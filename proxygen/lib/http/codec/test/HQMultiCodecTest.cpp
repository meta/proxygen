/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * This source code is licensed under the BSD-style license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include <folly/portability/GTest.h>
#include <proxygen/lib/http/codec/HQMultiCodec.h>
#include <proxygen/lib/http/codec/test/TestUtils.h>

using namespace proxygen;
using namespace proxygen::hq;
using namespace testing;

class HQMultiCodecRemovalTest : public TestWithParam<TransportDirection> {
 protected:
  void SetUp() override {
    streamCodec_ = &static_cast<HQStreamCodec&>(codec_.addCodec(0));
    codec_.setCallback(&callbacks_);
  }

  void generateHeaders() {
    peer_.addCodec(0);
    peer_.generateHeader(writeBuf_,
                         0,
                         GetParam() == TransportDirection::DOWNSTREAM
                             ? getGetRequest()
                             : getResponse(200));
  }

  void generateBlockedHeaders() {
    peer_.getQPACKCodec().setEncoderHeaderTableSize(4096);
    peer_.setQPACKEncoderMaxDataFn([] { return 1000; });
    peer_.addCodec(0);
    codec_.getQPACKCodec().setDecoderHeaderTableMaxSize(4096);
    auto msg = GetParam() == TransportDirection::DOWNSTREAM ? getGetRequest()
                                                            : getResponse(200);
    msg.getHeaders().add("x-dynamic", "value");
    peer_.generateHeader(writeBuf_, 0, msg);
  }

  void parse() {
    ASSERT_TRUE(codec_.setCurrentStream(0));
    auto buf = writeBuf_.move();
    codec_.onIngress(*buf);
  }

  void expectRemovalOnError(HTTPCodec::StreamID errorStream) {
    EXPECT_CALL(callbacks_, onError(errorStream, _, _))
        .WillOnce(Invoke([this](auto, auto, bool) {
          codec_.removeCodec(0);
          EXPECT_FALSE(codec_.setCurrentStream(0));
        }));
  }

  HQMultiCodec codec_{GetParam()};
  HQMultiCodec peer_{GetParam() == TransportDirection::DOWNSTREAM
                         ? TransportDirection::UPSTREAM
                         : TransportDirection::DOWNSTREAM};
  NiceMock<MockHTTPCodecCallback> callbacks_;
  HQStreamCodec* streamCodec_{nullptr};
  folly::IOBufQueue writeBuf_{folly::IOBufQueue::cacheChainLength()};
};

TEST_P(HQMultiCodecRemovalTest, OversizedHeaders) {
  generateHeaders();
  parse();
  expectRemovalOnError(0);
  // HEADERS declaring 131073 bytes, without a payload.
  std::array<uint8_t, 5> oversized{0x01, 0x80, 0x02, 0x00, 0x01};
  writeBuf_.append(
      folly::IOBuf::copyBuffer(oversized.data(), oversized.size()));
  parse();
}

TEST_P(HQMultiCodecRemovalTest, ExtraTrailers) {
  generateHeaders();
  peer_.generateTrailers(writeBuf_, 0, HTTPHeaders());
  parse();
  expectRemovalOnError(0);
  peer_.generateTrailers(writeBuf_, 0, HTTPHeaders());
  parse();
}

TEST_P(HQMultiCodecRemovalTest, InvalidQPACK) {
  expectRemovalOnError(kSessionStreamId);
  std::array<uint8_t, 3> invalid{0x01, 0x01, 0x00};
  writeBuf_.append(folly::IOBuf::copyBuffer(invalid.data(), invalid.size()));
  parse();
}

TEST_P(HQMultiCodecRemovalTest, HeadersComplete) {
  streamCodec_->setResumeHook([] { ADD_FAILURE() << "Removed codec resumed"; });
  EXPECT_CALL(callbacks_, onHeadersComplete(0, _))
      .WillOnce(Invoke([this](auto, auto) { codec_.removeCodec(0); }));
  EXPECT_CALL(callbacks_, onBody(_, _, _)).Times(0);
  generateHeaders();
  peer_.generateBody(writeBuf_, 0, makeBuf(10), folly::none, false);
  parse();
  EXPECT_FALSE(codec_.setCurrentStream(0));
}

TEST_P(HQMultiCodecRemovalTest, MessageBegin) {
  EXPECT_CALL(callbacks_, onMessageBegin(0, _))
      .WillOnce(Invoke([this](auto, auto) { codec_.removeCodec(0); }));
  EXPECT_CALL(callbacks_, onHeadersComplete(_, _)).Times(0);
  generateHeaders();
  parse();
  EXPECT_FALSE(codec_.setCurrentStream(0));
}

TEST_P(HQMultiCodecRemovalTest, Body) {
  generateHeaders();
  parse();
  EXPECT_CALL(callbacks_, onBody(0, _, _))
      .WillOnce(Invoke([this](auto, auto, auto) { codec_.removeCodec(0); }));
  peer_.generateBody(writeBuf_, 0, makeBuf(10), folly::none, false);
  peer_.generateBody(writeBuf_, 0, makeBuf(10), folly::none, false);
  parse();
  EXPECT_FALSE(codec_.setCurrentStream(0));
}

TEST_P(HQMultiCodecRemovalTest, DelayedQPACKHeadersComplete) {
  generateBlockedHeaders();
  EXPECT_CALL(callbacks_, onHeadersComplete(_, _)).Times(0);
  parse();
  ASSERT_GT(peer_.getQPACKEncoderWriteBuf().chainLength(), 0);
  Mock::VerifyAndClearExpectations(&callbacks_);
  streamCodec_->setResumeHook([] { ADD_FAILURE() << "Removed codec resumed"; });
  EXPECT_CALL(callbacks_, onHeadersComplete(0, _))
      .WillOnce(Invoke([this](auto, auto) { codec_.removeCodec(0); }));
  EXPECT_EQ(codec_.getQPACKCodec().decodeEncoderStream(
                peer_.getQPACKEncoderWriteBuf().move()),
            HPACK::DecodeError::NONE);
  EXPECT_FALSE(codec_.setCurrentStream(0));
}

TEST_P(HQMultiCodecRemovalTest, DeferredEOF) {
  generateBlockedHeaders();
  EXPECT_CALL(callbacks_, onHeadersComplete(_, _)).Times(0);
  EXPECT_CALL(callbacks_, onMessageComplete(_, _)).Times(0);
  parse();
  ASSERT_TRUE(codec_.setCurrentStream(0));
  codec_.onIngressEOF();
  ASSERT_GT(peer_.getQPACKEncoderWriteBuf().chainLength(), 0);
  Mock::VerifyAndClearExpectations(&callbacks_);
  EXPECT_CALL(callbacks_, onHeadersComplete(0, _))
      .WillOnce(Invoke([this](auto, auto) { codec_.removeCodec(0); }));
  EXPECT_CALL(callbacks_, onMessageComplete(_, _)).Times(0);
  EXPECT_EQ(codec_.getQPACKCodec().decodeEncoderStream(
                peer_.getQPACKEncoderWriteBuf().move()),
            HPACK::DecodeError::NONE);
  EXPECT_FALSE(codec_.setCurrentStream(0));
}

TEST_P(HQMultiCodecRemovalTest, IngressEOF) {
  generateHeaders();
  parse();
  EXPECT_CALL(callbacks_, onMessageComplete(0, _))
      .WillOnce(Invoke([this](auto, auto) { codec_.removeCodec(0); }));
  ASSERT_TRUE(codec_.setCurrentStream(0));
  codec_.onIngressEOF();
  EXPECT_FALSE(codec_.setCurrentStream(0));
}

INSTANTIATE_TEST_SUITE_P(Directions,
                         HQMultiCodecRemovalTest,
                         Values(TransportDirection::UPSTREAM,
                                TransportDirection::DOWNSTREAM));

TEST(HQMultiCodecPushRemovalTest, PushPromiseBegin) {
  HQMultiCodec codec{TransportDirection::UPSTREAM};
  HQMultiCodec peer{TransportDirection::DOWNSTREAM};
  NiceMock<MockHTTPCodecCallback> callbacks;
  folly::IOBufQueue writeBuf{folly::IOBufQueue::cacheChainLength()};
  codec.addCodec(0);
  codec.setCallback(&callbacks);
  peer.addCodec(0);
  EXPECT_CALL(callbacks, onPushMessageBegin(_, 0, _))
      .WillOnce(Invoke([&](auto, auto, auto) { codec.removeCodec(0); }));
  EXPECT_CALL(callbacks, onHeadersComplete(_, _)).Times(0);
  peer.generatePushPromise(
      writeBuf, 0, getGetRequest(), peer.nextPushID(), false, nullptr);
  ASSERT_TRUE(codec.setCurrentStream(0));
  codec.onIngress(*writeBuf.move());
  EXPECT_FALSE(codec.setCurrentStream(0));
}

class HQMultiCodecTest : public Test {
 public:
  void SetUp() override {
    codec_.setControlStreamID(kSessionStreamId);
  }

 protected:
  HQMultiCodec codec_{TransportDirection::DOWNSTREAM};
  folly::IOBufQueue writeBuf_{folly::IOBufQueue::cacheChainLength()};
};

TEST_F(HQMultiCodecTest, Egress) {
  codec_.getQPACKCodec().setEncoderHeaderTableSize(4096);
  codec_.setQPACKEncoderMaxDataFn([] { return 100; });
  EXPECT_EQ(codec_.generateConnectionPreface(writeBuf_), 0);
  EXPECT_GT(codec_.generateSettings(writeBuf_), 0);
  EXPECT_EQ(codec_.generateSettingsAck(writeBuf_), 0);

  HTTPCodec::StreamID id{1};
  codec_.addCodec(id);
  HTTPHeaderSize size;
  codec_.generateHeader(writeBuf_, id, getResponse(200), false, &size);
  EXPECT_GT(size.uncompressed, 0);
  EXPECT_GT(codec_.getQPACKEncoderWriteBuf().chainLength(), 0);
  EXPECT_GT(
      codec_.generateBody(writeBuf_, id, makeBuf(100), folly::none, false), 0);
  codec_.generatePushPromise(
      writeBuf_, id, getGetRequest(), codec_.nextPushID(), false, &size);
  EXPECT_GT(size.uncompressed, 0);
  HTTPHeaders trailers;
  trailers.add("x-trailer1", "trailer1");
  EXPECT_GT(codec_.generateTrailers(writeBuf_, id, trailers), 0);
  EXPECT_EQ(codec_.generateEOM(writeBuf_, id), 0);
  codec_.removeCodec(id);
  EXPECT_GT(codec_.generateGoaway(
                writeBuf_, HTTPCodec::MaxStreamID, ErrorCode::NO_ERROR),
            0);
}

TEST_F(HQMultiCodecTest, Ingress) {
  FakeHTTPCodecCallback callbacks;
  callbacks.setSessionStreamId(kSessionStreamId);
  HQMultiCodec upstreamCodec{TransportDirection::UPSTREAM};
  HTTPCodec::StreamID id{0};
  upstreamCodec.addCodec(id);
  upstreamCodec.generateHeader(writeBuf_, id, getPostRequest(100));
  upstreamCodec.generateBody(writeBuf_, id, makeBuf(100), folly::none, false);
  upstreamCodec.generateEOM(writeBuf_, id);

  // Test setting callback after codec creation
  codec_.addCodec(id);
  codec_.setCallback(&callbacks);

  HTTPCodec::StreamID id2{4};
  EXPECT_FALSE(codec_.setCurrentStream(id2));
  codec_.addCodec(id2);
  EXPECT_TRUE(codec_.setCurrentStream(id2));
  EXPECT_EQ(codec_.onIngress(*writeBuf_.front()), writeBuf_.chainLength());
  EXPECT_EQ(callbacks.messageBegin, 1);
  EXPECT_EQ(callbacks.headersComplete, 1);
  EXPECT_EQ(callbacks.headersCompleteId, id2);
  EXPECT_EQ(callbacks.bodyCalls, 1);
  EXPECT_EQ(callbacks.messageComplete, 0);
  EXPECT_EQ(callbacks.streamErrors, 0);
  EXPECT_EQ(callbacks.sessionErrors, 0);
  EXPECT_GT(codec_.getCompressionInfo().ingress.staticRefs_, 0);

  EXPECT_TRUE(codec_.setCurrentStream(id));
  writeBuf_.reset();
  std::array<uint8_t, 2> frameMissingPayload{0x01, 0x10};
  writeBuf_.append(folly::IOBuf::wrapBuffer(frameMissingPayload.data(),
                                            frameMissingPayload.size()));
  EXPECT_EQ(codec_.onIngress(*writeBuf_.front()), writeBuf_.chainLength());
  EXPECT_TRUE(codec_.setCurrentStream(id));
  codec_.onIngressEOF();
  EXPECT_EQ(callbacks.streamErrors, 0);
  EXPECT_EQ(callbacks.sessionErrors, 1);
  EXPECT_EQ(callbacks.lastParseError->getHttp3ErrorCode(),
            HTTP3::ErrorCode::HTTP_FRAME_ERROR);

  EXPECT_TRUE(codec_.setCurrentStream(id2));
  codec_.onIngressEOF();
  EXPECT_EQ(callbacks.messageComplete, 1);
}

TEST_F(HQMultiCodecTest, RemoveCodecWithBlockedHeaders) {
  // Remove a codec whose header block is still waiting on encoder data, then
  // deliver that data
  HQMultiCodec upstreamCodec{TransportDirection::UPSTREAM};
  upstreamCodec.getQPACKCodec().setEncoderHeaderTableSize(4096);
  upstreamCodec.setQPACKEncoderMaxDataFn([] { return 1000; });
  codec_.getQPACKCodec().setDecoderHeaderTableMaxSize(4096);

  HTTPCodec::StreamID id{0};
  upstreamCodec.addCodec(id);
  auto req = getGetRequest();
  req.getHeaders().add("Blarf", "Blah");
  upstreamCodec.generateHeader(writeBuf_, id, req, true);
  // The encoder indexed a header, so the block references the dynamic table
  EXPECT_GT(upstreamCodec.getQPACKEncoderWriteBuf().chainLength(), 0);

  FakeHTTPCodecCallback callbacks;
  callbacks.setSessionStreamId(kSessionStreamId);
  codec_.addCodec(id);
  codec_.setCallback(&callbacks);
  EXPECT_TRUE(codec_.setCurrentStream(id));
  codec_.onIngress(*writeBuf_.front());
  // Blocked on the encoder stream, which has not arrived
  EXPECT_EQ(callbacks.headersComplete, 0);

  codec_.removeCodec(id);

  EXPECT_EQ(codec_.getQPACKCodec().decodeEncoderStream(
                upstreamCodec.getQPACKEncoderWriteBuf().move()),
            HPACK::DecodeError::NONE);
  EXPECT_EQ(callbacks.headersComplete, 0);
}

TEST_F(HQMultiCodecTest, RemoveCodecWithBlockedTrailers) {
  // Same as above, but the queued block is a trailer section
  HQMultiCodec upstreamCodec{TransportDirection::UPSTREAM};
  upstreamCodec.getQPACKCodec().setEncoderHeaderTableSize(4096);
  upstreamCodec.setQPACKEncoderMaxDataFn([] { return 1000; });
  codec_.getQPACKCodec().setDecoderHeaderTableMaxSize(4096);

  HTTPCodec::StreamID id{0};
  upstreamCodec.addCodec(id);
  auto req = getGetRequest();
  req.getHeaders().add("Blarf", "Blah");
  upstreamCodec.generateHeader(writeBuf_, id, req, false);

  FakeHTTPCodecCallback callbacks;
  callbacks.setSessionStreamId(kSessionStreamId);
  codec_.addCodec(id);
  codec_.setCallback(&callbacks);

  // Let the headers decode, so only the trailers end up queued
  EXPECT_EQ(codec_.getQPACKCodec().decodeEncoderStream(
                upstreamCodec.getQPACKEncoderWriteBuf().move()),
            HPACK::DecodeError::NONE);
  EXPECT_TRUE(codec_.setCurrentStream(id));
  codec_.onIngress(*writeBuf_.front());
  EXPECT_EQ(callbacks.headersComplete, 1);

  writeBuf_.reset();
  HTTPHeaders trailers;
  trailers.add("x-trailer1", "trailer1");
  upstreamCodec.generateTrailers(writeBuf_, id, trailers);
  EXPECT_GT(upstreamCodec.getQPACKEncoderWriteBuf().chainLength(), 0);
  EXPECT_TRUE(codec_.setCurrentStream(id));
  codec_.onIngress(*writeBuf_.front());
  EXPECT_EQ(callbacks.trailers, 0);

  codec_.removeCodec(id);

  EXPECT_EQ(codec_.getQPACKCodec().decodeEncoderStream(
                upstreamCodec.getQPACKEncoderWriteBuf().move()),
            HPACK::DecodeError::NONE);
  EXPECT_EQ(callbacks.trailers, 0);
}

TEST_F(HQMultiCodecTest, WebsocketUpgrade) {
  HQMultiCodec upstreamCodec{TransportDirection::UPSTREAM};
  HTTPCodec::StreamID id{0};
  upstreamCodec.addCodec(id);
  auto req = getGetRequest("/websocket");
  req.setSecure(true);
  req.setEgressWebsocketUpgrade();
  upstreamCodec.generateHeader(writeBuf_, id, req);

  FakeHTTPCodecCallback callbacks;
  callbacks.setSessionStreamId(kSessionStreamId);
  codec_.addCodec(id);
  codec_.setCallback(&callbacks);
  EXPECT_TRUE(codec_.setCurrentStream(id));
  codec_.onIngress(*writeBuf_.front());
  EXPECT_EQ(callbacks.headersComplete, 1);
  EXPECT_TRUE(callbacks.msg->isIngressWebsocketUpgrade());
}

TEST_F(HQMultiCodecTest, Generic) {
  EXPECT_TRUE(codec_.supportsParallelRequests());
  EXPECT_NE(codec_.getEgressSettings(), nullptr);
  EXPECT_EQ(codec_.getDefaultWindowSize(),
            std::numeric_limits<uint32_t>::max());
  EXPECT_TRUE(codec_.isWaitingToDrain());
  codec_.enableDoubleGoawayDrain();
  EXPECT_FALSE(codec_.isWaitingToDrain());
  EXPECT_TRUE(codec_.isReusable());
  EXPECT_EQ(codec_.getUserAgent(), std::string());
  codec_.onIngressPushId(0);
}
