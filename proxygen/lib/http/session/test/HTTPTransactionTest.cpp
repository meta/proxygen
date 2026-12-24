/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * This source code is licensed under the BSD-style license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include <chrono>
#include <cstdint>
#include <folly/Optional.h>
#include <folly/io/async/EventBase.h>
#include <folly/portability/GMock.h>
#include <folly/portability/GTest.h>
#include <memory>
#include <proxygen/lib/http/session/ByteEvents.h>
#include <proxygen/lib/http/session/HTTP2PriorityQueue.h>
#include <proxygen/lib/http/session/HTTPTransaction.h>
#include <proxygen/lib/http/session/test/HTTPSessionMocks.h>
#include <proxygen/lib/http/session/test/HTTPTransactionMocks.h>
#include <proxygen/lib/http/session/test/MockHTTPTransactionObserver.h>
#include <proxygen/lib/http/sink/HTTPTransactionSink.h>
#include <string>

using namespace proxygen;
using namespace testing;
using namespace std::chrono_literals;
using TxnBytesEvent = HTTPTransactionObserverInterface::TxnBytesEvent;
using BodyByteStreamRange = TxnBytesEvent::BodyByteStreamRange;

TEST(BodyByteStreamRangeTest, BuilderRequiresAllFields) {
  EXPECT_DEATH(BodyByteStreamRange::Builder()
                   .setBodyOffset(2)
                   .setStreamOffset(3)
                   .setLength(4)
                   .build(),
               "Check failed");
  EXPECT_DEATH(BodyByteStreamRange::Builder()
                   .setStreamId(1)
                   .setStreamOffset(3)
                   .setLength(4)
                   .build(),
               "Check failed");
  EXPECT_DEATH(BodyByteStreamRange::Builder()
                   .setStreamId(1)
                   .setBodyOffset(2)
                   .setLength(4)
                   .build(),
               "Check failed");
  EXPECT_DEATH(BodyByteStreamRange::Builder()
                   .setStreamId(1)
                   .setBodyOffset(2)
                   .setStreamOffset(3)
                   .build(),
               "Check failed");
}

class HTTPTransactionObservabilityTest : public ::testing::Test {
 protected:
  void SetUp() override {
    txn_ = std::make_unique<HTTPTransaction>(TransportDirection::DOWNSTREAM,
                                             HTTPCodec::StreamID(1),
                                             0,
                                             transport_,
                                             txnEgressQueue_,
                                             &evb_.timer());
  }

  void TearDown() override {
    if (txn_) {
      EXPECT_CALL(transport_, detach(txn_.get())).WillOnce([this] {
        txn_.reset();
      });
      EXPECT_CALL(transport_, sendAbort(txn_.get(), _));
      txn_->sendAbort();
    }
  }

  std::unique_ptr<MockHTTPTransactionObserver> addMockTxnObserver(
      MockHTTPTransactionObserver::EventSet eventSet) {
    auto observer =
        std::make_unique<NiceMock<MockHTTPTransactionObserver>>(eventSet);
    EXPECT_CALL(*observer, attached(Eq(txn_->getObserverAccessor()))).Times(1);
    txn_->addObserver(observer.get());
    return std::move(observer);
  }

  std::shared_ptr<MockHTTPTransactionObserver> addMockTxnObserverShared(
      MockHTTPTransactionObserver::EventSet eventSet) {
    auto observer =
        std::make_shared<NiceMock<MockHTTPTransactionObserver>>(eventSet);
    EXPECT_CALL(*observer, attached(Eq(txn_->getObserverAccessor()))).Times(1);
    txn_->addObserver(observer);
    return observer;
  }

  folly::EventBase evb_;
  HTTP2PriorityQueue txnEgressQueue_;
  StrictMock<MockHTTPTransactionTransport> transport_;
  NiceMock<MockHTTPHandler> handler_;
  std::unique_ptr<HTTPTransaction> txn_;
};

TEST_F(HTTPTransactionObservabilityTest,
       RateDemotionRefillUsesTransportEventBase) {
  folly::EventBase timerEvb;
  txn_.reset();
  txn_ = std::make_unique<HTTPTransaction>(TransportDirection::DOWNSTREAM,
                                           HTTPCodec::StreamID(1),
                                           0,
                                           transport_,
                                           txnEgressQueue_,
                                           &timerEvb.timer());

  const HTTPPriority originalPriority(1, true);
  EXPECT_CALL(transport_, getHTTPPriority())
      .WillRepeatedly(Return(folly::Optional<HTTPPriority>(originalPriority)));
  EXPECT_CALL(transport_, getEventBase()).WillOnce(Return(&evb_));
  EXPECT_CALL(transport_, notifyPendingEgress()).Times(AnyNumber());
  EXPECT_CALL(transport_, notifyEgressBodyBuffered(_)).Times(AnyNumber());
  EXPECT_CALL(transport_, sendHeaders(txn_.get(), _, _, false));
  EXPECT_CALL(transport_, sendBody(txn_.get(), _, false, _))
      .WillOnce(
          [](HTTPTransaction*, std::shared_ptr<folly::IOBuf> body, bool, bool) {
            return HTTPTransaction::Transport::SendBodyResult{
                .encodedSize = body->computeChainDataLength(),
                .bodyByteStreamRange = folly::none};
          });

  bool restored = false;
  {
    InSequence changes;
    EXPECT_CALL(transport_, changePriority(txn_.get(), HTTPPriority(7, true)));
    EXPECT_CALL(transport_, changePriority(txn_.get(), originalPriority))
        .WillOnce([&](HTTPTransaction*, HTTPPriority) {
          restored = true;
          return size_t{0};
        });
  }

  txn_->setEgressRateDemotion(11200, HTTPPriority(7, true));
  HTTPMessage response;
  response.setStatusCode(200);
  txn_->sendHeaders(response);
  txn_->sendBody(folly::IOBuf::copyBuffer(std::string(1400, 'x')));
  txn_->onWriteReady(1400, 1.0);

  evb_.loop();
  EXPECT_TRUE(restored);

  EXPECT_CALL(transport_, detach(txn_.get())).WillOnce([&] { txn_.reset(); });
  EXPECT_CALL(transport_, sendAbort(txn_.get(), _));
  txn_->sendAbort();
}

TEST_F(HTTPTransactionObservabilityTest, ObserverAttachedDetached) {
  MockHTTPTransactionObserver::EventSet eventSet;
  auto observer = addMockTxnObserver(eventSet);
  EXPECT_CALL(*observer, detached(Eq(txn_->getObserverAccessor()))).Times(1);
  txn_->removeObserver(observer.get());
}

// A sink over the transaction hands it the observer: with no other reference
// left, the observer lives until the transaction is destroyed.
TEST_F(HTTPTransactionObservabilityTest, SinkHandsTheTransactionTheObserver) {
  HTTPTransactionSink sink(txn_.get());
  auto observer = std::make_shared<NiceMock<MockHTTPTransactionObserver>>(
      MockHTTPTransactionObserver::EventSet());
  EXPECT_CALL(*observer, attached(Eq(txn_->getObserverAccessor())));
  EXPECT_CALL(*observer, destroyed(Eq(txn_->getObserverAccessor()), _));

  EXPECT_TRUE(sink.addTransactionObserver(std::move(observer)));
  txn_ = nullptr;
}

TEST_F(HTTPTransactionObservabilityTest, ObserverAttachedDestroyed) {
  MockHTTPTransactionObserver::EventSet eventSet;
  auto observer = addMockTxnObserver(eventSet);
  EXPECT_CALL(*observer, destroyed(txn_->getObserverAccessor(), _));
  txn_ = nullptr;
}

TEST_F(HTTPTransactionObservabilityTest, ObserverAttachedDetachedSharedPtr) {
  MockHTTPTransactionObserver::EventSet eventSet;
  auto observer = addMockTxnObserverShared(eventSet);
  EXPECT_CALL(*observer, detached(Eq(txn_->getObserverAccessor()))).Times(1);
  txn_->removeObserver(observer.get());
}

TEST_F(HTTPTransactionObservabilityTest, ObserverAttachedDestroyedSharedPtr) {
  MockHTTPTransactionObserver::EventSet eventSet;
  auto observer = addMockTxnObserverShared(eventSet);
  EXPECT_CALL(*observer, destroyed(txn_->getObserverAccessor(), _));
  txn_ = nullptr;
}

TEST_F(HTTPTransactionObservabilityTest, ObserverAccessorReturnsHTTPPriority) {
  const HTTPPriority initialPriority(1 /* urgency */,
                                     false /* incremental */,
                                     7 /* orderId */,
                                     true /* paused */,
                                     1000 /* requiredBps */);
  const HTTPPriority updatedPriority(5 /* urgency */, true /* incremental */);
  EXPECT_CALL(transport_, getHTTPPriority())
      .WillOnce(Return(initialPriority))
      .WillOnce(Return(updatedPriority))
      .WillOnce(Return(folly::none));

  const auto* accessor = txn_->getObserverAccessor();
  EXPECT_EQ(accessor->getHTTPPriority(), initialPriority);
  EXPECT_EQ(accessor->getHTTPPriority(), updatedPriority);
  EXPECT_EQ(accessor->getHTTPPriority(), folly::none);
}

TEST_F(HTTPTransactionObservabilityTest,
       OnPriorityChange_NotifiesOnlyTxnPriorityObservers) {
  using TxnPriorityEvent = HTTPTransactionObserverInterface::TxnPriorityEvent;
  auto bytesObserver = addMockTxnObserver(
      MockHTTPTransactionObserver::EventSetBuilder()
          .enable(MockHTTPTransactionObserver::Events::TxnBytes)
          .build());
  auto priorityObserver = addMockTxnObserver(
      MockHTTPTransactionObserver::EventSetBuilder()
          .enable(MockHTTPTransactionObserver::Events::TxnPriority)
          .build());
  EXPECT_CALL(*bytesObserver, onPriorityEvent(_, _)).Times(0);
  EXPECT_CALL(
      *priorityObserver,
      onPriorityEvent(
          Eq(txn_->getObserverAccessor()),
          AllOf(Field(&TxnPriorityEvent::source,
                      TxnPriorityEvent::Source::PRIORITY_UPDATE),
                Field(&TxnPriorityEvent::priority, HTTPPriority(2, false)),
                Field(&TxnPriorityEvent::applied, false))));
  EXPECT_TRUE(txn_->hasPriorityEventObservers());
  txn_->onPriorityChange(HTTPPriority(2, false),
                         TxnPriorityEvent::Source::PRIORITY_UPDATE,
                         false /* applied */);
}

TEST_F(HTTPTransactionObservabilityTest,
       OnTrailers_NotifiesOnlyTxnTrailersObserversAndSkipsPlainEOM) {
  using TxnTrailersEvent = HTTPTransactionObserverInterface::TxnTrailersEvent;
  auto bytesObserver = addMockTxnObserver(
      MockHTTPTransactionObserver::EventSetBuilder()
          .enable(MockHTTPTransactionObserver::Events::TxnBytes)
          .build());
  auto trailersObserver = addMockTxnObserver(
      MockHTTPTransactionObserver::EventSetBuilder()
          .enable(MockHTTPTransactionObserver::Events::TxnTrailers)
          .build());
  EXPECT_CALL(*bytesObserver, onTrailersEvent(_, _)).Times(0);

  auto req = std::make_unique<HTTPMessage>();
  req->setMethod(HTTPMethod::POST);
  req->setURL("/upload");
  txn_->onIngressHeadersComplete(std::move(req));

  // Downstream ingress trailers are request trailers; pause ingress first to
  // verify dispatch runs once on receipt and not again when resumed.
  EXPECT_CALL(transport_, pauseIngress(txn_.get()));
  txn_->pauseIngress();
  EXPECT_CALL(*trailersObserver,
              onTrailersEvent(Eq(txn_->getObserverAccessor()),
                              Field(&TxnTrailersEvent::messageType,
                                    TxnTrailersEvent::MessageType::REQUEST)))
      .WillOnce([](auto*, const TxnTrailersEvent& event) {
        EXPECT_EQ(event.trailers.getSingleOrEmpty("x-req-trailer"), "req-val");
      });
  auto ingressTrailers = std::make_unique<HTTPHeaders>();
  ingressTrailers->add("x-req-trailer", "req-val");
  txn_->onIngressTrailers(std::move(ingressTrailers));
  testing::Mock::VerifyAndClearExpectations(trailersObserver.get());
  EXPECT_CALL(*trailersObserver, onTrailersEvent(_, _)).Times(0);
  EXPECT_CALL(transport_, resumeIngress(txn_.get()));
  txn_->resumeIngress();
  evb_.loopOnce();

  // Downstream egress trailers are response trailers.
  HTTPMessage resp;
  resp.setStatusCode(200);
  EXPECT_CALL(transport_, sendHeaders(txn_.get(), _, _, false));
  txn_->sendHeaders(resp);

  HTTPHeaders egressTrailers;
  egressTrailers.add("x-resp-trailer", "resp-val");
  txn_->sendTrailers(egressTrailers);

  EXPECT_CALL(*trailersObserver,
              onTrailersEvent(Eq(txn_->getObserverAccessor()),
                              Field(&TxnTrailersEvent::messageType,
                                    TxnTrailersEvent::MessageType::RESPONSE)))
      .WillOnce([](auto*, const TxnTrailersEvent& event) {
        EXPECT_EQ(event.trailers.getSingleOrEmpty("x-resp-trailer"),
                  "resp-val");
      });
  EXPECT_CALL(transport_, sendEOM(txn_.get(), NotNull())).WillOnce(Return(12));
  EXPECT_CALL(transport_, notifyPendingEgress());
  txn_->sendEOM();
}

TEST_F(HTTPTransactionObservabilityTest, OnTrailers_EOMWithoutTrailersNoEvent) {
  auto trailersObserver = addMockTxnObserver(
      MockHTTPTransactionObserver::EventSetBuilder()
          .enable(MockHTTPTransactionObserver::Events::TxnTrailers)
          .build());
  EXPECT_CALL(*trailersObserver, onTrailersEvent(_, _)).Times(0);

  auto req = std::make_unique<HTTPMessage>();
  req->setMethod(HTTPMethod::GET);
  req->setURL("/plain");
  txn_->onIngressHeadersComplete(std::move(req));

  HTTPMessage resp;
  resp.setStatusCode(200);
  EXPECT_CALL(transport_, sendHeaders(txn_.get(), _, _, false));
  txn_->sendHeaders(resp);
  EXPECT_CALL(transport_, sendEOM(txn_.get(), IsNull())).WillOnce(Return(0));
  EXPECT_CALL(transport_, notifyPendingEgress());
  txn_->sendEOM();
}

TEST_F(HTTPTransactionObservabilityTest,
       OnTrailers_UpstreamClassifiesRequestAndResponse) {
  using TxnTrailersEvent = HTTPTransactionObserverInterface::TxnTrailersEvent;
  {
    EXPECT_CALL(transport_, detach(txn_.get())).WillOnce([this] {
      txn_.reset();
    });
    EXPECT_CALL(transport_, sendAbort(txn_.get(), _));
    txn_->sendAbort();
  }
  txn_ = std::make_unique<HTTPTransaction>(TransportDirection::UPSTREAM,
                                           HTTPCodec::StreamID(1),
                                           0,
                                           transport_,
                                           txnEgressQueue_,
                                           &evb_.timer());
  auto trailersObserver = addMockTxnObserver(
      MockHTTPTransactionObserver::EventSetBuilder()
          .enable(MockHTTPTransactionObserver::Events::TxnTrailers)
          .build());

  // Upstream egress trailers are request trailers.
  HTTPMessage req;
  req.setMethod(HTTPMethod::POST);
  req.setURL("/upload");
  EXPECT_CALL(transport_, sendHeaders(txn_.get(), _, _, false));
  txn_->sendHeaders(req);

  HTTPHeaders egressTrailers;
  egressTrailers.add("x-up-req", "up-req-val");
  txn_->sendTrailers(egressTrailers);

  EXPECT_CALL(*trailersObserver,
              onTrailersEvent(Eq(txn_->getObserverAccessor()),
                              Field(&TxnTrailersEvent::messageType,
                                    TxnTrailersEvent::MessageType::REQUEST)))
      .WillOnce([](auto*, const TxnTrailersEvent& event) {
        EXPECT_EQ(event.trailers.getSingleOrEmpty("x-up-req"), "up-req-val");
      });
  EXPECT_CALL(transport_, sendEOM(txn_.get(), NotNull())).WillOnce(Return(10));
  EXPECT_CALL(transport_, notifyPendingEgress());
  txn_->sendEOM();

  // Upstream ingress trailers are response trailers.
  auto resp = std::make_unique<HTTPMessage>();
  resp->setStatusCode(200);
  txn_->onIngressHeadersComplete(std::move(resp));

  EXPECT_CALL(*trailersObserver,
              onTrailersEvent(Eq(txn_->getObserverAccessor()),
                              Field(&TxnTrailersEvent::messageType,
                                    TxnTrailersEvent::MessageType::RESPONSE)))
      .WillOnce([](auto*, const TxnTrailersEvent& event) {
        EXPECT_EQ(event.trailers.getSingleOrEmpty("x-up-resp"), "up-resp-val");
      });
  auto ingressTrailers = std::make_unique<HTTPHeaders>();
  ingressTrailers->add("x-up-resp", "up-resp-val");
  txn_->onIngressTrailers(std::move(ingressTrailers));
}

TEST(HTTPTransactionObserverAccessorTest, DefaultHTTPPriorityIsNone) {
  class TestAccessor : public HTTPTransactionObserverAccessor {
   public:
    bool addObserver(HTTPTransactionObserverContainer::Observer*) override {
      return false;
    }
    bool addObserver(
        std::shared_ptr<HTTPTransactionObserverContainer::Observer>) override {
      return false;
    }
    [[nodiscard]] uint64_t getTxnId() const override {
      return 0;
    }
  };

  const TestAccessor accessor;
  EXPECT_EQ(accessor.getHTTPPriority(), folly::none);
}

TEST_F(HTTPTransactionObservabilityTest,
       OnBytesEvent_ObserverNotSubscribedToTxnBytesEvent) {
  auto observer =
      addMockTxnObserver(MockHTTPTransactionObserver::EventSetBuilder()
                             .build() /* no events set */);
  EXPECT_CALL(*observer, onBytesEvent(_, _)).Times(0);
  txn_->onEgressHeaderFirstByte();
}

TEST_F(HTTPTransactionObservabilityTest,
       OnBytesEvent_ObserverSubscribedToTxnBytesEvent) {
  auto observer = addMockTxnObserver(
      MockHTTPTransactionObserver::EventSetBuilder()
          .enable(MockHTTPTransactionObserver::Events::TxnBytes)
          .build());
  InSequence s;
  EXPECT_CALL(*observer, onBytesEvent(_, _))
      .WillOnce(Invoke(
          [&](HTTPTransactionObserverAccessor* observerAccessor,
              const proxygen::HTTPTransactionObserverInterface::TxnBytesEvent&
                  event) {
            EXPECT_THAT(observerAccessor, Eq(txn_->getObserverAccessor()));
            EXPECT_THAT(event.type,
                        Eq(proxygen::HTTPTransactionObserverInterface::
                               TxnBytesEvent::Type::FIRST_HEADER_BYTE_WRITE));
          }));
  EXPECT_CALL(*observer, onBytesEvent(_, _))
      .WillOnce(Invoke(
          [&](HTTPTransactionObserverAccessor* observerAccessor,
              const proxygen::HTTPTransactionObserverInterface::TxnBytesEvent&
                  event) {
            EXPECT_THAT(observerAccessor, Eq(txn_->getObserverAccessor()));
            EXPECT_THAT(event.type,
                        Eq(proxygen::HTTPTransactionObserverInterface::
                               TxnBytesEvent::Type::FIRST_BODY_BYTE_WRITE));
          }));
  EXPECT_CALL(*observer, onBytesEvent(_, _))
      .WillOnce(Invoke(
          [&](HTTPTransactionObserverAccessor* observerAccessor,
              const proxygen::HTTPTransactionObserverInterface::TxnBytesEvent&
                  event) {
            EXPECT_THAT(observerAccessor, Eq(txn_->getObserverAccessor()));
            EXPECT_THAT(event.type,
                        Eq(proxygen::HTTPTransactionObserverInterface::
                               TxnBytesEvent::Type::LAST_BODY_BYTE_WRITE));
          }));
  EXPECT_CALL(*observer, onBytesEvent(_, _))
      .WillOnce(Invoke(
          [&](HTTPTransactionObserverAccessor* observerAccessor,
              const proxygen::HTTPTransactionObserverInterface::TxnBytesEvent&
                  event) {
            EXPECT_THAT(observerAccessor, Eq(txn_->getObserverAccessor()));
            EXPECT_THAT(event.type,
                        Eq(proxygen::HTTPTransactionObserverInterface::
                               TxnBytesEvent::Type::FIRST_BODY_BYTE_ACK));
          }));
  EXPECT_CALL(*observer, onBytesEvent(_, _))
      .WillOnce(Invoke(
          [&](HTTPTransactionObserverAccessor* observerAccessor,
              const proxygen::HTTPTransactionObserverInterface::TxnBytesEvent&
                  event) {
            EXPECT_THAT(observerAccessor, Eq(txn_->getObserverAccessor()));
            EXPECT_THAT(event.type,
                        Eq(proxygen::HTTPTransactionObserverInterface::
                               TxnBytesEvent::Type::LAST_BODY_BYTE_ACK));
          }));
  txn_->onEgressHeaderFirstByte();
  txn_->onEgressBodyFirstByte();
  txn_->onEgressBodyLastByte();
  txn_->onEgressTrackedByteEventAck(
      {0 /* byteOffset */, ByteEvent::FIRST_BYTE});
  txn_->onEgressLastByteAck(42ms /* latency */);

  // Currently, observers are not notified of egress bytes acked for non-first
  // byte
  EXPECT_CALL(*observer, onBytesEvent(_, _)).Times(0);
  txn_->onEgressTrackedByteEventAck(
      {2 /* byteOffset */, ByteEvent::TRACKED_BYTE});
  txn_->onEgressTrackedByteEventAck({3 /* byteOffset */, ByteEvent::LAST_BYTE});
}

TEST_F(HTTPTransactionObservabilityTest,
       OnBytesEvent_FirstAndLastBodyByteTxCarryTheirPackets) {
  auto observer = addMockTxnObserver(
      MockHTTPTransactionObserver::EventSetBuilder()
          .enable(MockHTTPTransactionObserver::Events::TxnBytes)
          .build());
  const auto txTime = proxygen::SteadyClock::now();
  const uint64_t packetNum = 7;
  InSequence s;
  EXPECT_CALL(*observer, onBytesEvent(Eq(txn_->getObserverAccessor()), _))
      .WillOnce(
          [&](HTTPTransactionObserverAccessor*, const TxnBytesEvent& event) {
            EXPECT_EQ(event.type, TxnBytesEvent::Type::FIRST_BODY_BYTE_TX);
            ASSERT_TRUE(event.maybeTxPacketInfo.has_value());
            EXPECT_EQ(event.maybeTxPacketInfo->packetNum, packetNum);
            EXPECT_EQ(event.maybeTxPacketInfo->txTime, txTime);
          });
  EXPECT_CALL(*observer, onBytesEvent(Eq(txn_->getObserverAccessor()), _))
      .WillOnce(
          [&](HTTPTransactionObserverAccessor*, const TxnBytesEvent& event) {
            EXPECT_EQ(event.type, TxnBytesEvent::Type::LAST_BODY_BYTE_TX);
            EXPECT_FALSE(event.maybeTxPacketInfo.has_value());
          });
  txn_->onEgressTrackedByteEventTX(
      {0 /* byteOffset */, ByteEvent::FIRST_BYTE},
      TxnBytesEvent::TxPacketInfo{.packetNum = packetNum, .txTime = txTime});
  txn_->onEgressTrackedByteEventTX({9 /* byteOffset */, ByteEvent::LAST_BYTE});

  // Other tracked bytes have no TX event.
  EXPECT_CALL(*observer, onBytesEvent(_, _)).Times(0);
  txn_->onEgressTrackedByteEventTX(
      {2 /* byteOffset */, ByteEvent::TRACKED_BYTE});
}

TEST_F(HTTPTransactionObservabilityTest,
       BodyBytesGeneratedIncludesBodyStreamRange) {
  HTTPMessage response;
  response.setStatusCode(200);
  EXPECT_CALL(transport_, sendHeaders(txn_.get(), _, _, false))
      .WillOnce(
          [](HTTPTransaction*, const HTTPMessage&, HTTPHeaderSize* size, bool) {
            size->compressed = 1;
          });
  txn_->sendHeaders(response);

  auto observer = addMockTxnObserver(
      MockHTTPTransactionObserver::EventSetBuilder()
          .enable(MockHTTPTransactionObserver::Events::TxnBytes)
          .build());

  constexpr size_t kBodyLength = 100;
  constexpr size_t kEncodedLength = 102;
  EXPECT_CALL(transport_, notifyEgressBodyBuffered(kBodyLength));
  EXPECT_CALL(transport_, notifyPendingEgress());
  txn_->sendBody(folly::IOBuf::copyBuffer(std::string(kBodyLength, 'a')));

  EXPECT_CALL(transport_,
              notifyEgressBodyBuffered(-static_cast<int64_t>(kBodyLength)));
  EXPECT_CALL(transport_, sendBody(txn_.get(), _, false, false))
      .WillOnce(Return(HTTPTransaction::Transport::SendBodyResult{
          .encodedSize = kEncodedLength,
          .bodyByteStreamRange = BodyByteStreamRange::Builder()
                                     .setStreamId(1)
                                     .setBodyOffset(0)
                                     .setStreamOffset(2)
                                     .setLength(kBodyLength)
                                     .build()}));
  EXPECT_CALL(*observer, onBytesEvent(_, _))
      .WillOnce([&](HTTPTransactionObserverAccessor* observerAccessor,
                    const TxnBytesEvent& event) {
        EXPECT_THAT(observerAccessor, Eq(txn_->getObserverAccessor()));
        EXPECT_THAT(event.type, Eq(TxnBytesEvent::Type::BODY_BYTES_GENERATED));
        ASSERT_TRUE(event.maybeNumBytes.has_value());
        EXPECT_THAT(event.maybeNumBytes.value(), Eq(kEncodedLength));
        EXPECT_THAT(event.maybeNumBodyBytes, Optional(Eq(kBodyLength)));
        ASSERT_TRUE(event.maybeBodyByteStreamRange.has_value());
        const auto& range = *event.maybeBodyByteStreamRange;
        EXPECT_THAT(range.streamId, Eq(1));
        EXPECT_THAT(range.bodyOffset, Eq(0));
        EXPECT_THAT(range.streamOffset, Eq(2));
        EXPECT_THAT(range.length, Eq(kBodyLength));
      });
  txn_->onWriteReady(kBodyLength, 1.0);

  EXPECT_CALL(*observer, detached(Eq(txn_->getObserverAccessor()))).Times(1);
  txn_->removeObserver(observer.get());
}

TEST_F(HTTPTransactionObservabilityTest,
       ChunkedFlushEmitsOneBodyBytesGeneratedEventPerWrite) {
  HTTPMessage response;
  response.setStatusCode(200);
  EXPECT_CALL(transport_, sendHeaders(txn_.get(), _, _, false))
      .WillOnce(
          [](HTTPTransaction*, const HTTPMessage&, HTTPHeaderSize* size, bool) {
            size->compressed = 1;
          });
  txn_->sendHeaders(response);

  auto observer = addMockTxnObserver(
      MockHTTPTransactionObserver::EventSetBuilder()
          .enable(MockHTTPTransactionObserver::Events::TxnBytes)
          .build());

  constexpr size_t kBodyLength = 100;
  constexpr size_t kChunkHeaderLength = 4;
  constexpr size_t kChunkTerminatorLength = 2;
  constexpr size_t kEOMLength = 5;
  EXPECT_CALL(transport_, notifyEgressBodyBuffered(kBodyLength));
  EXPECT_CALL(transport_, notifyPendingEgress()).Times(AnyNumber());
  txn_->sendChunkHeader(kBodyLength);
  txn_->sendBody(folly::IOBuf::copyBuffer(std::string(kBodyLength, 'a')));
  txn_->sendChunkTerminator();
  txn_->sendEOM();

  EXPECT_CALL(transport_,
              notifyEgressBodyBuffered(-static_cast<int64_t>(kBodyLength)));
  EXPECT_CALL(transport_, sendChunkHeader(txn_.get(), kBodyLength))
      .WillOnce(Return(kChunkHeaderLength));
  EXPECT_CALL(transport_, sendBody(txn_.get(), _, false, false))
      .WillOnce(Return(HTTPTransaction::Transport::SendBodyResult{
          .encodedSize = kBodyLength, .bodyByteStreamRange = folly::none}));
  EXPECT_CALL(transport_, sendChunkTerminator(txn_.get()))
      .WillOnce(Return(kChunkTerminatorLength));
  EXPECT_CALL(transport_, sendEOM(txn_.get(), _)).WillOnce(Return(kEOMLength));
  {
    InSequence sequence;
    // The body write carries its chunk framing.
    EXPECT_CALL(*observer, onBytesEvent(_, _))
        .WillOnce(
            [](HTTPTransactionObserverAccessor*, const TxnBytesEvent& event) {
              EXPECT_THAT(event.type,
                          Eq(TxnBytesEvent::Type::BODY_BYTES_GENERATED));
              EXPECT_THAT(event.maybeNumBytes,
                          Optional(Eq(kChunkHeaderLength + kBodyLength +
                                      kChunkTerminatorLength)));
              EXPECT_THAT(event.maybeNumBodyBytes, Optional(Eq(kBodyLength)));
              EXPECT_FALSE(event.maybeBodyByteStreamRange.has_value());
            });
    // The EOM write is its own event with no body bytes.
    EXPECT_CALL(*observer, onBytesEvent(_, _))
        .WillOnce(
            [](HTTPTransactionObserverAccessor*, const TxnBytesEvent& event) {
              EXPECT_THAT(event.type,
                          Eq(TxnBytesEvent::Type::BODY_BYTES_GENERATED));
              EXPECT_THAT(event.maybeNumBytes, Optional(Eq(kEOMLength)));
              EXPECT_THAT(event.maybeNumBodyBytes, Optional(Eq(0)));
              EXPECT_FALSE(event.maybeBodyByteStreamRange.has_value());
            });
  }
  txn_->onWriteReady(1000, 1.0);

  EXPECT_CALL(*observer, detached(Eq(txn_->getObserverAccessor()))).Times(1);
  txn_->removeObserver(observer.get());
}

TEST_F(HTTPTransactionObservabilityTest,
       ObserverAttachedByHeadersEOMCallbackReceivesZeroBodyBytesGenerated) {
  auto observer = std::make_unique<NiceMock<MockHTTPTransactionObserver>>(
      MockHTTPTransactionObserver::EventSetBuilder()
          .enable(MockHTTPTransactionObserver::Events::TxnBytes)
          .build());
  NiceMock<MockHTTPTransactionTransportCallback> transportCallback;
  txn_->setTransportCallback(&transportCallback);
  HTTPMessage response;
  response.setStatusCode(200);
  EXPECT_CALL(transport_, sendHeaders(txn_.get(), _, _, true))
      .WillOnce(
          [](HTTPTransaction*, const HTTPMessage&, HTTPHeaderSize* size, bool) {
            size->compressed = 1;
          });

  EXPECT_CALL(transportCallback, bodyBytesGenerated(0)).WillOnce([&] {
    EXPECT_CALL(*observer, attached(Eq(txn_->getObserverAccessor())));
    txn_->addObserver(observer.get());
  });
  EXPECT_CALL(*observer, onBytesEvent(_, _))
      .WillOnce([](HTTPTransactionObserverAccessor*,
                   const TxnBytesEvent& event) {
        EXPECT_THAT(event.type, Eq(TxnBytesEvent::Type::BODY_BYTES_GENERATED));
        EXPECT_THAT(event.maybeNumBodyBytes, Optional(Eq(0)));
        EXPECT_NE(event.timestamp, SteadyClock::time_point{});
      });
  txn_->sendHeadersWithEOM(response);

  EXPECT_CALL(*observer, detached(Eq(txn_->getObserverAccessor()))).Times(1);
  txn_->removeObserver(observer.get());
  txn_->setTransportCallback(nullptr);
}

TEST_F(HTTPTransactionObservabilityTest,
       HeadersWithEOMGeneratedEventsShareTimestamp) {
  auto observer = addMockTxnObserver(
      MockHTTPTransactionObserver::EventSetBuilder()
          .enable(MockHTTPTransactionObserver::Events::TxnBytes)
          .build());
  HTTPMessage response;
  response.setStatusCode(200);
  EXPECT_CALL(transport_, sendHeaders(txn_.get(), _, _, true))
      .WillOnce(
          [](HTTPTransaction*, const HTTPMessage&, HTTPHeaderSize* size, bool) {
            size->compressed = 1;
          });

  folly::Optional<TimePoint> headerTimestamp;
  InSequence sequence;
  EXPECT_CALL(*observer, onBytesEvent(_, _))
      .WillOnce(
          [&](HTTPTransactionObserverAccessor*, const TxnBytesEvent& event) {
            EXPECT_THAT(event.type,
                        Eq(TxnBytesEvent::Type::HEADER_BYTES_GENERATED));
            headerTimestamp = event.timestamp;
          });
  EXPECT_CALL(*observer, onBytesEvent(_, _))
      .WillOnce([&](HTTPTransactionObserverAccessor*,
                    const TxnBytesEvent& event) {
        EXPECT_THAT(event.type, Eq(TxnBytesEvent::Type::BODY_BYTES_GENERATED));
        EXPECT_THAT(event.maybeNumBodyBytes, Optional(Eq(0)));
        ASSERT_TRUE(headerTimestamp.has_value());
        EXPECT_EQ(event.timestamp, *headerTimestamp);
      });
  txn_->sendHeadersWithEOM(response);

  EXPECT_CALL(*observer, detached(Eq(txn_->getObserverAccessor()))).Times(1);
  txn_->removeObserver(observer.get());
}

TEST_F(HTTPTransactionObservabilityTest,
       ObserverAttachedByTransportCallbackReceivesBodyBytesGenerated) {
  HTTPMessage response;
  response.setStatusCode(200);
  EXPECT_CALL(transport_, sendHeaders(txn_.get(), _, _, false))
      .WillOnce(
          [](HTTPTransaction*, const HTTPMessage&, HTTPHeaderSize* size, bool) {
            size->compressed = 1;
          });
  txn_->sendHeaders(response);

  auto observer = std::make_unique<NiceMock<MockHTTPTransactionObserver>>(
      MockHTTPTransactionObserver::EventSetBuilder()
          .enable(MockHTTPTransactionObserver::Events::TxnBytes)
          .build());
  NiceMock<MockHTTPTransactionTransportCallback> transportCallback;
  txn_->setTransportCallback(&transportCallback);

  constexpr size_t kBodyLength = 100;
  constexpr size_t kEncodedLength = 102;
  EXPECT_CALL(transport_, notifyEgressBodyBuffered(kBodyLength));
  EXPECT_CALL(transport_, notifyPendingEgress());
  txn_->sendBody(folly::IOBuf::copyBuffer(std::string(kBodyLength, 'a')));

  EXPECT_CALL(transport_,
              notifyEgressBodyBuffered(-static_cast<int64_t>(kBodyLength)));
  EXPECT_CALL(transport_, sendBody(txn_.get(), _, false, false))
      .WillOnce(Return(HTTPTransaction::Transport::SendBodyResult{
          .encodedSize = kEncodedLength,
          .bodyByteStreamRange = BodyByteStreamRange::Builder()
                                     .setStreamId(1)
                                     .setBodyOffset(0)
                                     .setStreamOffset(2)
                                     .setLength(kBodyLength)
                                     .build()}));
  EXPECT_CALL(transportCallback, bodyBytesGenerated(kEncodedLength))
      .WillOnce([&] {
        EXPECT_CALL(*observer, attached(Eq(txn_->getObserverAccessor())));
        txn_->addObserver(observer.get());
      });
  EXPECT_CALL(*observer, onBytesEvent(_, _))
      .WillOnce([&](HTTPTransactionObserverAccessor* observerAccessor,
                    const TxnBytesEvent& event) {
        EXPECT_THAT(observerAccessor, Eq(txn_->getObserverAccessor()));
        EXPECT_THAT(event.type, Eq(TxnBytesEvent::Type::BODY_BYTES_GENERATED));
        EXPECT_THAT(event.maybeNumBytes, Optional(Eq(kEncodedLength)));
        EXPECT_THAT(event.maybeNumBodyBytes, Optional(Eq(kBodyLength)));
        ASSERT_TRUE(event.maybeBodyByteStreamRange.has_value());
        const auto& range = *event.maybeBodyByteStreamRange;
        EXPECT_THAT(range.streamId, Eq(1));
        EXPECT_THAT(range.bodyOffset, Eq(0));
        EXPECT_THAT(range.streamOffset, Eq(2));
        EXPECT_THAT(range.length, Eq(kBodyLength));
      });
  txn_->onWriteReady(kBodyLength, 1.0);

  EXPECT_CALL(*observer, detached(Eq(txn_->getObserverAccessor())));
  txn_->removeObserver(observer.get());
  txn_->setTransportCallback(nullptr);
}

TEST_F(HTTPTransactionObservabilityTest,
       AbortFallbackReportsLocalForCodecError) {
  auto observer = addMockTxnObserver(
      MockHTTPTransactionObserver::EventSetBuilder()
          .enable(MockHTTPTransactionObserver::Events::TxnAbort)
          .build());
  HTTPException ex(HTTPException::Direction::INGRESS_AND_EGRESS, "codec error");
  ex.setCodecStatusCode(ErrorCode::PROTOCOL_ERROR);

  EXPECT_CALL(
      *observer,
      onAbortEvent(
          Eq(txn_->getObserverAccessor()),
          AllOf(
              Field(&HTTPTransactionObserverInterface::TxnAbortEvent::initiator,
                    HTTPTransactionObserverInterface::TxnAbortEvent::Initiator::
                        LOCAL),
              Field(&HTTPTransactionObserverInterface::TxnAbortEvent::direction,
                    HTTPException::Direction::INGRESS_AND_EGRESS),
              Field(
                  &HTTPTransactionObserverInterface::TxnAbortEvent::codecError,
                  Optional(Eq(ErrorCode::PROTOCOL_ERROR))))));
  EXPECT_CALL(transport_, sendAbort(txn_.get(), ErrorCode::PROTOCOL_ERROR));
  EXPECT_CALL(transport_, detach(txn_.get())).WillOnce([this] {
    txn_.reset();
  });
  EXPECT_CALL(*observer, destroyed(Eq(txn_->getObserverAccessor()), _));
  txn_->onError(ex);
}

TEST_F(HTTPTransactionObservabilityTest,
       AbortFallbackReportsLocalForHttpStatusError) {
  auto observer = addMockTxnObserver(
      MockHTTPTransactionObserver::EventSetBuilder()
          .enable(MockHTTPTransactionObserver::Events::TxnAbort)
          .build());
  HTTPException ex(HTTPException::Direction::INGRESS, "bad request");
  ex.setHttpStatusCode(400);

  EXPECT_CALL(
      *observer,
      onAbortEvent(
          Eq(txn_->getObserverAccessor()),
          AllOf(
              Field(&HTTPTransactionObserverInterface::TxnAbortEvent::initiator,
                    HTTPTransactionObserverInterface::TxnAbortEvent::Initiator::
                        LOCAL),
              Field(&HTTPTransactionObserverInterface::TxnAbortEvent::direction,
                    HTTPException::Direction::INGRESS))));
  txn_->onError(ex);

  EXPECT_CALL(*observer, detached(Eq(txn_->getObserverAccessor())));
  txn_->removeObserver(observer.get());
}

TEST_F(HTTPTransactionObservabilityTest,
       AbortFallbackReportsPeerForStreamUnacknowledged) {
  auto observer = addMockTxnObserver(
      MockHTTPTransactionObserver::EventSetBuilder()
          .enable(MockHTTPTransactionObserver::Events::TxnAbort)
          .build());
  HTTPException ex(HTTPException::Direction::INGRESS_AND_EGRESS, "goaway");
  ex.setProxygenError(kErrorStreamUnacknowledged);

  EXPECT_CALL(
      *observer,
      onAbortEvent(
          Eq(txn_->getObserverAccessor()),
          AllOf(
              Field(&HTTPTransactionObserverInterface::TxnAbortEvent::initiator,
                    HTTPTransactionObserverInterface::TxnAbortEvent::Initiator::
                        PEER),
              Field(&HTTPTransactionObserverInterface::TxnAbortEvent::
                        proxygenError,
                    kErrorStreamUnacknowledged))));
  EXPECT_CALL(transport_, detach(txn_.get())).WillOnce([this] {
    txn_.reset();
  });
  EXPECT_CALL(*observer, destroyed(Eq(txn_->getObserverAccessor()), _));
  txn_->onError(ex);
}

TEST_F(HTTPTransactionObservabilityTest,
       AbortFallbackIgnoresIngressErrorAfterEOMWithoutWindowWait) {
  txn_->setHandler(&handler_);
  auto observer = addMockTxnObserver(
      MockHTTPTransactionObserver::EventSetBuilder()
          .enable(MockHTTPTransactionObserver::Events::TxnAbort)
          .build());
  auto req = std::make_unique<HTTPMessage>();
  req->setMethod(HTTPMethod::GET);
  req->setURL("/");
  txn_->onIngressHeadersComplete(std::move(req));
  txn_->onIngressEOM();

  HTTPException ex(HTTPException::Direction::INGRESS, "late ingress error");
  ex.setProxygenError(kErrorTimeout);
  EXPECT_CALL(*observer, onAbortEvent(_, _)).Times(0);
  txn_->onError(ex);

  EXPECT_CALL(*observer, detached(Eq(txn_->getObserverAccessor())));
  txn_->removeObserver(observer.get());
  txn_->setHandler(nullptr);
}

TEST_F(HTTPTransactionObservabilityTest,
       AbortFallbackIgnoresEgressErrorAfterEgressComplete) {
  txn_->setHandler(&handler_);
  auto observer = addMockTxnObserver(
      MockHTTPTransactionObserver::EventSetBuilder()
          .enable(MockHTTPTransactionObserver::Events::TxnAbort)
          .build());
  HTTPMessage resp;
  resp.setStatusCode(200);
  EXPECT_CALL(transport_, sendHeaders(txn_.get(), _, _, true));
  txn_->sendHeadersWithEOM(resp);

  HTTPException egressEof(HTTPException::Direction::EGRESS, "egress eof");
  egressEof.setProxygenError(kErrorEOF);
  EXPECT_CALL(*observer, onAbortEvent(_, _)).Times(0);
  txn_->onError(egressEof);

  // The ignored egress EOF must not trip the one-shot latch for a real abort.
  HTTPException connReset(HTTPException::Direction::INGRESS_AND_EGRESS,
                          "connection reset");
  connReset.setProxygenError(kErrorConnectionReset);
  EXPECT_CALL(
      *observer,
      onAbortEvent(
          Eq(txn_->getObserverAccessor()),
          AllOf(
              Field(&HTTPTransactionObserverInterface::TxnAbortEvent::initiator,
                    HTTPTransactionObserverInterface::TxnAbortEvent::Initiator::
                        CONNECTION),
              Field(&HTTPTransactionObserverInterface::TxnAbortEvent::
                        proxygenError,
                    kErrorConnectionReset))));
  EXPECT_CALL(transport_, detach(txn_.get())).WillOnce([this] {
    txn_.reset();
  });
  EXPECT_CALL(*observer, destroyed(Eq(txn_->getObserverAccessor()), _));
  txn_->onError(connReset);
}

TEST_F(HTTPTransactionObservabilityTest,
       AbortFallbackConvertsIngressErrorAfterEOMWhileExpectingWindowUpdate) {
  // Replace txn_ with a flow-controlled transaction with a 100-byte send
  // window so egress blocks waiting for a window update.
  EXPECT_CALL(transport_, detach(txn_.get()));
  EXPECT_CALL(transport_, sendAbort(txn_.get(), _));
  txn_->sendAbort();
  txn_ = std::make_unique<HTTPTransaction>(TransportDirection::DOWNSTREAM,
                                           HTTPCodec::StreamID(3),
                                           0,
                                           transport_,
                                           txnEgressQueue_,
                                           &evb_.timer(),
                                           folly::none,
                                           nullptr,
                                           true /* useFlowControl */,
                                           65536 /* receiveInitialWindowSize */,
                                           100 /* sendInitialWindowSize */);

  txn_->setHandler(&handler_);
  auto observer = addMockTxnObserver(
      MockHTTPTransactionObserver::EventSetBuilder()
          .enable(MockHTTPTransactionObserver::Events::TxnAbort)
          .build());
  auto req = std::make_unique<HTTPMessage>();
  req->setMethod(HTTPMethod::GET);
  req->setURL("/");
  txn_->onIngressHeadersComplete(std::move(req));
  txn_->onIngressEOM();

  HTTPMessage resp;
  resp.setStatusCode(200);
  EXPECT_CALL(transport_, sendHeaders(txn_.get(), _, _, false));
  txn_->sendHeaders(resp);
  EXPECT_CALL(transport_, notifyEgressBodyBuffered(_)).Times(AtLeast(1));
  EXPECT_CALL(transport_, notifyPendingEgress()).Times(AtLeast(1));
  txn_->sendBody(folly::IOBuf::copyBuffer(std::string(150, 'a')));
  EXPECT_CALL(transport_, sendBody(txn_.get(), _, false, false))
      .WillOnce(Return(
          HTTPTransaction::Transport::SendBodyResult{.encodedSize = 100}));
  txn_->onWriteReady(100, 1.0);

  HTTPException ex(HTTPException::Direction::INGRESS, "ingress eof");
  ex.setProxygenError(kErrorEOF);
  EXPECT_CALL(
      *observer,
      onAbortEvent(
          Eq(txn_->getObserverAccessor()),
          AllOf(
              Field(&HTTPTransactionObserverInterface::TxnAbortEvent::initiator,
                    HTTPTransactionObserverInterface::TxnAbortEvent::Initiator::
                        CONNECTION),
              Field(&HTTPTransactionObserverInterface::TxnAbortEvent::direction,
                    HTTPException::Direction::INGRESS_AND_EGRESS),
              Field(&HTTPTransactionObserverInterface::TxnAbortEvent::
                        proxygenError,
                    kErrorEOF))));
  EXPECT_CALL(transport_, sendAbort(txn_.get(), ErrorCode::FLOW_CONTROL_ERROR));
  EXPECT_CALL(transport_, detach(txn_.get())).WillOnce([this] {
    txn_.reset();
  });
  EXPECT_CALL(*observer, destroyed(Eq(txn_->getObserverAccessor()), _));
  txn_->onError(ex);
}

TEST_F(HTTPTransactionObservabilityTest,
       HeaderBytesGeneratedReportsTheHeaderBlockApartFromEncoderBytes) {
  auto observer = addMockTxnObserver(
      MockHTTPTransactionObserver::EventSetBuilder()
          .enable(MockHTTPTransactionObserver::Events::TxnBytes)
          .build());
  HTTPMessage response;
  response.setStatusCode(200);
  // As from QPACK: 40 encoder stream bytes and a 20-byte header block.
  EXPECT_CALL(transport_, sendHeaders(txn_.get(), _, _, false))
      .WillOnce(
          [](HTTPTransaction*, const HTTPMessage&, HTTPHeaderSize* size, bool) {
            size->compressed = 60;
            size->compressedBlock = 20;
          });
  EXPECT_CALL(*observer, onBytesEvent(_, _))
      .WillOnce(
          [](HTTPTransactionObserverAccessor*, const TxnBytesEvent& event) {
            EXPECT_THAT(event.type,
                        Eq(TxnBytesEvent::Type::HEADER_BYTES_GENERATED));
            EXPECT_THAT(event.maybeNumBytes, Optional(Eq(60)));
            EXPECT_THAT(event.maybeNumHeaderBlockBytes, Optional(Eq(20)));
          });
  txn_->sendHeaders(response);

  EXPECT_CALL(*observer, detached(Eq(txn_->getObserverAccessor()))).Times(1);
  txn_->removeObserver(observer.get());
}

TEST_F(HTTPTransactionObservabilityTest,
       HeaderBytesGeneratedOmitsABlockSizeLargerThanTheMessage) {
  auto observer = addMockTxnObserver(
      MockHTTPTransactionObserver::EventSetBuilder()
          .enable(MockHTTPTransactionObserver::Events::TxnBytes)
          .build());
  HTTPMessage response;
  response.setStatusCode(200);
  // As from HPACK after a connection's first message, whose block size
  // accumulates over the connection.
  EXPECT_CALL(transport_, sendHeaders(txn_.get(), _, _, false))
      .WillOnce(
          [](HTTPTransaction*, const HTTPMessage&, HTTPHeaderSize* size, bool) {
            size->compressed = 40;
            size->compressedBlock = 100;
          });
  EXPECT_CALL(*observer, onBytesEvent(_, _))
      .WillOnce(
          [](HTTPTransactionObserverAccessor*, const TxnBytesEvent& event) {
            EXPECT_THAT(event.type,
                        Eq(TxnBytesEvent::Type::HEADER_BYTES_GENERATED));
            EXPECT_THAT(event.maybeNumBytes, Optional(Eq(40)));
            EXPECT_FALSE(event.maybeNumHeaderBlockBytes.has_value());
          });
  txn_->sendHeaders(response);

  EXPECT_CALL(*observer, detached(Eq(txn_->getObserverAccessor()))).Times(1);
  txn_->removeObserver(observer.get());
}
