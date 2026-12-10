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
#include <cstdint>
#include <ios>
#include <map>
#include <memory>
#include <ostream>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#ifndef PRX_LOGGING_DISABLED
#include <folly/Range.h>
#include <folly/logging/LogCategory.h>
#include <folly/logging/LogHandler.h>
#include <folly/logging/LogHandlerConfig.h>
#include <folly/logging/LogLevel.h>
#include <folly/logging/LogMessage.h>
#include <folly/logging/LoggerDB.h>
#include <folly/logging/xlog.h>
#include <folly/portability/GMock.h>
#include <glog/logging.h>
#endif

PRX_LOG_SET_CATEGORY_NAME("proxygen.logshim_test");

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

#ifndef PRX_LOGGING_DISABLED
enum class Severity : std::uint8_t { Verbose, Info, Warning, Error };

struct Record {
  Severity severity;
  std::string message;
  bool operator==(const Record&) const = default;
};

void PrintTo(const Record& record, std::ostream* os) {
  *os << static_cast<int>(record.severity) << ":" << record.message;
}

// Records what reaches glog and what reaches folly logging, separately, while
// alive, so a test can check that a statement went to the selected backend.
class CapturedLogs {
 public:
  CapturedLogs()
      : root_(folly::LoggerDB::get().getCategory("")),
        savedHandlers_(root_->getHandlers()) {
    google::AddLogSink(&glogSink_);
    root_->addHandler(std::make_shared<FollyHandler>(folly_));
  }
  ~CapturedLogs() {
    google::RemoveLogSink(&glogSink_);
    root_->replaceHandlers(savedHandlers_);
  }
  CapturedLogs(const CapturedLogs&) = delete;
  CapturedLogs& operator=(const CapturedLogs&) = delete;

  [[nodiscard]] const std::vector<Record>& fromBackend() const {
#ifdef PRX_LOGGING_GLOG
    return glogSink_.records;
#else
    return folly_;
#endif
  }
  [[nodiscard]] const std::vector<Record>& fromOtherLibrary() const {
#ifdef PRX_LOGGING_GLOG
    return folly_;
#else
    return glogSink_.records;
#endif
  }
  [[nodiscard]] std::vector<std::string> messages() const {
    std::vector<std::string> result;
    for (const auto& record : fromBackend()) {
      result.push_back(record.message);
    }
    return result;
  }

 private:
  struct GlogSink : google::LogSink {
    void send(google::LogSeverity severity,
              const char* /*fullFilename*/,
              const char* /*baseFilename*/,
              int /*line*/,
              const struct ::tm* /*tmTime*/,
              const char* message,
              size_t messageLen) override {
      records.push_back(
          {toSeverity(severity), std::string(message, messageLen)});
    }
    static Severity toSeverity(google::LogSeverity severity) {
      // fbcode's glog logs VLOG at a GLOG_VERBOSE severity below GLOG_INFO.
      if (severity < google::GLOG_INFO) {
        return Severity::Verbose;
      }
      if (severity == google::GLOG_INFO) {
        return Severity::Info;
      }
      if (severity == google::GLOG_WARNING) {
        return Severity::Warning;
      }
      return Severity::Error;
    }
    std::vector<Record> records;
  };

  class FollyHandler : public folly::LogHandler {
   public:
    explicit FollyHandler(std::vector<Record>& records) : records_(records) {
    }
    void handleMessage(const folly::LogMessage& message,
                       const folly::LogCategory* /*handlerCategory*/) override {
      records_.push_back(
          {toSeverity(message.getLevel()), message.getMessage()});
    }
    void flush() override {
    }
    [[nodiscard]] folly::LogHandlerConfig getConfig() const override {
      return folly::LogHandlerConfig("captured");
    }

   private:
    static Severity toSeverity(folly::LogLevel level) {
      if (level >= folly::LogLevel::ERR) {
        return Severity::Error;
      }
      if (level >= folly::LogLevel::WARN) {
        return Severity::Warning;
      }
      if (level >= folly::LogLevel::INFO) {
        return Severity::Info;
      }
      return Severity::Verbose;
    }
    std::vector<Record>& records_;
  };

  folly::LogCategory* root_;
  std::vector<std::shared_ptr<folly::LogHandler>> savedHandlers_;
  GlogSink glogSink_;
  std::vector<Record> folly_;
};

// The category PRX_LOG_SET_CATEGORY_NAME gives this file in folly-logging mode.
constexpr const char* kFileCategory = "proxygen.logshim_test";
constexpr const char* kCohortCategory = "proxygen.logshim_test.cohort";

// Sets what a folly logging category logs and, since glog has no categories,
// what glog logs everywhere (--minloglevel and --v).
class ScopedLogLevel {
 public:
  // Verbose messages up to PRX_VLOG(verbosity), and everything above them.
  // fbcode's glog drops VLOG messages unless --minloglevel admits its
  // GLOG_VERBOSE severity (0); 0 is also stock glog's default.
  static ScopedLogLevel verbose(
      int verbosity, folly::StringPiece category = XLOG_GET_CATEGORY_NAME()) {
    return {category,
            verbosity > 9
                ? folly::LogLevel::DBG
                : static_cast<folly::LogLevel>(
                      static_cast<std::uint32_t>(folly::LogLevel::DBG0) -
                      verbosity),
            0,
            verbosity};
  }
  // Nothing less severe than the given level.
  static ScopedLogLevel atLeast(folly::LogLevel follyLevel,
                                int glogSeverity,
                                folly::StringPiece category) {
    return {category, follyLevel, glogSeverity, 0};
  }

  ~ScopedLogLevel() {
    FLAGS_v = savedV_;
    FLAGS_minloglevel = savedMinLogLevel_;
    category_->setLevel(savedLevel_.first, savedLevel_.second);
  }
  ScopedLogLevel(const ScopedLogLevel&) = delete;
  ScopedLogLevel& operator=(const ScopedLogLevel&) = delete;

 private:
  ScopedLogLevel(folly::StringPiece category,
                 folly::LogLevel follyLevel,
                 int glogMinLogLevel,
                 int glogVerbosity)
      : savedV_(FLAGS_v),
        savedMinLogLevel_(FLAGS_minloglevel),
        category_(folly::LoggerDB::get().getCategory(category)),
        savedLevel_(category_->getLevelInfo()) {
    FLAGS_v = glogVerbosity;
    FLAGS_minloglevel = glogMinLogLevel;
    category_->setLevel(follyLevel, false);
  }

  int savedV_;
  int savedMinLogLevel_;
  folly::LogCategory* category_;
  std::pair<folly::LogLevel, bool> savedLevel_;
};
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
  PRX_DLOG_IF(ERROR, count() > 0) << count();
  PRX_DLOG(DBG0) << count();
  PRX_DLOG_IF(DBG0, count() > 0) << count();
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
  PRX_LOG_ASSERT(value == 7);

  const char* name = "abc";
  PRX_CHECK_STREQ(name, "abc") << "streq";
  PRX_CHECK_STRNE(name, "abd");
  PRX_CHECK_STRCASEEQ(name, "ABC");
  PRX_CHECK_STRCASENE(name, "abd");
  PRX_CHECK_STREQ(nullptr, nullptr);
  PRX_CHECK_STRNE(name, nullptr);
  PRX_DCHECK_STREQ(name, "abc");
  PRX_DCHECK_STRCASENE(name, "abd");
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
  EXPECT_DEATH(PRX_LOGF(FATAL, "fatal {}", 1), "");
  EXPECT_DEATH(PRX_LOG_ASSERT(nullPointer != nullptr), "");
  EXPECT_DEATH(PRX_CHECK_STREQ("a", "b"), "");
  EXPECT_DEATH(PRX_CHECK_STRNE("a", "a"), "");
  EXPECT_DEATH(PRX_CHECK_STRCASEEQ("a", "b"), "");
  EXPECT_DEATH(PRX_CHECK_STRCASENE("a", "A"), "");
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

#ifndef PRX_LOGGING_DISABLED
using testing::ElementsAre;
using testing::IsEmpty;

TEST(LogShimTest, LogsGoToTheSelectedBackendWithTheirSeverity) {
  CapturedLogs logs;

  PRX_LOG(INFO) << "info " << 1;
  PRX_LOG(WARNING) << "warning";
  PRX_LOG(ERROR) << "error";
  PRX_LOG(CRITICAL) << "critical";

  EXPECT_THAT(logs.fromBackend(),
              ElementsAre(Record{Severity::Info, "info 1"},
                          Record{Severity::Warning, "warning"},
                          Record{Severity::Error, "error"},
                          Record{Severity::Error, "critical"}));
  EXPECT_THAT(logs.fromOtherLibrary(), IsEmpty());
}

TEST(LogShimTest, ConditionalLogsOnlyEvaluateWhenTaken) {
  CapturedLogs logs;
  int evaluated = 0;

  PRX_LOG_IF(INFO, false) << "skipped " << ++evaluated;
  PRX_LOG_IF(INFO, true) << "taken";
  PRX_PLOG_IF(ERROR, false) << "skipped " << ++evaluated;

  EXPECT_EQ(evaluated, 0);
  EXPECT_THAT(logs.messages(), ElementsAre("taken"));
}

TEST(LogShimTest, RateLimitedLogs) {
  CapturedLogs logs;
  const auto verbosity = ScopedLogLevel::verbose(1);

  for (int i = 0; i < 6; ++i) {
    PRX_LOG_EVERY_N(INFO, 3) << "every 3rd " << i;
  }
  for (int i = 0; i < 5; ++i) {
    PRX_LOG_FIRST_N(INFO, 2) << "first 2 " << i;
  }
  for (int i = 0; i < 3; ++i) {
    PRX_LOG_EVERY_MS(INFO, 3'600'000) << "once an hour " << i;
  }
  for (int i = 0; i < 4; ++i) {
    PRX_VLOG_EVERY_N(1, 2) << "every 2nd verbose " << i;
  }
  for (int i = 0; i < 9; ++i) {
    PRX_LOG_IF_EVERY_N(INFO, i % 2 == 0, 2) << "every 2nd even " << i;
  }
  for (int i = 0; i < 4; ++i) {
    PRX_LOG_EVERY_MS_IF(INFO, i > 1, 3'600'000) << "once an hour past 1 " << i;
  }
  for (int i = 0; i < 3; ++i) {
    PRX_VLOG_EVERY_MS(1, 3'600'000) << "verbose once an hour " << i;
    PRX_VLOG_EVERY_MS(2, 0) << "too verbose " << i;
  }

  EXPECT_THAT(logs.messages(),
              ElementsAre("every 3rd 0",
                          "every 3rd 3",
                          "first 2 0",
                          "first 2 1",
                          "once an hour 0",
                          "every 2nd verbose 0",
                          "every 2nd verbose 2",
                          "every 2nd even 0",
                          "every 2nd even 4",
                          "every 2nd even 8",
                          "once an hour past 1 2",
                          "verbose once an hour 0"));
}

TEST(LogShimTest, FormattedLogs) {
  CapturedLogs logs;
  const auto verbosity = ScopedLogLevel::verbose(1);

  PRX_LOGF(WARNING, "{} + {} = {}", 1, 2, 3);
  PRX_VLOGF(1, "verbose {}", "one");
  PRX_VLOGF(2, "verbose {}", "two");
  for (int i = 0; i < 3; ++i) {
    PRX_LOGF_EVERY_MS(ERROR, 3'600'000, "once an hour {}", i);
    PRX_VLOGF_EVERY_MS(1, 3'600'000, "verbose once an hour {}", i);
  }

  EXPECT_THAT(logs.fromBackend(),
              ElementsAre(Record{Severity::Warning, "1 + 2 = 3"},
                          Record{Severity::Verbose, "verbose one"},
                          Record{Severity::Error, "once an hour 0"},
                          Record{Severity::Verbose, "verbose once an hour 0"}));
}

TEST(LogShimTest, VerboseLogsFollowTheConfiguredVerbosity) {
  CapturedLogs logs;
  const auto verbosity = ScopedLogLevel::verbose(2);
  int evaluated = 0;
  auto count = [&evaluated] { return ++evaluated; };
  int enabledLevel = 2;
  int disabledLevel = 3;

  PRX_VLOG(2) << "vlog 2";
  PRX_VLOG(3) << "vlog 3 " << count();
  PRX_VLOG_IF(2, true) << "vlog_if taken";
  PRX_VLOG_IF(2, false) << "vlog_if skipped " << count();
  PRX_VLOG_LEVEL(enabledLevel) << "runtime 2";
  PRX_VLOG_LEVEL(disabledLevel) << "runtime 3 " << count();

  EXPECT_TRUE(PRX_VLOG_IS_ON(2));
  EXPECT_FALSE(PRX_VLOG_IS_ON(3));
  EXPECT_EQ(evaluated, 0);
  EXPECT_THAT(logs.messages(),
              ElementsAre("vlog 2", "vlog_if taken", "runtime 2"));
}

// PRX_LOG and friends also take folly's level names: WARN and ERR for WARNING
// and ERROR, and DBGn for PRX_VLOG(n).
TEST(LogShimTest, FollyLevelNamesLogLikeTheirGlogEquivalents) {
  CapturedLogs logs;
  const auto verbosity = ScopedLogLevel::verbose(2);

  PRX_LOG(WARN) << "warn";
  PRX_LOG(ERR) << "err";
  PRX_LOG(DBG2) << "dbg2";
  PRX_LOG(DBG3) << "dbg3 hidden";
  PRX_LOG_IF(DBG1, true) << "dbg1 taken";
  PRX_LOG_IF(DBG1, false) << "dbg1 skipped";
  PRX_LOGF(DBG2, "formatted {}", 2);
  for (int i = 0; i < 4; ++i) {
    PRX_LOG_EVERY_N(DBG2, 3) << "every 3rd " << i;
    PRX_LOG_FIRST_N(DBG2, 1) << "first " << i;
    PRX_LOG_FIRST_N(DBG3, 1) << "first hidden " << i;
    PRX_LOG_EVERY_MS(DBG2, 3'600'000) << "once an hour " << i;
    PRX_LOG_EVERY_MS_IF(DBG2, i > 0, 3'600'000) << "once an hour past 0 " << i;
    PRX_LOG_IF_EVERY_N(DBG2, i % 2 == 1, 1) << "odd " << i;
    PRX_LOGF_EVERY_MS(DBG1, 3'600'000, "formatted once an hour {}", i);
  }

  EXPECT_TRUE(PRX_LOG_IS_ON(WARN));
  EXPECT_TRUE(PRX_LOG_IS_ON(ERR));
  EXPECT_TRUE(PRX_LOG_IS_ON(DBG2));
  EXPECT_FALSE(PRX_LOG_IS_ON(DBG3));
  EXPECT_THAT(logs.fromBackend(),
              ElementsAre(Record{Severity::Warning, "warn"},
                          Record{Severity::Error, "err"},
                          Record{Severity::Verbose, "dbg2"},
                          Record{Severity::Verbose, "dbg1 taken"},
                          Record{Severity::Verbose, "formatted 2"},
                          Record{Severity::Verbose, "every 3rd 0"},
                          Record{Severity::Verbose, "first 0"},
                          Record{Severity::Verbose, "once an hour 0"},
                          Record{Severity::Verbose, "formatted once an hour 0"},
                          Record{Severity::Verbose, "once an hour past 0 1"},
                          Record{Severity::Verbose, "odd 1"},
                          Record{Severity::Verbose, "every 3rd 3"},
                          Record{Severity::Verbose, "odd 3"}));
}

// Like glog's VLOG(10+), verbosity above 9 stays hidden at verbosity 9.
TEST(LogShimTest, VerbosityAboveNineIsTheMostVerbose) {
  CapturedLogs logs;
  int level = 10;
  {
    const auto verbosity = ScopedLogLevel::verbose(9);
    PRX_VLOG(10) << "hidden";
    PRX_LOG(DBG) << "hidden dbg";
    PRX_VLOG_LEVEL(level) << "hidden runtime";
    EXPECT_FALSE(PRX_VLOG_IS_ON(10));
  }
  const auto verbosity = ScopedLogLevel::verbose(10);
  PRX_VLOG(10) << "shown";
  PRX_LOG(DBG) << "shown dbg";
  PRX_VLOG_LEVEL(level) << "shown runtime";

  EXPECT_TRUE(PRX_VLOG_IS_ON(10));
  EXPECT_THAT(logs.messages(),
              ElementsAre("shown", "shown dbg", "shown runtime"));
}

TEST(LogShimTest, CategoryLogsFollowThatCategory) {
  CapturedLogs logs;
  const auto verbosity = ScopedLogLevel::verbose(2, kCohortCategory);

  PRX_VLOG_CATEGORY(kCohortCategory, 2) << "cohort 2";
  PRX_VLOG_CATEGORY(kCohortCategory, 3) << "cohort 3";

  EXPECT_TRUE(PRX_VLOG_CATEGORY_IS_ON(kCohortCategory, 2));
  EXPECT_FALSE(PRX_VLOG_CATEGORY_IS_ON(kCohortCategory, 3));
  EXPECT_THAT(logs.fromBackend(),
              ElementsAre(Record{Severity::Verbose, "cohort 2"}));
}

// In folly-logging mode this only passes if PRX_LOG_SET_CATEGORY_NAME renamed
// this file's category to kFileCategory.
TEST(LogShimTest, MinimumLevelDropsLessSevereLogs) {
  CapturedLogs logs;
  const auto level = ScopedLogLevel::atLeast(
      folly::LogLevel::WARN, google::GLOG_WARNING, kFileCategory);

  PRX_LOG(INFO) << "info";
  PRX_LOG(WARNING) << "warning";

  EXPECT_FALSE(PRX_LOG_IS_ON(INFO));
  EXPECT_TRUE(PRX_LOG_IS_ON(WARNING));
  EXPECT_TRUE(PRX_LOG_IS_ON(ERROR));
  EXPECT_TRUE(PRX_LOG_IS_ON(CRITICAL));
  EXPECT_TRUE(PRX_LOG_IS_ON(FATAL));
  EXPECT_TRUE(PRX_LOG_IS_ON(DFATAL));
  EXPECT_THAT(logs.messages(), ElementsAre("warning"));
}

TEST(LogShimTest, DebugLogsOnlyInDebugBuilds) {
  CapturedLogs logs;
  const auto verbosity = ScopedLogLevel::verbose(1);
  int level = 1;

  PRX_DLOG(INFO) << "dlog";
  PRX_DLOG_IF(INFO, true) << "dlog_if";
  PRX_DLOG_IF(INFO, false) << "dlog_if skipped";
  PRX_DLOG(DBG1) << "dlog dbg1";
  PRX_DLOG_IF(DBG1, true) << "dlog_if dbg1";
  PRX_DLOG_IF(DBG1, false) << "dlog_if dbg1 skipped";
  PRX_DVLOG(1) << "dvlog";
  PRX_DVLOG_LEVEL(level) << "dvlog runtime";

#ifdef NDEBUG
  EXPECT_THAT(logs.messages(), IsEmpty());
#else
  EXPECT_THAT(logs.messages(),
              ElementsAre("dlog",
                          "dlog_if",
                          "dlog dbg1",
                          "dlog_if dbg1",
                          "dvlog",
                          "dvlog runtime"));
#endif
}

TEST(LogShimTest, PlogAppendsErrnoAtEverySeverity) {
  CapturedLogs logs;

  errno = ENOENT;
  PRX_PLOG(ERROR) << "open failed";
  errno = EACCES;
  PRX_PLOG_IF(WARNING, true) << "denied";
  errno = EPERM;
  PRX_PLOG(WARN) << "not permitted";
  errno = EBADF;
  PRX_PLOG_IF(ERR, true) << "bad fd";

  EXPECT_THAT(
      logs.fromBackend(),
      ElementsAre(
          Record{Severity::Error, "open failed: No such file or directory [2]"},
          Record{Severity::Warning, "denied: Permission denied [13]"},
          Record{Severity::Warning,
                 "not permitted: Operation not permitted [1]"},
          Record{Severity::Error, "bad fd: Bad file descriptor [9]"}));
}

TEST(LogShimTest, FailingChecksReportTheCheck) {
  int one = 1;
  int* nullPointer = nullptr;
  EXPECT_DEATH(PRX_CHECK(one == 2) << "custom",
               "Check failed: one == 2.*custom");
  EXPECT_DEATH(PRX_CHECK_EQ(one, 2), "Check failed: one == 2");
  EXPECT_DEATH(PRX_CHECK_NE(one, 1), "Check failed: one != 1");
  EXPECT_DEATH(PRX_CHECK_LT(one, 1), "Check failed: one < 1");
  EXPECT_DEATH(PRX_CHECK_LE(one, 0), "Check failed: one <= 0");
  EXPECT_DEATH(PRX_CHECK_GT(one, 1), "Check failed: one > 1");
  EXPECT_DEATH(PRX_CHECK_GE(one, 2), "Check failed: one >= 2");
  EXPECT_DEATH(PRX_CHECK_NOTNULL(nullPointer),
               "'nullPointer' Must be non NULL");
  EXPECT_DEATH(PRX_LOG(FATAL) << "fatal message", "fatal message");
  EXPECT_DEATH(PRX_LOGF(FATAL, "fatal {}", 42), "fatal 42");
  EXPECT_DEATH(PRX_LOG_ASSERT(one == 2), "Assert failed: one == 2");

  const char* name = "abc";
  EXPECT_DEATH(
      PRX_CHECK_STREQ(name, "abd") << " custom",
      "CHECK_STREQ failed: name == \"abd\" \\(abc vs\\. abd\\) custom");
  EXPECT_DEATH(PRX_CHECK_STRNE(name, "abc"),
               "CHECK_STRNE failed: name != \"abc\" \\(abc vs\\. abc\\)");
  EXPECT_DEATH(PRX_CHECK_STRCASEEQ(name, "abd"),
               "CHECK_STRCASEEQ failed: name == \"abd\" \\(abc vs\\. abd\\)");
  EXPECT_DEATH(PRX_CHECK_STRCASENE(name, "ABC"),
               "CHECK_STRCASENE failed: name != \"ABC\" \\(abc vs\\. ABC\\)");
  EXPECT_DEATH(PRX_CHECK_STREQ(name, nullptr),
               "CHECK_STREQ failed: name == nullptr \\(abc vs\\. \\)");
}
#else
// With logging disabled nothing is logged, so log operands are never
// evaluated; only fatal statements and failing checks still abort.
TEST(LogShimTest, DisabledLoggingNeverEvaluatesLogOperands) {
  int evaluated = 0;
  auto count = [&evaluated] { return ++evaluated; };
  int level = 1;

  PRX_LOG(INFO) << count();
  PRX_LOG(WARNING) << count();
  PRX_LOG(ERROR) << count();
  PRX_LOG_IF(INFO, true) << count();
  PRX_LOG_EVERY_N(INFO, 1) << count();
  PRX_LOG_FIRST_N(INFO, 1) << count();
  PRX_LOG_EVERY_MS(INFO, 1) << count();
  PRX_PLOG(ERROR) << count();
  PRX_PLOG_IF(ERROR, true) << count();
  PRX_VLOG(0) << count();
  PRX_VLOG_IF(0, true) << count();
  PRX_VLOG_EVERY_N(0, 1) << count();
  PRX_VLOG_LEVEL(level) << count();
  PRX_LOG(CRITICAL) << count();
  PRX_LOGF(INFO, "{}", count());
  PRX_LOGF_EVERY_MS(INFO, 1, "{}", count());
  PRX_LOG_IF_EVERY_N(INFO, true, 1) << count();
  PRX_LOG_EVERY_MS_IF(INFO, true, 1) << count();
  PRX_DLOG_IF(INFO, true) << count();
  PRX_VLOGF(0, "{}", count());
  PRX_VLOG_EVERY_MS(0, 1) << count();
  PRX_VLOGF_EVERY_MS(0, 1, "{}", count());
  PRX_VLOG_CATEGORY("category", 0) << count();
  PRX_LOG(WARN) << count();
  PRX_LOG(ERR) << count();
  PRX_LOG(DBG2) << count();
  PRX_LOG(DBG) << count();
  PRX_LOG_IF(DBG1, true) << count();
  PRX_LOGF(DBG1, "{}", count());
  PRX_DLOG_IF(DBG0, true) << count();
  PRX_PLOG(ERR) << count();
  PRX_PLOG_IF(WARN, true) << count();

  EXPECT_EQ(evaluated, 0);
  EXPECT_FALSE(PRX_VLOG_IS_ON(0));
  EXPECT_FALSE(PRX_LOG_IS_ON(ERROR));
  EXPECT_FALSE(PRX_LOG_IS_ON(DBG0));
  EXPECT_FALSE(PRX_VLOG_CATEGORY_IS_ON("category", 0));
}
#endif

TEST(LogShimTest, DchecksOnlyRunInDebugBuilds) {
  int evaluated = 0;
  auto count = [&evaluated] { return ++evaluated; };
  auto text = [&evaluated] {
    ++evaluated;
    return "a";
  };
  int one = 1;
  int* nullPointer = nullptr;

  PRX_DCHECK(count() > 0);
  PRX_DCHECK_EQ(count() * 0, 0);
  PRX_DCHECK_NE(count(), 0);
  PRX_DCHECK_LT(0, count());
  PRX_DCHECK_LE(0, count());
  PRX_DCHECK_GT(count(), 0);
  PRX_DCHECK_GE(count(), 0);
  PRX_DCHECK_STREQ(text(), "a");
  PRX_DCHECK_STRNE(text(), "b");
  PRX_DCHECK_STRCASEEQ(text(), "A");
  PRX_DCHECK_STRCASENE(text(), "b");

#ifdef NDEBUG
  EXPECT_EQ(evaluated, 0);
  EXPECT_EQ(PRX_DCHECK_NOTNULL(nullPointer), nullptr);
  PRX_DCHECK(one == 2);
  PRX_DCHECK_STREQ("a", "b");
#else
  EXPECT_GE(evaluated, 11);
  EXPECT_DEATH(PRX_DCHECK(one == 2), "");
  EXPECT_DEATH(PRX_DCHECK_EQ(one, 2), "");
  EXPECT_DEATH(PRX_DCHECK_NOTNULL(nullPointer), "");
  EXPECT_DEATH(PRX_DCHECK_STREQ("a", "b"), "");
#endif
}
