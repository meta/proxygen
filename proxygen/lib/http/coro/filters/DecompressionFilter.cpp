/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * This source code is licensed under the BSD-style license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "proxygen/lib/http/coro/filters/DecompressionFilter.h"
#include <folly/io/Cursor.h>
#include <proxygen/lib/utils/ZstdStreamDecompressor.h>

namespace {

#define DecompressionFailedError \
  HTTPError(HTTPErrorCode::INTERNAL_ERROR, "DecompressionFilter failed")

using CompressionType = proxygen::CompressionType;
struct SupportedCompression {
  std::string_view name;
  CompressionType type;
};

// sorted in descending order of preference
constexpr std::array kSupportedCompressionTypes = {
    SupportedCompression{.name = "gzip", .type = CompressionType::GZIP},
    SupportedCompression{.name = "deflate", .type = CompressionType::DEFLATE},
    SupportedCompression{.name = "zstd", .type = CompressionType::ZSTD}};

using folly::coro::co_error;

using AcceptedEncodings =
    std::array<std::string_view, kSupportedCompressionTypes.size()>;
AcceptedEncodings getAcceptedEncodings() {
  AcceptedEncodings acceptedEncodings{};
  for (size_t idx = 0; idx < kSupportedCompressionTypes.size(); idx++) {
    acceptedEncodings[idx] = kSupportedCompressionTypes[idx].name;
  }
  return acceptedEncodings;
}

using namespace proxygen;
using namespace proxygen::coro;
void decompressionEgressHeaderEventHook(HTTPHeaderEvent& headerEvent) {
  // append the supported compression types if the header doesn't exist
  if (!headerEvent.headers->getHeaders().exists(HTTP_HEADER_ACCEPT_ENCODING)) {
    std::string acceptedEncodings = folly::join(", ", getAcceptedEncodings());
    headerEvent.headers->getHeaders().set(HTTP_HEADER_ACCEPT_ENCODING,
                                          acceptedEncodings);
  }
}

}; // namespace

namespace proxygen::coro {

DecompressionEgressFilter::DecompressionEgressFilter(HTTPSource* source)
    : MutateFilter(source,
                   /*headerHook=*/
                   decompressionEgressHeaderEventHook,
                   /*bodyHook=*/nullptr) {
}

folly::coro::Task<HTTPHeaderEvent>
DecompressionIngressFilter::readHeaderEvent() {
  auto headerEvent =
      co_await co_awaitTry(readHeaderEventImpl(/*deleteOnDone=*/false));
  auto guard = folly::makeGuard(lifetime(headerEvent));
  if (headerEvent.hasException() || headerEvent->eom) {
    co_yield folly::coro::co_result(std::move(headerEvent));
  }
  initializeWithHTTPMessage(*headerEvent->headers);
  co_yield folly::coro::co_result(std::move(headerEvent));
}

/* static */ bool DecompressionIngressFilter::compressionSupported(
    HTTPMessage& msg) {
  const auto& contentEncoding =
      msg.getHeaders().getSingleOrEmpty(HTTP_HEADER_CONTENT_ENCODING);
  return std::any_of(kSupportedCompressionTypes.begin(),
                     kSupportedCompressionTypes.end(),
                     [&contentEncoding](const auto& supportedCompression) {
                       return supportedCompression.name == contentEncoding;
                     });
}

void DecompressionIngressFilter::initializeWithHTTPMessage(HTTPMessage& msg) {
  auto& headers = msg.getHeaders();
  const auto& contentEncoding =
      headers.getSingleOrEmpty(HTTP_HEADER_CONTENT_ENCODING);

  // instantiate decompressor_ if supported compression type
  auto it = std::find_if(kSupportedCompressionTypes.begin(),
                         kSupportedCompressionTypes.end(),
                         [&contentEncoding](const auto& supportedCompression) {
                           return supportedCompression.name == contentEncoding;
                         });
  if (it != kSupportedCompressionTypes.end()) {
    headers.remove(HTTP_HEADER_CONTENT_LENGTH);
    headers.remove(HTTP_HEADER_CONTENT_ENCODING);
    headers.set(HTTP_HEADER_TRANSFER_ENCODING, "chunked");
    msg.setIsChunked(true);
    if (statsCallback_) {
      statsCallback_->onDecompressionAlgo(std::string(it->name));
    }
    if (it->type == CompressionType::ZSTD) {
      decompressor_ =
          std::make_unique<proxygen::decompression::ZstdStreamDecompressor>();
    } else {
      decompressor_ =
          std::make_unique<proxygen::decompression::ZlibStreamDecompressor>(
              it->type);
    }
  } else if (statsCallback_) {
    statsCallback_->onDecompressionAlgo("");
  }
}

folly::coro::Task<HTTPBodyEvent> DecompressionIngressFilter::readBodyEvent(
    uint32_t max) {
  using Status = decompression::BoundedStreamDecompressor::Status;
  constexpr uint32_t kDecodeQuantum = 64 * 1024;
  const auto capacity = std::min(max, kDecodeQuantum);
  bool terminal = true;
  auto guard = folly::makeGuard([this, &terminal] {
    if (terminal) {
      stopReading();
    }
  });
  auto error = [this] {
    if (statsCallback_) {
      statsCallback_->onDecompressionError();
    }
    return DecompressionFailedError;
  };

  while (true) {
    const bool needsInput =
        !compressedInput_ && decompressorStatus_ != Status::NEEDS_OUTPUT;
    if (decompressor_ && needsInput && upstreamEOM_) {
      if (decompressorStatus_ != Status::FINISHED) {
        co_yield co_error(error());
      }
      HTTPBodyEvent event{nullptr, true};
      event.byteEventRegistrations = std::move(pendingRegistrations_);
      co_return event;
    }
    if (decompressor_ && max == 0) {
      terminal = false;
      co_return HTTPBodyEvent{};
    }
    if (!decompressor_ || needsInput) {
      captureStreamID();
      auto bodyEvent = co_await co_awaitTry(readBodyEventImpl(
          decompressor_ ? capacity : max, /*deleteOnDone=*/false));
      if (bodyEvent.hasException()) {
        co_yield folly::coro::co_result(std::move(bodyEvent));
      }
      if (!decompressor_) {
        terminal = bodyEvent->eom;
        co_yield folly::coro::co_result(std::move(bodyEvent));
      }
      auto* body = asBodyEv(*bodyEvent);
      if (!body) {
        if (bodyEvent->eom && !decompressor_->finished()) {
          co_yield co_error(error());
        }
        terminal = bodyEvent->eom;
        co_yield folly::coro::co_result(std::move(bodyEvent));
      }
      if (body->chainLength() > capacity) {
        co_yield co_error(error());
      }
      upstreamEOM_ = bodyEvent->eom;
      pendingRegistrations_ = std::move(bodyEvent->byteEventRegistrations);
      if (auto compressed = body->move();
          compressed && compressed->computeChainDataLength() > 0) {
        // Own only this read's bytes, not a slice of a larger backing buffer.
        const auto length = compressed->computeChainDataLength();
        compressedInput_ = folly::IOBuf::create(length);
        folly::io::Cursor(compressed.get())
            .pull(compressedInput_->writableData(), length);
        compressedInput_->append(length);
      }
    }

    auto output = folly::IOBuf::create(capacity);
    decompression::BoundedStreamDecompressor::InputRange input;
    if (compressedInput_) {
      input = {.data = compressedInput_->data(),
               .size = compressedInput_->length()};
    }
    const auto result = decompressor_->decompress(
        input, {.data = output->writableData(), .size = capacity});
    XCHECK_LE(result.inputConsumed, input.size);
    XCHECK_LE(result.outputProduced, size_t{capacity});
    if (compressedInput_) {
      compressedInput_->trimStart(result.inputConsumed);
      if (compressedInput_->empty()) {
        compressedInput_.reset();
      }
    }
    decompressorStatus_ = result.status;
    const bool drained =
        !compressedInput_ && result.status != Status::NEEDS_OUTPUT;
    if (result.status == Status::ERROR ||
        (upstreamEOM_ && drained && result.status != Status::FINISHED)) {
      co_yield co_error(error());
    }
    if (result.outputProduced > 0 || (upstreamEOM_ && drained)) {
      output->append(result.outputProduced);
      if (output->empty()) {
        output.reset();
      } else if (output->length() < output->capacity() / 2) {
        output = folly::IOBuf::copyBuffer(output->data(), output->length());
      }
      HTTPBodyEvent event{std::move(output), upstreamEOM_ && drained};
      if (drained) {
        event.byteEventRegistrations = std::move(pendingRegistrations_);
        pendingRegistrations_.clear();
      }
      terminal = event.eom;
      co_return event;
    }
    if (drained && !pendingRegistrations_.empty()) {
      HTTPBodyEvent event{HTTPBodyEvent::Padding{}, 0};
      event.byteEventRegistrations = std::move(pendingRegistrations_);
      pendingRegistrations_.clear();
      terminal = false;
      co_return event;
    }
    if (result.status == Status::NEEDS_OUTPUT ||
        (result.status == Status::PROGRESS && result.inputConsumed == 0)) {
      co_yield co_error(error());
    }
  }
}

void DecompressionIngressFilter::stopReading(
    folly::Optional<const HTTPErrorCode> error) noexcept {
  compressedInput_.reset();
  pendingRegistrations_.clear();
  decompressor_.reset();
  if (readable()) {
    HTTPSourceFilter::stopReading(error);
  } else if (heapAllocated_) {
    delete this;
  }
}

}; // namespace proxygen::coro
