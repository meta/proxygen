/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * All rights reserved.
 *
 * This source code is licensed under the BSD-style license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <proxygen/proxygen-config.h>

/**
 * proxygen/lib/utils/LogShim.h defines the PRX_LOG, PRX_LOGF, PRX_VLOG,
 * PRX_VLOGF, PRX_PLOG, PRX_CHECK, PRX_DCHECK, PRX_PCHECK and PRX_FLUSH_LOGS
 * macro families.
 *
 * The backend is selected by exactly one of PRX_LOGGING_GLOG,
 * PRX_LOGGING_XLOG, or PRX_LOGGING_DISABLED being defined to 1
 * in <proxygen/proxygen-config.h>. CMake derives that from
 * -DPROXYGEN_LOGGING_BACKEND ({GLOG,XLOG,DISABLED}); Buck consumers select
 * the variant via `-c proxygen.logging_backend={glog,xlog,disabled}` (default
 * glog), which the //proxygen/lib/utils:config rule reads to pick the
 * appropriate hand-written header.
 *
 * Macro authoring constraints:
 *   - PRX_LOG(level): `level` must be one of the unqualified glog tokens
 *     INFO, WARNING, ERROR, CRITICAL, FATAL, DFATAL, or folly's names WARN,
 *     ERR, DBG0..DBG9 and DBG. PRX_LOG(DBGn) logs like PRX_VLOG(n), and
 *     PRX_LOG(DBG) like PRX_VLOG(10). The same holds for every macro taking a
 *     level, except PRX_PLOG and PRX_PLOG_IF, which take only the
 *     non-verbose ones. glog builds without a CRITICAL severity (stock glog;
 *     fbcode's has one) log CRITICAL at ERROR.
 *   - PRX_VLOG(n): `n` must be an integer literal 0..9. Values 10..15 are
 *     accepted (all mapped to DBG, folly's most verbose level, in
 *     folly-logging mode, where larger values don't compile); for granularity
 *     finer than 0..9, use the appropriate PRX_LOG level instead.
 *   - PRX_LOGF/PRX_VLOGF and their _EVERY_MS forms take an {fmt} format
 *     string and its arguments instead of a stream. On glog the format string
 *     must be a literal (it is checked at compile time); folly logging logs a
 *     formatting error instead of the message.
 *   - PRX_VLOG_CATEGORY(category, n) and PRX_VLOG_CATEGORY_IS_ON(category, n)
 *     use the named folly logging category instead of this file's. glog has no
 *     categories, so they behave like PRX_VLOG(n) and PRX_VLOG_IS_ON(n) there.
 *     PRX_LOG_SET_CATEGORY_NAME(name) renames this file's category (folly's
 *     XLOG_SET_CATEGORY_NAME) and does nothing on the other backends.
 *   - PRX_PLOG and PRX_PCHECK lose the `: <strerror(errno)>` suffix in
 *     disabled mode only.
 *   - PRX_FLUSH_LOGS() flushes the selected backend and, where the config
 *     header says the other library is always linked
 *     (PRX_LOGGING_FLUSH_FOLLY / PRX_LOGGING_FLUSH_GLOG), that one too.
 */

#ifndef PRX_LOGGING_GLOG
#include <cctype>

namespace proxygen::logging::detail {
// glog's CHECK_STR* comparison: null only equals null.
inline bool strEqual(const char* s1, const char* s2, bool ignoreCase) {
  if (s1 == nullptr || s2 == nullptr) {
    return s1 == s2;
  }
  for (;; ++s1, ++s2) {
    const auto c1 = static_cast<unsigned char>(*s1);
    const auto c2 = static_cast<unsigned char>(*s2);
    if (ignoreCase ? std::tolower(c1) != std::tolower(c2) : c1 != c2) {
      return false;
    }
    if (c1 == 0) {
      return true;
    }
  }
}
} // namespace proxygen::logging::detail
#endif

#ifdef PRX_LOGGING_GLOG

#include <fmt/format.h>
#include <folly/GLog.h>
#include <folly/logging/RateLimiter.h>

#include <atomic>
#include <chrono>
#include <cstdint>

// Stock glog has no CRITICAL severity; log PRX_LOG(CRITICAL) at ERROR there.
#ifndef COMPACT_GOOGLE_LOG_CRITICAL
#define COMPACT_GOOGLE_LOG_CRITICAL COMPACT_GOOGLE_LOG_ERROR
#define GLOG_CRITICAL GLOG_ERROR
#endif

// True at most once per `ms` milliseconds per call site, like XLOG_EVERY_MS.
#define PRX_LOGGING_EVERY_MS_(ms)                              \
  ([_prx_ms = (ms)] {                                          \
    static ::folly::logging::IntervalRateLimiter _prx_limiter( \
        1, ::std::chrono::milliseconds(_prx_ms));              \
    return _prx_limiter.check();                               \
  }())

// PRX_LOGGING_GLOG_<level>(sev, verbose, args...) expands to
// sev(<glog severity>, args...), or for folly's verbose levels to
// verbose(<verbosity>, args...), so each PRX_LOG* macro can name the glog
// macro (or PRX_LOGGING_* helper) for either kind of level.
#define PRX_LOGGING_GLOG_INFO(sev, verbose, ...) sev(INFO, ##__VA_ARGS__)
#define PRX_LOGGING_GLOG_WARNING(sev, verbose, ...) sev(WARNING, ##__VA_ARGS__)
#define PRX_LOGGING_GLOG_WARN(sev, verbose, ...) sev(WARNING, ##__VA_ARGS__)
#define PRX_LOGGING_GLOG_ERROR(sev, verbose, ...) sev(ERROR, ##__VA_ARGS__)
#define PRX_LOGGING_GLOG_ERR(sev, verbose, ...) sev(ERROR, ##__VA_ARGS__)
#define PRX_LOGGING_GLOG_CRITICAL(sev, verbose, ...) \
  sev(CRITICAL, ##__VA_ARGS__)
#define PRX_LOGGING_GLOG_FATAL(sev, verbose, ...) sev(FATAL, ##__VA_ARGS__)
#define PRX_LOGGING_GLOG_DFATAL(sev, verbose, ...) sev(DFATAL, ##__VA_ARGS__)
#define PRX_LOGGING_GLOG_DBG0(sev, verbose, ...) verbose(0, ##__VA_ARGS__)
#define PRX_LOGGING_GLOG_DBG1(sev, verbose, ...) verbose(1, ##__VA_ARGS__)
#define PRX_LOGGING_GLOG_DBG2(sev, verbose, ...) verbose(2, ##__VA_ARGS__)
#define PRX_LOGGING_GLOG_DBG3(sev, verbose, ...) verbose(3, ##__VA_ARGS__)
#define PRX_LOGGING_GLOG_DBG4(sev, verbose, ...) verbose(4, ##__VA_ARGS__)
#define PRX_LOGGING_GLOG_DBG5(sev, verbose, ...) verbose(5, ##__VA_ARGS__)
#define PRX_LOGGING_GLOG_DBG6(sev, verbose, ...) verbose(6, ##__VA_ARGS__)
#define PRX_LOGGING_GLOG_DBG7(sev, verbose, ...) verbose(7, ##__VA_ARGS__)
#define PRX_LOGGING_GLOG_DBG8(sev, verbose, ...) verbose(8, ##__VA_ARGS__)
#define PRX_LOGGING_GLOG_DBG9(sev, verbose, ...) verbose(9, ##__VA_ARGS__)
#define PRX_LOGGING_GLOG_DBG(sev, verbose, ...) verbose(10, ##__VA_ARGS__)

// The rest of each glog/verbose pair that glog doesn't provide itself.
#define PRX_LOGGING_FIRST_N_(count)                              \
  ([_prx_count = (count)] {                                      \
    static ::std::atomic<::std::uint64_t> _prx_seen{0};          \
    return _prx_seen.fetch_add(1, ::std::memory_order_relaxed) < \
           static_cast<::std::uint64_t>(_prx_count);             \
  }())
#define PRX_LOGGING_VLOG_FIRST_N_(n, count) \
  VLOG_IF(n, VLOG_IS_ON(n) && PRX_LOGGING_FIRST_N_(count))
#define PRX_LOGGING_LOG_EVERY_MS_IF_(severity, cond, ms) \
  LOG_IF(severity, (cond) && PRX_LOGGING_EVERY_MS_(ms))
#define PRX_LOGGING_VLOG_EVERY_MS_IF_(n, cond, ms) \
  VLOG_IF(n, VLOG_IS_ON(n) && (cond) && PRX_LOGGING_EVERY_MS_(ms))
#ifdef NDEBUG
#define PRX_LOGGING_DVLOG_IF_(n, cond) VLOG_IF(n, false && (cond))
#else
#define PRX_LOGGING_DVLOG_IF_(n, cond) VLOG_IF(n, cond)
#endif
#define PRX_LOGGING_LOG_IS_ON_(severity) \
  (PRX_LOGGING_GLOG_SEVERITY_##severity >= FLAGS_minloglevel)

#define PRX_LOGGING_GLOG_SEVERITY_INFO ::google::GLOG_INFO
#define PRX_LOGGING_GLOG_SEVERITY_WARNING ::google::GLOG_WARNING
#define PRX_LOGGING_GLOG_SEVERITY_ERROR ::google::GLOG_ERROR
#define PRX_LOGGING_GLOG_SEVERITY_CRITICAL ::google::GLOG_CRITICAL
#define PRX_LOGGING_GLOG_SEVERITY_FATAL ::google::GLOG_FATAL
#define PRX_LOGGING_GLOG_SEVERITY_DFATAL ::google::DFATAL_LEVEL

#define PRX_VLOG VLOG
#define PRX_VLOG_LEVEL VLOG
#define PRX_VLOG_IF VLOG_IF
#define PRX_VLOG_IS_ON VLOG_IS_ON
#define PRX_VLOGF(n, ...) VLOG(n) << ::fmt::format(__VA_ARGS__)
#define PRX_VLOG_EVERY_MS(n, ms) \
  VLOG_IF(n, VLOG_IS_ON(n) && PRX_LOGGING_EVERY_MS_(ms))
#define PRX_VLOGF_EVERY_MS(n, ms, ...) \
  PRX_VLOG_EVERY_MS(n, ms) << ::fmt::format(__VA_ARGS__)
#define PRX_VLOG_CATEGORY(category, n) VLOG(n)
#define PRX_VLOG_CATEGORY_IS_ON(category, n) VLOG_IS_ON(n)
#define PRX_DLOG(level) PRX_LOGGING_GLOG_##level(DLOG, DVLOG)
#define PRX_DLOG_IF(level, cond) \
  PRX_LOGGING_GLOG_##level(DLOG_IF, PRX_LOGGING_DVLOG_IF_, cond)
#define PRX_DVLOG DVLOG
#define PRX_DVLOG_LEVEL DVLOG
#define PRX_LOG(level) PRX_LOGGING_GLOG_##level(LOG, VLOG)
#define PRX_LOGF(level, ...) \
  PRX_LOGGING_GLOG_##level(LOG, VLOG) << ::fmt::format(__VA_ARGS__)
#define PRX_LOG_IF(level, cond) PRX_LOGGING_GLOG_##level(LOG_IF, VLOG_IF, cond)
#define PRX_LOG_IF_EVERY_N(level, cond, n) \
  PRX_LOGGING_GLOG_##level(LOG_IF_EVERY_N, VLOG_IF_EVERY_N, cond, n)
#define PRX_LOG_EVERY_MS(level, ms) \
  PRX_LOGGING_GLOG_##level(FB_LOG_EVERY_MS, PRX_VLOG_EVERY_MS, ms)
#define PRX_LOG_EVERY_MS_IF(level, cond, ms) \
  PRX_LOGGING_GLOG_##level(                  \
      PRX_LOGGING_LOG_EVERY_MS_IF_, PRX_LOGGING_VLOG_EVERY_MS_IF_, cond, ms)
#define PRX_LOGF_EVERY_MS(level, ms, ...)                          \
  PRX_LOGGING_GLOG_##level(FB_LOG_EVERY_MS, PRX_VLOG_EVERY_MS, ms) \
      << ::fmt::format(__VA_ARGS__)
#define PRX_LOG_EVERY_N(level, n) \
  PRX_LOGGING_GLOG_##level(LOG_EVERY_N, VLOG_EVERY_N, n)
#define PRX_LOG_FIRST_N(level, n) \
  PRX_LOGGING_GLOG_##level(LOG_FIRST_N, PRX_LOGGING_VLOG_FIRST_N_, n)
#define PRX_LOG_IS_ON(level) \
  PRX_LOGGING_GLOG_##level(PRX_LOGGING_LOG_IS_ON_, VLOG_IS_ON)
#define PRX_LOG_ASSERT LOG_ASSERT
#define PRX_LOG_SET_CATEGORY_NAME(category)
#define PRX_VLOG_EVERY_N VLOG_EVERY_N
// PLOG has no verbose form; a DBG level names this undefined macro.
#define PRX_PLOG(level) \
  PRX_LOGGING_GLOG_##level(PLOG, PRX_LOGGING_PLOG_TAKES_NO_DBG_LEVEL)
#define PRX_PLOG_IF(level, cond) \
  PRX_LOGGING_GLOG_##level(PLOG_IF, PRX_LOGGING_PLOG_TAKES_NO_DBG_LEVEL, cond)
#define PRX_CHECK CHECK
#define PRX_CHECK_EQ CHECK_EQ
#define PRX_CHECK_NE CHECK_NE
#define PRX_CHECK_GE CHECK_GE
#define PRX_CHECK_GT CHECK_GT
#define PRX_CHECK_LE CHECK_LE
#define PRX_CHECK_LT CHECK_LT
#define PRX_CHECK_NOTNULL CHECK_NOTNULL
#define PRX_CHECK_STREQ CHECK_STREQ
#define PRX_CHECK_STRNE CHECK_STRNE
#define PRX_CHECK_STRCASEEQ CHECK_STRCASEEQ
#define PRX_CHECK_STRCASENE CHECK_STRCASENE
#define PRX_PCHECK PCHECK
#define PRX_DCHECK DCHECK
#define PRX_DCHECK_EQ DCHECK_EQ
#define PRX_DCHECK_NE DCHECK_NE
#define PRX_DCHECK_GE DCHECK_GE
#define PRX_DCHECK_GT DCHECK_GT
#define PRX_DCHECK_LE DCHECK_LE
#define PRX_DCHECK_LT DCHECK_LT
#define PRX_DCHECK_NOTNULL DCHECK_NOTNULL
#define PRX_DCHECK_STREQ DCHECK_STREQ
#define PRX_DCHECK_STRNE DCHECK_STRNE
#define PRX_DCHECK_STRCASEEQ DCHECK_STRCASEEQ
#define PRX_DCHECK_STRCASENE DCHECK_STRCASENE

#ifdef PRX_LOGGING_FLUSH_FOLLY
#include <folly/logging/LoggerDB.h>
#define PRX_FLUSH_LOGS()                        \
  (::folly::LoggerDB::get().flushAllHandlers(), \
   ::google::FlushLogFiles(::google::GLOG_INFO))
#else
#define PRX_FLUSH_LOGS() ::google::FlushLogFiles(::google::GLOG_INFO)
#endif

#elif defined(PRX_LOGGING_XLOG)

#include <cerrno>
#include <cstdlib>
#include <optional>
#include <ostream>
#include <sstream>
#include <string>
#include <type_traits>

#include <folly/Range.h>
#include <folly/String.h>
#include <folly/logging/LogLevel.h>
#include <folly/logging/LogStreamProcessor.h>
#include <folly/logging/Logger.h>
#include <folly/logging/LoggerDB.h>
#include <folly/logging/xlog.h>

// Mapping from glog level tokens to the corresponding folly::xlog values.
#define PRX_LOGLEVEL_INFO INFO
#define PRX_LOGLEVEL_WARNING WARN
#define PRX_LOGLEVEL_WARN WARN
#define PRX_LOGLEVEL_ERROR ERR
#define PRX_LOGLEVEL_ERR ERR
#define PRX_LOGLEVEL_CRITICAL CRITICAL
#define PRX_LOGLEVEL_DBG0 DBG0
#define PRX_LOGLEVEL_DBG1 DBG1
#define PRX_LOGLEVEL_DBG2 DBG2
#define PRX_LOGLEVEL_DBG3 DBG3
#define PRX_LOGLEVEL_DBG4 DBG4
#define PRX_LOGLEVEL_DBG5 DBG5
#define PRX_LOGLEVEL_DBG6 DBG6
#define PRX_LOGLEVEL_DBG7 DBG7
#define PRX_LOGLEVEL_DBG8 DBG8
#define PRX_LOGLEVEL_DBG9 DBG9
#define PRX_LOGLEVEL_DBG DBG
#define PRX_LOGLEVEL_FATAL FATAL
#define PRX_LOGLEVEL_DFATAL DFATAL

// glog's VLOG(n) accepts arbitrary integer verbosity; folly's xlog only
// defines DBG0..DBG9 and DBG, which is more verbose than all of them. Map 0..9
// directly and higher values to DBG, so like VLOG(10+) they stay hidden at
// verbosity 9. The cap is documented at the top of this header.
#define PRX_LOGGING_DBG_0 DBG0
#define PRX_LOGGING_DBG_1 DBG1
#define PRX_LOGGING_DBG_2 DBG2
#define PRX_LOGGING_DBG_3 DBG3
#define PRX_LOGGING_DBG_4 DBG4
#define PRX_LOGGING_DBG_5 DBG5
#define PRX_LOGGING_DBG_6 DBG6
#define PRX_LOGGING_DBG_7 DBG7
#define PRX_LOGGING_DBG_8 DBG8
#define PRX_LOGGING_DBG_9 DBG9
#define PRX_LOGGING_DBG_10 DBG
#define PRX_LOGGING_DBG_11 DBG
#define PRX_LOGGING_DBG_12 DBG
#define PRX_LOGGING_DBG_13 DBG
#define PRX_LOGGING_DBG_14 DBG
#define PRX_LOGGING_DBG_15 DBG

#define PRX_VLOG(n) XLOG(PRX_LOGGING_DBG_##n)
#define PRX_VLOG_IF(n, cond) XLOG_IF(PRX_LOGGING_DBG_##n, (cond))
#define PRX_VLOG_IS_ON(n) XLOG_IS_ON(PRX_LOGGING_DBG_##n)
#define PRX_VLOGF(n, ...) XLOGF(PRX_LOGGING_DBG_##n, __VA_ARGS__)
#define PRX_VLOG_EVERY_MS(n, ms) XLOG_EVERY_MS(PRX_LOGGING_DBG_##n, ms)
#define PRX_VLOGF_EVERY_MS(n, ms, ...) \
  XLOGF_EVERY_MS(PRX_LOGGING_DBG_##n, ms, __VA_ARGS__)
// Like glog's DLOG/DVLOG, these compile out under NDEBUG: operands are
// type-checked but never evaluated.
#ifdef NDEBUG
#define PRX_DLOG(level) true ? static_cast<void>(0) : XLOG(PRX_LOGLEVEL_##level)
#define PRX_DLOG_IF(level, cond) \
  true ? static_cast<void>(0) : XLOG_IF(PRX_LOGLEVEL_##level, (cond))
#define PRX_DVLOG(n) true ? static_cast<void>(0) : XLOG(PRX_LOGGING_DBG_##n)
#else
#define PRX_DLOG(level) XLOG(PRX_LOGLEVEL_##level)
#define PRX_DLOG_IF(level, cond) XLOG_IF(PRX_LOGLEVEL_##level, (cond))
#define PRX_DVLOG(n) XLOG(PRX_LOGGING_DBG_##n)
#endif

namespace proxygen::logging::detail {
// PRX_VLOG_LEVEL(n) runtime path: convert int -> folly::LogLevel. n in 0..9
// maps to DBG0..DBG9 (more verbose as n grows), and larger values to DBG.
inline constexpr ::folly::LogLevel prxVLogLevel(int n) {
  if (n > 9) {
    return ::folly::LogLevel::DBG;
  }
  return static_cast<::folly::LogLevel>(
      static_cast<::std::uint32_t>(::folly::LogLevel::DBG0) -
      static_cast<::std::uint32_t>(n < 0 ? 0 : n));
}
} // namespace proxygen::logging::detail

// A per-call-site cached Logger, so the category lookup happens once per
// site, not once per call.
#define PRX_LOGGING_CATEGORY_LOGGER_(category)    \
  ([]() -> ::folly::Logger& {                     \
    static ::folly::Logger _prx_logger{category}; \
    return _prx_logger;                           \
  }())
#define PRX_LOGGING_SITE_LOGGER_() \
  PRX_LOGGING_CATEGORY_LOGGER_(XLOG_GET_CATEGORY_NAME())

// Runtime-level variants for callers that need to pass a non-literal n.
// Prefer PRX_VLOG(n) when n is a literal — that path stays on the fast XLOG
// static-cached check.
#define PRX_VLOG_LEVEL(n)                                  \
  FB_LOG_RAW(PRX_LOGGING_SITE_LOGGER_(),                   \
             ::proxygen::logging::detail::prxVLogLevel(n), \
             XLOG_FILENAME,                                \
             __LINE__,                                     \
             __func__)
#ifdef NDEBUG
#define PRX_DVLOG_LEVEL(n) true ? static_cast<void>(0) : PRX_VLOG_LEVEL(n)
#else
#define PRX_DVLOG_LEVEL(n) PRX_VLOG_LEVEL(n)
#endif

#define PRX_VLOG_CATEGORY(category, n) \
  FB_LOG(PRX_LOGGING_CATEGORY_LOGGER_(category), PRX_LOGGING_DBG_##n)
#define PRX_VLOG_CATEGORY_IS_ON(category, n)                      \
  PRX_LOGGING_CATEGORY_LOGGER_(category).getCategory()->logCheck( \
      ::folly::LogLevel::PRX_LOGGING_DBG_##n)

#define PRX_LOG(level) XLOG(PRX_LOGLEVEL_##level)
#define PRX_LOGF(level, ...) XLOGF(PRX_LOGLEVEL_##level, __VA_ARGS__)
#define PRX_LOG_IF(level, cond) XLOG_IF(PRX_LOGLEVEL_##level, (cond))
#define PRX_LOG_IF_EVERY_N(level, cond, n) \
  XLOG_EVERY_N_IF(PRX_LOGLEVEL_##level, (cond), n)
#define PRX_LOG_EVERY_MS(level, ms) XLOG_EVERY_MS(PRX_LOGLEVEL_##level, ms)
#define PRX_LOG_EVERY_MS_IF(level, cond, ms) \
  XLOG_EVERY_MS_IF(PRX_LOGLEVEL_##level, (cond), ms)
#define PRX_LOGF_EVERY_MS(level, ms, ...) \
  XLOGF_EVERY_MS(PRX_LOGLEVEL_##level, ms, __VA_ARGS__)
#define PRX_LOG_EVERY_N(level, n) XLOG_EVERY_N(PRX_LOGLEVEL_##level, n)
#define PRX_LOG_FIRST_N(level, n) XLOG_FIRST_N(PRX_LOGLEVEL_##level, n)
#define PRX_LOG_IS_ON(level) XLOG_IS_ON(PRX_LOGLEVEL_##level)
#define PRX_LOG_ASSERT(cond) \
  PRX_LOG_IF(FATAL, !(cond)) << "Assert failed: " #cond
#define PRX_LOG_SET_CATEGORY_NAME(category) XLOG_SET_CATEGORY_NAME(category)
#define PRX_VLOG_EVERY_N(n, every) XLOG_EVERY_N(PRX_LOGGING_DBG_##n, every)

namespace proxygen::logging::detail {
// PRX_PLOG: glog's PLOG appends ": <strerror(errno)> [errno]" after the
// streamed message, which XLOG has no hook for. Buffer the message and log it
// with the suffix when the statement ends: from the destructor, or for FATAL
// from PLogFatalVoidify's [[noreturn]] operator& (folly logs fatal messages
// there too, before temporaries are destroyed).
class PLogMessage {
 public:
  class Stream : public std::ostringstream {
   public:
    explicit Stream(PLogMessage* message) : message_(message) {
    }
    PLogMessage* message() const {
      return message_;
    }

   private:
    PLogMessage* message_;
  };

  PLogMessage(const ::folly::Logger& logger,
              ::folly::LogLevel level,
              ::folly::StringPiece file,
              unsigned line,
              ::folly::StringPiece func)
      : savedErrno_(errno),
        logger_(logger),
        level_(level),
        file_(file),
        line_(line),
        func_(func),
        stream_(this) {
  }
  PLogMessage(const PLogMessage&) = delete;
  PLogMessage& operator=(const PLogMessage&) = delete;
  ~PLogMessage() {
    if (!logged_) {
      logNow();
    }
  }

  std::ostream& stream() {
    return stream_;
  }

  void logNow() {
    logged_ = true;
    FB_LOG_RAW(logger_, level_, file_, line_, func_)
        << stream_.str() << ": " << ::folly::errnoStr(savedErrno_) << " ["
        << savedErrno_ << "]";
  }

 private:
  const int savedErrno_;
  const ::folly::Logger& logger_;
  const ::folly::LogLevel level_;
  const ::folly::StringPiece file_;
  const unsigned line_;
  const ::folly::StringPiece func_;
  bool logged_{false};
  Stream stream_;
};

struct PLogFatalVoidify {
  [[noreturn]] void operator&(std::ostream& stream) {
    static_cast<PLogMessage::Stream&>(stream).message()->logNow();
    std::abort();
  }
};
} // namespace proxygen::logging::detail

#define PRX_LOGGING_PLOG_VOIDIFY_INFO ::folly::LogStreamVoidify<false>
#define PRX_LOGGING_PLOG_VOIDIFY_WARNING ::folly::LogStreamVoidify<false>
#define PRX_LOGGING_PLOG_VOIDIFY_WARN ::folly::LogStreamVoidify<false>
#define PRX_LOGGING_PLOG_VOIDIFY_ERROR ::folly::LogStreamVoidify<false>
#define PRX_LOGGING_PLOG_VOIDIFY_ERR ::folly::LogStreamVoidify<false>
#define PRX_LOGGING_PLOG_VOIDIFY_CRITICAL ::folly::LogStreamVoidify<false>
#define PRX_LOGGING_PLOG_VOIDIFY_DFATAL ::folly::LogStreamVoidify<false>
#define PRX_LOGGING_PLOG_VOIDIFY_FATAL \
  ::proxygen::logging::detail::PLogFatalVoidify

#define PRX_PLOG(level)                                          \
  !XLOG_IS_ON(PRX_LOGLEVEL_##level)                              \
      ? ::folly::logDisabledHelper(                              \
            std::integral_constant<                              \
                bool,                                            \
                ::folly::isLogLevelFatal(                        \
                    ::folly::LogLevel::PRX_LOGLEVEL_##level)>{}) \
      : PRX_LOGGING_PLOG_VOIDIFY_##level{} &                     \
            ::proxygen::logging::detail::PLogMessage(            \
                PRX_LOGGING_SITE_LOGGER_(),                      \
                ::folly::LogLevel::PRX_LOGLEVEL_##level,         \
                XLOG_FILENAME,                                   \
                __LINE__,                                        \
                __func__)                                        \
                .stream()
#define PRX_PLOG_IF(level, cond) \
  !static_cast<bool>(cond) ? static_cast<void>(0) : PRX_PLOG(level)

#define PRX_CHECK XCHECK
#define PRX_CHECK_EQ XCHECK_EQ
#define PRX_CHECK_NE XCHECK_NE
#define PRX_CHECK_GE XCHECK_GE
#define PRX_CHECK_GT XCHECK_GT
#define PRX_CHECK_LE XCHECK_LE
#define PRX_CHECK_LT XCHECK_LT
// XCHECK_NOTNULL is not provided by folly; emulate via a generic lambda that
// asserts non-null. Like glog's CHECK_NOTNULL it returns rvalues by value, so
// a reference bound to the result never outlives a temporary; lvalues come back
// by reference, so smart-pointer lvalues work too.
#define PRX_CHECK_NOTNULL(p)                                               \
  ([](auto&& _prx_p)                                                       \
       -> std::conditional_t<std::is_lvalue_reference_v<decltype(_prx_p)>, \
                             decltype(_prx_p),                             \
                             std::remove_cvref_t<decltype(_prx_p)>> {      \
    XCHECK(_prx_p != nullptr) << "'" #p "' Must be non NULL";              \
    return std::forward<decltype(_prx_p)>(_prx_p);                         \
  }(p))
#ifdef NDEBUG
#define PRX_DCHECK_NOTNULL(p) (p)
#else
#define PRX_DCHECK_NOTNULL(p) PRX_CHECK_NOTNULL(p)
#endif

namespace proxygen::logging::detail {
// glog's CHECK_STR* failure message, e.g.
// "CHECK_STREQ failed: name == "b" (a vs. b)", or nullopt if the check holds.
inline std::optional<std::string> checkStrOp(const char* check,
                                             bool expectEqual,
                                             bool ignoreCase,
                                             const char* s1,
                                             const char* s2,
                                             const char* names) {
  if (strEqual(s1, s2, ignoreCase) == expectEqual) {
    return std::nullopt;
  }
  std::string message(check);
  message.append(" failed: ").append(names).append(" (");
  message.append(s1 != nullptr ? s1 : "").append(" vs. ");
  message.append(s2 != nullptr ? s2 : "").append(")");
  return message;
}
} // namespace proxygen::logging::detail

#define PRX_LOGGING_CHECK_STROP_(check, expectEqual, ignoreCase, op, s1, s2) \
  while (                                                                    \
      const auto _prx_failure = ::proxygen::logging::detail::checkStrOp(     \
          #check, expectEqual, ignoreCase, (s1), (s2), #s1 " " #op " " #s2)) \
  XLOG(FATAL) << *_prx_failure
#define PRX_CHECK_STREQ(s1, s2) \
  PRX_LOGGING_CHECK_STROP_(CHECK_STREQ, true, false, ==, s1, s2)
#define PRX_CHECK_STRNE(s1, s2) \
  PRX_LOGGING_CHECK_STROP_(CHECK_STRNE, false, false, !=, s1, s2)
#define PRX_CHECK_STRCASEEQ(s1, s2) \
  PRX_LOGGING_CHECK_STROP_(CHECK_STRCASEEQ, true, true, ==, s1, s2)
#define PRX_CHECK_STRCASENE(s1, s2) \
  PRX_LOGGING_CHECK_STROP_(CHECK_STRCASENE, false, true, !=, s1, s2)
#ifdef NDEBUG
#define PRX_DCHECK_STREQ(s1, s2) \
  while (false)                  \
  PRX_CHECK_STREQ(s1, s2)
#define PRX_DCHECK_STRNE(s1, s2) \
  while (false)                  \
  PRX_CHECK_STRNE(s1, s2)
#define PRX_DCHECK_STRCASEEQ(s1, s2) \
  while (false)                      \
  PRX_CHECK_STRCASEEQ(s1, s2)
#define PRX_DCHECK_STRCASENE(s1, s2) \
  while (false)                      \
  PRX_CHECK_STRCASENE(s1, s2)
#else
#define PRX_DCHECK_STREQ PRX_CHECK_STREQ
#define PRX_DCHECK_STRNE PRX_CHECK_STRNE
#define PRX_DCHECK_STRCASEEQ PRX_CHECK_STRCASEEQ
#define PRX_DCHECK_STRCASENE PRX_CHECK_STRCASENE
#endif
// Same message layout as glog's PCHECK: "Check failed: <cond> <msg>: <errno>".
#define PRX_PCHECK(cond) \
  PRX_PLOG_IF(FATAL, !(cond)) << "Check failed: " #cond " "
#define PRX_DCHECK XDCHECK
#define PRX_DCHECK_EQ XDCHECK_EQ
#define PRX_DCHECK_NE XDCHECK_NE
#define PRX_DCHECK_GE XDCHECK_GE
#define PRX_DCHECK_GT XDCHECK_GT
#define PRX_DCHECK_LE XDCHECK_LE
#define PRX_DCHECK_LT XDCHECK_LT

#ifdef PRX_LOGGING_FLUSH_GLOG
#include <glog/logging.h>
#define PRX_FLUSH_LOGS()                        \
  (::folly::LoggerDB::get().flushAllHandlers(), \
   ::google::FlushLogFiles(::google::GLOG_INFO))
#else
#define PRX_FLUSH_LOGS() ::folly::LoggerDB::get().flushAllHandlers()
#endif

#else // PRX_LOGGING_DISABLED

// Proxygen logging disabled
//
// Log statements are type-checked but never evaluated, except that
// PRX_LOG(FATAL) (and PRX_LOG(DFATAL) in debug builds) still abort.
// PRX_CHECK()s and PRX_PCHECK()s abort when they fail, evaluating their
// message only then. PRX_LOG_IS_ON() and PRX_VLOG*_IS_ON() are false.
// PRX_DCHECK()s behave like PRX_CHECK()s in debug builds and are not evaluated
// under NDEBUG. PRX_PLOG and PRX_PCHECK don't add the strerror(errno) suffix,
// and PRX_FLUSH_LOGS() does nothing.

#include <cstdlib>
#include <iosfwd>
#include <type_traits>
#include <utility>

namespace proxygen::logging::detail {

struct NoopStream {
  template <class T>
  const NoopStream& operator<<(const T& /*value*/) const {
    return *this;
  }
  const NoopStream& operator<<(std::ostream& (*)(std::ostream&)) const {
    return *this;
  }
  const NoopStream& operator<<(std::ios_base& (*)(std::ios_base&)) const {
    return *this;
  }
};

template <class... Args>
NoopStream noopStream(const Args&... /*args*/) {
  return {};
}

// `cond ? (void)0 : Voidify() & stream` keeps the stream operands
// type-checked while never evaluating them (the glog idiom).
struct Voidify {
  void operator&(const NoopStream& /*stream*/) const {
  }
};

struct AbortVoidify {
  [[noreturn]] void operator&(const NoopStream& /*stream*/) const {
    std::abort();
  }
};

// DFATAL aborts in debug builds but, as with glog, is not [[noreturn]]: code
// after it must stay reachable because it runs in optimized builds.
struct DebugAbortVoidify {
  void operator&(const NoopStream& /*stream*/) const {
    std::abort();
  }
};

} // namespace proxygen::logging::detail

#define PRX_LOGGING_DISCARD_(...)                 \
  true ? static_cast<void>(0)                     \
       : ::proxygen::logging::detail::Voidify() & \
             ::proxygen::logging::detail::noopStream(__VA_ARGS__)
#define PRX_LOGGING_ABORT_(...)                 \
  ::proxygen::logging::detail::AbortVoidify() & \
      ::proxygen::logging::detail::noopStream(__VA_ARGS__)

#define PRX_LOGGING_DEBUG_ABORT_(...)                \
  ::proxygen::logging::detail::DebugAbortVoidify() & \
      ::proxygen::logging::detail::noopStream(__VA_ARGS__)

// Only the levels listed at the top of this header are valid PRX_LOG()
// levels; any other token fails to expand.
#define PRX_LOGGING_LOG_INFO PRX_LOGGING_DISCARD_
#define PRX_LOGGING_LOG_WARNING PRX_LOGGING_DISCARD_
#define PRX_LOGGING_LOG_WARN PRX_LOGGING_DISCARD_
#define PRX_LOGGING_LOG_ERROR PRX_LOGGING_DISCARD_
#define PRX_LOGGING_LOG_ERR PRX_LOGGING_DISCARD_
#define PRX_LOGGING_LOG_CRITICAL PRX_LOGGING_DISCARD_
#define PRX_LOGGING_LOG_DBG0 PRX_LOGGING_DISCARD_
#define PRX_LOGGING_LOG_DBG1 PRX_LOGGING_DISCARD_
#define PRX_LOGGING_LOG_DBG2 PRX_LOGGING_DISCARD_
#define PRX_LOGGING_LOG_DBG3 PRX_LOGGING_DISCARD_
#define PRX_LOGGING_LOG_DBG4 PRX_LOGGING_DISCARD_
#define PRX_LOGGING_LOG_DBG5 PRX_LOGGING_DISCARD_
#define PRX_LOGGING_LOG_DBG6 PRX_LOGGING_DISCARD_
#define PRX_LOGGING_LOG_DBG7 PRX_LOGGING_DISCARD_
#define PRX_LOGGING_LOG_DBG8 PRX_LOGGING_DISCARD_
#define PRX_LOGGING_LOG_DBG9 PRX_LOGGING_DISCARD_
#define PRX_LOGGING_LOG_DBG PRX_LOGGING_DISCARD_
#define PRX_LOGGING_LOG_FATAL PRX_LOGGING_ABORT_
#ifdef NDEBUG
#define PRX_LOGGING_LOG_DFATAL PRX_LOGGING_DISCARD_
#else
#define PRX_LOGGING_LOG_DFATAL PRX_LOGGING_DEBUG_ABORT_
#endif

// The non-verbose levels: the only ones PRX_PLOG() takes.
#define PRX_LOGGING_SEVERITY_INFO 0
#define PRX_LOGGING_SEVERITY_WARNING 0
#define PRX_LOGGING_SEVERITY_WARN 0
#define PRX_LOGGING_SEVERITY_ERROR 0
#define PRX_LOGGING_SEVERITY_ERR 0
#define PRX_LOGGING_SEVERITY_CRITICAL 0
#define PRX_LOGGING_SEVERITY_FATAL 0
#define PRX_LOGGING_SEVERITY_DFATAL 0

#define PRX_LOGGING_LEVEL_INFO 0
#define PRX_LOGGING_LEVEL_WARNING 0
#define PRX_LOGGING_LEVEL_WARN 0
#define PRX_LOGGING_LEVEL_ERROR 0
#define PRX_LOGGING_LEVEL_ERR 0
#define PRX_LOGGING_LEVEL_CRITICAL 0
#define PRX_LOGGING_LEVEL_FATAL 0
#define PRX_LOGGING_LEVEL_DFATAL 0
#define PRX_LOGGING_LEVEL_DBG0 0
#define PRX_LOGGING_LEVEL_DBG1 0
#define PRX_LOGGING_LEVEL_DBG2 0
#define PRX_LOGGING_LEVEL_DBG3 0
#define PRX_LOGGING_LEVEL_DBG4 0
#define PRX_LOGGING_LEVEL_DBG5 0
#define PRX_LOGGING_LEVEL_DBG6 0
#define PRX_LOGGING_LEVEL_DBG7 0
#define PRX_LOGGING_LEVEL_DBG8 0
#define PRX_LOGGING_LEVEL_DBG9 0
#define PRX_LOGGING_LEVEL_DBG 0

#define PRX_LOG(level) PRX_LOGGING_LOG_##level()
#define PRX_LOGF(level, ...) PRX_LOGGING_LOG_##level(__VA_ARGS__)
#define PRX_LOG_IF(level, cond) \
  !static_cast<bool>(cond) ? static_cast<void>(0) : PRX_LOG(level)
#define PRX_LOG_IF_EVERY_N(level, cond, n) \
  !static_cast<bool>(cond) ? static_cast<void>(0) : PRX_LOGGING_LOG_##level(n)
#define PRX_LOG_EVERY_MS(level, ms) PRX_LOGGING_LOG_##level(ms)
#define PRX_LOG_EVERY_MS_IF(level, cond, ms) \
  !static_cast<bool>(cond) ? static_cast<void>(0) : PRX_LOGGING_LOG_##level(ms)
#define PRX_LOGF_EVERY_MS(level, ms, ...) \
  PRX_LOGGING_LOG_##level(ms, __VA_ARGS__)
#define PRX_LOG_EVERY_N(level, n) PRX_LOGGING_LOG_##level(n)
#define PRX_LOG_FIRST_N(level, n) PRX_LOGGING_LOG_##level(n)
#define PRX_LOG_IS_ON(level) \
  (static_cast<void>(PRX_LOGGING_LEVEL_##level), false)
#define PRX_LOG_ASSERT(cond) \
  PRX_LOG_IF(FATAL, !(cond)) << "Assert failed: " #cond
#define PRX_LOG_SET_CATEGORY_NAME(category)
#define PRX_PLOG(level) PRX_LOGGING_LOG_##level(PRX_LOGGING_SEVERITY_##level)
#define PRX_PLOG_IF(level, cond) \
  !static_cast<bool>(cond) ? static_cast<void>(0) : PRX_PLOG(level)
#ifdef NDEBUG
#define PRX_DLOG(level) PRX_LOGGING_DISCARD_(PRX_LOGGING_LEVEL_##level)
#define PRX_DLOG_IF(level, cond) \
  PRX_LOGGING_DISCARD_(PRX_LOGGING_LEVEL_##level, static_cast<bool>(cond))
#else
#define PRX_DLOG(level) PRX_LOG(level)
#define PRX_DLOG_IF(level, cond) PRX_LOG_IF(level, cond)
#endif

#define PRX_VLOG(level) PRX_LOGGING_DISCARD_(level)
#define PRX_VLOG_LEVEL(level) PRX_VLOG(level)
#define PRX_DVLOG(level) PRX_VLOG(level)
#define PRX_DVLOG_LEVEL(level) PRX_VLOG(level)
#define PRX_VLOG_IF(level, cond) \
  PRX_LOGGING_DISCARD_(level, static_cast<bool>(cond))
#define PRX_VLOG_EVERY_N(level, n) PRX_LOGGING_DISCARD_(level, n)
#define PRX_VLOG_IS_ON(level) (static_cast<void>(sizeof(level)), false)
#define PRX_VLOGF(level, ...) PRX_LOGGING_DISCARD_(level, __VA_ARGS__)
#define PRX_VLOG_EVERY_MS(level, ms) PRX_LOGGING_DISCARD_(level, ms)
#define PRX_VLOGF_EVERY_MS(level, ms, ...) \
  PRX_LOGGING_DISCARD_(level, ms, __VA_ARGS__)
#define PRX_VLOG_CATEGORY(category, level) PRX_LOGGING_DISCARD_(category, level)
#define PRX_VLOG_CATEGORY_IS_ON(category, level) \
  (static_cast<void>(sizeof(category)), static_cast<void>(sizeof(level)), false)

#define PRX_CHECK(expr) \
  static_cast<bool>(expr) ? static_cast<void>(0) : PRX_LOGGING_ABORT_()
#define PRX_CHECK_BINOP_(a, op, b) PRX_CHECK((a)op(b))
#define PRX_CHECK_EQ(a, b) PRX_CHECK_BINOP_(a, ==, b)
#define PRX_CHECK_NE(a, b) PRX_CHECK_BINOP_(a, !=, b)
#define PRX_CHECK_GE(a, b) PRX_CHECK_BINOP_(a, >=, b)
#define PRX_CHECK_GT(a, b) PRX_CHECK_BINOP_(a, >, b)
#define PRX_CHECK_LE(a, b) PRX_CHECK_BINOP_(a, <=, b)
#define PRX_CHECK_LT(a, b) PRX_CHECK_BINOP_(a, <, b)
#define PRX_CHECK_NOTNULL(p)                                               \
  ([](auto&& _prx_p)                                                       \
       -> std::conditional_t<std::is_lvalue_reference_v<decltype(_prx_p)>, \
                             decltype(_prx_p),                             \
                             std::remove_cvref_t<decltype(_prx_p)>> {      \
    if (_prx_p == nullptr) {                                               \
      std::abort();                                                        \
    }                                                                      \
    return std::forward<decltype(_prx_p)>(_prx_p);                         \
  }(p))
#define PRX_LOGGING_CHECK_STROP_(expectEqual, ignoreCase, s1, s2)            \
  PRX_CHECK(::proxygen::logging::detail::strEqual((s1), (s2), ignoreCase) == \
            (expectEqual))
#define PRX_CHECK_STREQ(s1, s2) PRX_LOGGING_CHECK_STROP_(true, false, s1, s2)
#define PRX_CHECK_STRNE(s1, s2) PRX_LOGGING_CHECK_STROP_(false, false, s1, s2)
#define PRX_CHECK_STRCASEEQ(s1, s2) PRX_LOGGING_CHECK_STROP_(true, true, s1, s2)
#define PRX_CHECK_STRCASENE(s1, s2) \
  PRX_LOGGING_CHECK_STROP_(false, true, s1, s2)
// PCHECK loses the strerror(errno) suffix glog provides.
#define PRX_PCHECK PRX_CHECK
#ifdef NDEBUG
#define PRX_DCHECK_NOTNULL(p) (p)
#else
#define PRX_DCHECK_NOTNULL(p) PRX_CHECK_NOTNULL(p)
#endif

#ifdef NDEBUG
#define PRX_DCHECK(expr) PRX_LOGGING_DISCARD_(static_cast<bool>(expr))
#define PRX_DCHECK_BINOP_(a, op, b) PRX_LOGGING_DISCARD_((a)op(b))
#else
#define PRX_DCHECK(expr) PRX_CHECK(expr)
#define PRX_DCHECK_BINOP_(a, op, b) PRX_CHECK_BINOP_(a, op, b)
#endif
#define PRX_DCHECK_EQ(a, b) PRX_DCHECK_BINOP_(a, ==, b)
#define PRX_DCHECK_NE(a, b) PRX_DCHECK_BINOP_(a, !=, b)
#define PRX_DCHECK_GE(a, b) PRX_DCHECK_BINOP_(a, >=, b)
#define PRX_DCHECK_GT(a, b) PRX_DCHECK_BINOP_(a, >, b)
#define PRX_DCHECK_LE(a, b) PRX_DCHECK_BINOP_(a, <=, b)
#define PRX_DCHECK_LT(a, b) PRX_DCHECK_BINOP_(a, <, b)
#ifdef NDEBUG
#define PRX_DCHECK_STREQ(s1, s2) \
  while (false)                  \
  PRX_CHECK_STREQ(s1, s2)
#define PRX_DCHECK_STRNE(s1, s2) \
  while (false)                  \
  PRX_CHECK_STRNE(s1, s2)
#define PRX_DCHECK_STRCASEEQ(s1, s2) \
  while (false)                      \
  PRX_CHECK_STRCASEEQ(s1, s2)
#define PRX_DCHECK_STRCASENE(s1, s2) \
  while (false)                      \
  PRX_CHECK_STRCASENE(s1, s2)
#else
#define PRX_DCHECK_STREQ PRX_CHECK_STREQ
#define PRX_DCHECK_STRNE PRX_CHECK_STRNE
#define PRX_DCHECK_STRCASEEQ PRX_CHECK_STRCASEEQ
#define PRX_DCHECK_STRCASENE PRX_CHECK_STRCASENE
#endif

#define PRX_FLUSH_LOGS() static_cast<void>(0)

#endif
