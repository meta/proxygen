/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * This source code is licensed under the BSD-style license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <cstdint>
#include <folly/Optional.h>
#include <proxygen/lib/http/HTTPException.h>
#include <proxygen/lib/http/HTTPMessage.h>
#include <proxygen/lib/utils/Time.h>

namespace proxygen {

class HTTPTransactionObserverAccessor;

/**
 * Observer of HTTP transaction events.
 */
class HTTPTransactionObserverInterface {
 public:
  virtual ~HTTPTransactionObserverInterface() = default;

  enum class Events {
    TxnBytes = 1,
    TxnPriority = 2,
    TxnAbort = 3,
    TxnEgressSupply = 4,
    TxnTrailers = 5,
  };

  struct TxnBytesEvent {
    /**
     * Where one write's body payload landed on a transport stream: `length`
     * payload bytes starting at body offset `bodyOffset` were written at
     * stream offset `streamOffset` of stream `streamId`.
     */
    struct BodyByteStreamRange {
      uint64_t streamId;
      uint64_t bodyOffset;
      uint64_t streamOffset;
      size_t length;

      struct BuilderFields {
        folly::Optional<uint64_t> maybeStreamId;
        folly::Optional<uint64_t> maybeBodyOffset;
        folly::Optional<uint64_t> maybeStreamOffset;
        folly::Optional<size_t> maybeLength;
        explicit BuilderFields() = default;
      };

      struct Builder : private BuilderFields {
        Builder&& setStreamId(uint64_t streamIdIn);
        Builder&& setBodyOffset(uint64_t bodyOffsetIn);
        Builder&& setStreamOffset(uint64_t streamOffsetIn);
        Builder&& setLength(size_t lengthIn);
        BodyByteStreamRange build() &&;
        explicit Builder() = default;
      };

      explicit BodyByteStreamRange(BuilderFields& builderFields);
    };

    /**
     * The QUIC packet that first carried a tracked byte, and the send time the
     * transport recorded when writing it. `txTime` doesn't prove the packet
     * left the host; the event's `timestamp` is when the event was built,
     * after that write.
     */
    struct TxPacketInfo {
      uint64_t packetNum;
      proxygen::TimePoint txTime;
    };

    enum class Type : uint8_t {
      LAST_HEADER_BYTE_READ,
      BODY_BYTES_READ,
      FIRST_HEADER_BYTE_WRITE,
      FIRST_BODY_BYTE_WRITE,
      FIRST_BODY_BYTE_ACK,
      LAST_BODY_BYTE_WRITE,
      LAST_BODY_BYTE_ACK,
      BODY_BYTES_GENERATED,
      HEADER_BYTES_GENERATED,
      // When the transport reports TX of the bytes FIRST_BODY_BYTE_ACK and
      // LAST_BODY_BYTE_ACK track. On HTTP/3 those are the first byte of the
      // first DATA frame, its header, and the stream's last byte or FIN, so
      // the packet may carry only that header or only the FIN, and
      // LAST_BODY_BYTE_TX also fires for a response without a body. On
      // HTTP/1.1 and HTTP/2 they fire only when the session's byte event
      // tracker reports TX, as one driven by kernel TX timestamps does, and
      // carry no packet info.
      FIRST_BODY_BYTE_TX,
      LAST_BODY_BYTE_TX,
    };

    const proxygen::TimePoint timestamp;
    const Type type;
    // For BODY_BYTES_GENERATED, each event describes one transport write:
    // `maybeNumBytes` is its encoded size, `maybeNumBodyBytes` the payload
    // bytes inside it, and `maybeBodyByteStreamRange` where that payload
    // landed on the stream, when the transport knows. EOM bytes written on
    // their own are an event with zero body bytes.
    const folly::Optional<size_t> maybeNumBytes;
    const folly::Optional<size_t> maybeNumBodyBytes;
    // For HEADER_BYTES_GENERATED from a codec that compresses headers, the
    // encoded header block alone: `maybeNumBytes` counts it together with any
    // bytes the encoder wrote elsewhere, such as on the HTTP/3 QPACK encoder
    // stream. Unset when the codec reports no block size of the message's
    // own, as for HTTP/1.x and for HTTP/2 messages after a connection's first.
    const folly::Optional<size_t> maybeNumHeaderBlockBytes;
    const folly::Optional<std::reference_wrapper<const HTTPMessage>>
        maybeHeadersRef;
    const folly::Optional<BodyByteStreamRange> maybeBodyByteStreamRange;
    // For FIRST_BODY_BYTE_TX and LAST_BODY_BYTE_TX, the packet that first
    // carried the byte, when the transport reports it.
    const folly::Optional<TxPacketInfo> maybeTxPacketInfo;

    TxnBytesEvent(TxnBytesEvent&&) = delete;
    TxnBytesEvent& operator=(const TxnBytesEvent&) = delete;
    TxnBytesEvent& operator=(TxnBytesEvent&& rhs) = delete;
    TxnBytesEvent(const TxnBytesEvent&) = delete;

    struct BuilderFields {
      folly::Optional<std::reference_wrapper<const proxygen::TimePoint>>
          maybeTimestampRef;
      Type type;
      size_t numBytes;
      folly::Optional<size_t> numBodyBytes;
      folly::Optional<size_t> numHeaderBlockBytes;
      folly::Optional<std::reference_wrapper<const HTTPMessage>>
          maybeHeadersRef;
      folly::Optional<BodyByteStreamRange> maybeBodyByteStreamRange;
      folly::Optional<TxPacketInfo> maybeTxPacketInfo;
      explicit BuilderFields() = default;
    };

    struct Builder : public BuilderFields {
      Builder&& setTimestamp(const proxygen::TimePoint& timestampIn);
      Builder&& setType(Type typeIn);
      Builder&& setNumBytes(const size_t numBytes);
      Builder&& setNumBodyBytes(size_t numBodyBytesIn);
      Builder&& setNumHeaderBlockBytes(size_t numHeaderBlockBytesIn);
      Builder&& setHeaders(const proxygen::HTTPMessage& headersIn);
      Builder&& setBodyByteStreamRange(
          const BodyByteStreamRange& bodyByteStreamRangeIn);
      Builder&& setTxPacketInfo(const TxPacketInfo& txPacketInfoIn);
      TxnBytesEvent build() &&;
      explicit Builder() = default;
    };

    // Use builder to construct
    explicit TxnBytesEvent(const BuilderFields& builderFields);
  };

  /**
   * A new HTTP priority for the transaction: one the session applied to
   * egress scheduling, or one the peer requested that the session did not
   * apply (see `applied`).
   */
  struct TxnPriorityEvent {
    // What the applied priority came from.
    enum class Source : uint8_t {
      // The Priority header of the request message.
      REQUEST_HEADER,
      // The Priority header of a response message.
      RESPONSE_HEADER,
      // A PRIORITY_UPDATE frame that arrived before the request headers,
      // applied once they arrived. It overrides the request header.
      BUFFERED_PRIORITY_UPDATE,
      // A PRIORITY_UPDATE frame that arrived after the request headers.
      PRIORITY_UPDATE,
      // The local application (`HTTPTransaction::updateAndSendPriority`).
      LOCAL,
    };

    TxnPriorityEvent(const proxygen::TimePoint& timestampIn,
                     const HTTPPriority& priorityIn,
                     Source sourceIn,
                     bool appliedIn)
        : timestamp(timestampIn),
          priority(priorityIn),
          source(sourceIn),
          applied(appliedIn) {
    }

    proxygen::TimePoint timestamp;
    HTTPPriority priority;
    Source source;
    // Whether the session applied `priority` to egress scheduling. False
    // means the peer requested this priority and the session did not apply
    // it: `HTTPSession` (HTTP/1.x and HTTP/2) does not schedule by priority,
    // and `HQSession` defers it while the transaction is rate demoted. A
    // deferred priority is applied when demotion ends, reported as `LOCAL`.
    bool applied;
  };

  /**
   * The transaction ended abnormally: an endpoint reset or cancelled its
   * stream, or the connection under it closed or failed. Reported once per
   * transaction, for the first such end; the errors and aborts that follow it
   * on the same transaction are not reported.
   */
  struct TxnAbortEvent {
    // Who ended the transaction.
    enum class Initiator : uint8_t {
      // This endpoint: the handler aborted the transaction, or the session
      // aborted it after a timeout, a local HTTP/3 stream write error, or a
      // protocol error it detected.
      LOCAL,
      // The peer reset, cancelled or refused the stream.
      PEER,
      // The connection closed or failed under the transaction from either
      // side (including transport-level write errors on HTTP/1.x and HTTP/2).
      CONNECTION,
    };

    const proxygen::TimePoint timestamp;
    const Initiator initiator;
    // The half of the stream the abort ended, from this endpoint's view. A
    // peer's HTTP/3 RESET_STREAM ends INGRESS (the peer stopped sending), its
    // HTTP/3 STOP_SENDING ends EGRESS (the peer stopped reading), and an
    // HTTP/2 RST_STREAM ends both. A local abort with NO_ERROR, which only
    // stops the request after the response's EOM, is not reported.
    const HTTPException::Direction direction;
    // proxygen's classification of the error; kErrorNone when no proxygen
    // classification applies (for example, a handler abort or a codec-only
    // error).
    const ProxygenError proxygenError;
    // The HTTP/2-style code: the peer's RST_STREAM code, the code this
    // endpoint aborted with, or the code the session mapped a peer's HTTP/3
    // code to.
    const folly::Optional<ErrorCode> codecError;
    // The HTTP/3 application error code: the peer's STOP_SENDING or
    // RESET_STREAM code, or the connection close code on CONNECTION aborts.
    const folly::Optional<HTTP3::ErrorCode> http3Error;

    struct BuilderFields {
      folly::Optional<std::reference_wrapper<const proxygen::TimePoint>>
          maybeTimestampRef;
      folly::Optional<Initiator> maybeInitiator;
      folly::Optional<HTTPException::Direction> maybeDirection;
      folly::Optional<ProxygenError> maybeProxygenError;
      folly::Optional<ErrorCode> codecError;
      folly::Optional<HTTP3::ErrorCode> http3Error;
      explicit BuilderFields() = default;
    };

    struct Builder : public BuilderFields {
      Builder&& setTimestamp(const proxygen::TimePoint& timestampIn);
      Builder&& setInitiator(Initiator initiatorIn);
      Builder&& setDirection(HTTPException::Direction directionIn);
      Builder&& setProxygenError(ProxygenError proxygenErrorIn);
      Builder&& setCodecError(ErrorCode codecErrorIn);
      Builder&& setHttp3Error(HTTP3::ErrorCode http3ErrorIn);
      TxnAbortEvent build() &&;
      explicit Builder() = default;
    };

    // Use builder to construct
    explicit TxnAbortEvent(const BuilderFields& builderFields);
    ~TxnAbortEvent() = default;
    TxnAbortEvent(const TxnAbortEvent&) = delete;
    TxnAbortEvent(TxnAbortEvent&&) = delete;
    TxnAbortEvent& operator=(const TxnAbortEvent&) = delete;
    TxnAbortEvent& operator=(TxnAbortEvent&&) = delete;
  };

  /**
   * The transaction's handler supplied egress: body bytes, or the end of the
   * message. Reported from sendBody() and sendEOM() before the transaction
   * passes what was supplied to its transport, and right after the headers
   * when the handler sends headers with the EOM. Paired with
   * BODY_BYTES_GENERATED, which reports what the transport took, it tells
   * whether the transaction is waiting for its handler or for its transport.
   */
  struct TxnEgressSupplyEvent {
    enum class Type : uint8_t {
      BODY_SUPPLIED,
      EOM_SUPPLIED,
    };

    const proxygen::TimePoint timestamp;
    const Type type;
    // Body bytes the handler supplied; unset for EOM_SUPPLIED.
    const folly::Optional<uint64_t> maybeBodyBytes;

    struct BuilderFields {
      folly::Optional<std::reference_wrapper<const proxygen::TimePoint>>
          maybeTimestampRef;
      folly::Optional<Type> maybeType;
      folly::Optional<uint64_t> maybeBodyBytes;
      explicit BuilderFields() = default;
    };

    struct Builder : public BuilderFields {
      Builder&& setTimestamp(const proxygen::TimePoint& timestampIn);
      Builder&& setType(Type typeIn);
      Builder&& setBodyBytes(uint64_t bodyBytesIn);
      TxnEgressSupplyEvent build() &&;
      explicit Builder() = default;
    };

    // Use builder to construct
    explicit TxnEgressSupplyEvent(const BuilderFields& builderFields);
    ~TxnEgressSupplyEvent() = default;
    TxnEgressSupplyEvent(const TxnEgressSupplyEvent&) = delete;
    TxnEgressSupplyEvent(TxnEgressSupplyEvent&&) = delete;
    TxnEgressSupplyEvent& operator=(const TxnEgressSupplyEvent&) = delete;
    TxnEgressSupplyEvent& operator=(TxnEgressSupplyEvent&&) = delete;
  };

  /**
   * HTTP trailers received on ingress or handed to the transport when flushing
   * egress EOM. `trailers` is borrowed only for the duration of the callback;
   * observers must not retain references to it. Note: on egress, non-chunked
   * HTTP/1.x codecs may omit trailers when generating EOM.
   */
  struct TxnTrailersEvent {
    enum class MessageType : uint8_t {
      REQUEST,
      RESPONSE,
    };

    const proxygen::TimePoint timestamp;
    const HTTPHeaders& trailers;
    const MessageType messageType;

    ~TxnTrailersEvent() = default;
    TxnTrailersEvent(TxnTrailersEvent&&) = delete;
    TxnTrailersEvent& operator=(const TxnTrailersEvent&) = delete;
    TxnTrailersEvent& operator=(TxnTrailersEvent&&) = delete;
    TxnTrailersEvent(const TxnTrailersEvent&) = delete;

    struct BuilderFields {
      folly::Optional<std::reference_wrapper<const proxygen::TimePoint>>
          maybeTimestampRef;
      folly::Optional<std::reference_wrapper<const HTTPHeaders>>
          maybeTrailersRef;
      folly::Optional<MessageType> maybeMessageType;
      explicit BuilderFields() = default;
    };

    struct Builder : public BuilderFields {
      Builder&& setTimestamp(const proxygen::TimePoint& timestampIn);
      Builder&& setTrailers(const HTTPHeaders& trailersIn);
      Builder&& setMessageType(MessageType messageTypeIn);
      TxnTrailersEvent build() &&;
      explicit Builder() = default;
    };

    // Use builder to construct.
    explicit TxnTrailersEvent(const BuilderFields& builderFields);
  };

  virtual void onBytesEvent(HTTPTransactionObserverAccessor* /* txn */,
                            const TxnBytesEvent& /* event */) noexcept {
  }

  virtual void onPriorityEvent(HTTPTransactionObserverAccessor* /* txn */,
                               const TxnPriorityEvent& /* event */) noexcept {
  }

  virtual void onAbortEvent(HTTPTransactionObserverAccessor* /* txn */,
                            const TxnAbortEvent& /* event */) noexcept {
  }

  virtual void onEgressSupplyEvent(
      HTTPTransactionObserverAccessor* /* txn */,
      const TxnEgressSupplyEvent& /* event */) noexcept {
  }

  virtual void onTrailersEvent(HTTPTransactionObserverAccessor* /* txn */,
                               const TxnTrailersEvent& /* event */) noexcept {
  }
};

} // namespace proxygen
