/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * This source code is licensed under the BSD-style license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include <folly/portability/GTest.h>

#include <proxygen/lib/http/HTTPMessage.h>
#include <proxygen/lib/http/HTTPPriorityFunctions.h>

using namespace proxygen;

TEST(HTTPPriorityFunctionsTest, PriorityHeaderUrgencyOnly) {
  HTTPMessage req;

  // urgency only
  req.getHeaders().add(HTTP_HEADER_PRIORITY, "u=5");
  auto priority = httpPriorityFromHTTPMessage(req);
  ASSERT_TRUE(priority.hasValue());
  EXPECT_EQ(priority->urgency, 5);
  EXPECT_FALSE(priority->incremental);
  EXPECT_FALSE(priority->requiredBps.has_value());

  // urgency with other random fields
  req.getHeaders().set(HTTP_HEADER_PRIORITY, "u=3, true");
  priority = httpPriorityFromHTTPMessage(req);
  ASSERT_TRUE(priority.hasValue());
  EXPECT_EQ(priority->urgency, 3);
  EXPECT_FALSE(priority->incremental);
  EXPECT_FALSE(priority->requiredBps.has_value());
}

TEST(HTTPPriorityFunctionsTest, PriorityHeaderIncrementalOnly) {
  HTTPMessage req;

  // incremental only
  req.getHeaders().add(HTTP_HEADER_PRIORITY, "i");
  auto priority = httpPriorityFromHTTPMessage(req);
  ASSERT_TRUE(priority.hasValue());
  EXPECT_EQ(priority->urgency, 3);
  EXPECT_TRUE(priority->incremental);
  EXPECT_FALSE(priority->requiredBps.has_value());

  // incremental with other random fields
  req.getHeaders().set(HTTP_HEADER_PRIORITY, "i, true");
  priority = httpPriorityFromHTTPMessage(req);
  ASSERT_TRUE(priority.hasValue());
  EXPECT_EQ(priority->urgency, 3);
  EXPECT_TRUE(priority->incremental);
  EXPECT_FALSE(priority->requiredBps.has_value());

  // incremental with int "truthy" value
  req.getHeaders().set(HTTP_HEADER_PRIORITY, "i=?1");
  priority = httpPriorityFromHTTPMessage(req);
  ASSERT_TRUE(priority.hasValue());
  EXPECT_EQ(priority->urgency, 3);
  EXPECT_TRUE(priority->incremental);
  EXPECT_FALSE(priority->requiredBps.has_value());

  // incremental with int "falsy" value
  req.getHeaders().set(HTTP_HEADER_PRIORITY, "i=?0");
  priority = httpPriorityFromHTTPMessage(req);
  ASSERT_TRUE(priority.hasValue());
  EXPECT_EQ(priority->urgency, 3);
  EXPECT_FALSE(priority->incremental);
  EXPECT_FALSE(priority->requiredBps.has_value());
}

TEST(HTTPPriorityFunctionsTest, PriorityHeaderWhiteSpace) {
  HTTPMessage req;
  req.getHeaders().add(HTTP_HEADER_PRIORITY, "    ");
  auto priority = httpPriorityFromHTTPMessage(req);
  EXPECT_FALSE(priority.hasValue());

  req.getHeaders().set(HTTP_HEADER_PRIORITY, "u=4,  i ");
  priority = httpPriorityFromHTTPMessage(req);
  ASSERT_TRUE(priority.hasValue());
  EXPECT_EQ(priority->urgency, 4);
  EXPECT_TRUE(priority->incremental);
  EXPECT_FALSE(priority->requiredBps.has_value());
}

TEST(HTTPPriorityFunctionsTest, PriorityHeaderUrgencyAndIncremental) {
  HTTPMessage req;
  req.getHeaders().add(HTTP_HEADER_PRIORITY, "u=4,i");
  auto priority = httpPriorityFromHTTPMessage(req);
  ASSERT_TRUE(priority.hasValue());
  EXPECT_EQ(priority->urgency, 4);
  EXPECT_TRUE(priority->incremental);
  EXPECT_FALSE(priority->requiredBps.has_value());
}

TEST(HTTPPriorityFunctionsTest, PriorityHeaderUrgencyAndIncrementalUppercase) {
  HTTPMessage req;
  req.getHeaders().add(HTTP_HEADER_PRIORITY, "U=4, I");
  auto priority = httpPriorityFromHTTPMessage(req);
  EXPECT_FALSE(priority.hasValue());
}

TEST(HTTPPriorityFunctionsTest, PriorityHeaderBadUrgency) {
  HTTPMessage req;
  req.getHeaders().add(HTTP_HEADER_PRIORITY, "x=3");
  auto priority = httpPriorityFromHTTPMessage(req);
  EXPECT_FALSE(priority.hasValue());

  // same as above but with incremental flag
  req.getHeaders().set(HTTP_HEADER_PRIORITY, "x=2, i");
  priority = httpPriorityFromHTTPMessage(req);
  // default to u=3 if urgency is missing but incremental is present
  ASSERT_TRUE(priority.hasValue());
  EXPECT_EQ(priority->urgency, 3);
  EXPECT_TRUE(priority->incremental);
  EXPECT_FALSE(priority->requiredBps.has_value());

  // urgency > kMaxPriority should fail
  req.getHeaders().set(HTTP_HEADER_PRIORITY, "u=8");
  priority = httpPriorityFromHTTPMessage(req);
  EXPECT_FALSE(priority.hasValue());

  // urgency < kMinPriority should fail
  req.getHeaders().set(HTTP_HEADER_PRIORITY, "u=-2");
  priority = httpPriorityFromHTTPMessage(req);
  EXPECT_FALSE(priority.hasValue());

  // urgency non-integral type should fail
  req.getHeaders().set(HTTP_HEADER_PRIORITY, "u=banana,i");
  priority = httpPriorityFromHTTPMessage(req);
  EXPECT_FALSE(priority.hasValue());
}

TEST(HTTPPriorityFunctionsTest, PriorityHeaderBadIncremental) {
  HTTPMessage req;
  req.getHeaders().add(HTTP_HEADER_PRIORITY, "u=3, i=0");
  auto priority = httpPriorityFromHTTPMessage(req);
  EXPECT_FALSE(priority.hasValue());
}

TEST(HTTPPriorityFunctionsTest, PriorityHeaderBadPaused) {
  HTTPMessage req;
  req.getHeaders().add(HTTP_HEADER_PRIORITY, "u=3, p=0");
  auto priority = httpPriorityFromHTTPMessage(req);
  EXPECT_FALSE(priority.hasValue());
}

TEST(HTTPPriorityFunctionsTest, PriorityHeaderDefaultOrderId) {
  HTTPMessage req;
  req.getHeaders().add(HTTP_HEADER_PRIORITY, "u=3");
  auto priority = httpPriorityFromHTTPMessage(req);
  EXPECT_EQ(priority->orderId, 0);
  EXPECT_FALSE(priority->requiredBps.has_value());
}

TEST(HTTPPriorityFunctionsTest, PriorityHeaderCustomOrderId) {
  HTTPMessage req;
  req.getHeaders().add(HTTP_HEADER_PRIORITY, "u=3, o=100");
  auto priority = httpPriorityFromHTTPMessage(req);
  EXPECT_EQ(priority->urgency, 3);
  EXPECT_EQ(priority->orderId, 100);
  EXPECT_FALSE(priority->requiredBps.has_value());
}

TEST(HTTPPriorityFunctionsTest, PriorityHeaderDefaultUnpaused) {
  HTTPMessage req;
  req.getHeaders().add(HTTP_HEADER_PRIORITY, "u=3");
  auto priority = httpPriorityFromHTTPMessage(req);
  EXPECT_FALSE(priority->paused);
  EXPECT_FALSE(priority->requiredBps.has_value());
}

TEST(HTTPPriorityFunctionsTest, PriorityHeaderPaused) {
  HTTPMessage req;
  req.getHeaders().add(HTTP_HEADER_PRIORITY, "u=3, p");
  auto priority = httpPriorityFromHTTPMessage(req);
  EXPECT_TRUE(priority->paused);
  EXPECT_FALSE(priority->requiredBps.has_value());
}

TEST(HTTPPriorityFunctionsTest, PriorityHeaderRequiredRateValid) {
  HTTPMessage req;
  req.getHeaders().add(HTTP_HEADER_PRIORITY, "u=0, i, r=5000000");
  auto priority = httpPriorityFromHTTPMessage(req);
  ASSERT_TRUE(priority.hasValue());
  EXPECT_EQ(priority->urgency, 0);
  EXPECT_TRUE(priority->incremental);
  EXPECT_EQ(priority->requiredBps, 5000000);
}

TEST(HTTPPriorityFunctionsTest, PriorityHeaderRequiredRateZero) {
  HTTPMessage req;
  req.getHeaders().add(HTTP_HEADER_PRIORITY, "u=3, r=0");
  auto priority = httpPriorityFromHTTPMessage(req);
  ASSERT_TRUE(priority.hasValue());
  EXPECT_EQ(priority->urgency, 3);
  EXPECT_EQ(priority->requiredBps, 0);
}

TEST(HTTPPriorityFunctionsTest, PriorityHeaderRequiredRateOnly) {
  HTTPMessage req;
  req.getHeaders().add(HTTP_HEADER_PRIORITY, "r=1000000");
  auto priority = httpPriorityFromHTTPMessage(req);
  ASSERT_TRUE(priority.hasValue());
  EXPECT_EQ(priority->urgency, kDefaultHttpPriorityUrgency);
  EXPECT_FALSE(priority->incremental);
  EXPECT_EQ(priority->requiredBps, 1000000);
}

TEST(HTTPPriorityFunctionsTest, PriorityHeaderBadRequiredRate) {
  HTTPMessage req;

  // A negative or non-integer value leaves the rate unset and keeps the rest
  // of the header.
  req.getHeaders().add(HTTP_HEADER_PRIORITY, "u=3, r=-100");
  auto priority = httpPriorityFromHTTPMessage(req);
  ASSERT_TRUE(priority.hasValue());
  EXPECT_EQ(*priority, HTTPPriority(3, false));

  req.getHeaders().set(HTTP_HEADER_PRIORITY, "u=5, i, r=1.5");
  priority = httpPriorityFromHTTPMessage(req);
  ASSERT_TRUE(priority.hasValue());
  EXPECT_EQ(*priority, HTTPPriority(5, true));

  // A bare token fails at the structured header parsing level.
  req.getHeaders().set(HTTP_HEADER_PRIORITY, "u=5, i, r=invalid");
  priority = httpPriorityFromHTTPMessage(req);
  EXPECT_FALSE(priority.hasValue());

  // A header whose only parameter is an unusable rate has nothing to apply.
  req.getHeaders().set(HTTP_HEADER_PRIORITY, "r=-100");
  priority = httpPriorityFromHTTPMessage(req);
  EXPECT_FALSE(priority.hasValue());

  // uppercase R fails at structured header parsing level
  req.getHeaders().set(HTTP_HEADER_PRIORITY, "u=3, R=5000000");
  priority = httpPriorityFromHTTPMessage(req);
  EXPECT_FALSE(priority.hasValue());
}

TEST(HTTPPriorityFunctionsTest, PriorityHeaderRequiredRateLarge) {
  HTTPMessage req;
  // 100 Gbps
  req.getHeaders().add(HTTP_HEADER_PRIORITY, "u=0, r=100000000000");
  auto priority = httpPriorityFromHTTPMessage(req);
  ASSERT_TRUE(priority.hasValue());
  EXPECT_EQ(priority->urgency, 0);
  EXPECT_EQ(priority->requiredBps, 100000000000ULL);
}

TEST(HTTPPriorityFunctionsTest, PriorityHeaderRequiredRateZeroVsOmitted) {
  HTTPMessage req;
  // r=0 is a rate set to 0, which a peer can send by mistake.
  req.getHeaders().add(HTTP_HEADER_PRIORITY, "u=3, r=0, b=0");
  auto withZero = httpPriorityFromHTTPMessage(req);
  ASSERT_TRUE(withZero.hasValue());
  EXPECT_EQ(withZero->requiredBps, std::optional<uint64_t>(0));
  EXPECT_EQ(withZero->burstBytes, std::optional<uint64_t>(0));
  // Omitted r and b leave them unset.
  req.getHeaders().set(HTTP_HEADER_PRIORITY, "u=3");
  auto withOmitted = httpPriorityFromHTTPMessage(req);
  ASSERT_TRUE(withOmitted.hasValue());
  EXPECT_FALSE(withOmitted->requiredBps.has_value());
  EXPECT_FALSE(withOmitted->burstBytes.has_value());
  EXPECT_FALSE(*withZero == *withOmitted);
}

TEST(HTTPPriorityFunctionsTest, PriorityHeaderAllParameters) {
  HTTPMessage req;
  req.getHeaders().add(HTTP_HEADER_PRIORITY, "u=2, i, o=50, p, r=10000000");
  auto priority = httpPriorityFromHTTPMessage(req);
  ASSERT_TRUE(priority.hasValue());
  EXPECT_EQ(priority->urgency, 2);
  EXPECT_TRUE(priority->incremental);
  EXPECT_EQ(priority->orderId, 50);
  EXPECT_TRUE(priority->paused);
  EXPECT_EQ(priority->requiredBps, 10000000);
}

TEST(HTTPPriorityFunctionsTest, PriorityToStringWithRequiredRate) {
  HTTPPriority prio(0, true, 0, false, 5000000);
  std::string result = httpPriorityToString(prio);
  EXPECT_EQ(result, "u=0,i,r=5000000");
}

TEST(HTTPPriorityFunctionsTest, PriorityToStringNoRequiredRate) {
  EXPECT_EQ(httpPriorityToString(HTTPPriority(3, false)), "u=3");
  EXPECT_EQ(httpPriorityToString(HTTPPriority(3, false, 0, false, 0)),
            "u=3,r=0");
}

TEST(HTTPPriorityFunctionsTest, PriorityEqualityWithRequiredRate) {
  HTTPPriority a(1, true, 10, false, 5000000);
  HTTPPriority b(1, true, 10, false, 5000000);
  HTTPPriority c(1, true, 10, false, 6000000);
  HTTPPriority d(1, true, 10, false, 0);
  HTTPPriority e(1, true, 10, false);
  EXPECT_TRUE(a == b);
  EXPECT_FALSE(a == c);
  EXPECT_FALSE(a == d);
  EXPECT_FALSE(d == e);
}

TEST(HTTPPriorityFunctionsTest, PriorityHeaderBurst) {
  HTTPMessage req;
  req.getHeaders().add(HTTP_HEADER_PRIORITY, "u=0, i, r=5000000, b=750000");
  auto priority = httpPriorityFromHTTPMessage(req);
  ASSERT_TRUE(priority);
  EXPECT_EQ(*priority, HTTPPriority(0, true, 0, false, 5000000, 750000));
}

TEST(HTTPPriorityFunctionsTest, PriorityHeaderBurstWithoutRate) {
  HTTPMessage req;
  req.getHeaders().add(HTTP_HEADER_PRIORITY, "b=750000");
  auto priority = httpPriorityFromHTTPMessage(req);
  ASSERT_TRUE(priority);
  EXPECT_EQ(
      *priority,
      HTTPPriority(
          kDefaultHttpPriorityUrgency, false, 0, false, std::nullopt, 750000));
}

TEST(HTTPPriorityFunctionsTest, PriorityHeaderBadBurstIsIgnored) {
  for (const auto* header : {"u=3, r=1000, b=-5", "u=3, r=1000, b=1.5"}) {
    HTTPMessage req;
    req.getHeaders().add(HTTP_HEADER_PRIORITY, header);
    auto priority = httpPriorityFromHTTPMessage(req);
    ASSERT_TRUE(priority) << header;
    EXPECT_EQ(*priority, HTTPPriority(3, false, 0, false, 1000)) << header;
  }
}

TEST(HTTPPriorityFunctionsTest, PriorityToStringWritesRateAndBurstWhenSet) {
  EXPECT_EQ(
      httpPriorityToString(HTTPPriority(0, true, 0, false, 5000000, 750000)),
      "u=0,i,r=5000000,b=750000");
  EXPECT_EQ(httpPriorityToString(
                HTTPPriority(0, true, 0, false, std::nullopt, 750000)),
            "u=0,i,b=750000");
}

TEST(HTTPPriorityFunctionsTest, PriorityEqualityWithBurst) {
  HTTPPriority a(1, true, 10, false, 5000000, 750000);
  HTTPPriority b(1, true, 10, false, 5000000, 750000);
  HTTPPriority c(1, true, 10, false, 5000000, 0);
  EXPECT_TRUE(a == b);
  EXPECT_FALSE(a == c);
}
