/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * This source code is licensed under the BSD-style license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include <folly/portability/GTest.h>
#include <proxygen/lib/utils/LogShim.h>

#include <cerrno>
#include <ios>
#include <map>
#include <ostream>
#include <type_traits>

namespace {

struct Flags {
  bool enabled : 1;
};

// Must compile without -Wreturn-type / -Wimplicit-fallthrough errors on every
// backend, i.e. PRX_LOG(FATAL) has to be known not to return.
int fatalAtEnd(int value) {
  if (value > 0) {
    return value;
  }
  PRX_LOG(FATAL) << "negative value " << value;
}

const char* fatalInSwitchDefault(int value) {
  switch (value) {
    case 0:
      return "zero";
    default:
      PRX_LOG(FATAL);
  }
}

// Code after PRX_LOG(DFATAL) must stay reachable (it runs in opt builds).
int dfatalThenReturn(int value) {
  if (value < 0) {
    PRX_LOG(DFATAL) << "negative value " << value;
    return 0;
  }
  return value;
}

#ifndef PRX_LOGGING_GLOG
// glog's own PLOG(FATAL) isn't known not to return; the other backends are.
int plogFatalAtEnd(int value) {
  if (value > 0) {
    return value;
  }
  PRX_PLOG(FATAL) << "negative value " << value;
}
#endif

int logAtRuntimeLevel(int level) {
  PRX_VLOG_LEVEL(level) << "runtime level " << level;
  PRX_DVLOG_LEVEL(level) << "debug runtime level " << level;
  return level;
}

} // namespace

// Run under each backend with -c proxygen.logging_backend={glog,xlog,disabled}.
TEST(LogShimTest, LoggingMacrosCompileAndRun) {
  PRX_LOG(INFO) << "info";
  PRX_LOG(WARNING) << "warning";
  PRX_LOG(ERROR) << "error";
  PRX_VLOG(2) << "verbose";
  PRX_DVLOG(4) << "debug verbose";
  PRX_LOG_IF(INFO, true) << "conditional";
  PRX_VLOG_IF(3, true) << "conditional verbose";
  PRX_LOG_EVERY_N(INFO, 2) << "every n";
  PRX_LOG_EVERY_MS(INFO, 1000) << "every ms";
  PRX_LOG_FIRST_N(INFO, 1) << "first n";
  PRX_VLOG_EVERY_N(2, 3) << "verbose every n";
  PRX_PLOG(WARNING) << "plog";
  PRX_PLOG_IF(WARNING, false) << "plog if";
  PRX_FLUSH_LOGS();
  [[maybe_unused]] bool verboseOn = PRX_VLOG_IS_ON(9);
  EXPECT_EQ(logAtRuntimeLevel(3), 3);
}

// glog's DLOG/DVLOG compile out under NDEBUG; every backend must match.
TEST(LogShimTest, DebugLogsSkipOperandsUnderNDEBUG) {
  int evaluated = 0;
  auto count = [&evaluated] { return ++evaluated; };
  PRX_DLOG(ERROR) << count();
  PRX_DVLOG(0) << count();
  PRX_DVLOG_LEVEL(0) << count();
#ifdef NDEBUG
  EXPECT_EQ(evaluated, 0);
#elif !defined(PRX_LOGGING_DISABLED)
  EXPECT_GE(evaluated, 1);
#endif
}

// Like glog's CHECK_NOTNULL, an rvalue comes back by value, so binding a
// reference to the result never dangles.
TEST(LogShimTest, CheckNotNullReturnsRvaluesByValue) {
  int value = 7;
  int* ptr = &value;
  static_assert(std::is_same_v<decltype(PRX_CHECK_NOTNULL(&value)), int*>);
  const auto& fromTemporary = PRX_CHECK_NOTNULL(&value);
  EXPECT_EQ(fromTemporary, &value);
  EXPECT_EQ(PRX_CHECK_NOTNULL(ptr), &value);
}

TEST(LogShimTest, PassingChecksDoNotAbort) {
  int value = 7;
  PRX_CHECK(value == 7) << "check";
  PRX_CHECK_EQ(value, 7);
  PRX_CHECK_NE(value, 8);
  PRX_CHECK_LT(value, 8);
  PRX_CHECK_LE(value, 7);
  PRX_CHECK_GT(value, 6);
  PRX_CHECK_GE(value, 7);
  PRX_DCHECK(value == 7);
  PRX_DCHECK_EQ(value, 7);
  PRX_PCHECK(value == 7);
  PRX_PCHECK(value == 7) << "pcheck";
  EXPECT_EQ(PRX_CHECK_NOTNULL(&value), &value);
  EXPECT_EQ(PRX_DCHECK_NOTNULL(&value), &value);
}

TEST(LogShimTest, OperandsThatNeedSpecialHandling) {
  Flags flags{true};
  PRX_LOG(INFO) << "bit-field " << flags.enabled << std::flush;
  PRX_VLOG(1) << std::hex << 255 << std::dec;
  PRX_CHECK(flags.enabled);
  PRX_DCHECK_EQ(flags.enabled, true);

  std::map<int, int> values{{1, 2}};
  for (const auto& [key, value] : values) {
    PRX_DCHECK_LT(key, value) << key;
    PRX_CHECK_EQ(key + 1, value) << value;
  }
}

TEST(LogShimTest, CheckMessageOnlyEvaluatedOnFailure) {
  int evaluated = 0;
  auto sideEffect = [&] { return ++evaluated; };
  PRX_CHECK(true) << sideEffect();
  PRX_CHECK_EQ(1, 1) << sideEffect();
  EXPECT_EQ(evaluated, 0);
}

TEST(LogShimTest, FatalAndFailingChecksAbort) {
  EXPECT_EQ(fatalAtEnd(3), 3);
  EXPECT_STREQ(fatalInSwitchDefault(0), "zero");
  PRX_LOG_IF(FATAL, false) << "not taken";
  EXPECT_EQ(dfatalThenReturn(2), 2);
  EXPECT_DEBUG_DEATH(dfatalThenReturn(-1), "");
  EXPECT_DEATH(fatalAtEnd(-1), "");
  EXPECT_DEATH(fatalInSwitchDefault(1), "");
  EXPECT_DEATH(PRX_LOG_IF(FATAL, true) << "taken", "");
  EXPECT_DEATH(PRX_CHECK(false) << "expected failure", "");
  EXPECT_DEATH(PRX_CHECK_EQ(1, 2), "");
#ifndef PRX_LOGGING_GLOG
  EXPECT_EQ(plogFatalAtEnd(1), 1);
  EXPECT_DEATH(plogFatalAtEnd(-1), "");
#endif
  EXPECT_DEATH(PRX_PLOG(FATAL) << "plog", "");
  EXPECT_DEATH(PRX_PCHECK(false), "");
  int* nullPointer = nullptr;
  EXPECT_DEATH(PRX_CHECK_NOTNULL(nullPointer), "");
}

#ifndef PRX_LOGGING_DISABLED
TEST(LogShimTest, PlogAndPcheckAppendErrno) {
  EXPECT_DEATH(
      [] {
        errno = ENOENT;
        PRX_PLOG(FATAL) << "open failed";
      }(),
      "open failed: No such file or directory \\[2\\]");
  EXPECT_DEATH(
      [] {
        errno = EACCES;
        PRX_PCHECK(false) << "denied";
      }(),
      "Check failed: false denied: Permission denied \\[13\\]");
}
#endif
