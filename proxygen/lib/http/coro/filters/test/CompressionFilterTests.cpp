/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * This source code is licensed under the BSD-style license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "proxygen/lib/http/coro/filters/CompressionFilter.h"
#include <array>
#include <cstring>
#include <folly/coro/GmockHelpers.h>
#include <optional>
#include <proxygen/lib/http/codec/test/TestUtils.h>
#include <proxygen/lib/http/coro/HTTPFixedSource.h>
#include <proxygen/lib/http/coro/HTTPHybridSource.h>
#include <proxygen/lib/http/coro/HTTPSourceReader.h>
#include <proxygen/lib/http/coro/filters/DecompressionFilter.h>
#include <proxygen/lib/http/coro/test/Mocks.h>
#include <proxygen/lib/utils/ZlibStreamCompressor.h>
#include <proxygen/lib/utils/ZstdStreamDecompressor.h>

using namespace testing;
using namespace proxygen;
using namespace proxygen::coro;

namespace proxygen::coro::test {
MATCHER_P(IOBufEquals, expected, "") {
  return folly::IOBufEqualTo()(arg, expected);
}

struct ZlibTest {
  static std::unique_ptr<proxygen::decompression::StreamDecompressor>
  makeDecompressor() {
    return std::make_unique<proxygen::decompression::ZlibStreamDecompressor>(
        CompressionType::GZIP);
  }
  static std::string getExpectedEncoding() {
    return "gzip";
  }
  static int32_t getCompressionLevel() {
    return 4 /* default */;
  }
};

struct ZstdTest {
  static std::unique_ptr<proxygen::decompression::StreamDecompressor>
  makeDecompressor() {
    return std::make_unique<proxygen::decompression::ZstdStreamDecompressor>();
  }
  static std::string getExpectedEncoding() {
    return "zstd";
  }
  static int32_t getCompressionLevel() {
    return 4 /* default */;
  }
};

template <typename T>
class CompressionFilterTest : public Test {
 public:
  using CodecType = T;

  void SetUp() override {
    zd_ = T::makeDecompressor();
    source_ = new HTTPStreamSource(&evb_);
    source_->setHeapAllocated();
  }

  void TearDown() override {
  }

 protected:
  HTTPStreamSource* source_;
  std::unique_ptr<proxygen::decompression::StreamDecompressor> zd_;
  folly::EventBase evb_;

  void exercise_compression(
      bool expectCompression,
      const std::string& acceptedEncoding,
      const std::string& expectedEncoding,
      std::unique_ptr<HTTPMessage> respMsg,
      std::unique_ptr<folly::IOBuf> maybeChainedRespBody,
      const CompressionFilterUtils::FactoryOptions& compressionOpts) {
    // single iobuf in chain implies non-chunked msg
    bool isResponseChunked = maybeChainedRespBody->isChained();

    // testing response-only path (TODO: request&response path)
    if (!isResponseChunked) {
      // send unchunked response (however, coro doesn't currently support
      // unchunked compression – it will later override ContentLength header)
      EXPECT_FALSE(respMsg->getIsChunked());
      const auto respLen = maybeChainedRespBody->computeChainDataLength();
      respMsg->getHeaders().set(HTTP_HEADER_CONTENT_LENGTH,
                                folly::to<std::string>(respLen));
    }
    respMsg->setIsChunked(isResponseChunked);
    // queue response into source (with trailers to exercise trailing chunk)
    source_->headers(std::move(respMsg), /*eom=*/false);
    source_->body(maybeChainedRespBody->clone(), /*padding=*/0, /*eom=*/false);
    source_->trailers([]() {
      auto msg = std::make_unique<HTTPHeaders>();
      msg->add("foo", "bar");
      return msg;
    }());
    source_->eom();

    // create the compression filter if the client has declared support for it
    HTTPMessage req;
    req.getHeaders().set(HTTP_HEADER_ACCEPT_ENCODING, acceptedEncoding);
    auto filterParams =
        std::make_shared<folly::Optional<CompressionFilterUtils::FilterParams>>(
            CompressionFilterUtils::getFilterParams(req, compressionOpts));

    HTTPSourceReader reader;
    // create compression filter and set it to read from source_; set reader to
    // read from compression filter
    auto* compressionFilter =
        new CompressionFilter(source_, std::move(filterParams));
    compressionFilter->setHeapAllocated();
    reader.setSource(compressionFilter);

    reader.onHeaders(
        [expectCompression, expectedEncoding](
            std::unique_ptr<HTTPMessage> msg, bool /*final*/, bool /*eom*/) {
          if (expectCompression) {
            EXPECT_TRUE(msg->checkForHeaderToken(
                HTTP_HEADER_CONTENT_ENCODING, expectedEncoding.c_str(), false));
          }
          // coro filter currently only supports chunked compression
          EXPECT_EQ(expectCompression, msg->getIsChunked());
          // "Content-Length" is not set on chunked messages
          const auto& headers = msg->getHeaders();
          EXPECT_EQ(msg->getIsChunked(), !headers.exists("Content-Length"));
          return HTTPSourceReader::Continue;
        });

    // Accumulate the body, decompressing it if it's compressed
    std::unique_ptr<folly::IOBuf> decompressedResponseBody;
    reader.onBody([&](BufQueue body, bool eof) -> bool {
      // nothing to process
      if (body.chainLength() == 0) {
        return HTTPSourceReader::Continue;
      }
      auto processedBody =
          expectCompression ? zd_->decompress(body.move().get()) : body.move();
      CHECK(!zd_->hasError()) << "Failed to decompress body!";
      if (decompressedResponseBody) {
        decompressedResponseBody->prependChain(std::move(processedBody));
      } else {
        decompressedResponseBody = std::move(processedBody);
      }
      return HTTPSourceReader::Continue;
    });

    // read source
    co_withExecutor(&evb_, reader.read()).start();
    evb_.loop();

    CHECK(decompressedResponseBody);
    EXPECT_THAT(decompressedResponseBody.get(),
                IOBufEquals(maybeChainedRespBody.get()));
  }

  // Helper method to convert a vector of strings to an IOBuf chain
  // specifically create a chain because the chain pieces are chunks
  std::unique_ptr<folly::IOBuf> createResponseChain(
      const std::vector<std::string>& bodyStrings) {
    std::unique_ptr<folly::IOBuf> responseBodyChain;
    for (auto& s : bodyStrings) {
      auto nextBody = folly::IOBuf::copyBuffer(s.c_str());
      if (responseBodyChain) {
        responseBodyChain->prependChain(std::move(nextBody));
      } else {
        responseBodyChain = std::move(nextBody);
      }
    }
    return responseBodyChain;
  }

  // create compression object with provided options
  CompressionFilterUtils::FactoryOptions createCompressionOpts(
      int32_t compressionLevel = T::getCompressionLevel(),
      uint32_t minimumCompressionSize = 1,
      bool disableCompressionForThisEncoding = false) {
    CompressionFilterUtils::FactoryOptions opts{};
    opts.zlibCompressionLevel = compressionLevel;
    opts.minimumCompressionSize = minimumCompressionSize;
    opts.compressibleContentTypes = std::make_shared<std::set<std::string>>(
        std::set<std::string>{"text/html"});
    opts.enableZstd = true;
    if (disableCompressionForThisEncoding) {
      if (CodecType::getExpectedEncoding() == "gzip") {
        opts.enableGzip = false;
      }
      if (CodecType::getExpectedEncoding() == "zstd") {
        opts.enableZstd = false;
      }
    }
    return opts;
  }

  // create http resp message object with provided headers
  std::unique_ptr<HTTPMessage> createResponse(
      std::string contentType, bool respAlreadyCompressed = false) {
    // create response message & headers
    auto msg = makeResponse(200);
    msg->getHeaders().set(HTTP_HEADER_CONTENT_TYPE, contentType);
    // response already compressed, signal via header to skip filter
    if (respAlreadyCompressed) {
      msg->getHeaders().set(HTTP_HEADER_CONTENT_ENCODING, "gzip");
    }
    return msg;
  }
};

using CompressionCodecs = ::testing::Types<ZlibTest, ZstdTest>;

TYPED_TEST_SUITE(CompressionFilterTest, CompressionCodecs);

class CheckedCompressionFilter : public CompressionFilter {
 public:
  using CompressionFilter::CompressionFilter;

  folly::coro::Task<HTTPHeaderEvent> readHeaderEvent() override {
    auto event = co_await CompressionFilter::readHeaderEvent();
    EXPECT_TRUE(
        event.headers->getHeaders().exists(HTTP_HEADER_CONTENT_ENCODING));
    co_return event;
  }

  folly::coro::Task<HTTPBodyEvent> readBodyEvent(uint32_t max) override {
    auto event = co_await CompressionFilter::readBodyEvent(max);
    if (auto* body = asBodyEv(event)) {
      EXPECT_LE(body->chainLength(), max);
    }
    co_return event;
  }
};

TYPED_TEST(CompressionFilterTest, DecompressionDrainsCompressionTrailers) {
  using Codec = typename TestFixture::CodecType;
  auto response = this->createResponse("text/html");
  response->setIsChunked(true);
  this->source_->headers(std::move(response));
  this->source_->body(folly::IOBuf::copyBuffer("abcdef"), 0, false);
  auto trailers = std::make_unique<HTTPHeaders>();
  trailers->add("foo", "bar");
  this->source_->trailers(std::move(trailers));
  this->source_->eom();

  HTTPMessage request;
  request.getHeaders().set(HTTP_HEADER_ACCEPT_ENCODING,
                           Codec::getExpectedEncoding());
  auto params =
      std::make_shared<folly::Optional<CompressionFilterUtils::FilterParams>>(
          CompressionFilterUtils::getFilterParams(
              request, this->createCompressionOpts()));
  CheckedCompressionFilter compressed(this->source_, std::move(params));
  DecompressionIngressFilter decompressed(&compressed);
  std::string output;
  bool trailersSeen = false;
  bool eom = false;
  auto drain = [&]() -> folly::coro::Task<void> {
    co_await decompressed.readHeaderEvent();
    for (size_t reads = 0; !eom && reads < 8; ++reads) {
      auto event = co_await decompressed.readBodyEvent(128);
      if (auto* body = asBodyEv(event)) {
        if (auto bytes = body->move()) {
          output += bytes->toString();
        }
      } else {
        EXPECT_EQ(event.eventType, HTTPBodyEvent::TRAILERS);
        EXPECT_EQ(event.event.trailers->getSingleOrEmpty("foo"), "bar");
        EXPECT_TRUE(event.eom);
        trailersSeen = true;
      }
      eom = event.eom;
    }
  };
  co_withExecutor(&this->evb_, drain()).start();
  this->evb_.loop();
  EXPECT_TRUE(eom);
  EXPECT_TRUE(trailersSeen);
  EXPECT_EQ(output, "abcdef");
}

TYPED_TEST(CompressionFilterTest,
           DecompressionDrainsCompressionWithChangingMax) {
  using Codec = typename TestFixture::CodecType;
  auto response = this->createResponse("text/html");
  response->setIsChunked(true);
  this->source_->headers(std::move(response));
  this->source_->body(folly::IOBuf::copyBuffer("abcdef"), 0, false);
  auto trailers = std::make_unique<HTTPHeaders>();
  trailers->add("foo", "bar");
  this->source_->trailers(std::move(trailers));
  this->source_->eom();

  HTTPMessage request;
  request.getHeaders().set(HTTP_HEADER_ACCEPT_ENCODING,
                           Codec::getExpectedEncoding());
  auto params =
      std::make_shared<folly::Optional<CompressionFilterUtils::FilterParams>>(
          CompressionFilterUtils::getFilterParams(
              request, this->createCompressionOpts()));
  CheckedCompressionFilter compressed(this->source_, std::move(params));
  DecompressionIngressFilter decompressed(&compressed);
  std::string output;
  bool trailersSeen = false;
  bool eom = false;
  auto drain = [&]() -> folly::coro::Task<void> {
    co_await decompressed.readHeaderEvent();
    for (size_t reads = 0; !eom && reads < 256; ++reads) {
      auto event = co_await decompressed.readBodyEvent(reads % 3 == 0 ? 1 : 3);
      if (auto* body = asBodyEv(event)) {
        if (auto bytes = body->move()) {
          output += bytes->toString();
        }
      } else {
        EXPECT_EQ(event.eventType, HTTPBodyEvent::TRAILERS);
        EXPECT_EQ(event.event.trailers->getSingleOrEmpty("foo"), "bar");
        EXPECT_TRUE(event.eom);
        trailersSeen = true;
      }
      eom = event.eom;
    }
  };
  co_withExecutor(&this->evb_, drain()).start();
  this->evb_.loop();
  EXPECT_TRUE(eom);
  EXPECT_TRUE(trailersSeen);
  EXPECT_EQ(output, "abcdef");
}

namespace {
class ExpandingCompressor : public StreamCompressor {
 public:
  explicit ExpandingCompressor(
      bool fail = false, std::shared_ptr<const folly::IOBuf> output = nullptr)
      : fail_(fail), output_(std::move(output)) {
  }
  std::unique_ptr<folly::IOBuf> compress(const folly::IOBuf*, bool) override {
    error_ = fail_;
    if (output_) {
      return output_->clone();
    }
    auto output = folly::IOBuf::create(65536);
    std::memset(output->writableData(), 'x', 1024);
    output->append(1024);
    return output;
  }
  bool hasError() override {
    return error_;
  }

 private:
  bool fail_;
  bool error_{false};
  std::shared_ptr<const folly::IOBuf> output_;
};

std::shared_ptr<folly::Optional<CompressionFilterUtils::FilterParams>>
adapterCompressionParams(bool fail = false,
                         bool nullFactory = false,
                         std::shared_ptr<const folly::IOBuf> output = nullptr) {
  return std::make_shared<
      folly::Optional<CompressionFilterUtils::FilterParams>>(
      CompressionFilterUtils::FilterParams{
          .minimumCompressionSize = 0,
          .compressorFactory = [fail, nullFactory, output]()
              -> std::unique_ptr<StreamCompressor> {
            return nullFactory
                       ? nullptr
                       : std::make_unique<ExpandingCompressor>(fail, output);
          },
          .headerEncoding = "test",
          .compressibleContentTypes = std::make_shared<std::set<std::string>>(
              std::set<std::string>{"text/html"})});
}

folly::coro::Task<HTTPHeaderEvent> compressionHeaders() {
  auto response = makeResponse(200);
  response->getHeaders().set(HTTP_HEADER_CONTENT_TYPE, "text/html");
  response->setIsChunked(true);
  co_return HTTPHeaderEvent(std::move(response), false);
}

class CompressionByteEventCallback : public HTTPByteEventCallback {
 public:
  void onByteEvent(HTTPByteEvent) override {
    ADD_FAILURE() << "Undelivered registration fired";
  }
  void onByteEventCanceled(HTTPByteEvent, HTTPError error) override {
    EXPECT_EQ(error.code, HTTPErrorCode::CANCEL);
    ++cancellations;
  }
  size_t cancellations{0};
};

void registerCompressionEvent(HTTPBodyEvent& event,
                              CompressionByteEventCallback& callback) {
  auto& registration = event.byteEventRegistrations.emplace_back();
  registration.streamID = 7;
  registration.events = uint8_t(HTTPByteEvent::Type::TRANSPORT_WRITE);
  registration.callback = callback.getWeakRefCountedPtr();
}

class TrackedCompressionFilter : public CompressionFilter {
 public:
  TrackedCompressionFilter(HTTPSource* source,
                           size_t& destructions,
                           bool fail = false,
                           bool nullFactory = false)
      : CompressionFilter(source, adapterCompressionParams(fail, nullFactory)),
        destructions_(destructions) {
  }
  ~TrackedCompressionFilter() override {
    ++destructions_;
  }

 private:
  size_t& destructions_;
};
} // namespace

CO_TEST(CompressionAdapterTest, BoundedOutputPreservesMetadataAndFinalEvents) {
  const std::array<folly::Optional<uint64_t>, 3> ids{folly::none, 0, 7};
  for (auto id : ids) {
    for (bool trailers : {false, true}) {
      StrictMock<MockHTTPSource> source;
      CompressionByteEventCallback callback;
      folly::Optional<uint64_t> liveID = 1;
      EXPECT_CALL(source, getStreamID()).WillRepeatedly([&] { return liveID; });
      EXPECT_CALL(source, readHeaderEvent())
          .WillOnce(folly::coro::gmock_helpers::CoInvoke(compressionHeaders));
      EXPECT_CALL(source, readBodyEvent(1))
          .WillOnce(folly::coro::gmock_helpers::CoInvoke(
              [&](uint32_t) -> folly::coro::Task<HTTPBodyEvent> {
                HTTPBodyEvent event;
                if (trailers) {
                  auto headers = std::make_unique<HTTPHeaders>();
                  headers->add("foo", "bar");
                  event = HTTPBodyEvent(std::move(headers));
                } else {
                  event = HTTPBodyEvent(folly::IOBuf::copyBuffer("a"), true);
                }
                registerCompressionEvent(event, callback);
                co_return event;
              }));
      CompressionFilter filter(&source, adapterCompressionParams());
      EXPECT_EQ(filter.getStreamID(), uint64_t{1});
      co_await filter.readHeaderEvent();
      liveID = id;
      EXPECT_EQ(filter.getStreamID(), id);
      size_t output = 0;
      size_t registrations = 0;
      bool eom = false;
      for (size_t reads = 0; !eom && reads < 2048; ++reads) {
        if (output < 1024) {
          auto empty = co_await filter.readBodyEvent(0);
          EXPECT_EQ(empty.event.body.chainLength(), 0);
          EXPECT_FALSE(empty.eom);
          EXPECT_TRUE(empty.byteEventRegistrations.empty());
        }
        const uint32_t max = reads % 3 == 0 ? 1 : 7;
        auto event = co_await filter.readBodyEvent(max);
        if (auto* body = asBodyEv(event)) {
          EXPECT_LE(body->chainLength(), max);
          if (auto bytes = body->move()) {
            EXPECT_LE(bytes->computeChainCapacity(), max + 256);
            output += bytes->computeChainDataLength();
            EXPECT_EQ(bytes->toString(),
                      std::string(bytes->computeChainDataLength(), 'x'));
          }
          EXPECT_EQ(event.eom, !trailers && output == 1024);
        } else {
          EXPECT_TRUE(trailers);
          EXPECT_EQ(output, 1024);
          EXPECT_EQ(event.eventType, HTTPBodyEvent::TRAILERS);
          EXPECT_EQ(event.event.trailers->getSingleOrEmpty("foo"), "bar");
          EXPECT_TRUE(event.eom);
        }
        if (!event.byteEventRegistrations.empty()) {
          EXPECT_TRUE(event.eom);
          EXPECT_EQ(output, 1024);
          registrations += event.byteEventRegistrations.size();
        }
        eom = event.eom;
        EXPECT_EQ(filter.getStreamID(), id);
        filter.setReadTimeout(std::chrono::seconds(1));
      }
      EXPECT_TRUE(eom);
      EXPECT_EQ(output, 1024);
      EXPECT_EQ(registrations, 1);
      EXPECT_EQ(callback.cancellations, 1);
    }
  }
}

CO_TEST(CompressionAdapterTest, ZeroBudgetDeliversReadyTrailers) {
  for (bool heap : {false, true}) {
    StrictMock<MockHTTPSource> source;
    CompressionByteEventCallback callback;
    size_t destructions = 0;
    EXPECT_CALL(source, getStreamID()).WillOnce(Return(folly::none));
    EXPECT_CALL(source, readHeaderEvent())
        .WillOnce(folly::coro::gmock_helpers::CoInvoke(compressionHeaders));
    EXPECT_CALL(source, readBodyEvent(1))
        .WillOnce(folly::coro::gmock_helpers::CoInvoke(
            [&](uint32_t) -> folly::coro::Task<HTTPBodyEvent> {
              auto trailers = std::make_unique<HTTPHeaders>();
              trailers->add("foo", "bar");
              HTTPBodyEvent event(std::move(trailers));
              registerCompressionEvent(event, callback);
              co_return event;
            }));
    auto owner =
        std::make_unique<TrackedCompressionFilter>(&source, destructions);
    auto* filter = owner.get();
    if (heap) {
      filter->setHeapAllocated();
      filter = owner.release();
    }
    co_await filter->readHeaderEvent();
    auto first = co_await filter->readBodyEvent(1);
    EXPECT_EQ(first.event.body.chainLength(), 1);
    EXPECT_FALSE(first.eom);
    EXPECT_TRUE(first.byteEventRegistrations.empty());
    auto empty = co_await filter->readBodyEvent(0);
    EXPECT_EQ(empty.eventType, HTTPBodyEvent::BODY);
    if (auto* body = asBodyEv(empty)) {
      EXPECT_EQ(body->chainLength(), 0);
    }
    EXPECT_FALSE(empty.eom);
    EXPECT_TRUE(empty.byteEventRegistrations.empty());
    EXPECT_EQ(callback.cancellations, 0);
    EXPECT_EQ(destructions, 0);
    auto rest = co_await filter->readBodyEvent(1024);
    EXPECT_EQ(rest.event.body.chainLength(), 1023);
    EXPECT_FALSE(rest.eom);
    EXPECT_TRUE(rest.byteEventRegistrations.empty());
    {
      auto terminal = co_await filter->readBodyEvent(0);
      EXPECT_EQ(terminal.eventType, HTTPBodyEvent::TRAILERS);
      EXPECT_TRUE(terminal.eom);
      if (terminal.eventType == HTTPBodyEvent::TRAILERS) {
        EXPECT_EQ(terminal.event.trailers->getSingleOrEmpty("foo"), "bar");
      }
      EXPECT_EQ(terminal.byteEventRegistrations.size(), 1);
      EXPECT_EQ(callback.cancellations, 0);
      EXPECT_EQ(destructions, heap ? 1 : 0);
      if (!terminal.eom) {
        filter->stopReading();
      }
    }
    EXPECT_EQ(callback.cancellations, 1);
    owner.reset();
    EXPECT_EQ(destructions, 1);
  }
}

CO_TEST(CompressionAdapterTest, OutputStorageMatchesPayload) {
  for (bool sparseChain : {false, true}) {
    auto output = folly::IOBuf::create(sparseChain ? 32768 : 1024);
    std::string expected(sparseChain ? 512 : output->capacity(), 'a');
    std::memcpy(output->writableData(), expected.data(), expected.size());
    output->append(expected.size());
    if (sparseChain) {
      auto tail = folly::IOBuf::create(32768);
      std::memset(tail->writableData(), 'b', 512);
      tail->append(512);
      output->appendToChain(std::move(tail));
      expected.append(512, 'b');
    }
    std::shared_ptr<const folly::IOBuf> backing(std::move(output));
    NiceMock<MockHTTPSource> source;
    CompressionByteEventCallback callback;
    EXPECT_CALL(source, readHeaderEvent())
        .WillOnce(folly::coro::gmock_helpers::CoInvoke(compressionHeaders));
    EXPECT_CALL(source, readBodyEvent(8192))
        .WillOnce(folly::coro::gmock_helpers::CoInvoke(
            [&](uint32_t) -> folly::coro::Task<HTTPBodyEvent> {
              HTTPBodyEvent event(folly::IOBuf::copyBuffer("a"), true);
              registerCompressionEvent(event, callback);
              co_return event;
            }));
    CompressionFilter filter(&source,
                             adapterCompressionParams(false, false, backing));
    co_await filter.readHeaderEvent();
    auto event = co_await filter.readBodyEvent(8192);
    EXPECT_TRUE(event.eom);
    EXPECT_EQ(event.byteEventRegistrations.size(), 1);
    EXPECT_EQ(callback.cancellations, 0);
    auto bytes = event.event.body.move();
    EXPECT_TRUE(bytes);
    if (bytes) {
      EXPECT_EQ(bytes->toString(), expected);
      EXPECT_LE(bytes->computeChainCapacity(), expected.size() + 256);
      EXPECT_FALSE(bytes->isChained());
      if (sparseChain) {
        EXPECT_FALSE(bytes->isShared());
        EXPECT_NE(bytes->data(), backing->data());
      } else {
        EXPECT_TRUE(bytes->isShared());
        EXPECT_EQ(bytes->data(), backing->data());
      }
    }
    EXPECT_EQ(backing->toString(), expected);
  }
}

CO_TEST(CompressionAdapterTest, RetainedZstdOutputHasBoundedCapacity) {
  constexpr uint32_t kBudget = 64U * 1024U;
  const std::string plaintext(size_t{kBudget} * 4, 'a');
  auto response = makeResponse(200);
  response->getHeaders().set(HTTP_HEADER_CONTENT_TYPE, "text/html");
  HTTPFixedSource source(std::move(response),
                         folly::IOBuf::copyBuffer(plaintext));
  HTTPMessage request;
  request.getHeaders().set(HTTP_HEADER_ACCEPT_ENCODING, "zstd");
  CompressionFilterUtils::FactoryOptions options;
  options.enableZstd = true;
  options.minimumCompressionSize = 0;
  options.compressibleContentTypes = std::make_shared<std::set<std::string>>(
      std::set<std::string>{"text/html"});
  auto params =
      std::make_shared<folly::Optional<CompressionFilterUtils::FilterParams>>(
          CompressionFilterUtils::getFilterParams(request, options));
  CompressionFilter filter(&source, std::move(params));
  auto headers = co_await filter.readHeaderEvent();
  EXPECT_EQ(headers.headers->getHeaders().getSingleOrEmpty(
                HTTP_HEADER_CONTENT_ENCODING),
            "zstd");
  size_t retainedBytes = 0;
  size_t retainedCapacity = 0;
  size_t chunks = 0;
  BufQueue retained;
  bool eom = false;
  for (size_t reads = 0; !eom && reads < 16; ++reads) {
    EXPECT_LT(retainedBytes, kBudget);
    if (retainedBytes >= kBudget) {
      break;
    }
    auto event = co_await filter.readBodyEvent(
        kBudget - static_cast<uint32_t>(retainedBytes));
    eom = event.eom;
    if (auto bytes = event.event.body.move()) {
      retainedBytes += bytes->computeChainDataLength();
      retainedCapacity += bytes->computeChainCapacity();
      ++chunks;
      retained.append(std::move(bytes));
    }
  }
  EXPECT_TRUE(eom);
  EXPECT_GT(chunks, 1);
  EXPECT_LE(retainedCapacity, 2 * retainedBytes + chunks * 256);
  auto compressed = retained.move();
  proxygen::decompression::ZstdStreamDecompressor decoder(
      false, std::nullopt, plaintext.size());
  auto decoded = decoder.decompress(compressed.get());
  EXPECT_FALSE(decoder.hasError());
  EXPECT_TRUE(decoded);
  if (decoded) {
    EXPECT_EQ(decoded->toString(), plaintext);
  }
}

CO_TEST(CompressionAdapterTest, StopBufferedOutputAndRegistrations) {
  for (bool heap : {false, true}) {
    for (int completion = 0; completion < 3; ++completion) {
      const bool terminal = completion != 0;
      for (bool cancel : {false, true}) {
        auto reason =
            cancel ? folly::Optional<const HTTPErrorCode>{HTTPErrorCode::CANCEL}
                   : folly::Optional<const HTTPErrorCode>{folly::none};
        NiceMock<MockHTTPSource> source;
        CompressionByteEventCallback callback;
        size_t destructions = 0;
        EXPECT_CALL(source, readHeaderEvent())
            .WillOnce(folly::coro::gmock_helpers::CoInvoke(compressionHeaders));
        EXPECT_CALL(source, readBodyEvent(1))
            .WillOnce(folly::coro::gmock_helpers::CoInvoke(
                [&](uint32_t) -> folly::coro::Task<HTTPBodyEvent> {
                  HTTPBodyEvent event =
                      completion == 2
                          ? HTTPBodyEvent(std::make_unique<HTTPHeaders>())
                          : HTTPBodyEvent(folly::IOBuf::copyBuffer("a"),
                                          terminal);
                  registerCompressionEvent(event, callback);
                  co_return event;
                }));
        EXPECT_CALL(source, stopReading(reason)).Times(terminal ? 0 : 1);
        auto owner =
            std::make_unique<TrackedCompressionFilter>(&source, destructions);
        auto* filter = owner.get();
        if (heap) {
          filter->setHeapAllocated();
          owner.release();
        }
        co_await filter->readHeaderEvent();
        auto event = co_await filter->readBodyEvent(1);
        EXPECT_FALSE(event.eom);
        EXPECT_TRUE(event.byteEventRegistrations.empty());
        EXPECT_EQ(callback.cancellations, 0);
        filter->stopReading(reason);
        EXPECT_EQ(callback.cancellations, 1);
        EXPECT_EQ(destructions, heap ? 1 : 0);
        owner.reset();
        EXPECT_EQ(destructions, 1);
        EXPECT_EQ(callback.cancellations, 1);
      }
    }
  }
}

CO_TEST(CompressionAdapterTest, LocalErrorsDeleteHeapFilter) {
  for (int stage = 0; stage < 3; ++stage) {
    NiceMock<MockHTTPSource> source;
    size_t destructions = 0;
    CompressionByteEventCallback callback;
    EXPECT_CALL(source, readHeaderEvent())
        .WillOnce(folly::coro::gmock_helpers::CoInvoke(compressionHeaders));
    EXPECT_CALL(source,
                stopReading(folly::Optional<const HTTPErrorCode>{folly::none}))
        .Times(stage == 2 ? 0 : 1);
    if (stage != 0) {
      EXPECT_CALL(source, readBodyEvent(_))
          .WillOnce(folly::coro::gmock_helpers::CoInvoke(
              [&](uint32_t) -> folly::coro::Task<HTTPBodyEvent> {
                HTTPBodyEvent event =
                    stage == 1
                        ? HTTPBodyEvent(folly::IOBuf::copyBuffer("a"), false)
                        : HTTPBodyEvent(std::make_unique<HTTPHeaders>());
                registerCompressionEvent(event, callback);
                co_return event;
              }));
    }
    auto* filter =
        new TrackedCompressionFilter(&source, destructions, true, stage == 0);
    filter->setHeapAllocated();
    HTTPSourceHolder holder(filter);
    auto headers = co_await co_awaitTry(holder.readHeaderEvent());
    if (stage == 0) {
      EXPECT_TRUE(headers.hasException());
    } else {
      EXPECT_FALSE(headers.hasException());
      auto result = co_await co_awaitTry(holder.readBodyEvent());
      XCHECK(result.hasException());
      EXPECT_EQ(getHTTPError(result).code, HTTPErrorCode::INTERNAL_ERROR);
      EXPECT_EQ(callback.cancellations, 1);
    }
    EXPECT_FALSE(holder.readable());
    EXPECT_EQ(destructions, 1);
  }
}

// Basic smoke test
TYPED_TEST(CompressionFilterTest, NonchunkedCompression) {
  using Codec = typename TestFixture::CodecType;
  const std::vector<std::string> chunks = {"Hello World"};
  auto defaultOpts = this->createCompressionOpts();
  ASSERT_NO_FATAL_FAILURE({
    this->exercise_compression(
        /*expectCompression=*/true,
        /*acceptedEncoding=*/Codec::getExpectedEncoding(),
        /*expectedEncoding=*/Codec::getExpectedEncoding(),
        /*respMsg=*/this->createResponse("text/html"),
        /*maybeChainedRespBody=*/this->createResponseChain(chunks),
        /*compressionOpts=*/defaultOpts);
  });
}

TYPED_TEST(CompressionFilterTest, ChunkedCompression) {
  using Codec = typename TestFixture::CodecType;
  const std::vector<std::string> chunks = {"Hello", " World"};
  auto defaultOpts = this->createCompressionOpts();
  ASSERT_NO_FATAL_FAILURE({
    this->exercise_compression(
        /*expectCompression=*/true,
        /*acceptedEncoding=*/Codec::getExpectedEncoding(),
        /*expectedEncoding=*/Codec::getExpectedEncoding(),
        /*respMsg=*/this->createResponse("text/html"),
        /*maybeChainedRespBody=*/this->createResponseChain(chunks),
        /*compressionOpts=*/defaultOpts);
  });
}

TYPED_TEST(CompressionFilterTest, ParameterizedContenttype) {
  using Codec = typename TestFixture::CodecType;
  const std::vector<std::string> chunks = {"Hello World"};
  auto defaultOpts = this->createCompressionOpts();
  ASSERT_NO_FATAL_FAILURE({
    this->exercise_compression(
        /*expectCompression=*/true,
        /*acceptedEncoding=*/Codec::getExpectedEncoding(),
        /*expectedEncoding=*/Codec::getExpectedEncoding(),
        /*respMsg=*/this->createResponse("text/html; param1"),
        /*maybeChainedRespBody=*/this->createResponseChain(chunks),
        /*compressionOpts=*/defaultOpts);
  });
}

TYPED_TEST(CompressionFilterTest, MixedcaseContenttype) {
  using Codec = typename TestFixture::CodecType;
  const std::vector<std::string> chunks = {"Hello World"};
  auto defaultOpts = this->createCompressionOpts();
  ASSERT_NO_FATAL_FAILURE({
    this->exercise_compression(
        /*expectCompression=*/true,
        /*acceptedEncoding=*/Codec::getExpectedEncoding(),
        /*expectedEncoding=*/Codec::getExpectedEncoding(),
        /*respMsg=*/this->createResponse("Text/Html; param1"),
        /*maybeChainedRespBody=*/this->createResponseChain(chunks),
        /*compressionOpts=*/defaultOpts);
  });
}

// Client supports multiple possible compression encodings
TYPED_TEST(CompressionFilterTest, MultipleAcceptedEncodings) {
  using Codec = typename TestFixture::CodecType;
  const std::vector<std::string> chunks = {"Hello World"};
  auto defaultOpts = this->createCompressionOpts();
  ASSERT_NO_FATAL_FAILURE({
    this->exercise_compression(
        /*expectCompression=*/true,
        /*acceptedEncoding=*/Codec::getExpectedEncoding() +
            ", identity, deflate",
        /*expectedEncoding=*/Codec::getExpectedEncoding(),
        /*respMsg=*/this->createResponse("text/html"),
        /*maybeChainedRespBody=*/this->createResponseChain(chunks),
        /*compressionOpts=*/defaultOpts);
  });
}

// Server skips compressing if the response is already compressed
TYPED_TEST(CompressionFilterTest, ResponseAlreadyCompressedTest) {
  using Codec = typename TestFixture::CodecType;
  auto compressor =
      std::make_unique<ZlibStreamCompressor>(CompressionType::GZIP, 4);
  auto fakeCompressed = folly::IOBuf::copyBuffer("helloimsupposedlycompressed");
  auto compressionOpts =
      this->createCompressionOpts(/*compressionLevel=*/4,
                                  /*minimumCompressionSize=*/1);
  ASSERT_NO_FATAL_FAILURE({
    this->exercise_compression(
        /*expectCompression=*/false,
        /*acceptedEncoding=*/Codec::getExpectedEncoding(),
        /*expectedEncoding=*/Codec::getExpectedEncoding(),
        /*respMsg=*/
        this->createResponse("text/html", /*responseAlreadyCompressed=*/true),
        /*maybeChainedRespBody=*/std::move(fakeCompressed),
        /*compressionOpts=*/compressionOpts);
  });
}

TYPED_TEST(CompressionFilterTest, MultipleAcceptedEncodingsQvalues) {
  using Codec = typename TestFixture::CodecType;
  const std::vector<std::string> chunks = {"Hello World"};
  auto defaultOpts = this->createCompressionOpts();
  ASSERT_NO_FATAL_FAILURE({
    this->exercise_compression(
        /*expectCompression=*/true,
        /*acceptedEncoding=*/Codec::getExpectedEncoding() + "; q=.7;, identity",
        /*expectedEncoding=*/Codec::getExpectedEncoding(),
        /*respMsg=*/this->createResponse("text/html"),
        /*maybeChainedRespBody=*/this->createResponseChain(chunks),
        /*compressionOpts=*/defaultOpts);
  });
}

TYPED_TEST(CompressionFilterTest, NoCompressibleAcceptedEncodings) {
  const std::vector<std::string> chunks = {"Hello World"};
  auto defaultOpts = this->createCompressionOpts();
  ASSERT_NO_FATAL_FAILURE({
    this->exercise_compression(
        /*expectCompression=*/false,
        /*acceptedEncoding=*/"identity; q=.7;",
        /*expectedEncoding=*/"",
        /*respMsg=*/this->createResponse("text/html"),
        /*maybeChainedRespBody=*/this->createResponseChain(chunks),
        /*compressionOpts=*/defaultOpts);
  });
}

TYPED_TEST(CompressionFilterTest, MissingAcceptedEncodings) {
  const std::vector<std::string> chunks = {"Hello World"};
  auto defaultOpts = this->createCompressionOpts();
  ASSERT_NO_FATAL_FAILURE({
    this->exercise_compression(
        /*expectCompression=*/false,
        /*acceptedEncoding=*/"",
        /*expectedEncoding=*/"",
        /*respMsg=*/this->createResponse("text/html"),
        /*maybeChainedRespBody=*/this->createResponseChain(chunks),
        /*compressionOpts=*/defaultOpts);
  });
}

// Content is of an-uncompressible content-type
TYPED_TEST(CompressionFilterTest, UncompressibleContenttype) {
  using Codec = typename TestFixture::CodecType;
  const std::vector<std::string> chunks = {"Hello World"};
  auto defaultOpts = this->createCompressionOpts();
  ASSERT_NO_FATAL_FAILURE({
    this->exercise_compression(
        /*expectCompression=*/false,
        /*acceptedEncoding=*/Codec::getExpectedEncoding(),
        /*expectedEncoding=*/"",
        /*respMsg=*/this->createResponse("image/jpeg"),
        /*maybeChainedRespBody=*/this->createResponseChain(chunks),
        /*compressionOpts=*/defaultOpts);
  });
}

TYPED_TEST(CompressionFilterTest, UncompressibleContenttypeParam) {
  using Codec = typename TestFixture::CodecType;
  const std::vector<std::string> chunks = {"Hello World"};
  auto defaultOpts = this->createCompressionOpts();
  ASSERT_NO_FATAL_FAILURE({
    this->exercise_compression(
        /*expectCompression=*/false,
        /*acceptedEncoding=*/Codec::getExpectedEncoding(),
        /*expectedEncoding=*/"",
        /*respMsg=*/this->createResponse("application/jpeg; param1"),
        /*maybeChainedRespBody=*/this->createResponseChain(chunks),
        /*compressionOpts=*/defaultOpts);
  });
}

// Content is under the minimum compression size
TYPED_TEST(CompressionFilterTest, TooSmallToCompress) {
  using Codec = typename TestFixture::CodecType;
  const std::vector<std::string> chunks = {"Hello World"};
  auto compressionOpts = this->createCompressionOpts(
      /*compressionLevel=*/Codec::getCompressionLevel(),
      /*minimumCompressionSize=*/1000);
  ASSERT_NO_FATAL_FAILURE({
    this->exercise_compression(
        /*expectCompression=*/false,
        /*acceptedEncoding=*/Codec::getExpectedEncoding(),
        /*expectedEncoding=*/"",
        /*respMsg=*/this->createResponse("text/html"),
        /*maybeChainedRespBody=*/this->createResponseChain(chunks),
        /*compressionOpts=*/compressionOpts);
  });
}

TYPED_TEST(CompressionFilterTest, SmallChunksCompress) {
  // Expect this to compress despite being small because can't tell the content
  // length when we're chunked
  using Codec = typename TestFixture::CodecType;
  std::vector<std::string> chunks = {"Hello", " World"};
  auto compressionOpts = this->createCompressionOpts(
      /*compressionLevel=*/Codec::getCompressionLevel(),
      /*minimumCompressionSize=*/1000);
  ASSERT_NO_FATAL_FAILURE({
    this->exercise_compression(
        /*expectCompression=*/true,
        /*acceptedEncoding=*/Codec::getExpectedEncoding(),
        /*expectedEncoding=*/Codec::getExpectedEncoding(),
        /*respMsg=*/this->createResponse("text/html"),
        /*maybeChainedRespBody=*/this->createResponseChain(chunks),
        /*compressionOpts=*/compressionOpts);
  });
}

TYPED_TEST(CompressionFilterTest, MinimumCompressSizeEqualToRequestSize) {
  using Codec = typename TestFixture::CodecType;
  const std::vector<std::string> chunks = {"Hello World"};
  auto compressionOpts = this->createCompressionOpts(
      /*compressionLevel=*/Codec::getCompressionLevel(),
      /*minimumCompressionSize=*/chunks[0].size());
  ASSERT_NO_FATAL_FAILURE({
    this->exercise_compression(
        /*expectCompression=*/true,
        /*acceptedEncoding=*/Codec::getExpectedEncoding(),
        /*expectedEncoding=*/Codec::getExpectedEncoding(),
        /*respMsg=*/this->createResponse("text/html"),
        /*maybeChainedRespBody=*/this->createResponseChain(chunks),
        /*compressionOpts=*/compressionOpts);
  });
}

TYPED_TEST(CompressionFilterTest, CompressionDisabledForEncoding) {
  using Codec = typename TestFixture::CodecType;
  const std::vector<std::string> chunks = {"Hello World"};
  auto compressionOpts = this->createCompressionOpts(
      /*compressionLevel=*/1,
      /*minimumCompressionSize=*/1,
      /*disableCompressionForThisEncoding=*/true);
  ASSERT_NO_FATAL_FAILURE({
    this->exercise_compression(
        /*expectCompression=*/false,
        /*acceptedEncoding=*/Codec::getExpectedEncoding(),
        /*expectedEncoding=*/Codec::getExpectedEncoding(),
        /*respMsg=*/this->createResponse("text/html"),
        /*maybeChainedRespBody=*/this->createResponseChain(chunks),
        /*compressionOpts=*/compressionOpts);
  });
}
} // namespace proxygen::coro::test
