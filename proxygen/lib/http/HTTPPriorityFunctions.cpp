/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * This source code is licensed under the BSD-style license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include <proxygen/lib/http/HTTPPriorityFunctions.h>

#include <proxygen/lib/http/structuredheaders/StructuredHeadersDecoder.h>

namespace proxygen {

namespace {
template <class T>
T getWithDefault(StructuredHeaders::Dictionary& dict,
                 const std::string& key,
                 T value,
                 bool& missing,
                 bool& malformed) {
  auto it = dict.find(key);
  if (it == dict.end()) {
    missing = true;
    return value;
  }

  try {
    return it->second.get<T>();
  } catch (const std::bad_variant_access&) {
    malformed = true;
    return value;
  }
}

// A parameter that must be a non-negative integer. It is unset when absent
// and, with `invalid` set, when malformed or negative, which leaves the rest
// of the header usable (RFC 9218, section 4).
std::optional<uint64_t> getNonNegativeInteger(
    StructuredHeaders::Dictionary& dict,
    const std::string& key,
    bool& invalid) {
  auto it = dict.find(key);
  if (it == dict.end()) {
    return std::nullopt;
  }
  int64_t value = 0;
  try {
    value = it->second.get<int64_t>();
  } catch (const std::bad_variant_access&) {
    invalid = true;
    return std::nullopt;
  }
  if (value < 0) {
    invalid = true;
    return std::nullopt;
  }
  return static_cast<uint64_t>(value);
}
} // namespace

folly::Optional<HTTPPriority> httpPriorityFromHTTPMessage(
    const HTTPMessage& message) {
  return httpPriorityFromString(
      message.getHeaders().getSingleOrEmpty(HTTP_HEADER_PRIORITY));
}

folly::Optional<HTTPPriority> httpPriorityFromString(
    folly::StringPiece priority) {
  if (priority.empty()) {
    return folly::none;
  }
  bool logBadHeader = false;
  SCOPE_EXIT {
    if (logBadHeader) {
      LOG_EVERY_N(ERROR, 100)
          << "Received ill-formated priority header=" << priority;
    }
  };
  StructuredHeadersDecoder decoder(priority);
  StructuredHeaders::Dictionary dict;
  auto ret = decoder.decodeDictionary(dict);
  if (ret != StructuredHeaders::DecodeError::OK) {
    logBadHeader = true;
    return folly::none;
  }

  bool uMissing = false;
  bool iMissing = false;
  bool oMissing = false;
  bool pMissing = false;
  bool malformed = false;

  auto urgency = getWithDefault<int64_t>(
      dict, "u", (int64_t)kDefaultHttpPriorityUrgency, uMissing, malformed);
  bool incremental = getWithDefault(dict, "i", false, iMissing, malformed);
  auto orderId = getWithDefault<int64_t>(dict, "o", 0, oMissing, malformed);
  auto paused = getWithDefault(dict, "p", false, pMissing, malformed);
  bool rInvalid = false;
  auto requiredBps = getNonNegativeInteger(dict, "r", rInvalid);
  bool bInvalid = false;
  auto burstBytes = getNonNegativeInteger(dict, "b", bInvalid);
  // An unusable r or b is still reported, though it no longer drops the
  // header.
  if (rInvalid || bInvalid) {
    logBadHeader = true;
  }

  if ((urgency > kMaxPriority || urgency < kMinPriority) || (orderId < 0) ||
      (uMissing && iMissing && oMissing && pMissing && !requiredBps &&
       !burstBytes) ||
      malformed) {
    logBadHeader = true;
    return folly::none;
  }

  return HTTPPriority(static_cast<uint8_t>(urgency),
                      incremental,
                      static_cast<uint32_t>(orderId),
                      paused,
                      requiredBps,
                      burstBytes);
}

} // namespace proxygen
