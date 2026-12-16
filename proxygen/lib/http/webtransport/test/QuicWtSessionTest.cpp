/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * This source code is licensed under the BSD-style license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include <folly/portability/GMock.h>
#include <folly/portability/GTest.h>
#include <proxygen/lib/http/codec/webtransport/WebTransportFramer.h>
#include <proxygen/lib/http/session/test/MockQuicSocketDriver.h>
#include <proxygen/lib/http/webtransport/QuicWtSession.h>
#include <proxygen/lib/http/webtransport/test/Mocks.h>
#include <quic/api/test/TestQuicTransport.h>
#include <quic/common/testutil/MockAsyncUDPSocket.h>
#include <quic/state/stream/StreamReceiveHandlers.h>

using namespace proxygen;
using namespace proxygen::test;
using namespace testing;
using quic::MockQuicSocketDriver;

namespace {
constexpr uint32_t WT_ERROR_1 = 19;
constexpr uint32_t WT_ERROR_2 = 77;
constexpr uint64_t kMaxWtIngressBuf = quic::kDefaultStreamFlowControlWindow;

class MockDeliveryCallback : public WebTransport::ByteEventCallback {
 public:
  MOCK_METHOD(void, onByteEvent, (quic::StreamId, uint64_t), (noexcept));

  MOCK_METHOD(void,
              onByteEventCanceled,
              (quic::StreamId, uint64_t),
              (noexcept));
};

} // namespace

class QuicWtSessionTest : public Test {
 protected:
  void SetUp() override {
    handler_ = std::make_unique<StrictMock<MockWebTransportHandler>>();
    EXPECT_CALL(*handler_, onSessionEnd(_)).WillOnce([this](auto err) {
      EXPECT_EQ(err, expectedWtHandlerErr_);
    });

    session_ = std::make_unique<QuicWtSession>(socketDriver_.getSocket(),
                                               handler_.get());
    socketDriver_.setMaxUniStreams(100);
  }

  void TearDown() override {
    if (session_) {
      session_->closeSession(folly::none);
    }
  }

  folly::EventBase eventBase_;
  MockQuicSocketDriver socketDriver_{
      &eventBase_,
      nullptr,
      nullptr,
      MockQuicSocketDriver::TransportEnum::SERVER,
      "alpn1"};
  std::unique_ptr<StrictMock<MockWebTransportHandler>> handler_;
  std::unique_ptr<QuicWtSession> session_;
  folly::Optional<uint32_t> expectedWtHandlerErr_{folly::none};
};

TEST_F(QuicWtSessionTest, PeerUniStream) {
  EXPECT_CALL(*handler_, onNewUniStream(_))
      .WillOnce([this](WebTransport::StreamReadHandle* readHandle) {
        readHandle->awaitNextRead(
            &eventBase_,
            [](WebTransport::StreamReadHandle*,
               uint64_t,
               folly::Try<WebTransport::StreamData> data) {
              EXPECT_FALSE(data.hasException());
              EXPECT_EQ(data->data->computeChainDataLength(), 5);
              EXPECT_TRUE(data->fin);
            });
      });
  socketDriver_.addReadEvent(2, folly::IOBuf::copyBuffer("hello"), true);
  eventBase_.loop();
}

TEST_F(QuicWtSessionTest, PeerBidiStream) {
  EXPECT_CALL(*handler_, onNewBidiStream(_))
      .WillOnce([this](WebTransport::BidiStreamHandle bidiHandle) {
        bidiHandle.writeHandle->writeStreamData(
            folly::IOBuf::copyBuffer("hello"), true, nullptr);
        bidiHandle.readHandle->awaitNextRead(
            &eventBase_,
            [](WebTransport::StreamReadHandle*,
               uint64_t,
               folly::Try<WebTransport::StreamData> data) {
              EXPECT_FALSE(data.hasException());
              EXPECT_TRUE(data->fin);
            });
      });
  socketDriver_.addReadEvent(0, nullptr, true);
  eventBase_.loop();
  EXPECT_EQ(socketDriver_.streams_[0].writeBuf.chainLength(), 5);
}

TEST_F(QuicWtSessionTest, NewUniStream) {
  auto handle = session_->createUniStream();
  EXPECT_TRUE(handle.hasValue());
  auto id = handle.value()->getID();
  handle.value()->resetStream(WT_ERROR_1);
  eventBase_.loop();
  EXPECT_EQ(socketDriver_.streams_[id].error, WT_ERROR_1);
}

TEST_F(QuicWtSessionTest, NewBidiStream) {
  auto handle = session_->createBidiStream();
  EXPECT_TRUE(handle.hasValue());
  auto id = handle->readHandle->getID();
  handle->readHandle->stopSending(WT_ERROR_1);
  EXPECT_EQ(socketDriver_.streams_[id].error, WT_ERROR_1);
  handle->writeHandle->resetStream(WT_ERROR_2);
  EXPECT_EQ(socketDriver_.streams_[id].error, WT_ERROR_2);
}

TEST_F(QuicWtSessionTest, AwaitUniStreamCredit) {
  // credit already available -> immediate future
  auto fastFut = session_->awaitUniStreamCredit();
  EXPECT_TRUE(fastFut.isReady());

  // set max uni streams to 0 to exhaust stream credit
  socketDriver_.setMaxUniStreams(0);

  // try creating a uni stream when no credit is available, should fail
  auto res = session_->createUniStream();
  EXPECT_FALSE(res.hasValue());
  EXPECT_EQ(res.error(), WebTransport::ErrorCode::STREAM_CREATION_ERROR);
  auto fut = session_->awaitUniStreamCredit();
  EXPECT_FALSE(fut.isReady());

  // calling with 0 streams available should not fulfill the promise
  socketDriver_.getSocket()->connCb_->onUnidirectionalStreamsAvailable(0);
  EXPECT_FALSE(fut.isReady());

  // set max uni streams to make credit available
  socketDriver_.setMaxUniStreams(1);
  EXPECT_TRUE(fut.isReady());
  std::move(fut).getTry();

  // now that we have credit, creating a uni stream should succeed
  auto res2 = session_->createUniStream();
  EXPECT_TRUE(res2.hasValue());
  EXPECT_NE(res2.value(), nullptr);
}

TEST_F(QuicWtSessionTest, AwaitBidiStreamCredit) {
  // credit already available -> immediate future
  auto fastFut = session_->awaitBidiStreamCredit();
  EXPECT_TRUE(fastFut.isReady());

  // set max bidi streams to 0 to exhaust stream credit
  socketDriver_.setMaxBidiStreams(0);

  // try creating a bidi stream when no credit is available, should fail
  auto res = session_->createBidiStream();
  EXPECT_FALSE(res.hasValue());
  EXPECT_EQ(res.error(), WebTransport::ErrorCode::STREAM_CREATION_ERROR);
  auto fut = session_->awaitBidiStreamCredit();
  EXPECT_FALSE(fut.isReady());

  // calling with 0 streams available should not fulfill the promise
  socketDriver_.getSocket()->connCb_->onBidirectionalStreamsAvailable(0);
  EXPECT_FALSE(fut.isReady());

  // set max bidi streams to make credit available
  socketDriver_.setMaxBidiStreams(1);
  EXPECT_TRUE(fut.isReady());
  std::move(fut).getTry();

  // now that we have credit, creating a bidi stream should succeed
  auto res2 = session_->createBidiStream();
  EXPECT_TRUE(res2.hasValue());
  EXPECT_NE(res2->readHandle, nullptr);
  EXPECT_NE(res2->writeHandle, nullptr);
}

TEST_F(QuicWtSessionTest, WriteStreamData) {
  auto handle = session_->createUniStream();
  EXPECT_TRUE(handle.hasValue());
  const auto id = handle.value()->getID();
  const auto& stream = socketDriver_.streams_[id];
  EXPECT_NE(stream.stopSendingCb, nullptr); // installed when stream created

  auto data = folly::IOBuf::copyBuffer("hello world");
  auto res = session_->writeStreamData(id, std::move(data), true, nullptr);
  EXPECT_TRUE(res.hasValue());
  EXPECT_EQ(stream.stopSendingCb, nullptr); // removed when fin written

  eventBase_.loop();
  EXPECT_EQ(socketDriver_.streams_[id].writeBuf.chainLength(), 11);
}

TEST_F(QuicWtSessionTest, ShutdownWithOpenStreams) {
  // create one of each stream type
  auto uni = session_->createUniStream();
  auto bidi = session_->createBidiStream();
  CHECK(uni.hasValue() && bidi.hasValue());

  auto uniId = uni.value()->getID();
  auto bidiId = bidi.value().writeHandle->getID();

  // validate StopSendingCallback is installed for each
  auto& streams = socketDriver_.streams_;
  EXPECT_NE(streams[uniId].stopSendingCb, nullptr);
  EXPECT_NE(streams[bidiId].stopSendingCb, nullptr);

  // close with open streams should bidirectionally reset each stream
  session_->closeSession(folly::none);

  { // bidi
    auto& stream = streams[bidiId];
    EXPECT_EQ(stream.writeState, MockQuicSocketDriver::StateEnum::ERROR);
    EXPECT_EQ(stream.readState, MockQuicSocketDriver::StateEnum::ERROR);
    EXPECT_NE(stream.stopSendingCb, nullptr);
  }

  { // uni
    auto& stream = streams[uniId];
    EXPECT_EQ(stream.writeState, MockQuicSocketDriver::StateEnum::ERROR);
    EXPECT_EQ(stream.readState, MockQuicSocketDriver::StateEnum::CLOSED);
    EXPECT_NE(stream.stopSendingCb, nullptr);
  }
}

TEST_F(QuicWtSessionTest, ReadStreamData) {
  // id=3 is server-initiated uni, so it's not ingress for the server
  constexpr uint64_t kServerInitiatedUniId = 3;

  auto res = session_->readStreamData(kServerInitiatedUniId);
  EXPECT_FALSE(res.hasValue());
  EXPECT_EQ(res.error(), WebTransport::ErrorCode::INVALID_STREAM_ID);

  // simulate peer opening a bidi stream
  WebTransport::StreamReadHandle* readHandle = nullptr;
  EXPECT_CALL(*handler_, onNewBidiStream(_))
      .WillOnce([&](WebTransport::BidiStreamHandle handle) {
        readHandle = handle.readHandle;
      });
  socketDriver_.addReadEvent(0, nullptr, false);
  eventBase_.loopOnce();
  ASSERT_NE(readHandle, nullptr);

  auto id = readHandle->getID();
  auto readRes = session_->readStreamData(id);
  EXPECT_TRUE(readRes.hasValue());

  auto data = folly::IOBuf::copyBuffer("test data");
  socketDriver_.addReadEvent(id, std::move(data), true);
  eventBase_.loopOnce();

  EXPECT_TRUE(readRes.value().isReady());
  auto streamData = std::move(readRes.value()).getTry();
  EXPECT_TRUE(streamData.hasValue());
  EXPECT_EQ(streamData.value().data->computeChainDataLength(), 9);
  EXPECT_TRUE(streamData.value().fin);
}

TEST_F(QuicWtSessionTest, Datagram) {
  // send multiple datagrams
  session_->sendDatagram(folly::IOBuf::copyBuffer("out1"));
  session_->sendDatagram(folly::IOBuf::copyBuffer("out2"));
  EXPECT_EQ(socketDriver_.outDatagrams_.size(), 2);

  // receive multiple datagrams
  socketDriver_.addDatagram(folly::IOBuf::copyBuffer("in1"));
  socketDriver_.addDatagram(folly::IOBuf::copyBuffer("in2"));

  std::vector<std::string> received;
  EXPECT_CALL(*handler_, onDatagrams(_))
      .WillOnce([&](std::vector<std::unique_ptr<folly::IOBuf>> datagrams) {
        for (auto& datagram : datagrams) {
          received.push_back(datagram->toString());
        }
      });
  socketDriver_.addDatagramsAvailableReadEvent();
  eventBase_.loop();

  ASSERT_EQ(received.size(), 2);
  EXPECT_EQ(received[0], "in1");
  EXPECT_EQ(received[1], "in2");

  // sending a datagram that exceeds size limit should fail
  auto maxSize = socketDriver_.getSocket()->getDatagramSizeLimit();
  auto largeDatagram = folly::IOBuf::create(maxSize + 100);
  largeDatagram->append(maxSize + 100);
  auto res = session_->sendDatagram(std::move(largeDatagram));
  EXPECT_FALSE(res.hasValue());
  EXPECT_EQ(res.error(), WebTransport::ErrorCode::GENERIC_ERROR);

  // simulate datagram read failure: close only the connection's write state
  // so readDatagramBufs() returns CONNECTION_CLOSED, while read state stays
  // OPEN to allow the datagram available event to fire.
  // closeSession(kInternalError) will be called, which closes the socket.
  expectedWtHandlerErr_ = WebTransport::kInternalError;
  socketDriver_.streams_[quic::kConnectionStreamId].writeState =
      quic::MockQuicSocketDriver::StateEnum::CLOSED;
  socketDriver_.addDatagramsAvailableReadEvent();
  eventBase_.loop();
  session_.reset();
}

TEST_F(QuicWtSessionTest, StopSending) {
  // id=3 is server-initiated uni, so it's not ingress for the server
  constexpr uint64_t kServerInitiatedUniId = 3;

  auto res = session_->stopSending(kServerInitiatedUniId, WT_ERROR_1);
  EXPECT_FALSE(res.hasValue());
  EXPECT_EQ(res.error(), WebTransport::ErrorCode::INVALID_STREAM_ID);

  // simulate peer opening a bidi stream
  WebTransport::StreamReadHandle* readHandle = nullptr;

  EXPECT_CALL(*handler_, onNewBidiStream(_))
      .WillOnce([&](WebTransport::BidiStreamHandle handle) {
        readHandle = handle.readHandle;
      });
  socketDriver_.addReadEvent(0, nullptr, false);
  eventBase_.loopOnce();
  ASSERT_NE(readHandle, nullptr);

  // we call stop sending
  auto id = readHandle->getID();
  auto res2 = session_->stopSending(id, WT_ERROR_1);
  EXPECT_TRUE(res2.hasValue());
  EXPECT_EQ(socketDriver_.streams_[id].error, WT_ERROR_1);

  // receive stop sending
  auto handle = session_->createBidiStream();
  EXPECT_TRUE(handle.hasValue());
  auto id2 = handle->writeHandle->getID();
  auto* writeHandle = handle->writeHandle;
  EXPECT_EQ(writeHandle->exception(), nullptr);

  // trigger stop sending to cancel the write handle and set exception
  socketDriver_.addStopSending(id2, WT_ERROR_1);
  eventBase_.loopOnce();

  EXPECT_NE(writeHandle->exception(), nullptr);
  EXPECT_EQ(writeHandle->exception()->error, WT_ERROR_1);
}

/**
 * A local STOP_SENDING must not unregister the quic read callback. The peer
 * answers STOP_SENDING with a RESET_STREAM, and that has to reach
 * QuicWtSessionBase::readCb_ for WtStreamManager to observe the ingress side
 * closing -- otherwise the stream is never reaped and its credit is never
 * returned to the peer.
 */
TEST_F(QuicWtSessionTest, StopSendingKeepsReadCallback) {
  // id=2 is client-initiated uni, i.e. ingress for us
  constexpr uint64_t kPeerUniId = 2;
  WebTransport::StreamReadHandle* readHandle = nullptr;
  EXPECT_CALL(*handler_, onNewUniStream(_))
      .WillOnce(
          [&](WebTransport::StreamReadHandle* handle) { readHandle = handle; });
  socketDriver_.addReadEvent(kPeerUniId, nullptr, false);
  eventBase_.loopOnce();
  ASSERT_NE(readHandle, nullptr);

  // park a read before stopping, so we can observe the peer's reset landing
  auto readFut = readHandle->readStreamData();

  auto res = session_->stopSending(kPeerUniId, WT_ERROR_1);
  EXPECT_TRUE(res.hasValue());
  eventBase_.loopOnce();
  EXPECT_EQ(socketDriver_.streams_[kPeerUniId].error, WT_ERROR_1);
  EXPECT_NE(socketDriver_.streams_[kPeerUniId].readCB, nullptr);

  // the peer resets in response; this must still be delivered to us
  socketDriver_.addReadError(
      kPeerUniId, quic::QuicErrorCode(quic::ApplicationErrorCode(WT_ERROR_2)));
  eventBase_.loopOnce();

  EXPECT_TRUE(readFut.isReady());
  auto result = std::move(readFut).getTry();
  EXPECT_TRUE(result.hasException());
}

TEST_F(QuicWtSessionTest, ResetStream) {
  // id=2 is client-initiated uni, so it's not egress for the server
  constexpr uint64_t kClientInitiatedUniId = 2;

  auto res = session_->resetStream(kClientInitiatedUniId, WT_ERROR_1);
  EXPECT_FALSE(res.hasValue());
  EXPECT_EQ(res.error(), WebTransport::ErrorCode::INVALID_STREAM_ID);

  auto handle = session_->createUniStream();
  EXPECT_TRUE(handle.hasValue());
  auto id = handle.value()->getID();

  auto res2 = session_->resetStream(id, WT_ERROR_1);
  EXPECT_TRUE(res2.hasValue());
  eventBase_.loop();
  EXPECT_EQ(socketDriver_.streams_[id].error, WT_ERROR_1);
}

TEST_F(QuicWtSessionTest, QuicStreamWriteError) {
  constexpr uint64_t kWriteWindow = 65'536;
  auto handle = session_->createUniStream().value();
  const auto id = handle->getID();
  bool cancellationRequested = false;
  folly::CancellationCallback cancelCb{handle->getCancelToken(), [&]() {
                                         cancellationRequested = true;
                                         handle->resetStream(0x00);
                                       }};

  // QuicWtSession will write up to kWriteWindow before applying egress
  // backpressure
  socketDriver_.setStreamFlowControlWindow(id, 0);
  auto result = handle->writeStreamData(
      folly::IOBuf::copyBuffer(std::string(2 * kWriteWindow, 'a')),
      false,
      nullptr);
  ASSERT_TRUE(result.hasValue());
  eventBase_.loop();

  auto& stream = socketDriver_.streams_[id];
  EXPECT_EQ(stream.unsentBuf.chainLength(), kWriteWindow);
  ASSERT_TRUE(stream.pendingWriteCb.stream);

  // ::onStreamWriteError should not cancel callback
  stream.pendingWriteCb.stream->onStreamWriteError(
      id, quic::QuicError{quic::ApplicationErrorCode(WT_ERROR_1)});
  EXPECT_FALSE(cancellationRequested);
}

TEST_F(QuicWtSessionTest, SetPriority) {
  auto handle = session_->createUniStream();
  ASSERT_TRUE(handle.hasValue());
  auto id = handle.value()->getID();

  quic::HTTPPriorityQueue::Priority priority(/*u=*/3,
                                             /*i=*/true,
                                             /*o=*/100);
  auto result = session_->setPriority(id, priority);
  EXPECT_TRUE(result.hasValue());

  auto pri = socketDriver_.getSocket()->getStreamPriority(id);
  ASSERT_TRUE(pri.has_value());
  quic::HTTPPriorityQueue::Priority httpPriority(*pri);
  EXPECT_EQ(httpPriority->urgency, 3);
  EXPECT_EQ(httpPriority->incremental, true);
}

// The priority must reach the QuicSocket, otherwise the stream sits at default
// priority in the connection's write queue and is never compared against the
// other streams (or the wt datagram flows) sharing it.
TEST_F(QuicWtSessionTest, SetPriorityPropagatesToQuicSocket) {
  auto handle = session_->createUniStream();
  ASSERT_TRUE(handle.hasValue());
  auto id = handle.value()->getID();

  // deliberately every field differs from HTTPPriorityQueue's default
  // (u=3, i=true, o=0), so this cannot pass on an unpropagated priority
  quic::HTTPPriorityQueue::Priority priority(/*u=*/5,
                                             /*i=*/false,
                                             /*o=*/42);
  socketDriver_.expectSetPriority(id, priority);

  EXPECT_TRUE(session_->setPriority(id, priority).hasValue());
  // the local egress schedule is updated too
  EXPECT_EQ(quic::HTTPPriorityQueue::Priority(handle.value()->getPriority()),
            priority);
}

// Applications reprioritize through the write handle they already hold rather
// than by stream id, so this is the path that has to reach the socket.
TEST_F(QuicWtSessionTest, WriteHandleSetPriorityPropagatesToQuicSocket) {
  auto handle = session_->createUniStream();
  ASSERT_TRUE(handle.hasValue());
  auto id = handle.value()->getID();

  quic::HTTPPriorityQueue::Priority priority(/*u=*/5,
                                             /*i=*/false,
                                             /*o=*/42);
  socketDriver_.expectSetPriority(id, priority);

  EXPECT_TRUE(handle.value()->setPriority(priority).hasValue());
  EXPECT_EQ(quic::HTTPPriorityQueue::Priority(handle.value()->getPriority()),
            priority);
}

TEST_F(QuicWtSessionTest, SetPriorityUnknownStreamId) {
  // no stream has been created, so there is nothing to prioritize
  constexpr uint64_t kUnknownStreamId = 4;
  EXPECT_CALL(*socketDriver_.getSocket(), setStreamPriority(_, _)).Times(0);

  auto res = session_->setPriority(kUnknownStreamId,
                                   quic::HTTPPriorityQueue::Priority(5, false));
  ASSERT_TRUE(res.hasError());
  EXPECT_EQ(res.error(), WebTransport::ErrorCode::INVALID_STREAM_ID);
}

// The socket half is best effort -- a transport that no longer has the stream
// does not make the call a failure, and the local schedule still applies.
TEST_F(QuicWtSessionTest, SetPriorityQuicSocketErrorIgnored) {
  auto handle = session_->createUniStream();
  ASSERT_TRUE(handle.hasValue());
  auto id = handle.value()->getID();

  quic::HTTPPriorityQueue::Priority priority(/*u=*/5, /*i=*/false, /*o=*/42);
  EXPECT_CALL(*socketDriver_.getSocket(), setStreamPriority(id, _))
      .WillOnce(Return(
          quic::make_unexpected(quic::LocalErrorCode::STREAM_NOT_EXISTS)));

  EXPECT_TRUE(session_->setPriority(id, priority).hasValue());
  EXPECT_EQ(quic::HTTPPriorityQueue::Priority(handle.value()->getPriority()),
            priority);
}

TEST_F(QuicWtSessionTest, AwaitWritable) {
  // Note: This test verifies basic functionality but doesn't test the blocking
  // scenario where awaitWritable returns a "not ready" future.
  // MockQuicSocketDriver auto-flushes writes immediately, making it difficult
  // to test the blocked state. The blocking behavior is tested at the
  // WtStreamManager level (see WtStreamManagerTest's AwaitWritableTest).

  // id=2 is client-initiated uni, so it's not egress for the server
  constexpr uint64_t kClientInitiatedUniId = 2;

  auto res = session_->awaitWritable(kClientInitiatedUniId);
  EXPECT_FALSE(res.hasValue());
  EXPECT_EQ(res.error(), WebTransport::ErrorCode::INVALID_STREAM_ID);

  auto handle = session_->createUniStream();
  EXPECT_TRUE(handle.hasValue());
  auto streamId = handle.value()->getID();

  auto res2 = session_->awaitWritable(streamId);
  EXPECT_TRUE(res2.hasValue());

  // verify the future completes successfully with available bytes
  EXPECT_TRUE(res2.value().isReady());
  auto bytes = std::move(res2).value().getTry();
  EXPECT_TRUE(bytes.hasValue());
  EXPECT_GT(bytes.value(), 0);
}

TEST_F(QuicWtSessionTest, ConnectionError) {
  auto handle = session_->createUniStream();
  EXPECT_TRUE(handle.hasValue());
  expectedWtHandlerErr_ = WT_ERROR_1;
  socketDriver_.deliverConnectionError(
      quic::QuicError(quic::ApplicationErrorCode(WT_ERROR_1), "peer close"));
}

TEST_F(QuicWtSessionTest, ConnectionEnd) {
  socketDriver_.deliverConnectionError(
      quic::QuicError(quic::LocalErrorCode::NO_ERROR, "clean close"));
  eventBase_.loop();
}

TEST_F(QuicWtSessionTest, DeliveryCallback) {
  auto handle = session_->createUniStream();
  EXPECT_TRUE(handle.hasValue());
  auto mockCallback = std::make_unique<StrictMock<MockDeliveryCallback>>();
  folly::StringPiece data = "test data";

  uint64_t expectedId = handle.value()->getID();
  uint32_t expectedOffset = data.size();
  EXPECT_CALL(*mockCallback, onByteEvent(expectedId, expectedOffset)).Times(1);

  handle.value()->writeStreamData(
      folly::IOBuf::copyBuffer(data), true, mockCallback.get());
  // The MockQuicSocketDriver automatically simulates the delivery of data
  // written to the QUIC socket.
  eventBase_.loop();
}

TEST_F(QuicWtSessionTest, CloseTransportCancelsReadTokens) {
  WebTransport::StreamReadHandle* readHandle1 = nullptr;
  WebTransport::StreamReadHandle* readHandle2 = nullptr;
  folly::CancellationToken token1;
  folly::CancellationToken token2;

  // create two read handles from incoming uni streams
  EXPECT_CALL(*handler_, onNewUniStream(_))
      .WillOnce([&](WebTransport::StreamReadHandle* handle) {
        readHandle1 = handle;
        token1 = handle->getCancelToken();
      })
      .WillOnce([&](WebTransport::StreamReadHandle* handle) {
        readHandle2 = handle;
        token2 = handle->getCancelToken();
      });

  // trigger two incoming uni streams
  socketDriver_.addReadEvent(2, nullptr, false);
  socketDriver_.addReadEvent(6, nullptr, false);
  eventBase_.loopOnce();

  ASSERT_NE(readHandle1, nullptr);
  ASSERT_NE(readHandle2, nullptr);
  EXPECT_FALSE(token1.isCancellationRequested());
  EXPECT_FALSE(token2.isCancellationRequested());

  // invoke read on the first handle (will be pending since no data)
  auto fut = readHandle1->readStreamData();

  // close the transport by delivering a connection error
  expectedWtHandlerErr_ = WT_ERROR_1;
  socketDriver_.deliverConnectionError(quic::QuicError(
      quic::ApplicationErrorCode(WT_ERROR_1), "connection close"));
  eventBase_.loop();

  // cancellation tokens should now all be cancelled
  EXPECT_TRUE(token1.isCancellationRequested());
  EXPECT_TRUE(token2.isCancellationRequested());
  EXPECT_TRUE(fut.isReady());
  auto readResult = std::move(fut).getTry();
  EXPECT_TRUE(readResult.hasException());
  auto* ex = readResult.tryGetExceptionObject<WebTransport::Exception>();
  ASSERT_NE(ex, nullptr);
  EXPECT_EQ(ex->error, WT_ERROR_1);
}

TEST_F(QuicWtSessionTest, DestructorTerminatesOpenStreams) {
  WebTransport::StreamReadHandle* uniReadHandle = nullptr;
  WebTransport::StreamReadHandle* bidiReadHandle = nullptr;
  WebTransport::StreamWriteHandle* bidiWriteHandle = nullptr;
  WebTransport::StreamWriteHandle* uniWriteHandle = nullptr;

  // create an incoming uni stream
  EXPECT_CALL(*handler_, onNewUniStream(_))
      .WillOnce([&](WebTransport::StreamReadHandle* handle) {
        uniReadHandle = handle;
      });
  socketDriver_.addReadEvent(2, nullptr, false);
  eventBase_.loopOnce();
  ASSERT_NE(uniReadHandle, nullptr);

  // create an incoming bidi stream
  EXPECT_CALL(*handler_, onNewBidiStream(_))
      .WillOnce([&](WebTransport::BidiStreamHandle handle) {
        bidiReadHandle = handle.readHandle;
        bidiWriteHandle = handle.writeHandle;
      });
  socketDriver_.addReadEvent(0, nullptr, false);
  eventBase_.loopOnce();
  ASSERT_NE(bidiReadHandle, nullptr);
  ASSERT_NE(bidiWriteHandle, nullptr);

  // create an outgoing uni stream
  auto uniStreamRes = session_->createUniStream();
  ASSERT_TRUE(uniStreamRes.hasValue());
  uniWriteHandle = uniStreamRes.value();

  // start pending read operations
  auto uniReadFuture = uniReadHandle->readStreamData();
  auto bidiReadFuture = bidiReadHandle->readStreamData();

  // store cancellation tokens before destroying transport
  auto uniReadToken = uniReadHandle->getCancelToken();
  auto bidiReadToken = bidiReadHandle->getCancelToken();
  auto bidiWriteToken = bidiWriteHandle->getCancelToken();
  auto uniWriteToken = uniWriteHandle->getCancelToken();

  // verify cancellation tokens are not yet cancelled
  EXPECT_FALSE(uniReadToken.isCancellationRequested());
  EXPECT_FALSE(bidiReadToken.isCancellationRequested());
  EXPECT_FALSE(bidiWriteToken.isCancellationRequested());
  EXPECT_FALSE(uniWriteToken.isCancellationRequested());

  session_.reset();
  eventBase_.loop();

  // cancellation tokens should now all be cancelled
  EXPECT_TRUE(uniReadToken.isCancellationRequested());
  EXPECT_TRUE(bidiReadToken.isCancellationRequested());
  EXPECT_TRUE(bidiWriteToken.isCancellationRequested());
  EXPECT_TRUE(uniWriteToken.isCancellationRequested());

  EXPECT_TRUE(uniReadFuture.isReady());
  auto uniReadResult = std::move(uniReadFuture).getTry();
  EXPECT_TRUE(uniReadResult.hasException());
  auto* uniEx = uniReadResult.tryGetExceptionObject<WebTransport::Exception>();
  ASSERT_NE(uniEx, nullptr);
  EXPECT_EQ(uniEx->error, 0);

  EXPECT_TRUE(bidiReadFuture.isReady());
  auto bidiReadResult = std::move(bidiReadFuture).getTry();
  EXPECT_TRUE(bidiReadResult.hasException());
  auto* bidiEx =
      bidiReadResult.tryGetExceptionObject<WebTransport::Exception>();
  ASSERT_NE(bidiEx, nullptr);
  EXPECT_EQ(bidiEx->error, 0);
}

TEST_F(QuicWtSessionTest, ReadError) {
  WebTransport::StreamReadHandle* readHandle = nullptr;
  EXPECT_CALL(*handler_, onNewUniStream(_))
      .WillOnce(
          [&](WebTransport::StreamReadHandle* handle) { readHandle = handle; });
  socketDriver_.addReadEvent(2, nullptr, false);
  eventBase_.loopOnce();
  ASSERT_NE(readHandle, nullptr);

  // set up a pending read on the stream
  auto readFut = readHandle->readStreamData();

  // deliver a stream-level read error
  socketDriver_.addReadError(
      2, quic::QuicErrorCode(quic::ApplicationErrorCode(WT_ERROR_2)));
  eventBase_.loopOnce();

  // the read future should resolve with the error
  EXPECT_TRUE(readFut.isReady());
  auto result = std::move(readFut).getTry();
  EXPECT_TRUE(result.hasException());
  auto* ex = result.tryGetExceptionObject<WebTransport::Exception>();
  ASSERT_NE(ex, nullptr);
  EXPECT_EQ(ex->error, WT_ERROR_2);
}

TEST_F(QuicWtSessionTest, SetHandlerNullClosesSession) {
  // create an incoming uni stream and start a pending read
  WebTransport::StreamReadHandle* readHandle = nullptr;
  EXPECT_CALL(*handler_, onNewUniStream(_))
      .WillOnce(
          [&](WebTransport::StreamReadHandle* handle) { readHandle = handle; });
  socketDriver_.addReadEvent(2, nullptr, false);
  eventBase_.loopOnce();
  ASSERT_NE(readHandle, nullptr);

  auto token = readHandle->getCancelToken();
  auto readFut = readHandle->readStreamData();
  EXPECT_FALSE(token.isCancellationRequested());

  // setHandler(nullptr) should trigger closeSession(folly::none), which:
  //   1. calls onSessionEnd(folly::none) on the handler (verified by SetUp)
  //   2. cancels all open streams
  session_->setHandler(nullptr);
  eventBase_.loop();

  EXPECT_TRUE(token.isCancellationRequested());
  EXPECT_TRUE(readFut.isReady());
  auto result = std::move(readFut).getTry();
  EXPECT_TRUE(result.hasException());
  auto* ex = result.tryGetExceptionObject<WebTransport::Exception>();
  ASSERT_NE(ex, nullptr);
  EXPECT_EQ(ex->error, 0);
  session_.reset();
}

TEST_F(QuicWtSessionTest, ConnectionEndWithError) {
  auto handle = session_->createUniStream();
  EXPECT_TRUE(handle.hasValue());
  expectedWtHandlerErr_ = WT_ERROR_1;
  // directly invoke the onConnectionEnd(QuicError) overload via the
  // connection callback, rather than going through deliverConnectionError
  socketDriver_.getSocket()->connCb_->onConnectionEnd(
      quic::QuicError(quic::ApplicationErrorCode(WT_ERROR_1), "peer close"));
  eventBase_.loop();
  session_.reset();
}

TEST(QuicWtSessionStandaloneTest, CloseSessionHandlerCanDestroySession) {
  folly::EventBase eventBase;
  MockQuicSocketDriver socketDriver{&eventBase,
                                    nullptr,
                                    nullptr,
                                    MockQuicSocketDriver::TransportEnum::SERVER,
                                    "alpn1"};
  StrictMock<MockWebTransportHandler> handler;
  int closeCount = 0;
  auto session =
      std::make_shared<QuicWtSession>(socketDriver.getSocket(), &handler);

  EXPECT_CALL(handler, onSessionEnd(folly::Optional<uint32_t>{WT_ERROR_1}))
      .WillOnce([&](auto) { session.reset(); });
  EXPECT_CALL(*socketDriver.getSocket(), close(_))
      .Times(2)
      .WillRepeatedly(Invoke([&](quic::Optional<quic::QuicError> errorCode) {
        ASSERT_TRUE(errorCode.has_value());
        ++closeCount;
        socketDriver.closeImpl(errorCode);
      }));

  session->closeSession(WT_ERROR_1);
  EXPECT_FALSE(session);
  EXPECT_EQ(closeCount, 2);
}

TEST_F(QuicWtSessionTest, ReadAvailableReadFails) {
  WebTransport::StreamReadHandle* readHandle = nullptr;
  EXPECT_CALL(*handler_, onNewBidiStream(_))
      .WillOnce([&](WebTransport::BidiStreamHandle handle) {
        readHandle = handle.readHandle;
      });
  socketDriver_.addReadEvent(0, nullptr, false);
  eventBase_.loopOnce();
  ASSERT_NE(readHandle, nullptr);

  auto id = readHandle->getID();
  socketDriver_.setReadError(id);
  // trigger readAvailable: read() will fail, session should continue
  socketDriver_.addReadEvent(id, folly::IOBuf::copyBuffer("data"), false);
  eventBase_.loopOnce();
  auto uniHandle = session_->createUniStream();
  EXPECT_TRUE(uniHandle.hasValue());
}

TEST_F(QuicWtSessionTest, WriteFlowControlBlocked) {
  /**
   * When a unidirectional stream is first created, it queries the QuicSocket
   * for available flow control. In the case of MockQuicSocketDriver, it
   * defaults to 65,536.
   *
   * In this test we enqueue one more byte + fin (i.e. 65,537 bytes).
   * QuicWtSession will only dequeue 65,536 bytes and keep the remaining byte +
   * fin buffered until additional flow control becomes available
   */
  auto handle = session_->createUniStream();
  ASSERT_TRUE(handle.hasValue());
  const auto id = handle.value()->getID();

  // unlimited conn fc
  socketDriver_.setConnectionFlowControlWindow(
      std::numeric_limits<uint64_t>::max());

  constexpr size_t kDataLength = 65'537;
  std::string data(kDataLength, 'a');
  handle.value()->writeStreamData(
      /*data=*/folly::IOBuf::copyBuffer(data), /*fin=*/true, nullptr);
  eventBase_.loopOnce();

  // We expect 65'536 bytes to be in the sent buffer
  auto& stream = socketDriver_.streams_[id];
  EXPECT_EQ(stream.writeBuf.chainLength(), kDataLength - 1);
  // QuicWtSession installs a PendingWriteCb when saturating peer advertised fc
  EXPECT_NE(stream.pendingWriteCb.stream, nullptr);

  // simulating peer advertisting additional fc credits
  socketDriver_.setStreamFlowControlWindow(id, kDataLength);
  eventBase_.loop();

  // data including remaining byte + fin should now be written
  EXPECT_EQ(stream.writeBuf.chainLength(), kDataLength);
  EXPECT_TRUE(stream.writeEOF);
}

TEST_F(QuicWtSessionTest, WriteRefreshesStaleFlowControl) {
  auto handle = session_->createUniStream();
  ASSERT_TRUE(handle.hasValue());
  const auto id = handle.value()->getID();
  socketDriver_.setConnectionFlowControlWindow(
      std::numeric_limits<uint64_t>::max());

  // Peer raised MAX_STREAM_DATA after creation; the cached window is stale.
  constexpr size_t kDataLength = 65'537;
  socketDriver_.setStreamFlowControlWindow(id, kDataLength);

  handle.value()->writeStreamData(
      folly::IOBuf::copyBuffer(std::string(kDataLength, 'a')), true, nullptr);
  eventBase_.loopOnce();

  auto& stream = socketDriver_.streams_[id];
  EXPECT_EQ(stream.writeBuf.chainLength(), kDataLength);
  EXPECT_TRUE(stream.writeEOF);
  EXPECT_EQ(stream.pendingWriteCb.stream, nullptr);
}

/**
 * Unsure if the following is possible in production (i.e. QuicTransportBase) --
 * but it tests when a ::writeChain fails without a prior ::readError or
 * ::connectionError
 */
TEST_F(QuicWtSessionTest, WriteChainFailure) {
  constexpr uint16_t kFlowControl = std::numeric_limits<uint16_t>::max();
  auto uni = session_->createUniStream().value();
  const auto id = uni->getID();
  socketDriver_.setConnectionFlowControlWindow(kFlowControl);
  socketDriver_.setStreamFlowControlWindow(id, kFlowControl);

  // poison stream's write state
  auto& stream = socketDriver_.streams_[id];
  stream.writeState = quic::MockQuicSocketDriver::StateEnum::ERROR;

  // attempt to write
  uni->writeStreamData(folly::IOBuf::copyBuffer("data"), true, nullptr);
  eventBase_.loop();
}

TEST_F(QuicWtSessionTest, StreamWriteError) {
  auto handle = session_->createUniStream();
  ASSERT_TRUE(handle.hasValue());
  auto id = handle.value()->getID();

  // block writes by setting stream flow control window to 0
  socketDriver_.setStreamFlowControlWindow(id, 0);

  // write data to trigger the flow-control-blocked path
  // eventsAvailable() sees maxData==0, calls notifyPendingWriteOnStream
  handle.value()->writeStreamData(
      folly::IOBuf::copyBuffer("blocked"), false, nullptr);
  eventBase_.loopOnce();

  // the stream now has a pending write callback registered
  // deliver a write error to trigger onStreamWriteError()
  socketDriver_.deliverWriteError(
      id,
      socketDriver_.streams_[id],
      quic::QuicErrorCode(quic::ApplicationErrorCode(WT_ERROR_1)));
  eventBase_.loop();

  // the stream should have been reset with kInternalError
  EXPECT_EQ(socketDriver_.streams_[id].writeState,
            quic::MockQuicSocketDriver::StateEnum::ERROR);
}

TEST_F(QuicWtSessionTest, IngressBackpressure) {
  // simulate peer opening two bidi streams
  WebTransport::StreamReadHandle* readHandle1 = nullptr;
  WebTransport::StreamReadHandle* readHandle2 = nullptr;

  EXPECT_CALL(*handler_, onNewBidiStream(_))
      .WillOnce([&](WebTransport::BidiStreamHandle handle) {
        readHandle1 = handle.readHandle;
      })
      .WillOnce([&](WebTransport::BidiStreamHandle handle) {
        readHandle2 = handle.readHandle;
      });

  socketDriver_.addReadEvent(0, nullptr, false);
  socketDriver_.addReadEvent(4, nullptr, false);
  eventBase_.loopOnce();

  ASSERT_NE(readHandle1, nullptr);
  ASSERT_NE(readHandle2, nullptr);

  auto streamId1 = readHandle1->getID();
  auto streamId2 = readHandle2->getID();

  // fill id=1 buffer to trigger pause when bufferedBytes() >=
  // kMaxWTIngressBuf
  auto buf1 = folly::IOBuf::create(kMaxWtIngressBuf);
  buf1->append(kMaxWtIngressBuf);
  socketDriver_.addReadEvent(streamId1, std::move(buf1), false);
  eventBase_.loop();
  EXPECT_EQ(socketDriver_.streams_[streamId1].readState,
            MockQuicSocketDriver::PAUSED);
  EXPECT_EQ(socketDriver_.streams_[streamId2].readState,
            MockQuicSocketDriver::OPEN); // id=2 should be independent of
                                         // id=1

  // fill id=2 buffer to trigger pause
  auto buf2 = folly::IOBuf::create(kMaxWtIngressBuf);
  buf2->append(kMaxWtIngressBuf);
  socketDriver_.addReadEvent(streamId2, std::move(buf2), false);
  eventBase_.loop();
  EXPECT_EQ(socketDriver_.streams_[streamId1].readState,
            MockQuicSocketDriver::PAUSED);
  EXPECT_EQ(socketDriver_.streams_[streamId2].readState,
            MockQuicSocketDriver::PAUSED);

  // resume id=1 by reading
  auto fut1 = readHandle1->readStreamData();
  EXPECT_TRUE(fut1.isReady());
  std::move(fut1).via(&eventBase_).thenValue([](WebTransport::StreamData) {});
  eventBase_.loop();

  // id=1 resumed, id=2 still paused
  EXPECT_EQ(socketDriver_.streams_[streamId1].readState,
            MockQuicSocketDriver::OPEN);
  EXPECT_EQ(socketDriver_.streams_[streamId2].readState,
            MockQuicSocketDriver::PAUSED);
}

TEST_F(QuicWtSessionTest, ReleaseFlowControlOnAppRead) {
  // peer opens a bidi stream; quic credit is released only once the app reads
  auto sock = socketDriver_.getSocket();
  EXPECT_CALL(*sock, setStreamManualRead(0));
  WebTransport::StreamReadHandle* readHandle = nullptr;
  EXPECT_CALL(*handler_, onNewBidiStream(_))
      .WillOnce([&](WebTransport::BidiStreamHandle handle) {
        readHandle = handle.readHandle;
      });
  EXPECT_CALL(*sock, releaseManualReadFlowControl(_, _)).Times(0);
  socketDriver_.addReadEvent(0, folly::IOBuf::copyBuffer("hello"), false);
  eventBase_.loopOnce();
  ASSERT_NE(readHandle, nullptr);

  EXPECT_CALL(*sock, releaseManualReadFlowControl(0, 5));
  auto fut = readHandle->readStreamData();
  EXPECT_TRUE(fut.isReady());
}

TEST_F(QuicWtSessionTest, ReadAfterFinDoesNotResumeQuicRead) {
  // peer uni stream data+fin is buffered before the app reads; the quic stream
  // is finished, so the read must not resume it
  auto sock = socketDriver_.getSocket();
  WebTransport::StreamReadHandle* readHandle = nullptr;
  EXPECT_CALL(*handler_, onNewUniStream(_))
      .WillOnce(
          [&](WebTransport::StreamReadHandle* handle) { readHandle = handle; });
  socketDriver_.addReadEvent(2, folly::IOBuf::copyBuffer("hello"), true);
  eventBase_.loopOnce();
  ASSERT_NE(readHandle, nullptr);

  EXPECT_CALL(*sock, releaseManualReadFlowControl(2, 5));
  EXPECT_CALL(*sock, resumeRead(2)).Times(0);
  auto fut = readHandle->readStreamData();
  ASSERT_TRUE(fut.isReady());
  EXPECT_TRUE(fut.value().fin);
}

TEST_F(QuicWtSessionTest, StopSendingUnreadLeavesReleaseToQuic) {
  // peer uni stream data+fin is buffered; app stops sending without reading.
  // quic's stopSending releases the held credit, even for a removed stream.
  auto sock = socketDriver_.getSocket();
  WebTransport::StreamReadHandle* readHandle = nullptr;
  EXPECT_CALL(*handler_, onNewUniStream(_))
      .WillOnce(
          [&](WebTransport::StreamReadHandle* handle) { readHandle = handle; });
  socketDriver_.addReadEvent(2, folly::IOBuf::copyBuffer("hello"), true);
  eventBase_.loopOnce();
  ASSERT_NE(readHandle, nullptr);

  EXPECT_CALL(*sock, releaseManualReadFlowControl(_, _)).Times(0);
  readHandle->stopSending(WT_ERROR_1);
  eventBase_.loopOnce();
}

/*
 * H3WtSession shares most code w/ QuicWtSessionBase, so we test just the
 * overridden methods and validate the expected side-effects (e.g.
 * create(Uni|Bidi)Stream, ::closeSession, etc.)
 */
class H3WtSessionTest : public Test {
 protected:
  void SetUp() override {
    auto handler = std::make_unique<StrictMock<MockWebTransportHandler>>();
    EXPECT_CALL(*handler, onSessionEnd(_)).WillOnce([this](auto err) {
      EXPECT_EQ(err, expectedWtHandlerErr_);
    });

    handler_ = handler.get();
    session_ =
        std::make_shared<H3WtSession>(socketDriver_.getSocket(),
                                      std::move(handler),
                                      detail::WtStreamManager::WtConfig{},
                                      /*connectStreamId=*/0,
                                      connectStreamCb_);
  }

  void TearDown() override {
    session_->closeSession(folly::none);
    // hmm... MockQuicSocketDriver expects QuicSocket::close before destruction
    socketDriver_.closeImpl({});
  }

  folly::EventBase eventBase_;
  MockQuicSocketDriver socketDriver_{
      &eventBase_,
      nullptr,
      nullptr,
      MockQuicSocketDriver::TransportEnum::SERVER,
      "alpn1"};
  StrictMock<MockWebTransportHandler>* handler_{nullptr};
  std::shared_ptr<H3WtSession> session_;
  folly::Optional<uint32_t> expectedWtHandlerErr_{folly::none};

  class H3ConnectCb : public proxygen::H3ConnectStreamCallback {
   public:
    H3ConnectCb() : H3ConnectStreamCallback(this->writeBuf) {
    }
    void onEvent(detail::WtStreamManager::Event&& ev) noexcept override {
      events.push_back(std::move(ev));
    }
    folly::IOBufQueue writeBuf;
    std::vector<detail::WtStreamManager::Event> events;
  } connectStreamCb_;
};

TEST_F(H3WtSessionTest, CreateUniBidiStream) {
  // creating a bidi and uni stream should fail
  socketDriver_.setMaxBidiStreams(0);
  socketDriver_.setMaxUniStreams(0);

  { // fails to create due to lack of quic stream credit
    auto uniRes = session_->createUniStream();
    auto bidiRes = session_->createBidiStream();
    EXPECT_FALSE(uniRes && bidiRes);
    EXPECT_EQ(uniRes.error(), WebTransport::ErrorCode::STREAM_CREATION_ERROR);
    EXPECT_EQ(bidiRes.error(), WebTransport::ErrorCode::STREAM_CREATION_ERROR);
  }

  socketDriver_.setMaxBidiStreams(2);
  socketDriver_.setMaxUniStreams(2);

  { // uni&bidi stream credit now available
    auto uni = session_->createUniStream();
    auto bidi = session_->createBidiStream();
    CHECK(uni && bidi);

    // validate the wt stream prefix was written to the quic stream
    auto uniId = (*uni)->getID();
    auto bidiId = bidi->writeHandle->getID();

    /**
     * bidi & uni prefix
     *
     * Unidirectional Stream {
     *   Stream Type (i) = 0x54,
     *   Session ID (i),
     *   User-Specified Stream Data (..)
     * }
     *
     * Bidirectional Stream {
     *   Signal Value (i) = 0x41,
     *   Session ID (i),
     *   Stream Body (..)
     * }
     */
    auto& streams = socketDriver_.streams_;
    // checkpoint updated
    EXPECT_TRUE(streams[uniId].reliableResetCheckpoint);
    EXPECT_TRUE(streams[bidiId].reliableResetCheckpoint);

    const auto* buf = streams[uniId].pendingWriteBuf.front();
    EXPECT_TRUE(buf && buf->computeChainDataLength() == 3);
    EXPECT_EQ(buf->data()[0], 0x40); // varint encoding prefix
    EXPECT_EQ(buf->data()[1], 0x54);
    EXPECT_EQ(buf->data()[2], 0x00); // connectStreamId = 0

    buf = streams[bidiId].pendingWriteBuf.front();
    EXPECT_TRUE(buf && buf->computeChainDataLength() == 3);
    EXPECT_EQ(buf->data()[0], 0x40); // varint encoding prefix
    EXPECT_EQ(buf->data()[1], 0x41);
    EXPECT_EQ(buf->data()[2], 0x00); // connectStreamId = 0

    // quic credit remains, but the default WT credit is exhausted
    auto uniCredit = session_->awaitUniStreamCredit();
    auto bidiCredit = session_->awaitBidiStreamCredit();
    EXPECT_FALSE(uniCredit.isReady());
    EXPECT_FALSE(bidiCredit.isReady());

    auto uniRes = session_->createUniStream();
    auto bidiRes = session_->createBidiStream();
    EXPECT_FALSE(uniRes && bidiRes);
    EXPECT_EQ(uniRes.error(), WebTransport::ErrorCode::STREAM_CREATION_ERROR);
    EXPECT_EQ(bidiRes.error(), WebTransport::ErrorCode::STREAM_CREATION_ERROR);

    EXPECT_TRUE(
        session_->onMaxStreams(detail::WtStreamManager::MaxStreamsUni{2}));
    EXPECT_TRUE(
        session_->onMaxStreams(detail::WtStreamManager::MaxStreamsBidi{2}));
    EXPECT_TRUE(uniCredit.isReady());
    EXPECT_TRUE(bidiCredit.isReady());
    EXPECT_FALSE(std::move(uniCredit).getTry().hasException());
    EXPECT_FALSE(std::move(bidiCredit).getTry().hasException());

    // validate ::onCloseSession issues a rst_stream for each id
    expectedWtHandlerErr_ = 0x00;
    session_->onCloseSession({0x00, "::closeSession"});
    EXPECT_TRUE(streams[uniId].writeState ==
                MockQuicSocketDriver::StateEnum::ERROR);
    EXPECT_TRUE(streams[bidiId].writeState ==
                MockQuicSocketDriver::StateEnum::ERROR);
  }

  { // can no longer create bidi/uni streams after ::shutdown
    auto uni = session_->createUniStream();
    auto bidi = session_->createBidiStream();
    CHECK(!uni && !bidi);
  }
}

/**
 * A malformed capsule on the CONNECT stream is unrecoverable -- we can no
 * longer trust the framing -- so H3WtCapsuleCallback tears the wt session down
 * rather than ignoring it.
 */
TEST_F(H3WtSessionTest, CapsuleParseErrorClosesSession) {
  expectedWtHandlerErr_ = uint32_t(CapsuleCodec::ErrorCode::PARSE_UNDERFLOW);

  H3WtCapsuleCallback capsuleCb{*session_};
  WebTransportCapsuleCodec codec{&capsuleCb, CodecVersion::H3};

  // a well formed MAX_DATA capsule whose length byte is rewritten to announce
  // an 8-byte varint that is not there, so the codec reports a parse error
  folly::IOBufQueue queue{folly::IOBufQueue::cacheChainLength()};
  writeWTMaxData(queue, WTMaxDataCapsule{100});
  auto buf = queue.move();
  buf->writableData()[5] = 0xFF;

  codec.onIngress(std::move(buf), true);

  // the handler is notified via the fixture's onSessionEnd expectation, and the
  // session queues a CLOSE_SESSION for the connect stream
  EXPECT_FALSE(connectStreamCb_.events.empty());
  EXPECT_TRUE(std::holds_alternative<detail::WtStreamManager::CloseSession>(
      connectStreamCb_.events.back()));
}

// H3WtSession shares the QuicSocket with the http/3 session, so its wt streams
// have to be ranked in that shared write queue like any other quic stream.
TEST_F(H3WtSessionTest, SetPriorityPropagatesToQuicSocket) {
  socketDriver_.setMaxUniStreams(1);
  auto handle = session_->createUniStream();
  ASSERT_TRUE(handle.hasValue());
  auto id = handle.value()->getID();

  quic::HTTPPriorityQueue::Priority priority(/*u=*/5,
                                             /*i=*/false,
                                             /*o=*/42);
  socketDriver_.expectSetPriority(id, priority);

  EXPECT_TRUE(handle.value()->setPriority(priority).hasValue());
}

TEST_F(H3WtSessionTest, AcquireIngressStream) {
  // client-initiated stream ids (server is the local endpoint)
  constexpr uint64_t kClientBidiId = 0;
  constexpr uint64_t kClientUniId = 2;

  WebTransport::StreamReadHandle* uni = nullptr;
  EXPECT_CALL(*handler_, onNewUniStream(_)).WillOnce(SaveArg<0>(&uni));

  WebTransport::BidiStreamHandle bidi{nullptr, nullptr};
  EXPECT_CALL(*handler_, onNewBidiStream(_)).WillOnce(SaveArg<0>(&bidi));

  // acquire uni stream and verify handler notification
  EXPECT_TRUE(session_->acquireIngressStream(kClientUniId));
  XCHECK(uni && uni->getID() == kClientUniId);

  // acquire bidi stream and verify handler notification
  EXPECT_TRUE(session_->acquireIngressStream(kClientBidiId));
  XCHECK(bidi.readHandle && bidi.writeHandle &&
         bidi.readHandle->getID() == kClientBidiId);

  // enqueue data on uni&bidi stream and verify read handle receives it
  constexpr std::string_view body = "abcdefghijklmnopqrstuvwxyz";
  socketDriver_.addReadEvent(
      kClientUniId, folly::IOBuf::copyBuffer(body), true);
  socketDriver_.addReadEvent(
      kClientBidiId, folly::IOBuf::copyBuffer(body), true);
  eventBase_.loop();

  // expectations for ::readStreamData for both uni&bidi
  auto uniRead = uni->readStreamData();
  auto bidiRead = bidi.readHandle->readStreamData();
  for (auto& read : {&uniRead, &bidiRead}) {
    CHECK(read->isReady()); // fut should be ready;
    EXPECT_EQ(read->value().data->toString(), body);
    EXPECT_TRUE(read->value().fin);
  }
}

TEST_F(H3WtSessionTest, EncodesEgressErrorCodes) {
  socketDriver_.setMaxBidiStreams(1);
  auto handle = session_->createBidiStream();
  ASSERT_TRUE(handle.hasValue());
  auto id = handle->readHandle->getID();

  handle->readHandle->stopSending(WT_ERROR_1);
  eventBase_.loop();
  EXPECT_EQ(socketDriver_.streams_[id].error,
            WebTransport::toHTTPErrorCode(WT_ERROR_1));

  handle->writeHandle->resetStream(WT_ERROR_2);
  eventBase_.loop();
  EXPECT_EQ(socketDriver_.streams_[id].error,
            WebTransport::toHTTPErrorCode(WT_ERROR_2));
}

TEST_F(H3WtSessionTest, DecodesIngressResetCode) {
  constexpr uint64_t kClientUniId = 2;
  WebTransport::StreamReadHandle* uni = nullptr;
  EXPECT_CALL(*handler_, onNewUniStream(_)).WillOnce(SaveArg<0>(&uni));
  ASSERT_TRUE(session_->acquireIngressStream(kClientUniId));
  ASSERT_NE(uni, nullptr);
  auto read = uni->readStreamData();

  socketDriver_.addReadError(kClientUniId,
                             quic::QuicErrorCode(quic::ApplicationErrorCode(
                                 WebTransport::toHTTPErrorCode(WT_ERROR_2))));
  eventBase_.loop();

  ASSERT_TRUE(read.isReady());
  auto result = std::move(read).getTry();
  ASSERT_TRUE(result.hasException());
  auto* ex = result.exception().get_exception<WebTransport::Exception>();
  ASSERT_NE(ex, nullptr);
  EXPECT_EQ(ex->error, WT_ERROR_2);
}

TEST_F(H3WtSessionTest, RejectIngressStreamsAfterCloseSession) {
  constexpr uint64_t kClientBidiId = 4;
  constexpr uint64_t kClientUniId = 2;

  expectedWtHandlerErr_ = 0;
  session_->onCloseSession({.err = 0, .msg = "peer close"});

  EXPECT_FALSE(session_->acquireIngressStream(kClientBidiId));
  EXPECT_FALSE(session_->acquireIngressStream(kClientUniId));
}

TEST_F(H3WtSessionTest, SendDatagram) {
  // connectStreamId=0 => quarterStreamId=0 => varint = 0x00
  auto payload = folly::IOBuf::copyBuffer("dgram");
  auto res = session_->sendDatagram(std::move(payload));
  EXPECT_TRUE(res.hasValue());

  ASSERT_EQ(socketDriver_.outDatagrams_.size(), 1);
  auto buf = socketDriver_.outDatagrams_[0].move();
  ASSERT_NE(buf, nullptr);

  // expect: 1 byte varint(0) + 5 bytes "dgram" = 6 bytes total
  EXPECT_EQ(buf->computeChainDataLength(), 6);
  folly::io::Cursor cursor(buf.get());
  EXPECT_EQ(cursor.readBE<uint8_t>(), 0x00); // quarter stream id = 0
  auto remaining = cursor.readFixedString(5);
  EXPECT_EQ(remaining, "dgram");
}

TEST_F(H3WtSessionTest, SendDatagramLargeConnectStreamId) {
  // connectStreamId=256 => quarterStreamId=64 => 2-byte varint
  auto handler = std::make_unique<StrictMock<MockWebTransportHandler>>();
  EXPECT_CALL(*handler, onSessionEnd(folly::Optional<uint32_t>{folly::none}));
  auto session =
      std::make_shared<H3WtSession>(socketDriver_.getSocket(),
                                    std::move(handler),
                                    detail::WtStreamManager::WtConfig{},
                                    /*connectStreamId=*/256,
                                    connectStreamCb_);
  auto payload = folly::IOBuf::copyBuffer("hi");
  auto res = session->sendDatagram(std::move(payload));
  EXPECT_TRUE(res.hasValue());

  ASSERT_EQ(socketDriver_.outDatagrams_.size(), 1);
  auto buf = socketDriver_.outDatagrams_[0].move();
  ASSERT_NE(buf, nullptr);

  // expect: 2 byte varint(64) + 2 bytes "hi" = 4 bytes total
  EXPECT_EQ(buf->computeChainDataLength(), 4);
  folly::io::Cursor cursor(buf.get());
  EXPECT_EQ(cursor.readBE<uint8_t>(), 0x40); // 2-byte varint prefix
  EXPECT_EQ(cursor.readBE<uint8_t>(), 0x40); // value = 64
  auto remaining = cursor.readFixedString(2);
  EXPECT_EQ(remaining, "hi");

  session->closeSession(folly::none);
}

class QuicWtSessionReadCallbackTest : public Test {
 protected:
  class Transport final : public quic::TestQuicTransport {
   public:
    Transport(std::shared_ptr<quic::QuicEventBase> eventBase,
              std::unique_ptr<quic::QuicAsyncUDPSocket> socket)
        : quic::QuicTransportBaseLite(eventBase, std::move(socket)),
          quic::TestQuicTransport(
              std::move(eventBase), nullptr, nullptr, nullptr) {
    }
    using quic::TestQuicTransport::invokeReadDataAndCallbacks;

    bool hasReadCallback(quic::StreamId streamId) const {
      auto callback = readCallbacks_.find(streamId);
      return callback != readCallbacks_.end() && callback->second.readCb;
    }
  };

  void SetUp() override {
    auto quicEventBase =
        std::make_shared<quic::FollyQuicEventBase>(&eventBase_);
    transport_ = std::make_shared<Transport>(
        quicEventBase,
        std::make_unique<NiceMock<quic::test::MockAsyncUDPSocket>>(
            quicEventBase));
    auto& connection = transport_->getConnectionState();
    connection.flowControlState.peerAdvertisedInitialMaxStreamOffsetBidiLocal =
        quic::kDefaultStreamFlowControlWindow;
    connection.flowControlState.peerAdvertisedInitialMaxStreamOffsetUni =
        quic::kDefaultStreamFlowControlWindow;
    connection.flowControlState.peerAdvertisedMaxOffset =
        quic::kDefaultConnectionFlowControlWindow;
    ASSERT_FALSE(connection.streamManager->setMaxLocalBidirectionalStreams(1)
                     .hasError());
    ASSERT_FALSE(connection.streamManager->setMaxLocalUnidirectionalStreams(1)
                     .hasError());
    EXPECT_CALL(handler_, onSessionEnd(folly::Optional<uint32_t>{folly::none}));
    session_ = std::make_unique<QuicWtSession>(transport_, &handler_);
  }

  void TearDown() override {
    auto session = std::move(session_);
    session.reset();
    transport_->closeNow(std::nullopt);
  }

  void destroyDuringByteCancellation(bool readEOF) {
    auto bidi = session_->createBidiStream();
    ASSERT_TRUE(bidi.hasValue());
    const auto readId = bidi->readHandle->getID();
    ASSERT_TRUE(transport_->hasReadCallback(readId));
    if (readEOF) {
      auto read = bidi->readHandle->readStreamData();
      ASSERT_FALSE(read.isReady());
      ASSERT_TRUE(bidi->writeHandle->writeStreamData(nullptr, true, nullptr)
                      .hasValue());
      auto* stream =
          transport_->getConnectionState().streamManager->getStreamIfExists(
              readId);
      ASSERT_NE(stream, nullptr);
      quic::ReadStreamFrame frame(readId, 0, true);
      frame.data = folly::IOBuf::create(0);
      ASSERT_FALSE(
          quic::receiveReadStreamFrameSMHandler(*stream, std::move(frame))
              .hasError());
      transport_->invokeReadDataAndCallbacks(true);
      ASSERT_TRUE(read.isReady());
      EXPECT_TRUE(read.value().fin);
      ASSERT_TRUE(session_->readStreamData(readId).hasError());
      ASSERT_TRUE(
          transport_->getConnectionState().streamManager->streamExists(readId));
    }

    auto written = session_->createUniStream();
    ASSERT_TRUE(written.hasValue());
    const auto writtenId = written.value()->getID();
    EXPECT_CALL(delivery_, onByteEventCanceled(writtenId, _))
        .WillOnce([this, readId](auto, auto) {
          EXPECT_EQ(transport_->closeState(), quic::CloseState::CLOSED);
          session_.reset();
          EXPECT_FALSE(transport_->hasReadCallback(readId));
        });
    ASSERT_TRUE(written.value()
                    ->writeStreamData(
                        folly::IOBuf::copyBuffer("data"), false, &delivery_)
                    .hasValue());
    ASSERT_EQ(transport_->getNumByteEventCallbacksForStream(writtenId), 1);

    transport_->closeNow(
        quic::QuicError(quic::LocalErrorCode::CONNECTION_CLOSED));
    EXPECT_FALSE(session_);
  }

  folly::EventBase eventBase_;
  std::shared_ptr<Transport> transport_;
  StrictMock<MockWebTransportHandler> handler_;
  StrictMock<MockDeliveryCallback> delivery_;
  std::unique_ptr<QuicWtSession> session_;
};

TEST_F(QuicWtSessionReadCallbackTest, DestroyDuringByteCancellation) {
  destroyDuringByteCancellation(false);
}

TEST_F(QuicWtSessionReadCallbackTest,
       ReadEOFBeforeDestroyDuringByteCancellation) {
  destroyDuringByteCancellation(true);
}

namespace {
using WtConfig = detail::WtStreamManager::WtConfig;

// what getH3WtConfig builds when the peer sends no WebTransport limits, as a
// draft-02 browser does
WtConfig noPeerLimits() {
  WtConfig config;
  config.peerMaxStreamsBidi = config.peerMaxStreamsUni =
      config.peerMaxConnData = 0;
  return config;
}

WtConfig noSelfLimits() {
  WtConfig config;
  config.selfMaxStreamsBidi = config.selfMaxStreamsUni =
      config.selfMaxConnData = 0;
  return config;
}
} // namespace

// draft-ietf-webtrans-http3-17 §5.1: unless each side sends a WebTransport
// limit, an H3WtSession leaves flow control to QUIC.
class H3WtSessionFlowControlTest : public Test {
 protected:
  void makeSession(WtConfig config) {
    session_ = std::make_shared<H3WtSession>(
        socketDriver_.getSocket(),
        std::make_unique<NiceMock<MockWebTransportHandler>>(),
        config,
        /*connectStreamId=*/0,
        connectStreamCb_);
    socketDriver_.setMaxUniStreams(100);
    socketDriver_.setMaxBidiStreams(100);
  }

  void TearDown() override {
    session_->closeSession(folly::none);
    socketDriver_.closeImpl({});
  }

  void expectOnlyQuicLimits() {
    // more streams each way than any limit either side sent
    for (uint64_t i = 0; i < 20; ++i) {
      ASSERT_TRUE(session_->createUniStream().hasValue());
      ASSERT_TRUE(session_->createBidiStream().hasValue());
      ASSERT_TRUE(session_->acquireIngressStream(/*client uni=*/4 * i + 2));
    }
    // a lower limit from the peer is ignored, and no limit goes back to it
    session_->onMaxStreams(detail::WtStreamManager::MaxStreamsUni{1});
    EXPECT_TRUE(session_->createUniStream().hasValue());
    EXPECT_TRUE(connectStreamCb_.events.empty());
  }

  folly::EventBase eventBase_;
  MockQuicSocketDriver socketDriver_{
      &eventBase_,
      nullptr,
      nullptr,
      MockQuicSocketDriver::TransportEnum::SERVER,
      "alpn1"};
  std::shared_ptr<H3WtSession> session_;

  struct H3ConnectCb : public proxygen::H3ConnectStreamCallback {
    H3ConnectCb() : H3ConnectStreamCallback(writeBuf) {
    }
    void onEvent(detail::WtStreamManager::Event&& ev) noexcept override {
      events.push_back(std::move(ev));
    }
    folly::IOBufQueue writeBuf;
    std::vector<detail::WtStreamManager::Event> events;
  } connectStreamCb_;
};

TEST_F(H3WtSessionFlowControlTest, NoPeerLimitsLeavesOnlyQuicLimits) {
  makeSession(noPeerLimits());
  expectOnlyQuicLimits();
}

TEST_F(H3WtSessionFlowControlTest, NoSelfLimitsLeavesOnlyQuicLimits) {
  makeSession(noSelfLimits());
  expectOnlyQuicLimits();
}

TEST_F(H3WtSessionFlowControlTest, LimitsFromBothSidesAreKept) {
  WtConfig config;
  config.peerMaxStreamsUni = 2;
  config.peerMaxStreamsBidi = 0;
  makeSession(config);
  EXPECT_TRUE(session_->createUniStream().hasValue());
  EXPECT_TRUE(session_->createUniStream().hasValue());
  EXPECT_TRUE(session_->createUniStream().hasError());
  EXPECT_TRUE(session_->createBidiStream().hasError());
}
