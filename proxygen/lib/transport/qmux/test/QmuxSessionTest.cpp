/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * This source code is licensed under the BSD-style license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include <proxygen/lib/transport/qmux/QmuxSession.h>

#include <deque>
#include <folly/io/IOBufQueue.h>
#include <folly/io/async/EventBase.h>
#include <folly/portability/GTest.h>
#include <proxygen/lib/http/codec/webtransport/WebTransportFramer.h>
#include <proxygen/lib/http/coro/transport/test/TestCoroTransport.h>
#include <proxygen/lib/http/webtransport/WebTransport.h>
#include <proxygen/lib/transport/qmux/FollyQmuxTransport.h>
#include <proxygen/lib/transport/qmux/QmuxCodec.h>
#include <proxygen/lib/transport/qmux/QmuxFramer.h>
#include <quic/common/events/QuicFollyExecutorImpl.h>
#include <stdexcept>

using namespace proxygen;
using namespace proxygen::qmux;
using proxygen::coro::test::TestCoroTransport;
using DeliveryResult = QmuxTransport::DeliveryResult;

namespace {

//////// Wire-bytes parser (decodes what the session wrote) ////////
//
// A self-contained QmuxCodec + Callback that captures every dispatched event
// into vectors, so tests can inspect what the session emitted on the wire.

struct StubSm {
  struct EgressCb : detail::WtStreamManager::EgressCallback {
    void eventsAvailable() noexcept override {
    }
  };
  struct IngressCb : detail::WtStreamManager::IngressCallback {
    void onNewPeerStream(uint64_t) noexcept override {
    }
  };
  struct StubSession : detail::WtSessionBase {
    using WtSessionBase::WtSessionBase;
    [[nodiscard]] const folly::SocketAddress& getLocalAddress() const override {
      return addr;
    }
    [[nodiscard]] const folly::SocketAddress& getPeerAddress() const override {
      return addr;
    }
    folly::SocketAddress addr;
  };
  EgressCb egressCb;
  IngressCb ingressCb;
  quic::HTTPPriorityQueue pq;
  // The peer parser tracks its own offsets so the OffsetValidator returns the
  // bytes-already-received per stream.
  std::unordered_map<uint64_t, uint64_t> rxOffsets;
  detail::WtStreamManager sm{
      detail::WtDir::Client, {}, egressCb, ingressCb, pq};
  StubSession session{nullptr, sm};
};

class WireCallback : public QmuxCodec::Callback {
 public:
  explicit WireCallback(StubSm& infra)
      : QmuxCodec::Callback(infra.sm, infra.session) {
  }

  void onStream(WTStreamCapsule c) noexcept override {
    streams.push_back(std::move(c));
  }
  void onResetStream(WTResetStreamCapsule c) noexcept override {
    resetStreams.push_back(std::move(c));
  }
  void onDatagram(DatagramCapsule c) noexcept override {
    datagrams.push_back(std::move(c));
  }
  void onConnectionClose(QxConnectionClose c) noexcept override {
    connectionCloses.push_back(std::move(c));
  }
  void onTransportParameters(QxTransportParams p) noexcept override {
    transportParams.push_back(std::move(p));
  }
  void onPing(QxPing p) noexcept override {
    pings.push_back(p);
  }
  void onPong(QxPing p) noexcept override {
    pongs.push_back(p);
  }
  void onConnectionError(QmuxErrorCode err) noexcept override {
    connectionErrors.push_back(err);
  }

  std::vector<WTStreamCapsule> streams;
  std::vector<WTResetStreamCapsule> resetStreams;
  std::vector<DatagramCapsule> datagrams;
  std::vector<QxConnectionClose> connectionCloses;
  std::vector<QxTransportParams> transportParams;
  std::vector<QxPing> pings;
  std::vector<QxPing> pongs;
  std::vector<QmuxErrorCode> connectionErrors;
};

class WireParser {
 public:
  WireParser()
      : cb(infra), codec(&cb, [this](uint64_t id, uint64_t off) {
          // Validator must accept contiguous offsets; track per-stream.
          return off == infra.rxOffsets[id];
        }) {
    codec.setMaxRecordSize(kDefaultMaxRecordSize);
  }

  void feed(std::unique_ptr<folly::IOBuf> bytes) {
    codec.onIngress(std::move(bytes));
    // Update tracked offsets so subsequent STREAM frames pass the validator.
    for (auto& s : cb.streams) {
      auto len =
          s.streamData ? s.streamData->computeChainDataLength() : uint64_t{0};
      infra.rxOffsets[s.streamId] += len;
    }
  }

  StubSm infra;
  WireCallback cb;
  QmuxCodec codec;
};

//////// Wire-bytes builders ////////

std::unique_ptr<folly::IOBuf> wrapInRecord(folly::IOBufQueue& frames) {
  folly::IOBufQueue out{folly::IOBufQueue::cacheChainLength()};
  writeRecord(out, frames.move());
  return out.move();
}

std::unique_ptr<folly::IOBuf> streamRecord(uint64_t streamId,
                                           const std::string& data,
                                           bool fin) {
  folly::IOBufQueue frames{folly::IOBufQueue::cacheChainLength()};
  writeWTStream(frames,
                WTStreamCapsule{.streamId = streamId,
                                .streamData = folly::IOBuf::copyBuffer(data),
                                .fin = fin},
                FrameProtocol::QMUX);
  return wrapInRecord(frames);
}

std::unique_ptr<folly::IOBuf> datagramRecord(const std::string& data) {
  folly::IOBufQueue frames{folly::IOBufQueue::cacheChainLength()};
  writeDatagram(
      frames,
      DatagramCapsule{.httpDatagramPayload = folly::IOBuf::copyBuffer(data)},
      FrameProtocol::QMUX);
  return wrapInRecord(frames);
}

std::unique_ptr<folly::IOBuf> pingRecord(uint64_t seq) {
  folly::IOBufQueue frames{folly::IOBufQueue::cacheChainLength()};
  writePing(frames, QxPing{.sequenceNumber = seq});
  return wrapInRecord(frames);
}

std::unique_ptr<folly::IOBuf> pongRecord(uint64_t seq) {
  folly::IOBufQueue frames{folly::IOBufQueue::cacheChainLength()};
  writePong(frames, QxPing{.sequenceNumber = seq});
  return wrapInRecord(frames);
}

std::unique_ptr<folly::IOBuf> pingRecords(uint64_t count) {
  folly::IOBufQueue out{folly::IOBufQueue::cacheChainLength()};
  for (uint64_t seq = 0; seq < count; ++seq) {
    folly::IOBufQueue frames{folly::IOBufQueue::cacheChainLength()};
    writePing(frames, QxPing{.sequenceNumber = seq});
    writeRecord(out, frames.move());
  }
  return out.move();
}

std::unique_ptr<folly::IOBuf> connectionCloseRecord(uint64_t err,
                                                    std::string reason) {
  folly::IOBufQueue frames{folly::IOBufQueue::cacheChainLength()};
  writeConnectionClose(frames,
                       QxConnectionClose{.errorCode = err,
                                         .frameType = 0,
                                         .isAppError = true,
                                         .reasonPhrase = std::move(reason)});
  return wrapInRecord(frames);
}

//////// Test handler ////////

class TestWtHandler : public WebTransportHandler {
 public:
  void onWebTransportSession(
      std::shared_ptr<WebTransport> wt) noexcept override {
    sessionStarts++;
    wtSession = std::move(wt);
  }
  void onNewUniStream(WebTransport::StreamReadHandle* rh) noexcept override {
    newUniStreamIds.push_back(rh->getID());
  }
  void onNewBidiStream(WebTransport::BidiStreamHandle bh) noexcept override {
    newBidiStreamIds.push_back(bh.writeHandle->getID());
  }
  void onDatagrams(
      std::vector<std::unique_ptr<folly::IOBuf>> dgs) noexcept override {
    for (auto& dg : dgs) {
      datagrams.push_back(
          dg ? dg->cloneCoalescedAsValue().moveToFbString().toStdString()
             : std::string{});
    }
  }
  void onSessionEnd(folly::Optional<uint32_t> err) noexcept override {
    sessionEndCount++;
    sessionEndError = err;
  }
  void onSessionDrain() noexcept override {
    sessionDrains++;
  }

  std::shared_ptr<WebTransport> wtSession;
  std::vector<uint64_t> newUniStreamIds;
  std::vector<uint64_t> newBidiStreamIds;
  std::vector<std::string> datagrams;
  int sessionStarts{0};
  int sessionEndCount{0};
  int sessionDrains{0};
  folly::Optional<uint32_t> sessionEndError;
};

//////// Test byte-event callback ////////

// Records the delivery / cancellation events the session fires so a test can
// assert the app's ByteEventCallback is driven correctly.
class RecordingByteEventCallback : public WebTransport::ByteEventCallback {
 public:
  void onByteEvent(quic::StreamId id, uint64_t offset) noexcept override {
    byteEvents.emplace_back(id, offset);
  }
  void onByteEventCanceled(quic::StreamId id,
                           uint64_t offset) noexcept override {
    canceledEvents.emplace_back(id, offset);
  }

  std::vector<std::pair<quic::StreamId, uint64_t>> byteEvents;
  std::vector<std::pair<quic::StreamId, uint64_t>> canceledEvents;
};

class ControlledDeliveryTransport : public QmuxTransport {
 public:
  explicit ControlledDeliveryTransport(std::unique_ptr<QmuxTransport> transport)
      : transport_(std::move(transport)) {
  }

  ~ControlledDeliveryTransport() override {
    completeDeliveries(DeliveryResult::Cancelled);
  }

  folly::coro::Task<size_t> read(folly::IOBufQueue& readBuf,
                                 size_t minReadSize,
                                 size_t newAllocationSize,
                                 std::chrono::milliseconds timeout) override {
    co_return co_await transport_->read(
        readBuf, minReadSize, newAllocationSize, timeout);
  }

  folly::coro::Task<folly::Unit> write(
      folly::IOBufQueue& writeBuf, std::chrono::milliseconds timeout) override {
    if (failWrites) {
      throw std::runtime_error("test transport write failed");
    }
    co_await transport_->write(writeBuf, timeout);
    co_return folly::unit;
  }

  folly::coro::Task<folly::Unit> write(folly::IOBufQueue& writeBuf,
                                       std::chrono::milliseconds timeout,
                                       DeliveryCallback callback) override {
    if (!supportsAcknowledgments) {
      auto result = co_await folly::coro::co_awaitTry(write(writeBuf, timeout));
      if (callback) {
        callback(DeliveryResult::Cancelled);
      }
      co_return std::move(result).value();
    }
    auto delivery = std::make_shared<PendingDelivery>(std::move(callback));
    if (delivery->callback) {
      deliveries_.push_back(delivery);
    }
    try {
      co_await write(writeBuf, timeout);
    } catch (...) {
      delivery->complete(DeliveryResult::Cancelled);
      throw;
    }
    co_return folly::unit;
  }

  void shutdownWrite() override {
    transport_->shutdownWrite();
  }

  [[nodiscard]] folly::SocketAddress getLocalAddress() const noexcept override {
    return transport_->getLocalAddress();
  }

  [[nodiscard]] folly::SocketAddress getPeerAddress() const noexcept override {
    return transport_->getPeerAddress();
  }

  [[nodiscard]] folly::AsyncTransport* getUnderlyingTransport()
      const noexcept override {
    return transport_->getUnderlyingTransport();
  }

  void completeDeliveries(DeliveryResult result) {
    auto deliveries = std::move(deliveries_);
    deliveries_.clear();
    for (auto& delivery : deliveries) {
      delivery->complete(result);
    }
  }

  void completeNextDelivery(DeliveryResult result) {
    if (!deliveries_.empty()) {
      auto delivery = std::move(deliveries_.front());
      deliveries_.pop_front();
      delivery->complete(result);
    }
  }

  bool supportsAcknowledgments{true};
  bool failWrites{false};

 private:
  struct PendingDelivery {
    explicit PendingDelivery(DeliveryCallback cb) : callback(std::move(cb)) {
    }

    void complete(DeliveryResult result) {
      if (auto cb = std::move(callback)) {
        cb(result);
      }
    }

    DeliveryCallback callback;
  };

  std::unique_ptr<QmuxTransport> transport_;
  std::deque<std::shared_ptr<PendingDelivery>> deliveries_;
};

class CloseOnDeliveryCallback : public RecordingByteEventCallback {
 public:
  explicit CloseOnDeliveryCallback(std::shared_ptr<QmuxSession> session)
      : session_(std::move(session)) {
  }

  void onByteEvent(quic::StreamId id, uint64_t offset) noexcept override {
    RecordingByteEventCallback::onByteEvent(id, offset);
    session_->closeSession();
  }

 private:
  std::shared_ptr<QmuxSession> session_;
};

//////// Fixture ////////

class QmuxSessionTest : public ::testing::Test {
 protected:
  void SetUp() override {
    state_ = std::make_unique<TestCoroTransport::State>();
    auto transport = std::make_unique<TestCoroTransport>(&evb_, state_.get());
    transport_ = transport.get();
    auto deliveryTransport = std::make_unique<ControlledDeliveryTransport>(
        std::make_unique<FollyQmuxTransport>(std::move(transport)));
    deliveryTransport_ = deliveryTransport.get();

    QxTransportParams selfParams;
    selfParams.initialMaxData = 1 << 20;
    selfParams.initialMaxStreamsBidi = kSelfMaxStreams;
    selfParams.initialMaxStreamsUni = kSelfMaxStreams;
    selfParams.initialMaxStreamDataBidiLocal = 1 << 16;
    selfParams.initialMaxStreamDataBidiRemote = 1 << 16;
    selfParams.initialMaxStreamDataUni = 1 << 16;

    // Stand in for the peer-side TPs that QmuxConnector would deliver in
    // production; the values pre-grant peer flow-control credit so the
    // session can open and accept streams immediately.
    QxTransportParams peerParams;
    peerParams.initialMaxData = 1 << 20;
    peerParams.initialMaxStreamsBidi = 5;
    peerParams.initialMaxStreamsUni = 5;
    peerParams.initialMaxStreamDataBidiRemote = 1 << 16;
    peerParams.initialMaxStreamDataUni = 1 << 16;

    WtStreamManager::WtConfig wtConfig{
        .selfMaxStreamsBidi = selfParams.initialMaxStreamsBidi,
        .selfMaxStreamsUni = selfParams.initialMaxStreamsUni,
        .selfMaxConnData = selfParams.initialMaxData,
        .selfMaxStreamDataBidiLocal = selfParams.initialMaxStreamDataBidiLocal,
        .selfMaxStreamDataBidiRemote =
            selfParams.initialMaxStreamDataBidiRemote,
        .selfMaxStreamDataUni = selfParams.initialMaxStreamDataUni,
        .peerMaxStreamsBidi = peerParams.initialMaxStreamsBidi,
        .peerMaxStreamsUni = peerParams.initialMaxStreamsUni,
        .peerMaxConnData = peerParams.initialMaxData,
        .peerMaxStreamDataBidiLocal = peerParams.initialMaxStreamDataBidiLocal,
        .peerMaxStreamDataBidiRemote =
            peerParams.initialMaxStreamDataBidiRemote,
        .peerMaxStreamDataUni = peerParams.initialMaxStreamDataUni};

    session_ = std::make_shared<QmuxSession>(executor_,
                                             WtDir::Server,
                                             selfParams,
                                             std::move(deliveryTransport),
                                             std::move(wtConfig),
                                             peerParams.maxRecordSize,
                                             /*effectiveMaxIdleTimeoutMs=*/0,
                                             /*initialIngress=*/nullptr,
                                             sessionConfig_);
    selfParams_ = selfParams;
    handler_ = std::make_unique<TestWtHandler>();
    session_->setHandler(handler_.get());
    session_->start(session_);
    // Drive the initial scheduling so both coroutines reach their first
    // suspension point (read loop parks on transport_->read; write loop parks
    // on the WtStreamManager event baton).
    drain();
  }

  void TearDown() override {
    // Drive a clean shutdown via EOF so the read coroutine exits naturally
    // (instead of relying on cancellation propagation through the baton wait).
    if (session_ && handler_->sessionEndCount == 0) {
      transport_->addReadEvent(nullptr, /*eof=*/true);
      drain();
    }
    session_.reset();
    drain();
  }

  // Drain the EventBase for a bounded budget. We schedule a wakeup timer and
  // call loopOnce() in a loop until the timer fires; this lets every chained
  // baton-signal -> runInLoop -> coroutine-resume run to completion without
  // either hanging (plain loopOnce blocks if nothing is pending) or missing
  // callbacks (EVLOOP_NONBLOCK can race with not-yet-queued runInLoop).
  void drain(int budgetMs = 50) {
    bool fired = false;
    evb_.runAfterDelay([&] { fired = true; }, budgetMs);
    while (!fired) {
      evb_.loopOnce();
    }
  }

  void feedFromPeer(std::unique_ptr<folly::IOBuf> bytes, bool eof = false) {
    transport_->addReadEvent(std::move(bytes), eof);
    drain();
  }

  // Drain everything the session has written so far and feed it to the wire
  // parser. Subsequent calls only see newly-written bytes.
  void parseWrites() {
    auto writes = std::move(state_->writeEvents);
    for (auto& w : writes) {
      auto chunk = w.move();
      if (chunk) {
        wire_.feed(std::move(chunk));
      }
    }
  }

  static constexpr uint64_t kSelfMaxStreams = 10;
  // For a Server session, peer-initiated bidi stream IDs are 0x00, 0x04, ...
  static constexpr uint64_t kPeerBidiId = 0x00;

  folly::EventBase evb_;
  std::shared_ptr<quic::QuicFollyExecutorImpl> executor_{
      std::make_shared<quic::QuicFollyExecutorImpl>(&evb_)};
  std::unique_ptr<TestCoroTransport::State> state_;
  TestCoroTransport* transport_{nullptr};
  ControlledDeliveryTransport* deliveryTransport_{nullptr};
  std::unique_ptr<TestWtHandler> handler_;
  std::shared_ptr<QmuxSession> session_;
  QxTransportParams selfParams_;
  QmuxSession::Config sessionConfig_;
  WireParser wire_;
};

class QmuxSessionLivenessTest : public QmuxSessionTest {
 protected:
  static constexpr std::chrono::milliseconds kPingAfter{200};
  static constexpr std::chrono::milliseconds kLivenessTimeout{400};
  static constexpr int kSlackMs = 150;

  void SetUp() override {
    sessionConfig_.livenessPingAfter = kPingAfter;
    sessionConfig_.livenessTimeout = kLivenessTimeout;
    QmuxSessionTest::SetUp();
  }

  void drainUntilPingDue() {
    drain(static_cast<int>(kPingAfter.count()) + kSlackMs);
  }

  std::vector<uint64_t> pingSequenceNumbers() const {
    std::vector<uint64_t> sequenceNumbers;
    sequenceNumbers.reserve(wire_.cb.pings.size());
    for (const auto& ping : wire_.cb.pings) {
      sequenceNumbers.push_back(ping.sequenceNumber);
    }
    return sequenceNumbers;
  }
};

} // namespace

//////// Tests ////////
//
// QmuxSession runs only the steady-state I/O loops; the QX_TRANSPORT_PARAMETERS
// handshake is QmuxConnector's job. Tests here construct the session with a
// pre-built WtConfig (as the connector would) and exercise post-handshake
// behavior.

// 1) Peer credit comes from the constructor's WtConfig — bidi streams open
//    immediately, no on-wire handshake required.
TEST_F(QmuxSessionTest, CreateBidiStream_UsesConstructorPeerCredit) {
  auto created = session_->createBidiStream();
  ASSERT_TRUE(created.hasValue());
  EXPECT_NE(created.value().writeHandle, nullptr);
  EXPECT_NE(created.value().readHandle, nullptr);
}

// 2) A STREAM frame on a new peer-initiated bidi ID surfaces to the handler.
TEST_F(QmuxSessionTest, OnNewPeerBidiStream_NotifiesHandler) {
  feedFromPeer(streamRecord(kPeerBidiId, "hello", /*fin=*/false));

  ASSERT_EQ(handler_->newBidiStreamIds.size(), 1);
  EXPECT_EQ(handler_->newBidiStreamIds[0], kPeerBidiId);
  EXPECT_TRUE(handler_->newUniStreamIds.empty());
}

// 3) onDatagram on the codec forwards directly to the handler.
TEST_F(QmuxSessionTest, OnDatagram_ForwardsToHandler) {
  feedFromPeer(datagramRecord("dg-payload"));

  ASSERT_EQ(handler_->datagrams.size(), 1);
  EXPECT_EQ(handler_->datagrams[0], "dg-payload");
}

// 4) An inbound QX_PING is answered with a QX_PING response (same seq).
TEST_F(QmuxSessionTest, OnPing_RespondsWithPong) {
  feedFromPeer(pingRecord(/*seq=*/42));
  parseWrites();

  ASSERT_EQ(wire_.cb.pongs.size(), 1);
  EXPECT_EQ(wire_.cb.pongs[0].sequenceNumber, 42);
  EXPECT_TRUE(wire_.cb.pings.empty());
}

TEST_F(QmuxSessionTest, ManyPings_SplitsPongsIntoPeerSizedRecords) {
  constexpr uint64_t kPingCount = 4'000;

  feedFromPeer(pingRecords(kPingCount));
  parseWrites();

  EXPECT_TRUE(wire_.cb.connectionErrors.empty());
  ASSERT_EQ(wire_.cb.pongs.size(), static_cast<size_t>(kPingCount));
  for (uint64_t seq = 0; seq < kPingCount; ++seq) {
    EXPECT_EQ(wire_.cb.pongs[seq].sequenceNumber, seq);
  }
}

TEST_F(QmuxSessionTest, PingsAtPendingPongLimitWhileWriteStalled_AllAnswered) {
  transport_->pauseWrites();
  feedFromPeer(pingRecord(/*seq=*/0));
  feedFromPeer(pingRecords(QmuxSession::kMaxPendingPongs));
  transport_->resumeWrites();
  drain();
  parseWrites();

  EXPECT_TRUE(wire_.cb.connectionCloses.empty());
  EXPECT_EQ(wire_.cb.pongs.size(), QmuxSession::kMaxPendingPongs + 1);
  EXPECT_EQ(handler_->sessionEndCount, 0);
}

TEST_F(QmuxSessionTest,
       PingsOverPendingPongLimitWhileWriteStalled_ClosesSession) {
  feedFromPeer(streamRecord(kPeerBidiId, "hello", /*fin=*/false));
  transport_->pauseWrites();
  feedFromPeer(pingRecord(/*seq=*/0));
  feedFromPeer(pingRecords(QmuxSession::kMaxPendingPongs + 2));
  transport_->resumeWrites();
  drain();
  parseWrites();

  EXPECT_EQ(wire_.cb.pongs.size(), 1);
  ASSERT_EQ(wire_.cb.connectionCloses.size(), 1);
  EXPECT_EQ(wire_.cb.connectionCloses[0].errorCode,
            static_cast<uint64_t>(QmuxErrorCode::PROTOCOL_VIOLATION));
  EXPECT_EQ(handler_->sessionEndCount, 1);
}

// 5) An inbound CONNECTION_CLOSE drives the session to onSessionEnd.
TEST_F(QmuxSessionTest, OnConnectionClose_FiresSessionEnd) {
  feedFromPeer(connectionCloseRecord(/*err=*/0x0, "bye"));
  drain();

  EXPECT_EQ(handler_->sessionEndCount, 1);
}

// 6) sendDatagram queues a payload that the writeLoop emits as a DATAGRAM
//    frame on the wire.
TEST_F(QmuxSessionTest, SendDatagram_AppearsOnWire) {
  auto res = session_->sendDatagram(folly::IOBuf::copyBuffer("ping-payload"));
  ASSERT_TRUE(res.hasValue());
  drain();
  parseWrites();

  ASSERT_EQ(wire_.cb.datagrams.size(), 1);
  auto& dg = wire_.cb.datagrams[0];
  ASSERT_NE(dg.httpDatagramPayload, nullptr);
  EXPECT_EQ(dg.httpDatagramPayload->cloneCoalescedAsValue()
                .moveToFbString()
                .toStdString(),
            "ping-payload");
}

// 6a) Two datagrams that each fit but together exceed max_record_size are
//     split across records instead of overflowing one.
TEST_F(QmuxSessionTest, TwoDatagrams_SplitAcrossRecords) {
  const std::string first(kDefaultMaxRecordSize * 2 / 3, 'a');
  const std::string second(kDefaultMaxRecordSize * 2 / 3, 'b');
  ASSERT_TRUE(
      session_->sendDatagram(folly::IOBuf::copyBuffer(first)).hasValue());
  ASSERT_TRUE(
      session_->sendDatagram(folly::IOBuf::copyBuffer(second)).hasValue());
  drain();
  parseWrites();

  EXPECT_TRUE(wire_.cb.connectionErrors.empty());
  ASSERT_EQ(wire_.cb.datagrams.size(), 2);
  EXPECT_EQ(wire_.cb.datagrams[0]
                .httpDatagramPayload->cloneCoalescedAsValue()
                .moveToFbString()
                .toStdString(),
            first);
  EXPECT_EQ(wire_.cb.datagrams[1]
                .httpDatagramPayload->cloneCoalescedAsValue()
                .moveToFbString()
                .toStdString(),
            second);
}

// 6b) A datagram too large for any record is rejected up front rather than
//     accepted and dropped by the writeLoop.
TEST_F(QmuxSessionTest, SendDatagram_ExceedsPeerMaxRecordSize_Rejected) {
  std::string payload(kDefaultMaxRecordSize, 'x');
  auto res = session_->sendDatagram(folly::IOBuf::copyBuffer(payload));
  ASSERT_TRUE(res.hasError());
  drain();
  parseWrites();

  EXPECT_TRUE(wire_.cb.datagrams.empty());
}

// 7) Large stream writes are split into peer-sized QMUX records.
TEST_F(QmuxSessionTest, LargeStreamWrite_SplitsIntoPeerSizedRecords) {
  auto created = session_->createBidiStream();
  ASSERT_TRUE(created.hasValue());

  const auto streamId = created.value().writeHandle->getID();
  std::string payload(kDefaultMaxRecordSize * 2, 'x');
  auto writeResult = created.value().writeHandle->writeStreamData(
      folly::IOBuf::copyBuffer(payload), /*fin=*/false, nullptr);
  ASSERT_TRUE(writeResult.hasValue());
  drain();

  ASSERT_EQ(state_->writeEvents.size(), 1);
  parseWrites();

  EXPECT_TRUE(wire_.cb.connectionErrors.empty());
  ASSERT_GT(wire_.cb.streams.size(), 1);

  std::string observed;
  for (const auto& stream : wire_.cb.streams) {
    if (stream.streamId != streamId || !stream.streamData) {
      continue;
    }
    observed.append(stream.streamData->cloneCoalescedAsValue()
                        .moveToFbString()
                        .toStdString());
  }
  EXPECT_EQ(observed, payload);
}

// 8) Local closeSession fires onSessionEnd exactly once (both loops finish).
//    We also signal EOF as a belt-and-suspenders guarantee that the read
//    coroutine exits regardless of cancellation-propagation timing.
TEST_F(QmuxSessionTest, CloseSession_FiresSessionEndOnce) {
  auto res = session_->closeSession(/*error=*/folly::Optional<uint32_t>{42});
  ASSERT_TRUE(res.hasValue());
  transport_->addReadEvent(nullptr, /*eof=*/true);
  drain();

  EXPECT_EQ(handler_->sessionEndCount, 1);
}

// 9) Bytes the connector forwarded as initialIngress are drained by the
//    readLoop on its first iteration, before any new transport reads.
TEST_F(QmuxSessionTest, InitialIngress_IsDrainedOnStartup) {
  auto state = std::make_unique<TestCoroTransport::State>();
  auto transport = std::make_unique<TestCoroTransport>(&evb_, state.get());
  auto* rawTransport = transport.get();

  WtStreamManager::WtConfig wtConfig{.selfMaxStreamsBidi = kSelfMaxStreams,
                                     .selfMaxStreamsUni = kSelfMaxStreams,
                                     .selfMaxConnData = 1 << 20,
                                     .selfMaxStreamDataBidiLocal = 1 << 16,
                                     .selfMaxStreamDataBidiRemote = 1 << 16,
                                     .selfMaxStreamDataUni = 1 << 16,
                                     .peerMaxStreamsBidi = 5,
                                     .peerMaxStreamsUni = 5,
                                     .peerMaxConnData = 1 << 20,
                                     .peerMaxStreamDataBidiLocal = 1 << 16,
                                     .peerMaxStreamDataBidiRemote = 1 << 16,
                                     .peerMaxStreamDataUni = 1 << 16};

  auto preroll = streamRecord(kPeerBidiId, "preroll", /*fin=*/false);

  auto session = std::make_shared<QmuxSession>(
      executor_,
      WtDir::Server,
      selfParams_,
      std::make_unique<FollyQmuxTransport>(std::move(transport)),
      std::move(wtConfig),
      kDefaultMaxRecordSize,
      /*effectiveMaxIdleTimeoutMs=*/0,
      std::move(preroll),
      QmuxSession::Config{});
  auto handler = std::make_unique<TestWtHandler>();
  session->setHandler(handler.get());
  session->start(session);
  drain();

  EXPECT_EQ(handler->newBidiStreamIds, std::vector<uint64_t>{kPeerBidiId});

  // Clean shutdown.
  rawTransport->addReadEvent(nullptr, /*eof=*/true);
  drain();
}

TEST_F(QmuxSessionTest, WriteWithByteEventCallback_WaitsForAcknowledgment) {
  auto created = session_->createBidiStream();
  ASSERT_TRUE(created.hasValue());
  const auto streamId = created.value().writeHandle->getID();

  RecordingByteEventCallback byteEventCb;
  const std::string payload = "byte-event-payload";
  auto writeResult = created.value().writeHandle->writeStreamData(
      folly::IOBuf::copyBuffer(payload), /*fin=*/false, &byteEventCb);
  ASSERT_TRUE(writeResult.hasValue());
  drain();
  EXPECT_TRUE(byteEventCb.byteEvents.empty());
  EXPECT_TRUE(byteEventCb.canceledEvents.empty());

  parseWrites();
  EXPECT_TRUE(wire_.cb.connectionErrors.empty());
  ASSERT_EQ(wire_.cb.streams.size(), 1);
  EXPECT_EQ(wire_.cb.streams[0].streamId, streamId);
  EXPECT_EQ(wire_.cb.streams[0]
                .streamData->cloneCoalescedAsValue()
                .moveToFbString()
                .toStdString(),
            payload);

  deliveryTransport_->completeDeliveries(DeliveryResult::Acknowledged);
  drain();

  ASSERT_EQ(byteEventCb.byteEvents.size(), 1);
  EXPECT_EQ(byteEventCb.byteEvents[0].first, streamId);
  EXPECT_EQ(byteEventCb.byteEvents[0].second, payload.size() - 1);
  EXPECT_TRUE(byteEventCb.canceledEvents.empty());
}

TEST_F(QmuxSessionTest, AcknowledgmentDuringWrite_WaitsForWriteCompletion) {
  auto created = session_->createBidiStream();
  ASSERT_TRUE(created.hasValue());
  RecordingByteEventCallback byteEventCb;
  transport_->pauseWrites();
  ASSERT_TRUE(created.value()
                  .writeHandle
                  ->writeStreamData(
                      folly::IOBuf::copyBuffer("error"), false, &byteEventCb)
                  .hasValue());
  drain();
  ASSERT_EQ(state_->writeEvents.size(), 1);
  EXPECT_TRUE(byteEventCb.byteEvents.empty());

  deliveryTransport_->completeDeliveries(DeliveryResult::Acknowledged);
  drain();
  EXPECT_TRUE(byteEventCb.byteEvents.empty());
  EXPECT_TRUE(byteEventCb.canceledEvents.empty());

  transport_->resumeWrites();
  drain();
  ASSERT_EQ(byteEventCb.byteEvents.size(), 1);
  EXPECT_EQ(byteEventCb.byteEvents[0].second, 4);
  EXPECT_TRUE(byteEventCb.canceledEvents.empty());
}

TEST_F(QmuxSessionTest, DeliveryCancellation_CancelsWrittenByteEventOnce) {
  auto created = session_->createBidiStream();
  ASSERT_TRUE(created.hasValue());
  const auto streamId = created.value().writeHandle->getID();
  RecordingByteEventCallback byteEventCb;
  ASSERT_TRUE(created.value()
                  .writeHandle
                  ->writeStreamData(
                      folly::IOBuf::copyBuffer("error"), false, &byteEventCb)
                  .hasValue());
  drain();

  deliveryTransport_->completeDeliveries(DeliveryResult::Cancelled);
  deliveryTransport_->completeDeliveries(DeliveryResult::Acknowledged);
  drain();

  EXPECT_TRUE(byteEventCb.byteEvents.empty());
  ASSERT_EQ(byteEventCb.canceledEvents.size(), 1);
  EXPECT_EQ(byteEventCb.canceledEvents[0].first, streamId);
  EXPECT_EQ(byteEventCb.canceledEvents[0].second, 4);
}

TEST_F(QmuxSessionTest, WriteFailure_CancelsDequeuedByteEventOnce) {
  auto created = session_->createBidiStream();
  ASSERT_TRUE(created.hasValue());
  const auto streamId = created.value().writeHandle->getID();
  RecordingByteEventCallback byteEventCb;
  deliveryTransport_->failWrites = true;
  ASSERT_TRUE(created.value()
                  .writeHandle
                  ->writeStreamData(
                      folly::IOBuf::copyBuffer("error"), false, &byteEventCb)
                  .hasValue());
  drain();
  deliveryTransport_->completeDeliveries(DeliveryResult::Acknowledged);

  EXPECT_TRUE(state_->writeEvents.empty());
  EXPECT_TRUE(byteEventCb.byteEvents.empty());
  ASSERT_EQ(byteEventCb.canceledEvents.size(), 1);
  EXPECT_EQ(byteEventCb.canceledEvents[0].first, streamId);
  EXPECT_EQ(byteEventCb.canceledEvents[0].second, 4);
}

TEST_F(QmuxSessionTest, CloseSession_CancelsWrittenByteEventBeforeLateAck) {
  auto created = session_->createBidiStream();
  ASSERT_TRUE(created.hasValue());
  const auto streamId = created.value().writeHandle->getID();
  RecordingByteEventCallback byteEventCb;
  ASSERT_TRUE(created.value()
                  .writeHandle
                  ->writeStreamData(
                      folly::IOBuf::copyBuffer("error"), false, &byteEventCb)
                  .hasValue());
  drain();
  ASSERT_EQ(state_->writeEvents.size(), 1);
  EXPECT_TRUE(byteEventCb.byteEvents.empty());
  EXPECT_TRUE(byteEventCb.canceledEvents.empty());

  ASSERT_TRUE(session_->closeSession().hasValue());
  deliveryTransport_->completeDeliveries(DeliveryResult::Acknowledged);
  drain();

  EXPECT_TRUE(byteEventCb.byteEvents.empty());
  ASSERT_EQ(byteEventCb.canceledEvents.size(), 1);
  EXPECT_EQ(byteEventCb.canceledEvents[0].first, streamId);
  EXPECT_EQ(byteEventCb.canceledEvents[0].second, 4);
}

TEST_F(QmuxSessionTest, ResetStream_CancelsWrittenByteEventBeforeLateAck) {
  auto created = session_->createBidiStream();
  ASSERT_TRUE(created.hasValue());
  const auto streamId = created.value().writeHandle->getID();
  RecordingByteEventCallback byteEventCb;
  ASSERT_TRUE(created.value()
                  .writeHandle
                  ->writeStreamData(
                      folly::IOBuf::copyBuffer("error"), false, &byteEventCb)
                  .hasValue());
  drain();

  ASSERT_TRUE(created.value().writeHandle->resetStream(42).hasValue());
  deliveryTransport_->completeDeliveries(DeliveryResult::Acknowledged);
  drain();

  EXPECT_TRUE(byteEventCb.byteEvents.empty());
  ASSERT_EQ(byteEventCb.canceledEvents.size(), 1);
  EXPECT_EQ(byteEventCb.canceledEvents[0].first, streamId);
  EXPECT_EQ(byteEventCb.canceledEvents[0].second, 4);
}

TEST_F(QmuxSessionTest, DeliveryCallbackClosesSession_CancelsRemainingEvents) {
  auto first = session_->createBidiStream();
  auto second = session_->createBidiStream();
  ASSERT_TRUE(first.hasValue());
  ASSERT_TRUE(second.hasValue());
  CloseOnDeliveryCallback firstCallback(session_);
  CloseOnDeliveryCallback secondCallback(session_);
  ASSERT_TRUE(first.value()
                  .writeHandle
                  ->writeStreamData(
                      folly::IOBuf::copyBuffer("first"), false, &firstCallback)
                  .hasValue());
  ASSERT_TRUE(second.value()
                  .writeHandle
                  ->writeStreamData(folly::IOBuf::copyBuffer("second"),
                                    false,
                                    &secondCallback)
                  .hasValue());
  drain();
  ASSERT_EQ(state_->writeEvents.size(), 1);

  deliveryTransport_->completeDeliveries(DeliveryResult::Acknowledged);
  drain();

  EXPECT_EQ(firstCallback.byteEvents.size() + secondCallback.byteEvents.size(),
            1);
  EXPECT_EQ(firstCallback.canceledEvents.size() +
                secondCallback.canceledEvents.size(),
            1);
}

TEST_F(QmuxSessionTest,
       UnsupportedAcknowledgments_CancelsAfterWriteCompletion) {
  auto created = session_->createBidiStream();
  ASSERT_TRUE(created.hasValue());
  RecordingByteEventCallback byteEventCb;
  deliveryTransport_->supportsAcknowledgments = false;
  transport_->pauseWrites();
  ASSERT_TRUE(created.value()
                  .writeHandle
                  ->writeStreamData(
                      folly::IOBuf::copyBuffer("error"), false, &byteEventCb)
                  .hasValue());
  drain();
  ASSERT_EQ(state_->writeEvents.size(), 1);
  EXPECT_TRUE(byteEventCb.byteEvents.empty());
  EXPECT_TRUE(byteEventCb.canceledEvents.empty());

  transport_->resumeWrites();
  drain();
  EXPECT_TRUE(byteEventCb.byteEvents.empty());
  ASSERT_EQ(byteEventCb.canceledEvents.size(), 1);
  EXPECT_EQ(byteEventCb.canceledEvents[0].second, 4);
}

TEST_F(QmuxSessionTest,
       SeparateTransportWrites_WaitForTheirOwnAcknowledgments) {
  auto created = session_->createBidiStream();
  ASSERT_TRUE(created.hasValue());
  const auto streamId = created.value().writeHandle->getID();
  RecordingByteEventCallback firstCallback;
  RecordingByteEventCallback secondCallback;
  ASSERT_TRUE(created.value()
                  .writeHandle
                  ->writeStreamData(
                      folly::IOBuf::copyBuffer("first"), false, &firstCallback)
                  .hasValue());
  drain();
  ASSERT_TRUE(created.value()
                  .writeHandle
                  ->writeStreamData(folly::IOBuf::copyBuffer("second"),
                                    false,
                                    &secondCallback)
                  .hasValue());
  drain();
  ASSERT_EQ(state_->writeEvents.size(), 2);

  deliveryTransport_->completeNextDelivery(DeliveryResult::Acknowledged);
  drain();
  ASSERT_EQ(firstCallback.byteEvents.size(), 1);
  EXPECT_EQ(firstCallback.byteEvents[0].first, streamId);
  EXPECT_EQ(firstCallback.byteEvents[0].second, 4);
  EXPECT_TRUE(secondCallback.byteEvents.empty());

  deliveryTransport_->completeNextDelivery(DeliveryResult::Acknowledged);
  drain();
  ASSERT_EQ(secondCallback.byteEvents.size(), 1);
  EXPECT_EQ(secondCallback.byteEvents[0].first, streamId);
  EXPECT_EQ(secondCallback.byteEvents[0].second, 10);
  EXPECT_TRUE(firstCallback.canceledEvents.empty());
  EXPECT_TRUE(secondCallback.canceledEvents.empty());
}

TEST_F(QmuxSessionTest, FinWithByteEventCallback_WaitsForAcknowledgment) {
  auto created = session_->createBidiStream();
  ASSERT_TRUE(created.hasValue());
  const auto streamId = created.value().writeHandle->getID();
  RecordingByteEventCallback byteEventCb;
  ASSERT_TRUE(created.value()
                  .writeHandle
                  ->writeStreamData(
                      folly::IOBuf::copyBuffer("tail"), true, &byteEventCb)
                  .hasValue());
  drain();
  EXPECT_TRUE(byteEventCb.byteEvents.empty());
  EXPECT_TRUE(byteEventCb.canceledEvents.empty());
  parseWrites();
  ASSERT_EQ(wire_.cb.streams.size(), 1);
  EXPECT_TRUE(wire_.cb.streams[0].fin);

  deliveryTransport_->completeDeliveries(DeliveryResult::Acknowledged);
  drain();
  ASSERT_EQ(byteEventCb.byteEvents.size(), 1);
  EXPECT_EQ(byteEventCb.byteEvents[0].first, streamId);
  EXPECT_EQ(byteEventCb.byteEvents[0].second, 3);
  EXPECT_TRUE(byteEventCb.canceledEvents.empty());
}

// 11) Closing the session cancels the delivery callback of any write still
//     queued behind flow control: shutdown() -> WriteHandle::cancel() ->
//     WtBufferedStreamData::clear() fires onByteEventCanceled (not onByteEvent)
//     so the app's byte-event registration is released rather than leaked.
TEST_F(QmuxSessionTest, CloseSession_CancelsQueuedByteEvent) {
  auto created = session_->createBidiStream();
  ASSERT_TRUE(created.hasValue());
  const auto streamId = created.value().writeHandle->getID();

  RecordingByteEventCallback byteEventCb;
  // peerMaxStreamDataBidiRemote is 1<<16; write past it so the tail stays
  // queued behind stream flow control and the write never fully completes.
  const std::string payload((1 << 16) + 5000, 'x');
  auto writeResult = created.value().writeHandle->writeStreamData(
      folly::IOBuf::copyBuffer(payload), /*fin=*/false, &byteEventCb);
  ASSERT_TRUE(writeResult.hasValue());
  drain();

  // The write is incomplete (blocked), so no delivery event has fired yet.
  EXPECT_TRUE(byteEventCb.byteEvents.empty());
  EXPECT_TRUE(byteEventCb.canceledEvents.empty());

  // Closing the session must cancel the still-queued byte event.
  auto res = session_->closeSession(/*error=*/folly::Optional<uint32_t>{42});
  ASSERT_TRUE(res.hasValue());
  transport_->addReadEvent(nullptr, /*eof=*/true);
  drain();

  EXPECT_TRUE(byteEventCb.byteEvents.empty());
  ASSERT_EQ(byteEventCb.canceledEvents.size(), 1);
  EXPECT_EQ(byteEventCb.canceledEvents[0].first, streamId);
  EXPECT_EQ(byteEventCb.canceledEvents[0].second, payload.size() - 1);
}

// 12) A RESET_STREAM written after part of the stream went out carries the
//     bytes already written in STREAM frames as its Final Size (RFC 9000
//     section 19.4). Bytes still buffered when the reset is queued are dropped:
//     they do not count and never reach the wire.
TEST_F(QmuxSessionTest, ResetStream_AfterSentBytes_CarriesFinalSize) {
  auto created = session_->createBidiStream();
  ASSERT_TRUE(created.hasValue());
  auto* writeHandle = created.value().writeHandle;
  const auto streamId = writeHandle->getID();

  const std::string sent = "hello world";
  ASSERT_TRUE(writeHandle
                  ->writeStreamData(
                      folly::IOBuf::copyBuffer(sent), /*fin=*/false, nullptr)
                  .hasValue());
  drain();
  // Buffered behind the bytes already written, and not written before the
  // reset.
  ASSERT_TRUE(writeHandle
                  ->writeStreamData(
                      folly::IOBuf::copyBuffer("extra"), /*fin=*/false, nullptr)
                  .hasValue());
  // The write handle may be gone once the reset returns.
  ASSERT_TRUE(writeHandle->resetStream(/*error=*/1).hasValue());
  drain();
  parseWrites();

  EXPECT_TRUE(wire_.cb.connectionErrors.empty());
  ASSERT_EQ(wire_.cb.resetStreams.size(), 1);
  const auto& reset = wire_.cb.resetStreams[0];
  EXPECT_EQ(reset.streamId, streamId);
  EXPECT_EQ(reset.appProtocolErrorCode, uint32_t{1});
  // The codec stores RESET_STREAM's third field in reliableSize. Under QMUX
  // that field is the stream's Final Size: the bytes already sent.
  EXPECT_EQ(reset.reliableSize, uint64_t{sent.size()});

  std::string observed;
  for (const auto& stream : wire_.cb.streams) {
    if (stream.streamId != streamId || !stream.streamData) {
      continue;
    }
    observed.append(stream.streamData->cloneCoalescedAsValue()
                        .moveToFbString()
                        .toStdString());
  }
  EXPECT_EQ(observed, sent);
}

// 13) A peer's RESET_STREAM carries the stream's Final Size, not a reliable
//     size, so it applies at once: bytes the application has not read yet are
//     not delivered after it.
TEST_F(QmuxSessionTest, PeerResetStream_AppliesAtOnce) {
  feedFromPeer(streamRecord(kPeerBidiId, "hello world", /*fin=*/false));
  ASSERT_EQ(handler_->newBidiStreamIds, std::vector<uint64_t>{kPeerBidiId});

  folly::IOBufQueue frames{folly::IOBufQueue::cacheChainLength()};
  // The Final Size is the 11 bytes the peer sent.
  writeWTResetStream(frames,
                     WTResetStreamCapsule{.streamId = kPeerBidiId,
                                          .appProtocolErrorCode = 1,
                                          .reliableSize = 11},
                     FrameProtocol::QMUX);
  feedFromPeer(wrapInRecord(frames));

  auto read = session_->readStreamData(kPeerBidiId);
  if (read.hasError()) {
    // The reset ended the stream, so it has no read handle left.
    return;
  }
  auto& future = read.value();
  ASSERT_TRUE(future.isReady())
      << "the read neither failed nor resolved after the reset";
  if (future.hasValue()) {
    const auto& data = future.value().data;
    FAIL() << "the read delivered \""
           << (data ? data->to<std::string>() : std::string{})
           << "\" after a reset whose final size is every byte sent";
  }
  EXPECT_TRUE(future.hasException());
}

TEST_F(QmuxSessionTest, IdleTimer_NotArmedWhenEffectiveTimeoutZero) {
  EXPECT_FALSE(session_->isIdleTimeoutScheduled());
}

TEST_F(QmuxSessionTest, IdleTimer_ArmedWhenEffectiveTimeoutNonzero) {
  auto state = std::make_unique<TestCoroTransport::State>();
  auto transport = std::make_unique<TestCoroTransport>(&evb_, state.get());
  auto* rawTransport = transport.get();

  WtStreamManager::WtConfig wtConfig{.selfMaxStreamsBidi = kSelfMaxStreams,
                                     .selfMaxStreamsUni = kSelfMaxStreams,
                                     .selfMaxConnData = 1 << 20,
                                     .selfMaxStreamDataBidiLocal = 1 << 16,
                                     .selfMaxStreamDataBidiRemote = 1 << 16,
                                     .selfMaxStreamDataUni = 1 << 16,
                                     .peerMaxStreamsBidi = 5,
                                     .peerMaxStreamsUni = 5,
                                     .peerMaxConnData = 1 << 20,
                                     .peerMaxStreamDataBidiLocal = 1 << 16,
                                     .peerMaxStreamDataBidiRemote = 1 << 16,
                                     .peerMaxStreamDataUni = 1 << 16};

  auto session = std::make_shared<QmuxSession>(
      executor_,
      WtDir::Server,
      selfParams_,
      std::make_unique<FollyQmuxTransport>(std::move(transport)),
      std::move(wtConfig),
      kDefaultMaxRecordSize,
      /*effectiveMaxIdleTimeoutMs=*/30'000,
      /*initialIngress=*/nullptr,
      QmuxSession::Config{});
  auto handler = std::make_unique<TestWtHandler>();
  session->setHandler(handler.get());
  session->start(session);
  drain();

  EXPECT_TRUE(session->isIdleTimeoutScheduled());

  // Clean shutdown.
  rawTransport->addReadEvent(nullptr, /*eof=*/true);
  drain();
}

TEST_F(QmuxSessionTest, Liveness_OffSendsNoPings) {
  drain(500);
  parseWrites();

  EXPECT_TRUE(wire_.cb.pings.empty());
  EXPECT_EQ(handler_->sessionEndCount, 0);
}

TEST_F(QmuxSessionLivenessTest, Liveness_PingFollowsReceiveSilence) {
  feedFromPeer(datagramRecord("data"));
  parseWrites();
  EXPECT_TRUE(wire_.cb.pings.empty());

  drainUntilPingDue();
  parseWrites();

  EXPECT_EQ(pingSequenceNumbers(), std::vector<uint64_t>{0});
  EXPECT_EQ(handler_->sessionEndCount, 0);
}

TEST_F(QmuxSessionLivenessTest, Liveness_SilentPeerClosesAtTheDeadline) {
  drainUntilPingDue();
  parseWrites();
  ASSERT_EQ(pingSequenceNumbers(), std::vector<uint64_t>{0});
  EXPECT_EQ(handler_->sessionEndCount, 0);

  drain(static_cast<int>(kLivenessTimeout.count()));

  EXPECT_EQ(handler_->sessionEndCount, 1);
  EXPECT_EQ(handler_->sessionEndError,
            folly::Optional<uint32_t>(QmuxSession::kLivenessTimeoutError));
}

TEST_F(QmuxSessionLivenessTest, Liveness_IngressCancelsTheDeadline) {
  drainUntilPingDue();
  parseWrites();
  ASSERT_EQ(pingSequenceNumbers(), std::vector<uint64_t>{0});

  feedFromPeer(datagramRecord("data"));
  drain(static_cast<int>(kLivenessTimeout.count()));

  EXPECT_EQ(handler_->sessionEndCount, 0);
}

TEST_F(QmuxSessionLivenessTest, Liveness_PongsKeepAQuietSessionOpen) {
  constexpr uint64_t kRounds = 5;
  for (uint64_t round = 0; round < kRounds; ++round) {
    drainUntilPingDue();
    parseWrites();
    ASSERT_EQ(wire_.cb.pings.size(), round + 1);
    feedFromPeer(pongRecord(wire_.cb.pings.back().sequenceNumber));
  }

  EXPECT_EQ(handler_->sessionEndCount, 0);
  EXPECT_EQ(pingSequenceNumbers(), (std::vector<uint64_t>{0, 1, 2, 3, 4}));
}
