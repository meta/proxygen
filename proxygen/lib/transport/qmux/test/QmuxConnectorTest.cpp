/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * This source code is licensed under the BSD-style license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include <proxygen/lib/transport/qmux/QmuxConnector.h>

#include <folly/coro/Task.h>
#include <folly/io/IOBufQueue.h>
#include <folly/io/async/AsyncSocketException.h>
#include <folly/io/async/EventBase.h>
#include <folly/portability/GTest.h>
#include <proxygen/lib/http/coro/transport/test/TestCoroTransport.h>
#include <proxygen/lib/transport/qmux/FollyQmuxTransport.h>
#include <proxygen/lib/transport/qmux/QmuxFramer.h>
#include <quic/common/events/QuicFollyExecutorImpl.h>

#include <stdexcept>
#include <string_view>

using namespace proxygen;
using namespace proxygen::qmux;
using proxygen::coro::test::TestCoroTransport;

namespace {

QxTransportParams sampleSelfParams() {
  QxTransportParams p;
  p.initialMaxData = 1 << 20;
  p.initialMaxStreamsBidi = 10;
  p.initialMaxStreamsUni = 10;
  p.initialMaxStreamDataBidiLocal = 1 << 16;
  p.initialMaxStreamDataBidiRemote = 1 << 16;
  p.initialMaxStreamDataUni = 1 << 16;
  return p;
}

QxTransportParams samplePeerParams() {
  QxTransportParams p;
  p.initialMaxData = 1 << 21;
  p.initialMaxStreamsBidi = 7;
  p.initialMaxStreamsUni = 3;
  p.initialMaxStreamDataBidiLocal = 1 << 14;
  p.initialMaxStreamDataBidiRemote = 1 << 15;
  p.initialMaxStreamDataUni = 1 << 13;
  p.maxRecordSize = 32768;
  return p;
}

std::unique_ptr<folly::IOBuf> tpRecord(const QxTransportParams& params) {
  folly::IOBufQueue frames{folly::IOBufQueue::cacheChainLength()};
  writeTransportParams(frames, params);
  folly::IOBufQueue out{folly::IOBufQueue::cacheChainLength()};
  writeRecord(out, frames.move());
  return out.move();
}

std::unique_ptr<folly::IOBuf> connectionCloseRecord() {
  folly::IOBufQueue frames{folly::IOBufQueue::cacheChainLength()};
  writeConnectionClose(frames,
                       QxConnectionClose{.errorCode = 7,
                                         .frameType = 0,
                                         .isAppError = true,
                                         .reasonPhrase = "nope"});
  folly::IOBufQueue out{folly::IOBufQueue::cacheChainLength()};
  writeRecord(out, frames.move());
  return out.move();
}

// Builds a single record containing the peer's TPs followed by a QX_PING.
// Used to verify the connector hands off mid-record frames cleanly to the
// session's callback.
std::unique_ptr<folly::IOBuf> tpAndPingRecord(const QxTransportParams& params,
                                              uint64_t pingSeq) {
  folly::IOBufQueue frames{folly::IOBufQueue::cacheChainLength()};
  writeTransportParams(frames, params);
  writePing(frames, QxPing{.sequenceNumber = pingSeq});
  folly::IOBufQueue out{folly::IOBufQueue::cacheChainLength()};
  writeRecord(out, frames.move());
  return out.move();
}

// Free coroutine: arguments are coroutine-frame members, so the pointer
// out-params remain valid for the lifetime of the coroutine. Wrapping this
// in a capturing lambda would dangle the captures once the lambda temporary
// destructs at the call site.
folly::coro::Task<void> connectAndCapture(
    std::shared_ptr<quic::QuicExecutor> executor,
    WtDir dir,
    QxTransportParams selfParams,
    std::unique_ptr<QmuxTransport> transport,
    std::chrono::milliseconds timeout,
    folly::Try<QmuxSession::Ptr>* out,
    bool* done) {
  *out = co_await folly::coro::co_awaitTry(
      QmuxConnector::connect(std::move(executor),
                             dir,
                             std::move(selfParams),
                             std::move(transport),
                             timeout));
  *done = true;
}

void expectRuntimeError(const folly::Try<QmuxSession::Ptr>& result,
                        std::string_view message) {
  ASSERT_TRUE(result.hasException());
  const auto* ex = result.exception().get_exception<std::runtime_error>();
  ASSERT_NE(ex, nullptr) << result.exception().what();
  EXPECT_EQ(std::string_view(ex->what()), message);
}

class QmuxConnectorTest : public ::testing::Test {
 protected:
  void drain(int budgetMs = 50) {
    bool fired = false;
    evb_.runAfterDelay([&] { fired = true; }, budgetMs);
    while (!fired) {
      evb_.loopOnce();
    }
  }

  // Spawns the connector coroutine on evb_, drives the EventBase forward, and
  // returns the resulting Try once the coroutine completes.
  folly::Try<QmuxSession::Ptr> runConnector(
      std::unique_ptr<folly::coro::TransportIf> transport,
      std::chrono::milliseconds timeout = std::chrono::milliseconds(500),
      QxTransportParams selfParams = sampleSelfParams()) {
    folly::Try<QmuxSession::Ptr> result;
    bool done = false;
    co_withExecutor(executor_.get(),
                    connectAndCapture(executor_,
                                      WtDir::Client,
                                      std::move(selfParams),
                                      std::make_unique<FollyQmuxTransport>(
                                          std::move(transport)),
                                      timeout,
                                      &result,
                                      &done))
        .start();
    while (!done) {
      drain(20);
    }
    return result;
  }

  folly::EventBase evb_;
  std::shared_ptr<quic::QuicFollyExecutorImpl> executor_{
      std::make_shared<quic::QuicFollyExecutorImpl>(&evb_)};
};

} // namespace

// 1) Happy path: peer sends back valid TPs; connector returns a session.
TEST_F(QmuxConnectorTest, Connect_Succeeds) {
  auto state = std::make_unique<TestCoroTransport::State>();
  auto transport = std::make_unique<TestCoroTransport>(&evb_, state.get());
  transport->addReadEvent(tpRecord(samplePeerParams()), /*eof=*/false);

  auto result = runConnector(std::move(transport));
  ASSERT_FALSE(result.hasException()) << result.exception().what();
  ASSERT_NE(result.value(), nullptr);

  // The connector wrote our TPs to the wire before returning.
  EXPECT_FALSE(state->writeEvents.empty());
}

// 2) makeWtConfig pulls each side's advertised limits into the right slot.
TEST(MakeWtConfigTest, MapsParamsCorrectly) {
  auto self = sampleSelfParams();
  auto peer = samplePeerParams();
  auto cfg = makeWtConfig(self, peer);

  EXPECT_EQ(cfg.selfMaxStreamsBidi, self.initialMaxStreamsBidi);
  EXPECT_EQ(cfg.selfMaxConnData, self.initialMaxData);
  EXPECT_EQ(cfg.selfMaxStreamDataBidiLocal, self.initialMaxStreamDataBidiLocal);
  EXPECT_EQ(cfg.selfMaxStreamDataBidiRemote,
            self.initialMaxStreamDataBidiRemote);
  EXPECT_EQ(cfg.selfMaxStreamDataUni, self.initialMaxStreamDataUni);
  EXPECT_EQ(cfg.peerMaxStreamsBidi, peer.initialMaxStreamsBidi);
  EXPECT_EQ(cfg.peerMaxConnData, peer.initialMaxData);
  EXPECT_EQ(cfg.peerMaxStreamDataBidiLocal, peer.initialMaxStreamDataBidiLocal);
  EXPECT_EQ(cfg.peerMaxStreamDataBidiRemote,
            peer.initialMaxStreamDataBidiRemote);
  EXPECT_EQ(cfg.peerMaxStreamDataUni, peer.initialMaxStreamDataUni);
}

// 3) Peer closes the transport before sending TPs => the connector errors.
TEST_F(QmuxConnectorTest, Connect_FailsOnEofBeforeTPs) {
  auto state = std::make_unique<TestCoroTransport::State>();
  auto transport = std::make_unique<TestCoroTransport>(&evb_, state.get());
  transport->addReadEvent(/*ev=*/nullptr, /*eof=*/true);

  auto result = runConnector(std::move(transport));
  expectRuntimeError(result, "peer EOF before QX_TRANSPORT_PARAMETERS");
}

// 4) Peer sends a CONNECTION_CLOSE in place of TPs => the connector errors,
//    because the very first frame must be QX_TRANSPORT_PARAMETERS.
TEST_F(QmuxConnectorTest, Connect_FailsOnConnectionCloseBeforeTPs) {
  auto state = std::make_unique<TestCoroTransport::State>();
  auto transport = std::make_unique<TestCoroTransport>(&evb_, state.get());
  transport->addReadEvent(connectionCloseRecord(), /*eof=*/false);

  auto result = runConnector(std::move(transport));
  expectRuntimeError(result, "first frame must be QX_TRANSPORT_PARAMETERS");
}

// 5) Peer never sends TPs => the transport's read times out, and the connector
//    passes the transport's exception through unchanged.
TEST_F(QmuxConnectorTest, Connect_FailsOnTimeout) {
  auto state = std::make_unique<TestCoroTransport::State>();
  auto transport = std::make_unique<TestCoroTransport>(&evb_, state.get());
  // No reads queued; the connector parks on transport->read() until the read's
  // own timeout fires.

  auto result =
      runConnector(std::move(transport), std::chrono::milliseconds(20));
  ASSERT_TRUE(result.hasException());
  const auto* ex =
      result.exception().get_exception<folly::AsyncSocketException>();
  ASSERT_NE(ex, nullptr) << result.exception().what();
  EXPECT_EQ(ex->getType(), folly::AsyncSocketException::TIMED_OUT);
}

// 6) Peer crams TPs + PING into the same record. The connector swaps the
//    codec's callback to the session's mid-record, so the session's
//    QmuxCallback receives the PING and responds with a PONG once started.
TEST_F(QmuxConnectorTest, Connect_HandsOffSameRecordFrames) {
  auto state = std::make_unique<TestCoroTransport::State>();
  auto transport = std::make_unique<TestCoroTransport>(&evb_, state.get());
  auto* rawTransport = transport.get();
  transport->addReadEvent(tpAndPingRecord(samplePeerParams(), /*pingSeq=*/77),
                          /*eof=*/false);

  auto result = runConnector(std::move(transport));
  ASSERT_FALSE(result.hasException()) << result.exception().what();
  auto session = result.value();
  ASSERT_NE(session, nullptr);

  // Snapshot writes-so-far (just our self TPs); start the session and let
  // its readLoop flush the PONG that QmuxCallback queued during handoff.
  const auto writesBeforeStart = state->writeEvents.size();
  session->start(session);
  // Wait for the readLoop's preroll-flush to fire.
  drain();

  EXPECT_GT(state->writeEvents.size(), writesBeforeStart)
      << "expected the session to flush the queued PONG on startup";

  // Clean shutdown.
  rawTransport->addReadEvent(nullptr, /*eof=*/true);
  drain();
}

// 7) The timeout is spent once our TPs are written => the connector fails on
//    its own deadline without calling read(). Transports treat a 0 ms read
//    timeout as no timeout, so connect() must fail before issuing that read.
TEST_F(QmuxConnectorTest, Connect_FailsWithNoTimeLeftToRead) {
  auto state = std::make_unique<TestCoroTransport::State>();
  auto transport = std::make_unique<TestCoroTransport>(&evb_, state.get());

  auto result =
      runConnector(std::move(transport), std::chrono::milliseconds::zero());
  expectRuntimeError(result, "timed out waiting for QX_TRANSPORT_PARAMETERS");
  EXPECT_FALSE(state->writeEvents.empty());
}

// 8) The peer's TP record arrives split across two reads => the connector
//    reads again instead of failing, then succeeds.
TEST_F(QmuxConnectorTest, Connect_SucceedsWithTPsSplitAcrossReads) {
  auto state = std::make_unique<TestCoroTransport::State>();
  auto transport = std::make_unique<TestCoroTransport>(&evb_, state.get());
  auto* rawTransport = transport.get();
  auto record = tpRecord(samplePeerParams());
  const auto bytes = record->coalesce();
  const size_t splitAt = bytes.size() - 1;
  transport->addReadEvent(folly::IOBuf::copyBuffer(bytes.data(), splitAt),
                          /*eof=*/false);

  folly::Try<QmuxSession::Ptr> result;
  bool done = false;
  co_withExecutor(executor_.get(),
                  connectAndCapture(executor_,
                                    WtDir::Client,
                                    sampleSelfParams(),
                                    std::make_unique<FollyQmuxTransport>(
                                        std::move(transport)),
                                    std::chrono::seconds(5),
                                    &result,
                                    &done))
      .start();
  drain(20);
  // TestCoroTransport::read returns every queued event in one call, so the
  // rest of the record is queued only after the first part has been read.
  EXPECT_TRUE(state->readEvents.empty());
  ASSERT_FALSE(done) << "connector finished on a partial TP record";

  rawTransport->addReadEvent(
      folly::IOBuf::copyBuffer(bytes.data() + splitAt, bytes.size() - splitAt),
      /*eof=*/false);
  while (!done) {
    drain(20);
  }
  ASSERT_FALSE(result.hasException()) << result.exception().what();
  EXPECT_NE(result.value(), nullptr);
}
