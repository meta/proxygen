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
 * proxygen/lib/utils/LogShim.h defines the PRX_LOG, PRX_VLOG, PRX_PLOG,
 * PRX_CHECK, PRX_DCHECK, PRX_PCHECK and PRX_FLUSH_LOGS macros.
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
 *     INFO, WARNING, ERROR, FATAL, DFATAL.
 *   - PRX_VLOG(n): `n` must be an integer literal 0..9. Values >9 are
 *     accepted (saturated to DBG9 in folly-logging mode) but for granularity
 *     finer than 0..9, use the appropriate PRX_LOG level instead.
 *   - PRX_PLOG and PRX_PCHECK lose the `: <strerror(errno)>` suffix in
 *     disabled mode only.
 *   - PRX_FLUSH_LOGS() flushes the selected backend and, where the config
 *     header says the other library is always linked
 *     (PRX_LOGGING_FLUSH_FOLLY / PRX_LOGGING_FLUSH_GLOG), that one too.
 */

#ifdef PRX_LOGGING_GLOG

#include <folly/GLog.h>
#define PRX_VLOG VLOG
#define PRX_VLOG_LEVEL VLOG
#define PRX_VLOG_IF VLOG_IF
#define PRX_VLOG_IS_ON VLOG_IS_ON
#define PRX_DLOG DLOG
#define PRX_DVLOG DVLOG
#define PRX_DVLOG_LEVEL DVLOG
#define PRX_LOG LOG
#define PRX_LOG_IF LOG_IF
#define PRX_LOG_EVERY_MS FB_LOG_EVERY_MS
#define PRX_LOG_EVERY_N LOG_EVERY_N
#define PRX_LOG_FIRST_N LOG_FIRST_N
#define PRX_VLOG_EVERY_N VLOG_EVERY_N
#define PRX_PLOG PLOG
#define PRX_PLOG_IF PLOG_IF
#define PRX_CHECK CHECK
#define PRX_CHECK_EQ CHECK_EQ
#define PRX_CHECK_NE CHECK_NE
#define PRX_CHECK_GE CHECK_GE
#define PRX_CHECK_GT CHECK_GT
#define PRX_CHECK_LE CHECK_LE
#define PRX_CHECK_LT CHECK_LT
#define PRX_CHECK_NOTNULL CHECK_NOTNULL
#define PRX_PCHECK PCHECK
#define PRX_DCHECK DCHECK
#define PRX_DCHECK_EQ DCHECK_EQ
#define PRX_DCHECK_NE DCHECK_NE
#define PRX_DCHECK_GE DCHECK_GE
#define PRX_DCHECK_GT DCHECK_GT
#define PRX_DCHECK_LE DCHECK_LE
#define PRX_DCHECK_LT DCHECK_LT
#define PRX_DCHECK_NOTNULL DCHECK_NOTNULL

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
#include <ostream>
#include <sstream>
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
#define PRX_LOGLEVEL_ERROR ERR
#define PRX_LOGLEVEL_FATAL FATAL
#define PRX_LOGLEVEL_DFATAL DFATAL

// glog's VLOG(n) accepts arbitrary integer verbosity; folly's xlog only
// defines DBG0..DBG9. Map 0..9 directly; saturate higher values to DBG9 so
// VLOG(10+) call sites still compile in folly-logging mode. The cap is
// documented at the top of this header.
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
#define PRX_LOGGING_DBG_10 DBG9
#define PRX_LOGGING_DBG_11 DBG9
#define PRX_LOGGING_DBG_12 DBG9
#define PRX_LOGGING_DBG_13 DBG9
#define PRX_LOGGING_DBG_14 DBG9
#define PRX_LOGGING_DBG_15 DBG9

#define PRX_VLOG(n) XLOG(PRX_LOGGING_DBG_##n)
#define PRX_VLOG_IF(n, cond) XLOG_IF(PRX_LOGGING_DBG_##n, (cond))
#define PRX_VLOG_IS_ON(n) XLOG_IS_ON(PRX_LOGGING_DBG_##n)
// Like glog's DLOG/DVLOG, these compile out under NDEBUG: operands are
// type-checked but never evaluated.
#ifdef NDEBUG
#define PRX_DLOG(level) true ? static_cast<void>(0) : XLOG(PRX_LOGLEVEL_##level)
#define PRX_DVLOG(n) true ? static_cast<void>(0) : XLOG(PRX_LOGGING_DBG_##n)
#else
#define PRX_DLOG(level) XLOG(PRX_LOGLEVEL_##level)
#define PRX_DVLOG(n) XLOG(PRX_LOGGING_DBG_##n)
#endif

namespace proxygen::logging::detail {
// PRX_VLOG_LEVEL(n) runtime path: convert int -> folly::LogLevel. n in 0..9
// maps to DBG0..DBG9 (more verbose as n grows). Values >9 saturate at DBG9.
inline constexpr ::folly::LogLevel prxVLogLevel(int n) {
  return static_cast<::folly::LogLevel>(
      static_cast<::std::uint32_t>(::folly::LogLevel::DBG0) -
      static_cast<::std::uint32_t>(n < 0 ? 0 : (n > 9 ? 9 : n)));
}
} // namespace proxygen::logging::detail

// Runtime-level variants for callers that need to pass a non-literal n.
// Uses FB_LOG_RAW with a per-call-site cached Logger so the category lookup
// happens once per site, not once per call. Prefer PRX_VLOG(n) when n is a
// literal — that path stays on the fast XLOG static-cached check.
#define PRX_VLOG_LEVEL(n)                                                    \
  FB_LOG_RAW(([]() -> ::folly::Logger& {                                     \
               static ::folly::Logger _prx_logger{XLOG_GET_CATEGORY_NAME()}; \
               return _prx_logger;                                           \
             }()),                                                           \
             ::proxygen::logging::detail::prxVLogLevel(n),                   \
             XLOG_FILENAME,                                                  \
             __LINE__,                                                       \
             __func__)
#ifdef NDEBUG
#define PRX_DVLOG_LEVEL(n) true ? static_cast<void>(0) : PRX_VLOG_LEVEL(n)
#else
#define PRX_DVLOG_LEVEL(n) PRX_VLOG_LEVEL(n)
#endif

#define PRX_LOG(level) XLOG(PRX_LOGLEVEL_##level)
#define PRX_LOG_IF(level, cond) XLOG_IF(PRX_LOGLEVEL_##level, (cond))
#define PRX_LOG_EVERY_MS(level, ms) XLOG_EVERY_MS(PRX_LOGLEVEL_##level, ms)
#define PRX_LOG_EVERY_N(level, n) XLOG_EVERY_N(PRX_LOGLEVEL_##level, n)
#define PRX_LOG_FIRST_N(level, n) XLOG_FIRST_N(PRX_LOGLEVEL_##level, n)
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
#define PRX_LOGGING_PLOG_VOIDIFY_ERROR ::folly::LogStreamVoidify<false>
#define PRX_LOGGING_PLOG_VOIDIFY_DFATAL ::folly::LogStreamVoidify<false>
#define PRX_LOGGING_PLOG_VOIDIFY_FATAL \
  ::proxygen::logging::detail::PLogFatalVoidify

#define PRX_LOGGING_SITE_LOGGER_()                                \
  ([]() -> ::folly::Logger& {                                     \
    static ::folly::Logger _prx_logger{XLOG_GET_CATEGORY_NAME()}; \
    return _prx_logger;                                           \
  }())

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
// message only then. PRX_DCHECK()s behave like PRX_CHECK()s in debug builds
// and are not evaluated under NDEBUG. PRX_PLOG and PRX_PCHECK don't add the
// strerror(errno) suffix, and PRX_FLUSH_LOGS() does nothing.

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

// Only {INFO, WARNING, ERROR, FATAL, DFATAL} are valid PRX_LOG() levels; any
// other token fails to expand.
#define PRX_LOGGING_LOG_INFO PRX_LOGGING_DISCARD_
#define PRX_LOGGING_LOG_WARNING PRX_LOGGING_DISCARD_
#define PRX_LOGGING_LOG_ERROR PRX_LOGGING_DISCARD_
#define PRX_LOGGING_LOG_FATAL PRX_LOGGING_ABORT_
#ifdef NDEBUG
#define PRX_LOGGING_LOG_DFATAL PRX_LOGGING_DISCARD_
#else
#define PRX_LOGGING_LOG_DFATAL PRX_LOGGING_DEBUG_ABORT_
#endif

#define PRX_LOGGING_LEVEL_INFO 0
#define PRX_LOGGING_LEVEL_WARNING 0
#define PRX_LOGGING_LEVEL_ERROR 0
#define PRX_LOGGING_LEVEL_FATAL 0
#define PRX_LOGGING_LEVEL_DFATAL 0

#define PRX_LOG(level) PRX_LOGGING_LOG_##level()
#define PRX_LOG_IF(level, cond) \
  !static_cast<bool>(cond) ? static_cast<void>(0) : PRX_LOG(level)
#define PRX_LOG_EVERY_MS(level, ms) PRX_LOGGING_LOG_##level(ms)
#define PRX_LOG_EVERY_N(level, n) PRX_LOGGING_LOG_##level(n)
#define PRX_LOG_FIRST_N(level, n) PRX_LOGGING_LOG_##level(n)
#define PRX_PLOG(level) PRX_LOG(level)
#define PRX_PLOG_IF(level, cond) PRX_LOG_IF(level, cond)
#ifdef NDEBUG
#define PRX_DLOG(level) PRX_LOGGING_DISCARD_(PRX_LOGGING_LEVEL_##level)
#else
#define PRX_DLOG(level) PRX_LOG(level)
#endif

#define PRX_VLOG(level) PRX_LOGGING_DISCARD_(level)
#define PRX_VLOG_LEVEL(level) PRX_VLOG(level)
#define PRX_DVLOG(level) PRX_VLOG(level)
#define PRX_DVLOG_LEVEL(level) PRX_VLOG(level)
#define PRX_VLOG_IF(level, cond) \
  PRX_LOGGING_DISCARD_(level, static_cast<bool>(cond))
#define PRX_VLOG_EVERY_N(level, n) PRX_LOGGING_DISCARD_(level, n)
#define PRX_VLOG_IS_ON(level) (static_cast<void>(sizeof(level)), false)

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

#define PRX_FLUSH_LOGS() static_cast<void>(0)

#endif
