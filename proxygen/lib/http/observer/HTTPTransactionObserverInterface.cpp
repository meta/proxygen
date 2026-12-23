/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * This source code is licensed under the BSD-style license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include <proxygen/lib/http/observer/HTTPTransactionObserverInterface.h>

namespace proxygen {

HTTPTransactionObserverInterface::TxnBytesEvent::BodyByteStreamRange::Builder&&
HTTPTransactionObserverInterface::TxnBytesEvent::BodyByteStreamRange::Builder::
    setStreamId(uint64_t streamIdIn) {
  maybeStreamId = streamIdIn;
  return std::move(*this);
}

HTTPTransactionObserverInterface::TxnBytesEvent::BodyByteStreamRange::Builder&&
HTTPTransactionObserverInterface::TxnBytesEvent::BodyByteStreamRange::Builder::
    setBodyOffset(uint64_t bodyOffsetIn) {
  maybeBodyOffset = bodyOffsetIn;
  return std::move(*this);
}

HTTPTransactionObserverInterface::TxnBytesEvent::BodyByteStreamRange::Builder&&
HTTPTransactionObserverInterface::TxnBytesEvent::BodyByteStreamRange::Builder::
    setStreamOffset(uint64_t streamOffsetIn) {
  maybeStreamOffset = streamOffsetIn;
  return std::move(*this);
}

HTTPTransactionObserverInterface::TxnBytesEvent::BodyByteStreamRange::Builder&&
HTTPTransactionObserverInterface::TxnBytesEvent::BodyByteStreamRange::Builder::
    setLength(size_t lengthIn) {
  maybeLength = lengthIn;
  return std::move(*this);
}

HTTPTransactionObserverInterface::TxnBytesEvent::BodyByteStreamRange
HTTPTransactionObserverInterface::TxnBytesEvent::BodyByteStreamRange::Builder::
    build() && {
  return BodyByteStreamRange(*this);
}

HTTPTransactionObserverInterface::TxnBytesEvent::BodyByteStreamRange::
    BodyByteStreamRange(BuilderFields& builderFields)
    : streamId(*CHECK_NOTNULL(builderFields.maybeStreamId.get_pointer())),
      bodyOffset(*CHECK_NOTNULL(builderFields.maybeBodyOffset.get_pointer())),
      streamOffset(
          *CHECK_NOTNULL(builderFields.maybeStreamOffset.get_pointer())),
      length(*CHECK_NOTNULL(builderFields.maybeLength.get_pointer())) {
}

HTTPTransactionObserverInterface::TxnBytesEvent::Builder&&
HTTPTransactionObserverInterface::TxnBytesEvent::Builder::setTimestamp(
    const proxygen::TimePoint& timestampIn) {
  maybeTimestampRef = timestampIn;
  return std::move(*this);
}

HTTPTransactionObserverInterface::TxnBytesEvent::Builder&&
HTTPTransactionObserverInterface::TxnBytesEvent::Builder::setType(Type typeIn) {
  type = typeIn;
  return std::move(*this);
}

HTTPTransactionObserverInterface::TxnBytesEvent::Builder&&
HTTPTransactionObserverInterface::TxnBytesEvent::Builder::setNumBytes(
    const size_t numBytesIn) {
  numBytes = numBytesIn;
  return std::move(*this);
}

HTTPTransactionObserverInterface::TxnBytesEvent::Builder&&
HTTPTransactionObserverInterface::TxnBytesEvent::Builder::setNumBodyBytes(
    size_t numBodyBytesIn) {
  numBodyBytes = numBodyBytesIn;
  return std::move(*this);
}

HTTPTransactionObserverInterface::TxnBytesEvent::Builder&&
HTTPTransactionObserverInterface::TxnBytesEvent::Builder::
    setNumHeaderBlockBytes(size_t numHeaderBlockBytesIn) {
  numHeaderBlockBytes = numHeaderBlockBytesIn;
  return std::move(*this);
}

HTTPTransactionObserverInterface::TxnBytesEvent::Builder&&
HTTPTransactionObserverInterface::TxnBytesEvent::Builder::setHeaders(
    const HTTPMessage& headersIn) {
  maybeHeadersRef = headersIn;
  return std::move(*this);
}

HTTPTransactionObserverInterface::TxnBytesEvent::Builder&&
HTTPTransactionObserverInterface::TxnBytesEvent::Builder::
    setBodyByteStreamRange(const BodyByteStreamRange& bodyByteStreamRangeIn) {
  maybeBodyByteStreamRange = bodyByteStreamRangeIn;
  return std::move(*this);
}

HTTPTransactionObserverInterface::TxnBytesEvent::Builder&&
HTTPTransactionObserverInterface::TxnBytesEvent::Builder::setTxPacketInfo(
    const TxPacketInfo& txPacketInfoIn) {
  maybeTxPacketInfo = txPacketInfoIn;
  return std::move(*this);
}

HTTPTransactionObserverInterface::TxnBytesEvent
HTTPTransactionObserverInterface::TxnBytesEvent::Builder::build() && {
  return TxnBytesEvent(*this);
}

HTTPTransactionObserverInterface::TxnBytesEvent::TxnBytesEvent(
    const TxnBytesEvent::BuilderFields& builderFields)
    : timestamp(*CHECK_NOTNULL(builderFields.maybeTimestampRef.get_pointer())),
      type(builderFields.type),
      maybeNumBytes(builderFields.numBytes),
      maybeNumBodyBytes(builderFields.numBodyBytes),
      maybeNumHeaderBlockBytes(builderFields.numHeaderBlockBytes),
      maybeHeadersRef(builderFields.maybeHeadersRef),
      maybeBodyByteStreamRange(builderFields.maybeBodyByteStreamRange),
      maybeTxPacketInfo(builderFields.maybeTxPacketInfo) {
}

HTTPTransactionObserverInterface::TxnAbortEvent::Builder&&
HTTPTransactionObserverInterface::TxnAbortEvent::Builder::setTimestamp(
    const proxygen::TimePoint& timestampIn) {
  maybeTimestampRef = timestampIn;
  return std::move(*this);
}

HTTPTransactionObserverInterface::TxnAbortEvent::Builder&&
HTTPTransactionObserverInterface::TxnAbortEvent::Builder::setInitiator(
    Initiator initiatorIn) {
  maybeInitiator = initiatorIn;
  return std::move(*this);
}

HTTPTransactionObserverInterface::TxnAbortEvent::Builder&&
HTTPTransactionObserverInterface::TxnAbortEvent::Builder::setDirection(
    HTTPException::Direction directionIn) {
  maybeDirection = directionIn;
  return std::move(*this);
}

HTTPTransactionObserverInterface::TxnAbortEvent::Builder&&
HTTPTransactionObserverInterface::TxnAbortEvent::Builder::setProxygenError(
    ProxygenError proxygenErrorIn) {
  maybeProxygenError = proxygenErrorIn;
  return std::move(*this);
}

HTTPTransactionObserverInterface::TxnAbortEvent::Builder&&
HTTPTransactionObserverInterface::TxnAbortEvent::Builder::setCodecError(
    ErrorCode codecErrorIn) {
  codecError = codecErrorIn;
  return std::move(*this);
}

HTTPTransactionObserverInterface::TxnAbortEvent::Builder&&
HTTPTransactionObserverInterface::TxnAbortEvent::Builder::setHttp3Error(
    HTTP3::ErrorCode http3ErrorIn) {
  http3Error = http3ErrorIn;
  return std::move(*this);
}

HTTPTransactionObserverInterface::TxnAbortEvent
HTTPTransactionObserverInterface::TxnAbortEvent::Builder::build() && {
  return TxnAbortEvent(*this);
}

HTTPTransactionObserverInterface::TxnAbortEvent::TxnAbortEvent(
    const BuilderFields& builderFields)
    : timestamp(*CHECK_NOTNULL(builderFields.maybeTimestampRef.get_pointer())),
      initiator(*CHECK_NOTNULL(builderFields.maybeInitiator.get_pointer())),
      direction(*CHECK_NOTNULL(builderFields.maybeDirection.get_pointer())),
      proxygenError(
          *CHECK_NOTNULL(builderFields.maybeProxygenError.get_pointer())),
      codecError(builderFields.codecError),
      http3Error(builderFields.http3Error) {
}

HTTPTransactionObserverInterface::TxnEgressSupplyEvent::Builder&&
HTTPTransactionObserverInterface::TxnEgressSupplyEvent::Builder::setTimestamp(
    const proxygen::TimePoint& timestampIn) {
  maybeTimestampRef = timestampIn;
  return std::move(*this);
}

HTTPTransactionObserverInterface::TxnEgressSupplyEvent::Builder&&
HTTPTransactionObserverInterface::TxnEgressSupplyEvent::Builder::setType(
    Type typeIn) {
  maybeType = typeIn;
  return std::move(*this);
}

HTTPTransactionObserverInterface::TxnEgressSupplyEvent::Builder&&
HTTPTransactionObserverInterface::TxnEgressSupplyEvent::Builder::setBodyBytes(
    uint64_t bodyBytesIn) {
  maybeBodyBytes = bodyBytesIn;
  return std::move(*this);
}

HTTPTransactionObserverInterface::TxnEgressSupplyEvent
HTTPTransactionObserverInterface::TxnEgressSupplyEvent::Builder::build() && {
  return TxnEgressSupplyEvent(*this);
}

HTTPTransactionObserverInterface::TxnEgressSupplyEvent::TxnEgressSupplyEvent(
    const BuilderFields& builderFields)
    : timestamp(*CHECK_NOTNULL(builderFields.maybeTimestampRef.get_pointer())),
      type(*CHECK_NOTNULL(builderFields.maybeType.get_pointer())),
      maybeBodyBytes(builderFields.maybeBodyBytes) {
}

HTTPTransactionObserverInterface::TxnTrailersEvent::Builder&&
HTTPTransactionObserverInterface::TxnTrailersEvent::Builder::setTimestamp(
    const proxygen::TimePoint& timestampIn) {
  maybeTimestampRef = timestampIn;
  return std::move(*this);
}

HTTPTransactionObserverInterface::TxnTrailersEvent::Builder&&
HTTPTransactionObserverInterface::TxnTrailersEvent::Builder::setTrailers(
    const HTTPHeaders& trailersIn) {
  maybeTrailersRef = trailersIn;
  return std::move(*this);
}

HTTPTransactionObserverInterface::TxnTrailersEvent::Builder&&
HTTPTransactionObserverInterface::TxnTrailersEvent::Builder::setMessageType(
    MessageType messageTypeIn) {
  maybeMessageType = messageTypeIn;
  return std::move(*this);
}

HTTPTransactionObserverInterface::TxnTrailersEvent
HTTPTransactionObserverInterface::TxnTrailersEvent::Builder::build() && {
  return TxnTrailersEvent(*this);
}

HTTPTransactionObserverInterface::TxnTrailersEvent::TxnTrailersEvent(
    const TxnTrailersEvent::BuilderFields& builderFields)
    : timestamp(*CHECK_NOTNULL(builderFields.maybeTimestampRef.get_pointer())),
      trailers(*CHECK_NOTNULL(builderFields.maybeTrailersRef.get_pointer())),
      messageType(
          *CHECK_NOTNULL(builderFields.maybeMessageType.get_pointer())) {
}

} // namespace proxygen
