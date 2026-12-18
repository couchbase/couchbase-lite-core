//
// Logging.hh
//
// Copyright 2016-Present Couchbase, Inc.
//
// Use of this software is governed by the Business Source License included
// in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
// in that file, in accordance with the Business Source License, use of this
// software will be governed by the Apache License, Version 2.0, included in
// the file licenses/APL2.txt.
//

#pragma once
#include "c4Compat.h"
#include "fleece/slice.hh"
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cinttypes>  //for stdint.h fmt specifiers
#include <string>

/*
    This is a configurable console-logging facility that lets logging be turned on and off independently for various subsystems or areas of the code. It's used similarly to printf:
        Log(@"the value of foo is %d", foo);

    You can associate a log message with a particular subsystem or tag by defining a logging domain. In one source file, define the domain:
        DefineLogDomain(Foo);
    If you need to use the same domain in other source files, add the line
        UsingLogDomain(Foo);
    Now you can use the Foo domain for logging:
        LogTo(Foo, @"the value of foo is %d", foo);
 
    By default, logging is compiled in but disabled at runtime.

    To enable logging in general, set the user default 'Log' to 'YES'. You can do this persistently using the 'defaults write' command; but it's very convenient during development to use the Arguments tab in the Xcode Executable Info panel. Just add a new entry to the arguments list, of the form "-Log YES". Now you can check and uncheck that as desired; the change will take effect when relaunching.

    Once logging is enabled, you can turn on individual domains. For any domain "Foo", to enable output from calls of the form LogTo(Foo, @"..."), set the user default 'LogFoo' to 'YES', just as above.
 
    You can use LogVerbose() and LogDebug() for messages that add more detail but shouldn't be seen by default when the domain is enabled. To enable verbose mode for a domain, e.g. 'Foo', set the default 'LogFooVerbose' to YES. To enable both verbose and debug modes, set 'LogFooDebug' to YES.

    Warn() is a related function that _always_ logs, and prefixes the message with "WARNING:".
        Warn(@"Reactor coolant system has failed");
 
    Note: Logging is still present in release/nondebug builds. I've found this to be very useful in tracking down problems in the field, since I can tell a user how to turn on logging, and then get detailed logs back. To disable logging code from being compiled at all, define the preprocessor symbol _DISABLE_LOGGING (in your prefix header or target build settings.)
*/

struct c4LogDomain;  // C4LogDomain is a typedef of c4LogDomain*

namespace litecore {

    enum class LogLevel : int8_t { Uninitialized = -1, Debug, Verbose, Info, Warning, Error, None };

    /// Text that replaces a secret removed from a log message ("scrubbing").
    static constexpr const char* kLogScrubMarker = "***";

    /// Classes of data that log messages tag, following Sync Gateway's classification.
    /// Bit flags, combined as \ref LogTags.
    enum LogTag : uint8_t {
        /// <ud>: document IDs, contents and property paths, query text, full remote URLs, remote IP
        /// addresses, names set by people, text sent by the remote, error messages
        kLogTagUserData = 1 << 0,
        /// <sd>: this device's network interfaces, IP addresses and proxy settings, file paths,
        /// OS and device details
        kLogTagSystemData = 1 << 1,
        /// <md>: database, scope, collection and index names, generated SQL, remote host names and
        /// certificates, revision IDs, version vectors, sequences, remote database IDs
        kLogTagMetadata = 1 << 2,
    };

    /// A set of \ref LogTag flags.
    using LogTags = uint8_t;

    static constexpr LogTags kAllLogTags = kLogTagUserData | kLogTagSystemData | kLogTagMetadata;

#ifdef COUCHBASE_ENTERPRISE
    /// The classes that are enabled at startup, until `c4log_setTagging` replaces the set.
    static constexpr LogTags kDefaultLogTags = kLogTagUserData;

    /// The classes whose values are tagged in log messages. Global to the process and thread-safe.
    LogTags enabledLogTags() noexcept;

    /// Enables exactly the classes in `tags`, and disables the others. Bits that aren't a class
    /// are ignored.
    /// Thread-safe and sequentially consistent, like \ref setLogTagsEnabled.
    void setEnabledLogTags(LogTags tags) noexcept;

    /// Enables or disables every class in `tags`, and leaves the others unchanged.
    /// Thread-safe and sequentially consistent: a thread that observes the new value also sees
    /// every write the calling thread made before this call.
    void setLogTagsEnabled(LogTags tags, bool enabled) noexcept;
#else
    // Tagging is an Enterprise Edition feature; in Community Edition no class is ever enabled.
    constexpr LogTags enabledLogTags() noexcept { return 0; }
#endif

    /// Returns `value`, wrapped in the tags of class `tag` (e.g. "<ud>doc1</ud>") if that class is
    /// enabled, otherwise unchanged. Reads the switch once, so the tags are always balanced.
    /// A tagged value ends at its first NUL byte, as it would in a "%s" argument, so that the
    /// closing tag is never cut off.
    /// Use it through \ref LOG_UD, \ref LOG_SD and \ref LOG_MD, or directly for strings that are
    /// built at runtime.
    std::string logTag(LogTag tag, fleece::slice value);

/// Tag a value in a log message as user data (LOG_UD), system data (LOG_SD) or metadata (LOG_MD).
/// The value can be anything that converts to a `slice`: a slice, `std::string`, C string, etc.
/// The result is a C string for a `%s` specifier, e.g.
///     LogTo(DBLog, "Purging doc '%s.%s'", LOG_MD(collection), LOG_UD(docID));
/// It points into a temporary that lives until the end of the log statement, so never store it.
#define LOG_UD(V) (litecore::logTag(litecore::kLogTagUserData, (V)).c_str())
#define LOG_SD(V) (litecore::logTag(litecore::kLogTagSystemData, (V)).c_str())
#define LOG_MD(V) (litecore::logTag(litecore::kLogTagMetadata, (V)).c_str())

    static constexpr size_t kNumLogLevels = 5;  ///< Number of active levels, Debug...Error

    enum class LogObjectRef : unsigned { None = 0 };

    class Logging;
    class LogObservers;

    class LogDomain {
      public:
        /// Constructs and registers a LogDomain.
        /// Instances are generally declared as globals, which are registered at init time.
        /// Instances MUST NOT be destructed; they must live "forever".
        /// @param name  The displayed name of the domain. This is usually a C string constant;
        ///              if not, it MUST remain valid indefinitely.
        /// @param level  Its default level.
        explicit LogDomain(const char* name, LogLevel level = LogLevel::Info);

        static LogDomain* named(const char* name);

        const char* name() const { return _name; }

        void     setLevel(LogLevel lvl) noexcept;
        LogLevel level() const noexcept;

        /// The first domain in the linked list (in arbitrary order.)
        static LogDomain* first() noexcept { return sFirstDomain; }

        /// The next domain in the linked list (in arbitrary order), or nullptr at the end.
        LogDomain* next() const noexcept { return _next; }

        /// The level at which this domain will actually have an effect. This is based on the level(),
        /// but raised to take into account the levels of LogObservers.
        /// In other words, any log() calls below this level will produce no output. */
        LogLevel effectiveLevel() {
            computeLevel();
            return _effectiveLevel;
        }

        bool willLog(LogLevel lv) const { return _effectiveLevel <= lv; }

        void logNoCallback(LogLevel level, const char* fmt, ...) __printflike(3, 4);
        void log(LogLevel level, const char* fmt, ...) __printflike(3, 4);
        void vlog(LogLevel level, const char* fmt, va_list) __printflike(3, 0);

      private:
        friend class Logging;
        friend class LogObserver;

        void vlog(LogLevel level, const Logging* logger, bool callback, const char* fmt, va_list) __printflike(5, 0);
        void logToCallbacksOnly(LogLevel, const char* message);

        LogLevel computeLevel() noexcept;
        LogLevel levelFromEnvironment() const noexcept;

        void invalidateLevel() noexcept { _effectiveLevel = LogLevel::Uninitialized; }

        std::atomic<LogLevel> _effectiveLevel{LogLevel::Uninitialized};
        std::atomic<LogLevel> _level;
        const char*           _name;
        LogDomain*            _next;
        LogObservers*         _observers;

        static std::atomic<LogDomain*> sFirstDomain;
    };

    extern "C" CBL_CORE_API LogDomain kC4Cpp_DefaultLog;
    extern LogDomain                  BlobLog, DBLog, QueryLog, SyncLog, &ActorLog;

    /// Converts a C4LogDomain* to a LogDomain&.
    inline LogDomain& asInternal(c4LogDomain* domain) { return *reinterpret_cast<LogDomain*>(domain); }

    /// Converts a LogDomain& to a C4LogDomain*.
    inline c4LogDomain* asExternal(LogDomain& domain) { return reinterpret_cast<c4LogDomain*>(&domain); }

#define LogToAt(DOMAIN, LEVEL, FMT, ...)                                                                               \
    do {                                                                                                               \
        if ( _usuallyFalse((DOMAIN).willLog(litecore::LogLevel::LEVEL)) )                                              \
            (DOMAIN).log(litecore::LogLevel::LEVEL, FMT, ##__VA_ARGS__);                                               \
    } while ( 0 )

#define LogTo(DOMAIN, FMT, ...)      LogToAt(DOMAIN, Info, FMT, ##__VA_ARGS__)
#define LogVerbose(DOMAIN, FMT, ...) LogToAt(DOMAIN, Verbose, FMT, ##__VA_ARGS__)
#define LogWarn(DOMAIN, FMT, ...)    LogToAt(DOMAIN, Warning, FMT, ##__VA_ARGS__)
#define LogError(DOMAIN, FMT, ...)   LogToAt(DOMAIN, Error, FMT, ##__VA_ARGS__)

#define Log(FMT, ...)       LogToAt(litecore::kC4Cpp_DefaultLog, Info, FMT, ##__VA_ARGS__)
#define Warn(FMT, ...)      LogToAt(litecore::kC4Cpp_DefaultLog, Warning, FMT, ##__VA_ARGS__)
#define WarnError(FMT, ...) LogToAt(litecore::kC4Cpp_DefaultLog, Error, FMT, ##__VA_ARGS__)

#ifdef DEBUG
#    define LogDebug(DOMAIN, FMT, ...) LogToAt(DOMAIN, Debug, FMT, ##__VA_ARGS__)
#    define WriteDebug(FMT, ...)       LogToAt(litecore::kC4Cpp_DefaultLog, Debug, FMT, ##__VA_ARGS__)
#else
#    define LogDebug(DOMAIN, FMT, ...)
#    define WriteDebug(FMT, ...)
#endif

    /** Mixin that adds log(), warn(), etc. methods. The messages these write will be prefixed
        with a description of the object; by default this is just the class and address, but
        you can customize it by overriding loggingIdentifier(). */
    class Logging {
      public:
        std::string loggingName() const;

        LogObjectRef getObjectRef(LogLevel level = LogLevel::Info) const;
        void         setParentObjectRef(LogObjectRef parentObjRef);

      protected:
        explicit Logging(LogDomain& domain) : _domain(domain) {}

        virtual ~Logging();

        /** Override this to return a string identifying this object. */
        virtual std::string loggingIdentifier() const;
        virtual std::string loggingClassName() const;

        /** Override this to return aditional metadata about the object, in the form of
            space-separated "key=value" pairs.
            These will be logged with every message, even in the binary log file. */
        virtual std::string loggingKeyValuePairs() const { return {}; }

#define LOGBODY_(LEVEL)                                                                                                \
    va_list args;                                                                                                      \
    va_start(args, format);                                                                                            \
    _logv(LEVEL, format, args);                                                                                        \
    va_end(args);
#define LOGBODY(LEVEL) LOGBODY_(LogLevel::LEVEL)

        void warn(const char* format, ...) const __printflike(2, 3) { LOGBODY(Warning) }

        void logError(const char* format, ...) const __printflike(2, 3) { LOGBODY(Error) }

        // For performance reasons, logInfo(), logVerbose(), logDebug() are macros (below)
        void _logInfo(const char* format, ...) const __printflike(2, 3) { LOGBODY(Info) }

        void _logVerbose(const char* format, ...) const __printflike(2, 3) { LOGBODY(Verbose) }

        void _logDebug(const char* format, ...) const __printflike(2, 3) { LOGBODY(Debug) }

        bool willLog(LogLevel level = LogLevel::Info) const { return _domain.willLog(level); }

        void _log(LogLevel level, const char* format, ...) const __printflike(3, 4) { LOGBODY_(level) }

        void _logv(LogLevel level, const char* format, va_list) const __printflike(3, 0);

        LogDomain& _domain;

      private:
        friend class LogDomain;

        mutable LogObjectRef _objectRef{};
    };

#define _logAt(LEVEL, FMT, ...)                                                                                        \
    do {                                                                                                               \
        if ( _usuallyFalse(this->willLog(litecore::LogLevel::LEVEL)) )                                                 \
            this->_log(litecore::LogLevel::LEVEL, FMT, ##__VA_ARGS__);                                                 \
    } while ( 0 )
#define logInfo(FMT, ...)    _logAt(Info, FMT, ##__VA_ARGS__)
#define logVerbose(FMT, ...) _logAt(Verbose, FMT, ##__VA_ARGS__)

#if DEBUG
#    define logDebug(FMT, ...) _logAt(Debug, FMT, ##__VA_ARGS__)
#else
#    define logDebug(FMT, ...)
#endif

}  // namespace litecore
