/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * This source code is licensed under the BSD-style license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "proxygen/lib/http/coro/filters/CompressionFilter.h"

#define CompressionFailedError \
  HTTPError(HTTPErrorCode::INTERNAL_ERROR, "CompressionFilter failed")

namespace proxygen::coro {
folly::coro::Task<HTTPHeaderEvent> CompressionFilter::readHeaderEvent() {
  // read from source
  auto headerEvent =
      co_await co_awaitTry(readHeaderEventImpl(/*deleteOnDone=*/false));
  auto guard = folly::makeGuard(lifetime(headerEvent));

  // check if compression should be skipped
  skipCompression_ = headerEvent.hasException() || headerEvent->eom ||
                     !params_->has_value() ||
                     !CompressionFilterUtils::shouldCompress(
                         *headerEvent->headers, params_->value());
  if (skipCompression_) {
    // passthru if skipping compression / has exception
    co_yield folly::coro::co_result(std::move(headerEvent));
  }

  // try to create compressor
  compressor_ = params_->value().compressorFactory();
  if (!compressor_ || compressor_->hasError()) {
    headerEvent.emplaceException(CompressionFailedError);
    co_yield folly::coro::co_result(std::move(headerEvent));
  }

  // always set compressed req/res to chunked
  headerEvent->headers->getHeaders().remove(HTTP_HEADER_CONTENT_LENGTH);
  headerEvent->headers->getHeaders().set(HTTP_HEADER_CONTENT_ENCODING,
                                         params_->value().headerEncoding);
  headerEvent->headers->setIsChunked(true);
  co_yield folly::coro::co_result(std::move(headerEvent));
}

folly::coro::Task<HTTPBodyEvent> CompressionFilter::readBodyEvent(
    uint32_t max) {
  if (pendingOutput_) {
    auto event = takeOutput(max);
    auto guard = folly::makeGuard(lifetime(event));
    co_return event;
  }
  // check if there's a pending event (i.e. trailer), deliver before reading
  // from source
  if (pendingBodyEvent_) {
    // wrap in folly::Try<> for lifetime() guard
    auto bodyEvent =
        folly::Try<HTTPBodyEvent>(std::move(pendingBodyEvent_.value()));
    auto guard = folly::makeGuard(lifetime(bodyEvent));
    co_yield folly::coro::co_result(std::move(bodyEvent));
  }

  if (max == 0) {
    co_return HTTPBodyEvent{};
  }

  captureStreamID();
  auto bodyEvent =
      co_await co_awaitTry(readBodyEventImpl(max, /*deleteOnDone=*/false));
  folly::Try<HTTPBodyEvent> result{HTTPBodyEvent{}};
  auto guard = folly::makeGuard(lifetime(result));

  // passthru on skipCompression flag or body exception
  if (skipCompression_ || bodyEvent.hasException()) {
    result = std::move(bodyEvent);
    co_yield folly::coro::co_result(std::move(result));
  }

  // try to compress body, validate success
  if (auto* body = asBodyEv(*bodyEvent)) {
    CHECK(compressor_);
    folly::IOBuf emptyBuf{};
    auto* pBuf = bodyEvent->event.body.empty() ? &emptyBuf : body->front();
    auto compressed = compressor_->compress(pBuf, bodyEvent->eom);
    if (compressor_->hasError()) {
      result.emplaceException(CompressionFailedError);
      co_yield folly::coro::co_result(std::move(result));
    }
    // replace with compressed body
    bodyEvent->event.body = std::move(compressed);
    pendingOutput_.emplace(std::move(*bodyEvent));
  } else if (bodyEvent->eom) {
    // force flushing pending data in compressor and verify success
    folly::IOBuf emptyBuf{};
    auto compressed = compressor_->compress(&emptyBuf, /*trailer=*/true);
    if (compressor_->hasError()) {
      result.emplaceException(CompressionFailedError);
      co_yield folly::coro::co_result(std::move(result));
    }
    // if no remaining unflushed data, return bodyEvent as is
    if (compressed == nullptr || compressed->empty()) {
      result = std::move(bodyEvent);
      co_yield folly::coro::co_result(std::move(result));
    }

    CHECK(!pendingBodyEvent_);
    pendingBodyEvent_.emplace(std::move(*bodyEvent));
    pendingOutput_.emplace(std::move(compressed), false);
  } else {
    result = std::move(bodyEvent);
    co_yield folly::coro::co_result(std::move(result));
  }

  result.emplace(takeOutput(max));
  co_yield folly::coro::co_result(std::move(result));
}

HTTPBodyEvent CompressionFilter::takeOutput(uint32_t max) {
  HTTPBodyEvent event;
  if (pendingOutput_->event.body.chainLength() > max) {
    event = HTTPBodyEvent(pendingOutput_->event.body.splitAtMost(max), false);
  } else {
    event = std::move(*pendingOutput_);
    pendingOutput_.reset();
  }
  auto body = event.event.body.move();
  if (body && body->computeChainDataLength() != 0) {
    if (body->computeChainDataLength() < body->computeChainCapacity() / 2) {
      if (body->isChained()) {
        body->coalesceWithHeadroomTailroom(0, 0);
      } else {
        body = folly::IOBuf::copyBuffer(body->data(), body->length());
      }
    }
    event.event.body = std::move(body);
  }
  return event;
}

void CompressionFilter::stopReading(
    folly::Optional<const HTTPErrorCode> error) noexcept {
  pendingOutput_.reset();
  pendingBodyEvent_.reset();
  compressor_.reset();
  if (readable()) {
    HTTPSourceFilter::stopReading(error);
  } else if (heapAllocated_) {
    delete this;
  }
}
} // namespace proxygen::coro
