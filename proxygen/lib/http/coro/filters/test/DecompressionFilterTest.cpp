/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * This source code is licensed under the BSD-style license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include <cstring>
#include <folly/CancellationToken.h>
#include <proxygen/lib/http/codec/test/TestUtils.h>
#include <proxygen/lib/http/coro/HTTPBodyEventQueue.h>
#include <proxygen/lib/http/coro/HTTPFixedSource.h>
#include <proxygen/lib/http/coro/HTTPSourceFilter.h>
#include <proxygen/lib/http/coro/HTTPSourceHolder.h>
#include <proxygen/lib/http/coro/HTTPSourceReader.h>
#include <proxygen/lib/http/coro/HTTPStreamSource.h>
#include <proxygen/lib/http/coro/filters/DecompressionFilter.h>
#include <proxygen/lib/http/coro/filters/DecompressionFilterFactory.h>
#include <proxygen/lib/http/coro/test/HTTPTestSources.h>
#include <proxygen/lib/http/coro/util/test/TestHelpers.h>
#include <proxygen/lib/utils/ZlibStreamCompressor.h>
#include <proxygen/lib/utils/ZstdStreamCompressor.h>

using namespace testing;

namespace {

using namespace proxygen::coro;
using folly::coro::co_error;

HTTPSource* getEgressDecompressionFilter(HTTPSource* source) {
  auto decompressionFilters = ClientDecompressionFilterFactory{}.makeFilters();
  // unused, avoid memory leak
  delete decompressionFilters.second;
  decompressionFilters.first->setSource(source);
  return decompressionFilters.first;
}

HTTPSource* getIngressDecompressionFilter(HTTPSource* source) {
  auto decompressionFilters = ClientDecompressionFilterFactory{}.makeFilters();
  // unused, avoid memory leak
  delete decompressionFilters.first;
  decompressionFilters.second->setSource(source);
  return decompressionFilters.second;
}

}; // namespace

namespace proxygen::coro::test {

class DecompressionEgressFilterTest : public testing::Test {
 public:
  folly::DrivableExecutor* getExecutor() {
    return &evb_;
  }

 protected:
  folly::EventBase evb_;
};

CO_TEST_F_X(DecompressionEgressFilterTest, TestExceptionPassthru) {
  // test yielding exception on header event
  {
    YieldExceptionSource headerEventExceptionSource{
        YieldExceptionSource::Stage::HeaderEvent,
        YieldExceptionSource::MessageType::Request};

    // wrap reqSource with an egress decompression filter
    auto* egressFilter =
        getEgressDecompressionFilter(&headerEventExceptionSource);

    auto headerEvent = co_await co_awaitTry(egressFilter->readHeaderEvent());
    XCHECK(headerEvent.hasException());
  }

  // test yielding exception on body event
  {
    YieldExceptionSource bodyEventExceptionSource =
        YieldExceptionSource{YieldExceptionSource::Stage::BodyEvent,
                             YieldExceptionSource::MessageType::Request};
    auto* egressFilter =
        getEgressDecompressionFilter(&bodyEventExceptionSource);

    auto headerEvent = co_await co_awaitTry(egressFilter->readHeaderEvent());
    XCHECK(!headerEvent.hasException());
    auto bodyEvent = co_await co_awaitTry(egressFilter->readBodyEvent());
    XCHECK(bodyEvent.hasException());
  }
}

CO_TEST_F_X(DecompressionEgressFilterTest, SkipExistingAcceptEncoding) {
  // create req HTTPMessage with existing "accept-encoding: foo" header
  auto getReq = makeGetRequest();
  getReq->getHeaders().set(HTTP_HEADER_ACCEPT_ENCODING, "foo");
  auto* reqSource =
      HTTPFixedSource::makeFixedSource(std::move(getReq), nullptr);

  // wrap reqSource with an egress decompression filter
  auto* egressFilter = getEgressDecompressionFilter(reqSource);

  // check filter doesn't modify header
  auto headerEvent = co_await co_awaitTry(egressFilter->readHeaderEvent());
  XCHECK(!headerEvent.hasException() && headerEvent->eom);
  auto acceptEncoding = headerEvent->headers->getHeaders().getSingleOrEmpty(
      HTTP_HEADER_ACCEPT_ENCODING);
  EXPECT_EQ(acceptEncoding, "foo");
}

CO_TEST_F_X(DecompressionEgressFilterTest, AddAcceptEncodingIfMissing) {
  // create req HTTPMessage without "accept-encoding" header
  auto reqSource = HTTPFixedSource::makeFixedSource(makeGetRequest(), nullptr);

  // wrap reqSource with an egress decompression filter
  auto* egressFilter = getEgressDecompressionFilter(reqSource);

  // check filter adds headers
  auto headerEvent = co_await co_awaitTry(egressFilter->readHeaderEvent());
  XCHECK(!headerEvent.hasException() && headerEvent->eom);
  auto acceptEncoding = headerEvent->headers->getHeaders().getSingleOrEmpty(
      HTTP_HEADER_ACCEPT_ENCODING);
  EXPECT_EQ(acceptEncoding, "gzip, deflate, zstd");
}

class DecompressionIngressFilterTest : public testing::Test {
 public:
  folly::DrivableExecutor* getExecutor() {
    return &evb_;
  }

 protected:
  folly::EventBase evb_;
};

CO_TEST_F_X(DecompressionIngressFilterTest, TestExceptionPassthru) {
  // test yielding exception on header event
  {
    YieldExceptionSource headerEventExceptionSource{
        YieldExceptionSource::Stage::HeaderEvent,
        YieldExceptionSource::MessageType::Response};

    // wrap reqSource with an egress decompression filter
    auto* ingressFilter =
        getIngressDecompressionFilter(&headerEventExceptionSource);

    auto headerEvent = co_await co_awaitTry(ingressFilter->readHeaderEvent());
    XCHECK(headerEvent.hasException());
  }

  // test yielding exception on body event
  {
    YieldExceptionSource bodyEventExceptionSource =
        YieldExceptionSource{YieldExceptionSource::Stage::BodyEvent,
                             YieldExceptionSource::MessageType::Response};

    auto* ingressFilter =
        getIngressDecompressionFilter(&bodyEventExceptionSource);

    auto headerEvent = co_await co_awaitTry(ingressFilter->readHeaderEvent());
    XCHECK(!headerEvent.hasException());
    auto bodyEvent = co_await co_awaitTry(ingressFilter->readBodyEvent());
    XCHECK(bodyEvent.hasException());
  }
}

struct DecompressionIngressFilterCompressionParam {
  DecompressionIngressFilterCompressionParam(std::string_view encoding,
                                             std::string_view body)
      : encoding{encoding}, body{folly::unhexlify(body)} {
  }

  const std::string encoding;
  const std::string body;
};

class DecompressionIngressFilterCompressionTest
    : public DecompressionIngressFilterTest
    , public testing::WithParamInterface<
          DecompressionIngressFilterCompressionParam> {};

CO_TEST_P_X(DecompressionIngressFilterCompressionTest,
            TestClientDecompression) {
  HTTPFixedSource respSource(
      makeResponse(200),
      /*body=*/folly::IOBuf::wrapBuffer(folly::ByteRange{GetParam().body}));
  respSource.msg_->getHeaders().set(HTTP_HEADER_CONTENT_ENCODING,
                                    GetParam().encoding);

  // should we modify the headers if just eom (i.e. no body)?
  auto* ingressFilter = getIngressDecompressionFilter(&respSource);
  auto headerEvent = co_await co_awaitTry(ingressFilter->readHeaderEvent());
  XCHECK(!headerEvent.hasException());
  const auto& respHeaders = headerEvent->headers->getHeaders();
  // should have been stripped by the filter
  EXPECT_FALSE(respHeaders.exists(HTTP_HEADER_CONTENT_ENCODING));
  EXPECT_FALSE(respHeaders.exists(HTTP_HEADER_CONTENT_LENGTH));
  const auto& transferEncoding =
      respHeaders.getSingleOrEmpty(HTTP_HEADER_TRANSFER_ENCODING);
  EXPECT_EQ(transferEncoding, "chunked");

  auto bodyEvent = co_await co_awaitTry(ingressFilter->readBodyEvent());
  XCHECK(!bodyEvent.hasException());
  XCHECK(bodyEvent->eventType == HTTPBodyEvent::EventType::BODY &&
         bodyEvent->eom);
  EXPECT_EQ(bodyEvent->event.body.move()->toString(),
            "abcdefghijklmnopqrstuvwxyz");
}

CO_TEST_P_X(DecompressionIngressFilterCompressionTest,
            TestServerDecompression) {
  HTTPFixedSource reqSource(
      makePostRequest(GetParam().body.size()),
      /*body=*/folly::IOBuf::wrapBuffer(folly::ByteRange{GetParam().body}));
  reqSource.msg_->getHeaders().set(HTTP_HEADER_CONTENT_ENCODING,
                                   GetParam().encoding);

  auto&& [requestFilter, responseFilter] =
      ServerDecompressionFilterFactory{}.makeFilters();
  XCHECK(responseFilter == nullptr);
  XCHECK(requestFilter != nullptr);
  requestFilter->setSource(&reqSource);

  const auto headerEvent =
      co_await co_awaitTry(requestFilter->readHeaderEvent());
  XCHECK(headerEvent.hasValue());
  const auto& respHeaders = headerEvent->headers->getHeaders();
  // should have been stripped by the filter
  EXPECT_FALSE(respHeaders.exists(HTTP_HEADER_CONTENT_ENCODING));
  EXPECT_FALSE(respHeaders.exists(HTTP_HEADER_CONTENT_LENGTH));
  const auto& transferEncoding =
      respHeaders.getSingleOrEmpty(HTTP_HEADER_TRANSFER_ENCODING);
  EXPECT_EQ(transferEncoding, "chunked");

  auto bodyEvent = co_await co_awaitTry(requestFilter->readBodyEvent());
  XCHECK(bodyEvent.hasValue() &&
         bodyEvent->eventType == HTTPBodyEvent::EventType::BODY &&
         bodyEvent->eom);
  EXPECT_EQ(bodyEvent->event.body.move()->toString(),
            "abcdefghijklmnopqrstuvwxyz");
}

struct DecompressionLifecycle {
  size_t sourceDestructions{0};
  size_t filterDestructions{0};
  size_t stopCalls{0};
  size_t bodyReads{0};
  uint32_t largestReadMax{0};
  folly::Optional<HTTPErrorCode> stopError;
};

class TrackedDecompressionSource : public HTTPStreamSource {
 public:
  TrackedDecompressionSource(folly::EventBase* evb,
                             std::string_view encoding,
                             DecompressionLifecycle& lifecycle,
                             Callback* callback = nullptr)
      : HTTPStreamSource(evb, 1, callback), lifecycle_(lifecycle) {
    auto msg = makeResponse(200);
    msg->getHeaders().set(HTTP_HEADER_CONTENT_ENCODING, std::string(encoding));
    headers(std::move(msg));
  }

  ~TrackedDecompressionSource() override {
    ++lifecycle_.sourceDestructions;
  }

  folly::coro::Task<HTTPBodyEvent> readBodyEvent(uint32_t max) override {
    ++lifecycle_.bodyReads;
    lifecycle_.largestReadMax = std::max(lifecycle_.largestReadMax, max);
    return HTTPStreamSource::readBodyEvent(max);
  }

  void stopReading(
      folly::Optional<const HTTPErrorCode> error) noexcept override {
    ++lifecycle_.stopCalls;
    if (error) {
      lifecycle_.stopError = *error;
    }
    HTTPStreamSource::stopReading(error);
  }

 private:
  DecompressionLifecycle& lifecycle_;
};

class TrackedDecompressionFilter : public DecompressionIngressFilter {
 public:
  TrackedDecompressionFilter(
      HTTPSource* source,
      DecompressionLifecycle& lifecycle,
      std::shared_ptr<StatsCallback> statsCallback = nullptr)
      : DecompressionIngressFilter(source, std::move(statsCallback)),
        lifecycle_(lifecycle) {
  }

  ~TrackedDecompressionFilter() override {
    ++lifecycle_.filterDestructions;
  }

 private:
  DecompressionLifecycle& lifecycle_;
};

CO_TEST_P_X(DecompressionIngressFilterCompressionTest,
            MalformedNonEOMCleansUp) {
  DecompressionLifecycle lifecycle;
  auto* source =
      new TrackedDecompressionSource(&evb_, GetParam().encoding, lifecycle);
  source->setHeapAllocated();
  source->body(folly::IOBuf::copyBuffer("not compressed"), 0, false);
  auto* filter = new TrackedDecompressionFilter(source, lifecycle);
  filter->setHeapAllocated();
  {
    HTTPSourceHolder holder(filter);
    co_await holder.readHeaderEvent();
    auto result = co_await co_awaitTry(holder.readBodyEvent());
    XCHECK(result.hasException());
    EXPECT_EQ(getHTTPError(result).code, HTTPErrorCode::INTERNAL_ERROR);
    EXPECT_FALSE(holder.readable());
    EXPECT_EQ(lifecycle.sourceDestructions, 1);
    EXPECT_EQ(lifecycle.filterDestructions, 1);
    EXPECT_EQ(lifecycle.stopCalls, 1);
    EXPECT_FALSE(lifecycle.stopError.has_value());
    if (lifecycle.filterDestructions == 0) {
      filter->stopReading();
    }
  }
  EXPECT_EQ(lifecycle.stopCalls, 1);
}

CO_TEST_P_X(DecompressionIngressFilterCompressionTest,
            CorruptTrailerNonEOMCleansUp) {
  auto body = GetParam().body;
  body.back() ^= 1;
  DecompressionLifecycle lifecycle;
  auto* source =
      new TrackedDecompressionSource(&evb_, GetParam().encoding, lifecycle);
  source->setHeapAllocated();
  source->body(folly::IOBuf::copyBuffer(body), 0, false);
  auto* filter = new TrackedDecompressionFilter(source, lifecycle);
  filter->setHeapAllocated();
  HTTPSourceHolder holder(filter);
  co_await holder.readHeaderEvent();
  auto prefix = co_await holder.readBodyEvent(body.size() - 4);
  EXPECT_FALSE(prefix.eom);
  EXPECT_EQ(lifecycle.sourceDestructions, 0);
  EXPECT_EQ(lifecycle.filterDestructions, 0);
  auto result = co_await co_awaitTry(holder.readBodyEvent());
  XCHECK(result.hasException());
  EXPECT_EQ(getHTTPError(result).code, HTTPErrorCode::INTERNAL_ERROR);
  EXPECT_EQ(lifecycle.sourceDestructions, 1);
  EXPECT_EQ(lifecycle.filterDestructions, 1);
  EXPECT_EQ(lifecycle.stopCalls, 1);
  EXPECT_FALSE(lifecycle.stopError.has_value());
  if (lifecycle.filterDestructions == 0) {
    filter->stopReading();
  }
}

CO_TEST_P_X(DecompressionIngressFilterCompressionTest,
            ErrorAtEOMDoesNotStopCompletedSource) {
  for (const auto& body :
       {std::string("not compressed"),
        GetParam().body.substr(0, GetParam().body.size() - 1)}) {
    DecompressionLifecycle lifecycle;
    auto* source =
        new TrackedDecompressionSource(&evb_, GetParam().encoding, lifecycle);
    source->setHeapAllocated();
    source->body(folly::IOBuf::copyBuffer(body), 0, true);
    auto* filter = new TrackedDecompressionFilter(source, lifecycle);
    filter->setHeapAllocated();
    HTTPSourceHolder holder(filter);
    co_await holder.readHeaderEvent();
    auto result = co_await co_awaitTry(holder.readBodyEvent());
    XCHECK(result.hasException());
    EXPECT_EQ(getHTTPError(result).code, HTTPErrorCode::INTERNAL_ERROR);
    EXPECT_EQ(lifecycle.sourceDestructions, 1);
    EXPECT_EQ(lifecycle.filterDestructions, 1);
    EXPECT_EQ(lifecycle.stopCalls, 0);
  }
}

CO_TEST_P_X(DecompressionIngressFilterCompressionTest, ValidEOMCleansUp) {
  DecompressionLifecycle lifecycle;
  auto* source =
      new TrackedDecompressionSource(&evb_, GetParam().encoding, lifecycle);
  source->setHeapAllocated();
  source->body(folly::IOBuf::copyBuffer(GetParam().body), 0, true);
  auto* filter = new TrackedDecompressionFilter(source, lifecycle);
  filter->setHeapAllocated();
  HTTPSourceHolder holder(filter);
  co_await holder.readHeaderEvent();
  auto result = co_await holder.readBodyEvent();
  EXPECT_TRUE(result.eom);
  EXPECT_EQ(result.event.body.move()->toString(), "abcdefghijklmnopqrstuvwxyz");
  EXPECT_EQ(lifecycle.sourceDestructions, 1);
  EXPECT_EQ(lifecycle.filterDestructions, 1);
  EXPECT_EQ(lifecycle.stopCalls, 0);
}

CO_TEST_P_X(DecompressionIngressFilterCompressionTest, UpstreamErrorCleansUp) {
  DecompressionLifecycle lifecycle;
  auto* source =
      new TrackedDecompressionSource(&evb_, GetParam().encoding, lifecycle);
  source->setHeapAllocated();
  auto* filter = new TrackedDecompressionFilter(source, lifecycle);
  filter->setHeapAllocated();
  HTTPSourceHolder holder(filter);
  co_await holder.readHeaderEvent();
  source->abort(HTTPErrorCode::CANCEL);
  auto result = co_await co_awaitTry(holder.readBodyEvent());
  XCHECK(result.hasException());
  EXPECT_EQ(getHTTPError(result).code, HTTPErrorCode::CANCEL);
  EXPECT_EQ(lifecycle.sourceDestructions, 1);
  EXPECT_EQ(lifecycle.filterDestructions, 1);
  EXPECT_EQ(lifecycle.stopCalls, 0);
}

CO_TEST_P_X(DecompressionIngressFilterCompressionTest,
            StackFilterStopsSourceOnce) {
  DecompressionLifecycle lifecycle;
  {
    TrackedDecompressionSource source(&evb_, GetParam().encoding, lifecycle);
    source.body(folly::IOBuf::copyBuffer("not compressed"), 0, false);
    {
      TrackedDecompressionFilter filter(&source, lifecycle);
      co_await filter.readHeaderEvent();
      auto result = co_await co_awaitTry(filter.readBodyEvent());
      XCHECK(result.hasException());
      EXPECT_FALSE(filter.readable());
      EXPECT_EQ(lifecycle.stopCalls, 1);
      EXPECT_EQ(lifecycle.sourceDestructions, 0);
      EXPECT_EQ(lifecycle.filterDestructions, 0);
    }
    EXPECT_EQ(lifecycle.stopCalls, 1);
    EXPECT_EQ(lifecycle.filterDestructions, 1);
  }
  EXPECT_EQ(lifecycle.sourceDestructions, 1);
}

class CancelOnSourceCompletion : public HTTPStreamSource::Callback {
 public:
  void sourceComplete(proxygen::HTTPCodec::StreamID,
                      folly::Optional<HTTPError> error) override {
    ++calls;
    EXPECT_TRUE(error.has_value());
    if (error) {
      EXPECT_EQ(error->code, HTTPErrorCode::NO_ERROR);
    }
    cancellation.requestCancellation();
  }

  folly::CancellationSource cancellation;
  size_t calls{0};
};

CO_TEST_P_X(DecompressionIngressFilterCompressionTest,
            CompletionCancelsReaderWithoutDoubleCleanup) {
  DecompressionLifecycle lifecycle;
  CancelOnSourceCompletion completion;
  auto* source = new TrackedDecompressionSource(
      &evb_, GetParam().encoding, lifecycle, &completion);
  source->setHeapAllocated();
  source->body(folly::IOBuf::copyBuffer("not compressed"), 0, false);
  auto* filter = new TrackedDecompressionFilter(source, lifecycle);
  filter->setHeapAllocated();
  HTTPSourceReader reader(filter);
  auto result = co_await co_awaitTry(folly::coro::co_withCancellation(
      completion.cancellation.getToken(), reader.read()));
  XCHECK(result.hasException());
  EXPECT_EQ(getHTTPError(result).code, HTTPErrorCode::INTERNAL_ERROR);
  EXPECT_EQ(completion.calls, 1);
  EXPECT_EQ(lifecycle.sourceDestructions, 1);
  EXPECT_EQ(lifecycle.filterDestructions, 1);
  EXPECT_EQ(lifecycle.stopCalls, 1);
  if (lifecycle.filterDestructions == 0) {
    filter->stopReading();
  }
}

CO_TEST_F_X(DecompressionIngressFilterTest, ZstdRatioErrorNonEOMCleansUp) {
  auto input = folly::IOBuf::copyBuffer(std::string(1024 * 1024, 'a'));
  ZstdStreamCompressor compressor(1);
  auto compressed = compressor.compress(input.get());
  XCHECK(compressed);
  XCHECK_LT(compressed->computeChainDataLength() * 1000,
            input->computeChainDataLength());
  DecompressionLifecycle lifecycle;
  auto* source = new TrackedDecompressionSource(&evb_, "zstd", lifecycle);
  source->setHeapAllocated();
  source->body(std::move(compressed), 0, false);
  auto* filter = new TrackedDecompressionFilter(source, lifecycle);
  filter->setHeapAllocated();
  HTTPSourceHolder holder(filter);
  co_await holder.readHeaderEvent();
  auto result = co_await co_awaitTry(holder.readBodyEvent());
  XCHECK(result.hasException());
  EXPECT_EQ(getHTTPError(result).code, HTTPErrorCode::INTERNAL_ERROR);
  EXPECT_EQ(lifecycle.sourceDestructions, 1);
  EXPECT_EQ(lifecycle.filterDestructions, 1);
  EXPECT_EQ(lifecycle.stopCalls, 1);
  EXPECT_FALSE(lifecycle.stopError.has_value());
  if (lifecycle.filterDestructions == 0) {
    filter->stopReading();
  }
}

std::unique_ptr<folly::IOBuf> compressBody(std::string_view encoding,
                                           const std::string& plaintext) {
  auto input = folly::IOBuf::copyBuffer(plaintext);
  if (encoding == "zstd") {
    ZstdStreamCompressor compressor(1);
    return compressor.compress(input.get());
  }
  ZlibStreamCompressor compressor(
      encoding == "gzip" ? CompressionType::GZIP : CompressionType::DEFLATE, 6);
  return compressor.compress(input.get());
}

class DecompressionQueueCallback : public HTTPBodyEventQueue::Callback {
 public:
  void onEgressBytesBuffered(int64_t bytes) noexcept override {
    bufferedBytes += bytes;
  }

  int64_t bufferedBytes{0};
};

CO_TEST_P_X(DecompressionIngressFilterCompressionTest, CompactInputOwnership) {
  struct BufferObserver {
    size_t& frees;
    void afterFreeExtBuffer() const noexcept {
      ++frees;
    }
    void afterReleaseExtBuffer() const noexcept {
      ADD_FAILURE() << "Unexpected release of compressed input";
    }
  };

  std::string plaintext;
  uint32_t random = 1;
  for (size_t i = 0; i < 16384; ++i) {
    random = random * 1664525U + 1013904223U;
    plaintext.push_back(static_cast<char>(random >> 24));
  }
  plaintext.insert(1024, size_t{256} * 1024, 'a');
  const auto encoded = compressBody(GetParam().encoding, plaintext)->toString();
  constexpr uint32_t kMax = 32768;
  XCHECK_LT(encoded.size(), kMax);

  for (const std::string_view layout :
       {"compact", "headroom", "tailroom", "chain", "split_tail"}) {
    for (const bool drain : {false, true}) {
      SCOPED_TRACE(layout);
      SCOPED_TRACE(drain);
      size_t frees = 0;
      size_t allocations = 0;
      auto makeInput =
          [&](std::string_view bytes, size_t headroom, size_t tailroom) {
            auto input = headroom || tailroom
                             ? folly::IOBuf::createCombined(
                                   headroom + bytes.size() + tailroom)
                             : folly::IOBuf::createSeparate(bytes.size());
            input->advance(headroom);
            memcpy(input->writableTail(), bytes.data(), bytes.size());
            input->append(bytes.size());
            XCHECK(input->appendSharedInfoObserver(BufferObserver{frees}));
            ++allocations;
            return input;
          };
      constexpr size_t kSpare = size_t{1} << 20;
      auto input = makeInput(
          layout == "chain" ? std::string_view(encoded).substr(0, 7) : encoded,
          layout == "headroom" ? kSpare : 0,
          layout == "tailroom" || layout == "chain" ? kSpare : 0);
      if (layout == "chain") {
        input->appendToChain(
            makeInput(std::string_view(encoded).substr(7), kSpare, 0));
      } else if (layout == "split_tail") {
        input.reset();
        frees = allocations = 0;
        auto parent = folly::IOBuf::createCombined(kSpare);
        parent->append(parent->capacity() - encoded.size());
        XCHECK(parent->appendSharedInfoObserver(BufferObserver{frees}));
        ++allocations;
        input = parent->maybeSplitTail();
        XCHECK(input);
        memcpy(input->writableTail(), encoded.data(), encoded.size());
        input->append(encoded.size());
        EXPECT_EQ(input->headroom(), 0);
        EXPECT_EQ(input->tailroom(), 0);
        EXPECT_EQ(input->capacity(), encoded.size());
      }
      DecompressionLifecycle lifecycle;
      auto* source =
          new TrackedDecompressionSource(&evb_, GetParam().encoding, lifecycle);
      source->setHeapAllocated();
      source->body(std::move(input), 0, true);
      auto* filter = new TrackedDecompressionFilter(source, lifecycle);
      filter->setHeapAllocated();
      HTTPSourceHolder holder(filter);
      co_await holder.readHeaderEvent();
      auto event = co_await holder.readBodyEvent(kMax);
      EXPECT_FALSE(event.eom);
      EXPECT_EQ(event.event.body.chainLength(), kMax);
      EXPECT_EQ(lifecycle.sourceDestructions, 1);
      EXPECT_EQ(frees, allocations);
      if (drain) {
        std::string decoded = event.event.body.move()->toString();
        for (size_t reads = 0;
             !event.eom && reads < plaintext.size() / kMax + 2;
             ++reads) {
          event = co_await holder.readBodyEvent(kMax);
          EXPECT_LE(event.event.body.chainLength(), kMax);
          if (auto body = event.event.body.move()) {
            decoded += body->toString();
          }
        }
        EXPECT_TRUE(event.eom);
        EXPECT_EQ(decoded, plaintext);
      } else {
        holder.stopReading(HTTPErrorCode::CANCEL);
      }
      EXPECT_EQ(frees, allocations);
      EXPECT_EQ(lifecycle.filterDestructions, 1);
    }
  }
}

CO_TEST_P_X(DecompressionIngressFilterCompressionTest,
            TinyOutputDoesNotRetainDecodeCapacity) {
  constexpr size_t kChunks = 128;
  std::unique_ptr<StreamCompressor> compressor;
  if (GetParam().encoding == "zstd") {
    compressor = std::make_unique<ZstdStreamCompressor>(1);
  } else {
    compressor = std::make_unique<ZlibStreamCompressor>(
        GetParam().encoding == "gzip" ? CompressionType::GZIP
                                      : CompressionType::DEFLATE,
        6);
  }
  DecompressionLifecycle lifecycle;
  auto* source =
      new TrackedDecompressionSource(&evb_, GetParam().encoding, lifecycle);
  source->setHeapAllocated();
  auto* filter = new TrackedDecompressionFilter(source, lifecycle);
  filter->setHeapAllocated();
  DecompressionQueueCallback callback;
  HTTPBodyEventQueue queue(&evb_, 1, callback);
  queue.setSource(filter);
  co_await queue.readHeaderEvent();
  std::string plaintext;
  for (size_t i = 0; i < kChunks; ++i) {
    const bool last = i + 1 == kChunks;
    const char byte = static_cast<char>('a' + i % 26);
    plaintext.push_back(byte);
    auto input = folly::IOBuf::copyBuffer(&byte, 1);
    auto compressed = compressor->compress(input.get(), last);
    XCHECK(compressed);
    source->body(std::move(compressed), 0, last);
    auto read = co_await queue.readBodyEvent();
    EXPECT_FALSE(read.resume.has_value());
    EXPECT_EQ(read.eom, last);
    EXPECT_EQ(queue.observedBodyLength(), i + 1);
  }
  EXPECT_EQ(callback.bufferedBytes, kChunks);
  auto event = queue.dequeueBodyEvent();
  EXPECT_TRUE(event.eom);
  auto output = event.event.body.move();
  XCHECK(output);
  EXPECT_EQ(output->toString(), plaintext);
  EXPECT_LE(output->computeChainCapacity(), kChunks * 256);
  EXPECT_TRUE(queue.empty());
  EXPECT_EQ(lifecycle.sourceDestructions, 1);
  EXPECT_EQ(lifecycle.filterDestructions, 1);
  EXPECT_EQ(lifecycle.stopCalls, 0);
}

CO_TEST_P_X(DecompressionIngressFilterCompressionTest,
            EmptyOutputDoesNotRetainDecodeCapacity) {
  auto compressed = compressBody(GetParam().encoding, "");
  XCHECK(compressed);
  DecompressionLifecycle lifecycle;
  auto* source =
      new TrackedDecompressionSource(&evb_, GetParam().encoding, lifecycle);
  source->setHeapAllocated();
  source->body(std::move(compressed), 0, true);
  auto* filter = new TrackedDecompressionFilter(source, lifecycle);
  filter->setHeapAllocated();
  HTTPSourceHolder holder(filter);
  co_await holder.readHeaderEvent();
  auto event = co_await holder.readBodyEvent();
  EXPECT_TRUE(event.eom);
  EXPECT_EQ(event.event.body.chainLength(), 0);
  EXPECT_FALSE(event.event.body.move());
  EXPECT_EQ(lifecycle.sourceDestructions, 1);
  EXPECT_EQ(lifecycle.filterDestructions, 1);
  EXPECT_EQ(lifecycle.stopCalls, 0);
}

CO_TEST_P_X(DecompressionIngressFilterCompressionTest,
            BoundsExpandedOutputAndPreservesBody) {
  std::string plaintext;
  for (size_t i = 0; i < 16384; ++i) {
    plaintext.push_back(static_cast<char>('a' + i % 26));
  }
  for (const uint32_t max : {1U, 128U, 129U, 65536U, UINT32_MAX}) {
    SCOPED_TRACE(max);
    auto compressed = compressBody(GetParam().encoding, plaintext);
    XCHECK(compressed);
    XCHECK_LT(compressed->computeChainDataLength(), 128U);
    DecompressionLifecycle lifecycle;
    auto* source =
        new TrackedDecompressionSource(&evb_, GetParam().encoding, lifecycle);
    source->setHeapAllocated();
    source->body(std::move(compressed), 0, true);
    auto* filter = new TrackedDecompressionFilter(source, lifecycle);
    filter->setHeapAllocated();
    HTTPSourceHolder holder(filter);
    co_await holder.readHeaderEvent();
    std::string decoded;
    bool eom = false;
    size_t reads = 0;
    while (!eom && ++reads <= plaintext.size() + 1) {
      auto event = co_await holder.readBodyEvent(max);
      XCHECK(asBodyEv(event));
      const auto length = event.event.body.chainLength();
      EXPECT_LE(length, std::min(max, 65536U));
      EXPECT_TRUE(length > 0 || event.eom);
      eom = event.eom;
      if (auto body = event.event.body.move()) {
        decoded += body->toString();
      }
      if (length > std::min(max, 65536U)) {
        break;
      }
    }
    EXPECT_TRUE(eom);
    EXPECT_EQ(decoded, plaintext);
    EXPECT_EQ(lifecycle.sourceDestructions, 1);
    EXPECT_EQ(lifecycle.filterDestructions, 1);
    EXPECT_EQ(lifecycle.stopCalls, 0);
    EXPECT_LE(lifecycle.largestReadMax, 65536);
  }
}

CO_TEST_P_X(DecompressionIngressFilterCompressionTest,
            CancelWhileOutputRemainsAfterUpstreamEOM) {
  auto compressed = compressBody(GetParam().encoding, std::string(8192, 'a'));
  XCHECK(compressed);
  XCHECK_LE(compressed->computeChainDataLength(), 128U);
  DecompressionLifecycle lifecycle;
  auto* source =
      new TrackedDecompressionSource(&evb_, GetParam().encoding, lifecycle);
  source->setHeapAllocated();
  source->body(std::move(compressed), 0, true);
  auto* filter = new TrackedDecompressionFilter(source, lifecycle);
  filter->setHeapAllocated();
  HTTPSourceHolder holder(filter);
  co_await holder.readHeaderEvent();
  auto event = co_await holder.readBodyEvent(128);
  EXPECT_FALSE(event.eom);
  EXPECT_EQ(event.event.body.chainLength(), 128);
  EXPECT_EQ(lifecycle.sourceDestructions, 1);
  EXPECT_EQ(lifecycle.filterDestructions, 0);
  EXPECT_EQ(holder.getStreamID(), uint64_t{1});
  holder.setReadTimeout(std::chrono::seconds(1));
  if (holder.readable()) {
    holder.stopReading(HTTPErrorCode::CANCEL);
  }
  EXPECT_EQ(lifecycle.filterDestructions, 1);
  EXPECT_EQ(lifecycle.stopCalls, 0);
}

CO_TEST_P_X(DecompressionIngressFilterCompressionTest,
            DrainsBufferedOutputBeforeReadingUpstream) {
  auto compressed = compressBody(GetParam().encoding, std::string(8192, 'a'));
  XCHECK(compressed);
  XCHECK_LE(compressed->computeChainDataLength(), 128U);
  DecompressionLifecycle lifecycle;
  auto* source =
      new TrackedDecompressionSource(&evb_, GetParam().encoding, lifecycle);
  source->setHeapAllocated();
  source->body(std::move(compressed), 0, false);
  auto* filter = new TrackedDecompressionFilter(source, lifecycle);
  filter->setHeapAllocated();
  HTTPSourceHolder holder(filter);
  co_await holder.readHeaderEvent();
  for (size_t i = 0; i < 2; ++i) {
    auto event = co_await holder.readBodyEvent(128);
    EXPECT_FALSE(event.eom);
    EXPECT_EQ(event.event.body.chainLength(), 128);
    EXPECT_EQ(lifecycle.bodyReads, 1);
  }
  holder.stopReading(HTTPErrorCode::CANCEL);
  EXPECT_EQ(lifecycle.sourceDestructions, 1);
  EXPECT_EQ(lifecycle.filterDestructions, 1);
  EXPECT_EQ(lifecycle.stopCalls, 1);
  EXPECT_EQ(lifecycle.stopError, HTTPErrorCode::CANCEL);
}

CO_TEST_P_X(DecompressionIngressFilterCompressionTest,
            DefaultReadsUseBoundedQuanta) {
  std::string plaintext;
  for (size_t i = 0; i < size_t{128} * 1024; ++i) {
    plaintext.push_back(static_cast<char>(i % 256));
  }
  DecompressionLifecycle lifecycle;
  auto* source =
      new TrackedDecompressionSource(&evb_, GetParam().encoding, lifecycle);
  source->setHeapAllocated();
  source->body(compressBody(GetParam().encoding, plaintext), 0, true);
  auto* filter = new TrackedDecompressionFilter(source, lifecycle);
  filter->setHeapAllocated();
  HTTPSourceHolder holder(filter);
  co_await holder.readHeaderEvent();
  std::string decoded;
  bool eom = false;
  while (!eom) {
    auto event = co_await holder.readBodyEvent();
    XCHECK(asBodyEv(event));
    EXPECT_LE(event.event.body.chainLength(), 65536);
    eom = event.eom;
    if (auto body = event.event.body.move()) {
      decoded += body->toString();
    }
  }
  EXPECT_EQ(decoded, plaintext);
  EXPECT_LE(lifecycle.largestReadMax, 65536);
  EXPECT_EQ(lifecycle.sourceDestructions, 1);
  EXPECT_EQ(lifecycle.filterDestructions, 1);
}

class RegisteredFixedSource : public HTTPFixedSource {
 public:
  using HTTPFixedSource::HTTPFixedSource;

  folly::coro::Task<HTTPBodyEvent> readBodyEvent(uint32_t max) override {
    auto event = co_await HTTPFixedSource::readBodyEvent(max);
    HTTPByteEventRegistration registration;
    registration.streamID = ++reads;
    if (callback) {
      registration.events = uint8_t(HTTPByteEvent::Type::TRANSPORT_WRITE);
      registration.callback = callback->getWeakRefCountedPtr();
    }
    event.byteEventRegistrations.push_back(std::move(registration));
    co_return event;
  }

  uint64_t reads{0};
  HTTPByteEventCallback* callback{nullptr};
};

CO_TEST_F_X(DecompressionIngressFilterTest,
            ZeroBudgetPassthroughPreservesTrailers) {
  for (bool heapAllocated : {false, true}) {
    RegisteredFixedSource source(makeResponse(200),
                                 folly::IOBuf::copyBuffer("abcdef"));
    source.trailers_ = std::make_unique<HTTPHeaders>();
    source.trailers_->set("x-end", "yes");
    DecompressionLifecycle lifecycle;
    auto exercise =
        [&](TrackedDecompressionFilter* filter) -> folly::coro::Task<void> {
      HTTPSourceHolder holder(filter);
      co_await holder.readHeaderEvent();
      auto empty = co_await holder.readBodyEvent(0);
      EXPECT_FALSE(empty.eom);
      EXPECT_EQ(empty.event.body.chainLength(), 0);
      EXPECT_EQ(source.reads, 1);
      EXPECT_EQ(lifecycle.filterDestructions, 0);
      auto body = co_await holder.readBodyEvent(6);
      EXPECT_FALSE(body.eom);
      EXPECT_EQ(body.event.body.move()->toString(), "abcdef");
      auto trailers = co_await holder.readBodyEvent(0);
      EXPECT_EQ(trailers.eventType, HTTPBodyEvent::TRAILERS);
      EXPECT_TRUE(trailers.eom);
      EXPECT_EQ(trailers.event.trailers->getSingleOrEmpty("x-end"), "yes");
      EXPECT_EQ(trailers.byteEventRegistrations.size(), 1);
      EXPECT_EQ(trailers.byteEventRegistrations.front().streamID, uint64_t{3});
      EXPECT_EQ(source.reads, 3);
      EXPECT_FALSE(holder.readable());
      EXPECT_EQ(lifecycle.filterDestructions, heapAllocated ? 1 : 0);
    };
    if (heapAllocated) {
      auto* filter = new TrackedDecompressionFilter(&source, lifecycle);
      filter->setHeapAllocated();
      co_await exercise(filter);
    } else {
      TrackedDecompressionFilter filter(&source, lifecycle);
      co_await exercise(&filter);
    }
    EXPECT_EQ(lifecycle.filterDestructions, 1);
  }
}

CO_TEST_F_X(DecompressionIngressFilterTest,
            ZeroBudgetPassthroughPreservesError) {
  YieldExceptionSource source{YieldExceptionSource::Stage::BodyEvent,
                              YieldExceptionSource::MessageType::Response};
  DecompressionLifecycle lifecycle;
  auto* filter = new TrackedDecompressionFilter(&source, lifecycle);
  filter->setHeapAllocated();
  HTTPSourceHolder holder(filter);
  co_await holder.readHeaderEvent();
  auto result = co_await co_awaitTry(holder.readBodyEvent(0));
  EXPECT_TRUE(result.hasException());
  EXPECT_FALSE(holder.readable());
  EXPECT_EQ(lifecycle.filterDestructions, 1);
}

CO_TEST_P_X(DecompressionIngressFilterCompressionTest,
            ZeroBudgetPausesCompressedReads) {
  std::string plaintext;
  for (size_t i = 0; i < 8192; ++i) {
    plaintext.push_back(static_cast<char>('a' + i % 26));
  }
  for (bool trailers : {false, true}) {
    for (bool heapAllocated : {false, true}) {
      auto compressed = compressBody(GetParam().encoding, plaintext);
      XCHECK_LE(compressed->computeChainDataLength(), 128U);
      RegisteredFixedSource source(makeResponse(200), std::move(compressed));
      source.msg_->getHeaders().set(HTTP_HEADER_CONTENT_ENCODING,
                                    GetParam().encoding);
      if (trailers) {
        source.trailers_ = std::make_unique<HTTPHeaders>();
      }
      DecompressionLifecycle lifecycle;
      auto exercise =
          [&](TrackedDecompressionFilter* filter) -> folly::coro::Task<void> {
        HTTPSourceHolder holder(filter);
        co_await holder.readHeaderEvent();
        std::string decoded;
        size_t registrations = 0;
        bool eom = false;
        size_t reads = 0;
        while (!eom && ++reads <= plaintext.size() + 2) {
          const auto upstreamReads = source.reads;
          auto empty = co_await holder.readBodyEvent(0);
          EXPECT_FALSE(empty.eom);
          EXPECT_EQ(empty.event.body.chainLength(), 0);
          EXPECT_TRUE(empty.byteEventRegistrations.empty());
          EXPECT_EQ(source.reads, upstreamReads);
          EXPECT_EQ(lifecycle.filterDestructions, 0);
          auto event = co_await holder.readBodyEvent(128);
          if (auto* body = asBodyEv(event)) {
            EXPECT_LE(body->chainLength(), 128);
            if (auto bytes = body->move()) {
              decoded += bytes->toString();
            }
          } else {
            EXPECT_TRUE(trailers);
            EXPECT_EQ(event.eventType, HTTPBodyEvent::TRAILERS);
            EXPECT_TRUE(event.eom);
          }
          for (const auto& registration : event.byteEventRegistrations) {
            EXPECT_EQ(registration.streamID, ++registrations);
            EXPECT_EQ(decoded, plaintext);
          }
          eom = event.eom;
        }
        EXPECT_TRUE(eom);
        EXPECT_EQ(decoded, plaintext);
        EXPECT_EQ(source.reads, trailers ? 2 : 1);
        EXPECT_EQ(registrations, source.reads);
        EXPECT_FALSE(holder.readable());
        EXPECT_EQ(lifecycle.filterDestructions, heapAllocated ? 1 : 0);
      };
      if (heapAllocated) {
        auto* filter = new TrackedDecompressionFilter(&source, lifecycle);
        filter->setHeapAllocated();
        co_await exercise(filter);
      } else {
        TrackedDecompressionFilter filter(&source, lifecycle);
        co_await exercise(&filter);
      }
      EXPECT_EQ(lifecycle.filterDestructions, 1);
    }
  }
}

CO_TEST_P_X(DecompressionIngressFilterCompressionTest,
            RegistrationsFollowFinalDecodedTail) {
  const std::string plaintext(8192, 'a');
  RegisteredFixedSource source(makeResponse(200),
                               compressBody(GetParam().encoding, plaintext));
  source.msg_->getHeaders().set(HTTP_HEADER_CONTENT_ENCODING,
                                GetParam().encoding);
  DecompressionIngressFilter filter(&source);
  co_await filter.readHeaderEvent();
  size_t decoded = 0;
  size_t registrations = 0;
  bool eom = false;
  while (!eom) {
    auto event = co_await filter.readBodyEvent(128);
    if (auto* body = asBodyEv(event)) {
      decoded += body->chainLength();
    }
    for (const auto& registration : event.byteEventRegistrations) {
      EXPECT_EQ(registration.streamID, uint64_t{1});
      EXPECT_EQ(decoded, plaintext.size());
      ++registrations;
    }
    eom = event.eom;
  }
  EXPECT_EQ(source.reads, 1);
  EXPECT_EQ(registrations, 1);
  EXPECT_EQ(decoded, plaintext.size());
}

CO_TEST_P_X(DecompressionIngressFilterCompressionTest,
            ZeroOutputRegistrationsDoNotAccumulate) {
  RegisteredFixedSource source(makeResponse(200),
                               folly::IOBuf::copyBuffer(GetParam().body));
  source.msg_->getHeaders().set(HTTP_HEADER_CONTENT_ENCODING,
                                GetParam().encoding);
  DecompressionIngressFilter filter(&source);
  co_await filter.readHeaderEvent();
  std::string decoded;
  size_t registrations = 0;
  bool eom = false;
  while (!eom) {
    auto event = co_await filter.readBodyEvent(1);
    if (auto* body = asBodyEv(event)) {
      if (auto bytes = body->move()) {
        decoded += bytes->toString();
      }
    } else {
      EXPECT_EQ(event.eventType, HTTPBodyEvent::PADDING);
      EXPECT_EQ(event.event.paddingSize, 0);
    }
    EXPECT_LE(event.byteEventRegistrations.size(), 1);
    for (const auto& registration : event.byteEventRegistrations) {
      EXPECT_EQ(registration.streamID, ++registrations);
      EXPECT_EQ(source.reads, registrations);
    }
    eom = event.eom;
  }
  EXPECT_EQ(decoded, "abcdefghijklmnopqrstuvwxyz");
  EXPECT_EQ(registrations, GetParam().body.size());
}

CO_TEST_P_X(DecompressionIngressFilterCompressionTest,
            PaddingAndTrailersFollowDecodedBody) {
  const std::string plaintext(8192, 'a');
  DecompressionLifecycle lifecycle;
  TrackedDecompressionSource source(&evb_, GetParam().encoding, lifecycle);
  source.body(compressBody(GetParam().encoding, plaintext), 0, false);
  source.padding(7);
  source.trailers(std::make_unique<HTTPHeaders>());
  DecompressionIngressFilter filter(&source);
  co_await filter.readHeaderEvent();
  std::string decoded;
  bool paddingSeen = false;
  bool eom = false;
  while (!eom) {
    auto event = co_await filter.readBodyEvent(128);
    if (auto* body = asBodyEv(event)) {
      EXPECT_FALSE(paddingSeen);
      if (auto bytes = body->move()) {
        decoded += bytes->toString();
      }
    } else if (event.eventType == HTTPBodyEvent::PADDING) {
      EXPECT_EQ(decoded, plaintext);
      EXPECT_EQ(event.event.paddingSize, 7);
      paddingSeen = true;
    } else {
      EXPECT_EQ(event.eventType, HTTPBodyEvent::TRAILERS);
      EXPECT_TRUE(paddingSeen);
      EXPECT_TRUE(event.eom);
    }
    eom = event.eom;
  }
  EXPECT_EQ(decoded, plaintext);
  EXPECT_EQ(lifecycle.stopCalls, 0);
}

class CountingByteEventCallback : public HTTPByteEventCallback {
 public:
  void onByteEvent(HTTPByteEvent) override {
    ADD_FAILURE() << "Undelivered registration fired";
  }

  void onByteEventCanceled(HTTPByteEvent event, HTTPError error) override {
    EXPECT_EQ(event.type, HTTPByteEvent::Type::TRANSPORT_WRITE);
    EXPECT_EQ(error.code, HTTPErrorCode::CANCEL);
    ++cancellations;
  }

  size_t cancellations{0};
};

CO_TEST_P_X(DecompressionIngressFilterCompressionTest,
            CancelRetainedRegistrationOnce) {
  CountingByteEventCallback callback;
  {
    RegisteredFixedSource source(
        makeResponse(200),
        compressBody(GetParam().encoding, std::string(8192, 'a')));
    source.callback = &callback;
    source.msg_->getHeaders().set(HTTP_HEADER_CONTENT_ENCODING,
                                  GetParam().encoding);
    DecompressionIngressFilter filter(&source);
    co_await filter.readHeaderEvent();
    auto event = co_await filter.readBodyEvent(128);
    EXPECT_FALSE(event.eom);
    EXPECT_TRUE(event.byteEventRegistrations.empty());
    EXPECT_EQ(callback.cancellations, 0);
    auto empty = co_await filter.readBodyEvent(0);
    EXPECT_FALSE(empty.eom);
    EXPECT_EQ(empty.event.body.chainLength(), 0);
    EXPECT_TRUE(empty.byteEventRegistrations.empty());
    EXPECT_EQ(source.reads, 1);
    EXPECT_EQ(callback.cancellations, 0);
    filter.stopReading(HTTPErrorCode::CANCEL);
    EXPECT_EQ(callback.cancellations, 1);
  }
  EXPECT_EQ(callback.cancellations, 1);
}

INSTANTIATE_TEST_SUITE_P(
    DecompressionIngressFilterCompressionTests,
    DecompressionIngressFilterCompressionTest,
    testing::Values(DecompressionIngressFilterCompressionParam(
                        "gzip",
                        // gzip of "abcdefghijklmnopqrstuvwxyz"
                        "1f8b080092a3326600ff011a00e5ff6162636465666768696a6b6c"
                        "6d6e6f7071727374"
                        "75767778797abd50274c1a000000"),
                    DecompressionIngressFilterCompressionParam(
                        "deflate",
                        // deflate of "abcdefghijklmnopqrstuvwxyz"
                        "7801011a00e5ff6162636465666768696a6b6c6d6e6f7071727374"
                        "75767778797a90860b20"),
                    DecompressionIngressFilterCompressionParam(
                        "zstd",
                        // zstd of "abcdefghijklmnopqrstuvwxyz"
                        "28b52ffd0458d100006162636465666768696a6b6c6d6e6f707172"
                        "737475767778797a5c8389fa")),
    [](const auto& info) { return info.param.encoding; });

CO_TEST_F_X(DecompressionIngressFilterTest, TestUnsupportedCompression) {
  HTTPFixedSource respSource(
      makeResponse(200),
      /*body=*/folly::IOBuf::copyBuffer("abcdefghijklmnopqrstuvwxyz"));
  respSource.msg_->getHeaders().set(HTTP_HEADER_CONTENT_ENCODING,
                                    "foo-bar-baz");

  auto* ingressFilter = getIngressDecompressionFilter(&respSource);
  auto headerEvent = co_await co_awaitTry(ingressFilter->readHeaderEvent());
  XCHECK(!headerEvent.hasException());
  const auto& respHeaders = headerEvent->headers->getHeaders();
  // should NOT have been stripped by the filter
  const auto& contentEncoding =
      respHeaders.getSingleOrEmpty(HTTP_HEADER_CONTENT_ENCODING);
  EXPECT_EQ(contentEncoding, "foo-bar-baz");
  EXPECT_TRUE(respHeaders.exists(HTTP_HEADER_CONTENT_LENGTH));

  auto bodyEvent = co_await co_awaitTry(ingressFilter->readBodyEvent());
  XCHECK(!bodyEvent.hasException());
  XCHECK(bodyEvent->eventType == HTTPBodyEvent::EventType::BODY &&
         bodyEvent->eom);
  // should be identical to original body
  EXPECT_EQ(bodyEvent->event.body.move()->to<std::string>(),
            "abcdefghijklmnopqrstuvwxyz");
}

CO_TEST_F_X(DecompressionIngressFilterTest, TestMalformedCompression) {
  // gzip of "abcdefghijklmnopqrstuvwxyz" prefixed with "faceb00c"
  auto gzip = folly::unhexlify(
      "faceb00c"
      "1f8b080092a3326600ff011a00e5ff6162636465666768696a6b6c6d6e6f707172737475"
      "767778797abd50274c1a000000");

  HTTPFixedSource respSource(makeResponse(200),
                             /*body=*/folly::IOBuf::copyBuffer(gzip));
  respSource.msg_->getHeaders().set(HTTP_HEADER_CONTENT_ENCODING, "gzip");

  auto* ingressFilter = getIngressDecompressionFilter(&respSource);
  auto headerEvent = co_await co_awaitTry(ingressFilter->readHeaderEvent());
  XCHECK(!headerEvent.hasException());
  const auto& respHeaders = headerEvent->headers->getHeaders();
  // should have been stripped by the filter
  EXPECT_FALSE(respHeaders.exists(HTTP_HEADER_CONTENT_ENCODING));
  EXPECT_FALSE(respHeaders.exists(HTTP_HEADER_CONTENT_LENGTH));
  const auto& transferEncoding =
      respHeaders.getSingleOrEmpty(HTTP_HEADER_TRANSFER_ENCODING);
  EXPECT_EQ(transferEncoding, "chunked");

  auto bodyEvent = co_await co_awaitTry(ingressFilter->readBodyEvent());
  XCHECK(bodyEvent.hasException());
}

class MockStatsCallback : public DecompressionIngressFilter::StatsCallback {
 public:
  MOCK_METHOD(void, onDecompressionAlgo, (const std::string& algo), (override));
  MOCK_METHOD(void, onDecompressionError, (), (override));
};

class RegisteredDecompressionSource : public TrackedDecompressionSource {
 public:
  using TrackedDecompressionSource::TrackedDecompressionSource;

  folly::coro::Task<HTTPBodyEvent> readBodyEvent(uint32_t max) override {
    auto callback = byteEventCallback->getWeakRefCountedPtr();
    auto event = co_await TrackedDecompressionSource::readBodyEvent(max);
    auto& registration = event.byteEventRegistrations.emplace_back();
    registration.events = uint8_t(HTTPByteEvent::Type::TRANSPORT_WRITE);
    registration.callback = std::move(callback);
    co_return event;
  }

  HTTPByteEventCallback* byteEventCallback{nullptr};
};

class MockDecompressionByteEventCallback : public HTTPByteEventCallback {
 public:
  MOCK_METHOD(void, onByteEvent, (HTTPByteEvent), (override));
  MOCK_METHOD(void,
              onByteEventCanceled,
              (HTTPByteEvent, HTTPError),
              (override));
};

CO_TEST_P_X(DecompressionIngressFilterCompressionTest,
            LocalErrorReportsBeforeCancelingByteEvents) {
  for (bool eom : {false, true}) {
    DecompressionLifecycle lifecycle;
    bool errorReported = false;
    auto stats = std::make_shared<StrictMock<MockStatsCallback>>();
    StrictMock<MockDecompressionByteEventCallback> byteEventCallback;
    EXPECT_CALL(*stats, onDecompressionAlgo(GetParam().encoding));
    EXPECT_CALL(*stats, onDecompressionError()).WillOnce([&] {
      errorReported = true;
      EXPECT_EQ(lifecycle.filterDestructions, 0);
    });
    EXPECT_CALL(byteEventCallback, onByteEventCanceled(_, _))
        .WillOnce(
            [&](HTTPByteEvent, HTTPError) { EXPECT_TRUE(errorReported); });
    auto* source = new RegisteredDecompressionSource(
        &evb_, GetParam().encoding, lifecycle);
    source->byteEventCallback = &byteEventCallback;
    source->setHeapAllocated();
    auto body = eom ? GetParam().body.substr(0, GetParam().body.size() - 1)
                    : std::string("not compressed");
    source->body(folly::IOBuf::copyBuffer(body), 0, eom);
    auto* filter = new TrackedDecompressionFilter(source, lifecycle, stats);
    filter->setHeapAllocated();
    HTTPSourceHolder holder(filter);
    co_await holder.readHeaderEvent();
    auto result = co_await co_awaitTry(holder.readBodyEvent());
    XCHECK(result.hasException());
    EXPECT_EQ(getHTTPError(result).code, HTTPErrorCode::INTERNAL_ERROR);
    EXPECT_FALSE(holder.readable());
    EXPECT_EQ(lifecycle.sourceDestructions, 1);
    EXPECT_EQ(lifecycle.filterDestructions, 1);
    EXPECT_EQ(lifecycle.stopCalls, eom ? 0 : 1);
  }
}

CO_TEST_P_X(DecompressionIngressFilterCompressionTest,
            TestStatsCallback_Normal) {
  HTTPFixedSource respSource(
      makeResponse(200),
      /*body=*/folly::IOBuf::wrapBuffer(folly::ByteRange{GetParam().body}));
  respSource.msg_->getHeaders().set(HTTP_HEADER_CONTENT_ENCODING,
                                    GetParam().encoding);

  auto cb = std::make_shared<MockStatsCallback>();
  auto* ingressFilter = new DecompressionIngressFilter(&respSource, cb);
  ingressFilter->setHeapAllocated();

  EXPECT_CALL(*cb, onDecompressionAlgo(GetParam().encoding)).Times(1);
  EXPECT_CALL(*cb, onDecompressionError()).Times(0);

  co_await co_awaitTry(ingressFilter->readHeaderEvent());
  co_await co_awaitTry(ingressFilter->readBodyEvent());
}

CO_TEST_F_X(DecompressionIngressFilterTest, TestStatsCallback_Unsupported) {
  HTTPFixedSource respSource(
      makeResponse(200),
      /*body=*/folly::IOBuf::copyBuffer("abcdefghijklmnopqrstuvwxyz"));
  respSource.msg_->getHeaders().set(HTTP_HEADER_CONTENT_ENCODING,
                                    "foo-bar-baz");

  auto cb = std::make_shared<MockStatsCallback>();
  auto* ingressFilter = new DecompressionIngressFilter(&respSource, cb);
  ingressFilter->setHeapAllocated();

  EXPECT_CALL(*cb, onDecompressionAlgo("")).Times(1);
  EXPECT_CALL(*cb, onDecompressionError()).Times(0);
  co_await co_awaitTry(ingressFilter->readHeaderEvent());
  co_await co_awaitTry(ingressFilter->readBodyEvent());
}

CO_TEST_F_X(DecompressionIngressFilterTest, TestStatsCallback_Failure) {
  // gzip of "abcdefghijklmnopqrstuvwxyz" prefixed with "faceb00c"
  auto gzip = folly::unhexlify(
      "faceb00c"
      "1f8b080092a3326600ff011a00e5ff6162636465666768696a6b6c6d6e6f707172737475"
      "767778797abd50274c1a000000");

  HTTPFixedSource respSource(makeResponse(200),
                             /*body=*/folly::IOBuf::copyBuffer(gzip));
  respSource.msg_->getHeaders().set(HTTP_HEADER_CONTENT_ENCODING, "gzip");

  auto cb = std::make_shared<MockStatsCallback>();
  auto* ingressFilter = new DecompressionIngressFilter(&respSource, cb);
  ingressFilter->setHeapAllocated();

  EXPECT_CALL(*cb, onDecompressionAlgo("gzip")).Times(1);
  EXPECT_CALL(*cb, onDecompressionError()).Times(1);

  co_await co_awaitTry(ingressFilter->readHeaderEvent());
  auto bodyEvent = co_await co_awaitTry(ingressFilter->readBodyEvent());
  XCHECK(bodyEvent.hasException());
}

} // namespace proxygen::coro::test
