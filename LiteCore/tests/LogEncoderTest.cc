//
// LogEncoderTest.cc
//
// Copyright 2017-Present Couchbase, Inc.
//
// Use of this software is governed by the Business Source License included
// in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
// in that file, in accordance with the Business Source License, use of this
// software will be governed by the Apache License, Version 2.0, included in
// the file licenses/APL2.txt.
//

#include "LogObserverTest.hh"
#include "LogEncoder.hh"
#include "LogDecoder.hh"
#include "LogFiles.hh"
#include "Logging_Internal.hh"
#include "LiteCoreTest.hh"
#include "NumConversion.hh"
#include "StringUtil.hh"
#include "ParseDate.hh"
#include "c4Log.h"
#include "Defer.hh"
#include "fleece/PlatformCompat.hh"
#include <regex>
#include <sstream>
#include <fstream>
#include <thread>

#ifndef _MSC_VER
#    include <signal.h>
#    include <unistd.h>
#endif

using namespace std;

// These formats are used in the decoded log files. They are UTC times.
#define DATESTAMP "\\w+ \\d{4}-\\d{2}-\\d{2}T\\d{2}:\\d{2}:\\d{2}Z"
#define TIMESTAMP "\\d{4}-\\d{2}-\\d{2}T\\d{2}:\\d{2}:\\d{2}\\.\\d{6}Z"

constexpr size_t kFolderBufSize = 64;

// On Windows, the crash log file is created lazily on the first actual crash
// (see BacktraceSignalHandler::setLogPath), instead of eagerly at LogFiles
// construction time as on other platforms, so it's absent from directory
// listings taken during normal (non-crashing) test runs.
#ifdef _WIN32
constexpr int kCrashLogFileCount = 0;
#else
constexpr int kCrashLogFileCount = 1;
#endif

// This is moved here so that it can be shared between cbl-logtest
// and CppTests
FilePath TestFixture::sTempDir = GetTempDirectory();

static string dumpLog(const string& encoded, const vector<string>& levelNames) {
    cerr << "Encoded log is " << encoded.size() << " bytes\n";
    stringstream in(encoded);
    stringstream outDecoded;
    LogDecoder   decoder(in);
    decoder.decodeTo(outDecoded, levelNames);
    string result = outDecoded.str();
    cerr << result;
    return result;
}

TEST_CASE("LogEncoder formatting", "[Log]") {
    // For checking the timestamp in the path to the binary log file.
    stringstream out;
    {
        LogEncoder logger(out, int8_t(LogLevel::Info));
        size_t     size = 0xabcdabcd;
        logger.log(nullptr, "Unsigned %u, Long %lu, LongLong %llu, Size %zx, Pointer %p", 1234567890U, 2345678901LU,
                   123456789123456789LLU, size, (void*)0x7fff5fbc);
        for ( int sgn = -1; sgn <= 1; sgn += 2 ) {
            ptrdiff_t ptrdiff = 1234567890;
            logger.log(nullptr, "Int %d, Long %ld, LongLong %lld, Size %zd, Char %c", 1234567890 * sgn,
                       234567890L * sgn, 123456789123456789LL * sgn, ptrdiff * sgn, '@');
        }
        const char* str = "C string";
        slice       buf("hello");
        logger.log(nullptr, "String is '%s', slice is '%.*s' (hex %-.*s)", str, SPLAT(buf), SPLAT(buf));
    }
    string encoded = out.str();
    string result  = dumpLog(encoded, {});

    regex expected(
            TIMESTAMP
            " ---- Logging begins on " DATESTAMP " ----\\n" TIMESTAMP
            "   Unsigned 1234567890, Long 2345678901, LongLong 123456789123456789, Size abcdabcd, Pointer "
            "0x7fff5fbc\\n" TIMESTAMP "   Int -1234567890, Long -234567890, LongLong -123456789123456789, Size "
            "-1234567890, Char @\\n" TIMESTAMP
            "   Int 1234567890, Long 234567890, LongLong 123456789123456789, Size 1234567890, Char @\\n" TIMESTAMP
            "   String is 'C string', slice is 'hello' \\(hex 68656c6c6f\\)\\n");
    CHECK(regex_match(result, expected));

#ifdef LITECORE_CPPTEST
    // We insert timestamp in milliseconds (w.r.t. UTC) in the path to the binary log files.
    // We also add the timestamp inside the log. When decoded to string, it is
    // represented as UTC time, like, "Monday 2023-07-03T19:25:01Z"
    // We want to ensure they are consistent.
    regex  catchUTCTimeTag{"^" TIMESTAMP " ---- Logging begins on (" DATESTAMP ")"};
    smatch m;
    REQUIRE(regex_search(result, m, catchUTCTimeTag));
    CHECK(m.size() == 2);
    string utcTimeTag = m[1].str();
    // Remove the weekday name
    REQUIRE(regex_search(utcTimeTag, m, regex{"[^0-9]*"}));
    string utctime           = m.suffix().str();
    auto   utctimestampInLog = fleece::ParseISO8601Date(slice(utctime));

    string logPath = LogFiles::newLogFilePath("whatever", LogLevel::Info);
    REQUIRE(regex_search(logPath, m, regex{"^whatever.cbl_info_([0-9]*)\\.cbllog$"}));
    int64_t timestampOnLogFilePath;
    REQUIRE(ParseInteger(m[1].str().c_str(), timestampOnLogFilePath));

    // Both timestamps are in ms, but utctimestampInLog is rounded down to the last second
    // (always ends in 000), so the two might differ by up to 1000 + some small epsilon.
    INFO("utctimestampInLog=" << utctimestampInLog << ", timestampOnLogFilePath=" << timestampOnLogFilePath);
    CHECK(abs(utctimestampInLog - timestampOnLogFilePath) <= 1100);
#endif
}

TEST_CASE("LogEncoder levels/domains", "[Log]") {
    static const vector<string> kLevels = {"***", "", "", "WARNING", "ERROR"};
    stringstream                out[4];
    C4LogDomain                 domainDraw;
    {
        // CBL-5726. LogDomain stores a copy of name string when created by c4log_domain.
        std::string draw{"Draw"};
        domainDraw = c4log_getDomain(draw.c_str(), true);
    }
    {
        LogEncoder verbose(out[0], int8_t(LogLevel::Verbose));
        LogEncoder info(out[1], int8_t(LogLevel::Info));
        LogEncoder warning(out[2], int8_t(LogLevel::Warning));
        LogEncoder error(out[3], int8_t(LogLevel::Error));
        info.log(c4log_getDomainName(domainDraw), "drawing %d pictures", 2);
        verbose.log("Paint", "Waiting for drawings");
        warning.log(c4log_getDomainName(domainDraw), "made a mistake!");
        info.log(c4log_getDomainName(domainDraw), "redrawing %d picture(s)", 1);
        info.log(c4log_getDomainName(domainDraw), "Handing off to painter");
        info.log("Paint", "Painting");
        error.log("Customer", "This isn't what I asked for!");
    }

    static const vector<string> expectedDomains[] = {{"Paint"},
                                                     {"Draw", "Draw", "Draw", "Paint"},
                                                     {"Draw"},
                                                     {"Customer"}};

    for ( int i = 0; i < 4; i++ ) {
        string encoded = out[i].str();
        string result  = dumpLog(encoded, kLevels);

        stringstream in(encoded);
        LogDecoder   decoder(in);
        unsigned     j = 0;
        while ( decoder.next() ) {
            CHECK(decoder.level() == i + 1);
            CHECK(string(decoder.domain()) == expectedDomains[i][j]);
            ++j;
        }
    }
}

TEST_CASE("LogEncoder tokens", "[Log]") {
    LogObjectMap objects;
    LogObjectRef tweedledum{}, tweedledee{}, rattle{};
    REQUIRE(objects.registerObject(&tweedledum, "Tweedledum"));
    REQUIRE(objects.registerObject(&rattle, "rattle"));
    REQUIRE(objects.registerObject(&tweedledee, "Tweedledee"));
    objects.registerParentObject(rattle, tweedledum);
    objects.registerParentObject(tweedledee, rattle);

    CHECK(unsigned(tweedledum) == 1);
    CHECK(unsigned(rattle) == 2);
    CHECK(unsigned(tweedledee) == 3);

    CHECK(objects.getObjectPath(tweedledum) == "/Tweedledum#1/");
    CHECK(objects.getObjectPath(rattle) == "/Tweedledum#1/rattle#2/");
    CHECK(objects.getObjectPath(tweedledee) == "/Tweedledum#1/rattle#2/Tweedledee#3/");

    stringstream out;
    stringstream out2;
    {
        LogEncoder logger(out, int8_t(LogLevel::Info));
        LogEncoder logger2(out2, int8_t(LogLevel::Verbose));
        logger.log(nullptr, LogEncoder::ObjectRef{1}, objects.getObjectPath(tweedledum), "I'm Tweedledum");
        logger.log(nullptr, LogEncoder::ObjectRef{3}, objects.getObjectPath(tweedledee), "I'm Tweedledee");
        logger.log(nullptr, LogEncoder::ObjectRef{2}, objects.getObjectPath(rattle), "and I'm the rattle");
        logger.log(nullptr, LogEncoder::ObjectRef{2}, "", "I'm the rattle again");
        logger2.log(nullptr, LogEncoder::ObjectRef{2}, objects.getObjectPath(rattle), "Am I the rattle too?");
    }
    string encoded = out.str();
    string result  = dumpLog(encoded, {});
    regex  expected(TIMESTAMP " ---- Logging begins on " DATESTAMP " ----\\n" TIMESTAMP
                              "   Obj=/Tweedledum#1/ I'm Tweedledum\\n" TIMESTAMP
                              "   Obj=/Tweedledum#1/rattle#2/Tweedledee#3/ I'm Tweedledee\\n" TIMESTAMP
                              "   Obj=/Tweedledum#1/rattle#2/ and I'm the rattle\\n" TIMESTAMP
                              "   Obj=/Tweedledum#1/rattle#2/ I'm the rattle again\\n");
    UNSCOPED_INFO(result);
    CHECK(regex_match(result, expected));

    encoded = out2.str();
    result  = dumpLog(encoded, {});

    // Confirm other encoders have the same ref for "rattle"
    expected = regex(TIMESTAMP " ---- Logging begins on " DATESTAMP " ----\\n" TIMESTAMP
                               "   Obj=/Tweedledum#1/rattle#2/ Am I the rattle too\\?\\n");
    UNSCOPED_INFO(result);
    CHECK(regex_match(result, expected));
}

TEST_CASE("LogEncoder auto-flush", "[Log]") {
    stringstream out;
    LogEncoder   logger(out, int8_t(LogLevel::Info));
    logger.log(nullptr, "Hi there");

    logger.withStream([&](ostream& s) { CHECK(out.str().empty()); });
    string encoded;
    CHECK(WaitUntil(5000ms, [&out, &logger, &encoded] {
        logger.withStream([&](ostream& s) { encoded = out.str(); });
        return !encoded.empty();
    }));

    string result = dumpLog(encoded, {});
    CHECK(!result.empty());
}

struct LogFileTest {
    LogFileTest() {
        auto now = chrono::milliseconds(time(nullptr));
        char folderName[kFolderBufSize];
        snprintf(folderName, kFolderBufSize, "Log_Rollover_%" PRIms "/", now.count());
        tmpLogDir = TestFixture::sTempDir[folderName];
        tmpLogDir.delRecursive();
    }

    void createLogger(LogFiles::Options const& options, LogLevel level) {
        _logFiles = make_retained<LogFiles>(options);
        LogObserver::add(_logFiles, level);
    }

    void removeLogger() {
        if ( _logFiles ) {
            LogObserver::remove(_logFiles);
            _logFiles = nullptr;
        }
    }

    ~LogFileTest() { removeLogger(); }

    FilePath           tmpLogDir;
    Retained<LogFiles> _logFiles;
};

TEST_CASE_METHOD(LogFileTest, "Logging rollover", "[Log]") {
    tmpLogDir.mkdir();
    tmpLogDir["intheway"].mkdir();

    {
        ofstream tmpOut(tmpLogDir["abcd"].canonicalPath(), ios::binary);
        tmpOut << "I" << endl;
    }

    int maxCount = 0;
    SECTION("No Purge") {
        // Allows 3 log files
        maxCount = 2;
    }
    SECTION("Purge old logs") {
        // Allows 2 log files.
        // The first one, with serialNo=1, will be purged.
        maxCount = 1;
    }

    LogFiles::Options fileOptions{tmpLogDir.canonicalPath(), "Hello", 1024, maxCount, false};
    createLogger(fileOptions, LogLevel::Info);
    LogObject obj("dummy");
    // The following will trigger 2 rotations.
    for ( int i = 0; i < 1024; i++ ) {
        // Do a lot of logging, so that pruning also gets tested
        obj.doLog("This is line #%d in the log.", i);
        if ( i == 256 ) {
            // Otherwise the logging will happen to fast that
            // rollover won't have a chance to occur
            this_thread::sleep_for(1s);
        }
        if ( i == 256 * 2 ) {
            // To help to get 2 rotate events. If maxCount in the logOptions is 1,
            // one file will be purged from the disk. But we are guaranteed to
            // get 2 flush events on all platforms.
            this_thread::sleep_for(1s);
        }
    }

    _logFiles->flush();

    vector<string> infoFiles;
    int            totalCount = 0;
    tmpLogDir.forEachFile([&infoFiles, &totalCount](const FilePath& f) {
        totalCount++;
        if ( f.path().find("info") != string::npos ) { infoFiles.push_back(f.path()); }
    });

    // infoFiles.size(), log files at the Info level
    // 4 additional log files, 1 for each level besides Info, plus the crash log
    // (absent on Windows until an actual crash occurs).
    // 2 arbitrary files, "intheway" and "acbd", in particular
    REQUIRE(totalCount == infoFiles.size() + 6 + kCrashLogFileCount);
    // The rollover logic will cut a new file as its size reaches maxSize as specified in
    // the LogFiles::Options. However, we check the size by checking the number of bytes already
    // flushed to the fstream. Therefore, the number of files that have actually been cut
    // depends on when flush gets called. No matter how many files are generated, the number
    // of files left on the disk is bounded by maxCount + 1.
    CHECK(infoFiles.size() <= maxCount + 1);

    vector<std::array<string, 5>> lines;
    auto                          getLines = [&](int f) {
        stringstream out;
        ifstream     fin(infoFiles[f], ios::binary);
        LogDecoder   d(fin);
        d.decodeTo(out, vector<string>{"", "", "INFO", "", ""});
        lines.push_back({});
        std::getline(out, lines.back()[0], '\n');  // header 1
        std::getline(out, lines.back()[1], '\n');  // header 2
        std::getline(out, lines.back()[2], '\n');  // initialMessage
        std::getline(out, lines.back()[3], '\n');  // first line of the log
        string last;
        while ( std::getline(out, last, '\n') ) {
            lines.back()[4] = last;  // last line of the log
        }
    };
    for ( int n = 0; n < infoFiles.size(); ++n ) {
        // If obj ref rollover is not working then this will throw an exception as n > 0
        getLines(n);
    }
    REQUIRE(lines.size() == infoFiles.size());

    auto findSerialNo = [&](int f) {
        regex  regxSerialNo{R"(serialNo=([1-9][0-9]*))"};
        smatch m;
        // line 1 includes the serialNo
        CHECK(regex_search(lines[f][1], m, regxSerialNo));
        REQUIRE(m.size() == 2);
        stringstream ss{m[1].str()};
        int          ret = 0;
        ss >> ret;
        // serialNo starts from 1
        REQUIRE(1 <= ret);
        return ret;
    };
    std::map<int, int> bySerialNo;
    for ( int n = 0; n < infoFiles.size(); ++n ) {
        // serialNo map to file index 0-2
        bySerialNo.emplace(findSerialNo(n), n);
    }
    CHECK(bySerialNo.size() == infoFiles.size());
    std::cout << "Number of Info log files = " << infoFiles.size() << ", max number is " << maxCount + 1 << ", "
              << bySerialNo.begin()->first - 1 << " files are dropped" << std::endl;

    //    Example outputs:
    //    ---------------
    //        for (int n = 0; n < 3; ++n) {
    //            if (bySerialNo[n] < 0) continue;
    //            for (const auto& s : lines[bySerialNo[n]]) {
    //                cout << s << endl;
    //            }
    //            cout << endl;
    //        }
    //    The above code outputs the following.
    //
    //    00:26:16.000000Z| ---- Logging begins on Thursday 2023-07-20T00:26:16Z ----
    //    00:26:16.138985Z| INFO: ---- serialNo=1,logDirectory=/private/tmp/LiteCore_Tests_1689812776/Log_Rollover_1689812776,fileLogLevel=2,fileMaxSize=1024,fileMaxCount=2 ----
    //    00:26:16.139006Z| INFO: ---- Hello ----
    //    00:26:16.139315Z| [DB] INFO: {1|dummy} This is line #0 in the log.
    //    00:26:18.146657Z| [DB] INFO: {1} This is line #257 in the log.
    //
    //    00:26:18.000000Z| ---- Logging begins on Thursday 2023-07-20T00:26:18Z ----
    //    00:26:18.147429Z| INFO: ---- serialNo=2,logDirectory=/private/tmp/LiteCore_Tests_1689812776/Log_Rollover_1689812776,fileLogLevel=2,fileMaxSize=1024,fileMaxCount=2 ----
    //    00:26:18.147463Z| INFO: ---- Hello ----
    //    00:26:18.147587Z| [DB] INFO: {1|dummy} This is line #258 in the log.
    //    00:26:20.152145Z| [DB] INFO: {1} This is line #513 in the log.
    //
    //    00:26:20.000000Z| ---- Logging begins on Thursday 2023-07-20T00:26:20Z ----
    //    00:26:20.153720Z| INFO: ---- serialNo=3,logDirectory=/private/tmp/LiteCore_Tests_1689812776/Log_Rollover_1689812776,fileLogLevel=2,fileMaxSize=1024,fileMaxCount=2 ----
    //    00:26:20.153786Z| INFO: ---- Hello ----
    //    00:26:20.153917Z| [DB] INFO: {1|dummy} This is line #514 in the log.
    //    00:26:20.160590Z| [DB] INFO: {1} This is line #1023 in the log.

    auto findLineNo = [&](int f) {
        regex  regxLineNo{R"(This is line #([0-9]*) in the log)"};
        smatch m;
        CHECK(regex_search(lines[f][3], m, regxLineNo));
        REQUIRE(m.size() == 2);
        stringstream s1    = stringstream{m[1].str()};
        int          begin = 0;
        s1 >> begin;

        CHECK(regex_search(lines[f][4], m, regxLineNo));
        REQUIRE(m.size() == 2);
        stringstream s2  = stringstream{m[1].str()};
        int          end = 0;
        s2 >> end;
        return std::make_pair(begin, end);
    };

    std::map<int, int[2]> lineNos;
    for ( const auto& s2f : bySerialNo ) {
        auto& ln               = lineNos[s2f.first];
        std::tie(ln[0], ln[1]) = findLineNo(s2f.second);
    }
    REQUIRE(lineNos.size() == bySerialNo.size());

    int lastLine = 0;
    for ( auto it = lineNos.begin(), prev = lineNos.end(); it != lineNos.end(); ++it ) {
        if ( prev == lineNos.end() ) {
            if ( it->first == 1 ) {
                // SerialNo == 1
                CHECK(it->second[0] == 0);
            }
            prev     = it;
            lastLine = it->second[1];
            continue;
        }
        CHECK(prev->first + 1 == it->first);          // SerialNos are sonsecutive
        CHECK(prev->second[1] + 1 == it->second[0]);  // line numbers are consecutive
        lastLine = it->second[1];
        prev     = it;
    }
    CHECK(lastLine == 1023);
}

TEST_CASE_METHOD(LogFileTest, "Logging throw in c++", "[Log]") {
    LogFiles::Options fileOptions{tmpLogDir.path(), "", 1024, 1, false};
    // Note that we haven't created tmpLogDir. Therefore, there will be an exception.
    string msg{"File Logger failed to open file, "};
    msg += tmpLogDir.path();
    string excMsg;
    try {
        ExpectingExceptions x;
        createLogger(fileOptions, LogLevel::Info);
    } catch ( std::exception& exc ) { excMsg = exc.what(); }
    INFO("excMsg = " << excMsg);
    CHECK(excMsg.find(msg) == 0);
}

TEST_CASE_METHOD(LogFileTest, "Logging throw in c4", "[Log]") {
    // Note that we haven't created tmpLogDir.
    C4Error           error;
    LogFiles::Options prevOptions;
    {
        ExpectingExceptions x;
        CHECK(!c4log_writeToBinaryFile({kC4LogVerbose, slice(tmpLogDir.path()), 16 * 1024, 1, false}, &error));
    }
    string excMsg{"File Logger failed to open file, "};
    excMsg += tmpLogDir.path();
    string errMsg = "LiteCore CantOpenFile, \"";
    errMsg += excMsg;
    INFO("error = " << error.description());
    CHECK(string(c4error_getDescription(error)).find(errMsg) == 0);
}

TEST_CASE_METHOD(LogFileTest, "c4log writeToBinary", "[Log]") {
    auto logDir = GetTempDirectory()["writeToBinaryTest/"];
    (void)logDir.mkdir();  // it's OK if it already exists
    string path = logDir.path();

    auto getFileCount = [](FilePath& dir) -> int {
        int ret = 0;
        dir.forEachFile([&](const FilePath&) { ++ret; });
        return ret;
    };

    // Check effective level of each domain
    auto checkDomainEffectiveLevels = [](C4LogLevel level) -> bool {
        bool ret = true;
        for ( auto domain = LogDomain::first(); domain; domain = domain->next() ) {
            if ( !ret ) break;
            ret = ret && (C4LogLevel)domain->effectiveLevel() == level;
        }
        return ret;
    };

    // Create a new domain with initial level set to Debug.
    // This test will create 2 new domains that are not published.
    auto newDomain = [](const char* name) -> C4LogDomain {
        C4LogDomain ret = REQUIRED(c4log_getDomain(name, true));
        c4log_setLevel(ret, kC4LogDebug);
        return ret;
    };

    // We remove the callback observer from LogObservers to isolate the test on LogFile observer.
    struct SetUpAndRestore {
        C4LogLevel                              callbackLevel, fileLevel;
        vector<std::pair<LogDomain*, LogLevel>> domainLevels;

        SetUpAndRestore() {
            callbackLevel = c4log_callbackLevel();
            c4log_setCallbackLevel(kC4LogNone);
            fileLevel = c4log_binaryFileLevel();
            c4log_setBinaryFileLevel(kC4LogNone);

            // Setting levels of all domains to minimum to avoid their impact on effectiveLevels
            // At the Debug level the domain will emit all logs to the observers.
            // c.f. LogDomain::setLevel, _effectiveLevel = max(_level.load(), _observers->lowestLevel())
            for ( auto domain = LogDomain::first(); domain; domain = domain->next() ) {
                domainLevels.emplace_back(domain, domain->level());
                domain->setLevel(LogLevel::Debug);
            }
        }

        ~SetUpAndRestore() {
            for ( auto& dl : domainLevels ) dl.first->setLevel(dl.second);
            c4log_setCallbackLevel(callbackLevel);
            c4log_setBinaryFileLevel(fileLevel);
        }
    } setUpAndRestore;

    // file count at the start
    int fileCount = getFileCount(logDir);

    // Error: the log_level must be LogNone when the base_path is empty
    C4Error outError{};
    CHECK(!c4log_writeToBinaryFile({kC4LogInfo, nullslice /*base_path*/, 16 * 1024, 1, false}, &outError));
    CHECK(outError.code == kC4ErrorInvalidParameter);

    // Log level of LogNone may go with valid base_path. In this case, the log files will be created in the
    // log directory but not registered.

    CHECK(c4log_writeToBinaryFile({kC4LogNone, slice(path), 16 * 1024, 10, false}, nullptr));
    CHECK(c4log_binaryFileLevel() == kC4LogNone);
    alloc_slice binaryFilePath = c4log_binaryFilePath();
    CHECK(binaryFilePath == path);
    int currFileCount = fileCount;
    fileCount         = getFileCount(logDir);
    // 5 valid levels, plus the crash log (absent on Windows until an actual crash occurs).
    CHECK(fileCount - currFileCount == 5 + kCrashLogFileCount);

    // That is, no logs will be observed.
    CHECK(checkDomainEffectiveLevels(kC4LogNone));

    // Add a new domain and check again.
    (void)newDomain("newDomain1");
    CHECK(checkDomainEffectiveLevels(kC4LogNone));

    // To complete the set-up of file logs, call c4log_setBinaryFileLevel.

    c4log_setBinaryFileLevel(kC4LogVerbose);
    CHECK(c4log_binaryFileLevel() == kC4LogVerbose);
    CHECK(checkDomainEffectiveLevels(kC4LogVerbose));

    // Add a new domain and check again. DomainlessObservers is inherited by the new domain.
    (void)newDomain("newDomain2");
    CHECK(checkDomainEffectiveLevels(kC4LogVerbose));

    // Calling WriteToBinaryFile with valid path and level will update LogFiles observer.

    CHECK(c4log_writeToBinaryFile({kC4LogDebug, slice(path), 16 * 1024, 10, false}, nullptr));
    CHECK(c4log_binaryFileLevel() == kC4LogDebug);
    CHECK(checkDomainEffectiveLevels(kC4LogDebug));

    // Setting the level to None will unwire the DefaultLogFiles from all domains, but
    // We keep the DefaultLogFiles as unwired.

    c4log_setBinaryFileLevel(kC4LogNone);
    CHECK(c4log_binaryFileLevel() == kC4LogNone);
    CHECK(checkDomainEffectiveLevels(kC4LogNone));

    // Rewire the DefaultLogFiles to the Info level at all domains.

    c4log_setBinaryFileLevel(kC4LogInfo);
    CHECK(c4log_binaryFileLevel() == kC4LogInfo);
    CHECK(checkDomainEffectiveLevels(kC4LogInfo));

    // writeToBinaryFile will try to keep the existing log files if path and use_plaintext are
    // the same.

    CHECK(c4log_writeToBinaryFile({kC4LogInfo, slice(path), 10 * 1024, 11, false}, nullptr));
    CHECK(c4log_binaryFileLevel() == kC4LogInfo);
    CHECK(checkDomainEffectiveLevels(kC4LogInfo));
    currFileCount = fileCount;
    fileCount     = getFileCount(logDir);
    CHECK(fileCount - currFileCount == 0);  // No new files are created.

    // New log files will be created if use_plaintext is changed.

    this_thread::sleep_for(10ms);  // avoid file names conflict.
    CHECK(c4log_writeToBinaryFile({kC4LogVerbose, slice(path), 10 * 1024, 10, true}, nullptr));
    CHECK(c4log_binaryFileLevel() == kC4LogVerbose);
    CHECK(checkDomainEffectiveLevels(kC4LogVerbose));
    currFileCount = fileCount;
    fileCount     = getFileCount(logDir);
    CHECK(fileCount - currFileCount == 5);  // 5 new files are created.
}

TEST_CASE_METHOD(LogFileTest, "Logging plaintext", "[Log]") {
    tmpLogDir.mkdir();

    LogFiles::Options fileOptions{tmpLogDir.canonicalPath(), "Hello", 1024, 5, true};
    createLogger(fileOptions, LogLevel::Info);
    LogObject obj("dummy");
    obj.doLog("This will be in plaintext");

    vector<string> infoFiles;
    tmpLogDir.forEachFile([&infoFiles](const FilePath& f) {
        if ( f.path().find("info") != string::npos ) { infoFiles.push_back(f.path()); }
    });

    REQUIRE(infoFiles.size() == 1);
    ifstream       fin(infoFiles[0]);
    string         line;
    vector<string> lines;
    while ( fin.good() ) {
        getline(fin, line);
        lines.push_back(line);
    }

    int n = 0;
#ifdef LITECORE_CPPTEST
    regex checkHeader{
            TIMESTAMP
            R"(  Info ---- serialNo=1,logDirectory=[^,]*,fileLogLevel=2,fileMaxSize=1024,fileMaxCount=5 ----)"};
    smatch m;
    CHECK(regex_match(lines[n++], m, checkHeader));
#else
    n++;
#endif
    smatch m2;
    regex  checkLine1{TIMESTAMP "  Info ---- Hello ----"};
    CHECK(regex_match(lines[n++], m2, checkLine1));
    regex checkLine2{TIMESTAMP " DB Info Obj=/dummy#[0-9]+/ This will be in plaintext"};
    CHECK(regex_match(lines[n], m2, checkLine2));
}

// CBL-7866
TEST_CASE("LogEncoder Bad C-string", "[Log]") {
    // There is bug that we trusted that std::string holds a NULL terminated c-string.
    // In this case, we write the string by its length and but decoder reads it as a c-string
    // ending in 0, and hence leave some bytes unconsumed.
    // The resolution is to turn it to a c-string by truncating at 0:
    // "/Twe\0edledum#1/" becomes "/Twe".
    stringstream out;
    {
        LogEncoder  logger(out, int8_t(LogLevel::Info));
        std::string objPath{"/Twe\0edledum#1/", 15};
        logger.log(nullptr, LogEncoder::ObjectRef{20}, objPath, "and I'm the rattle");
        logger.log(nullptr, LogEncoder::ObjectRef{10}, "/Tweedledum#1/rattle#2/", "and I'm another rattle");
    }
    string encoded = out.str();
    string result  = dumpLog(encoded, {});
    regex  expected(TIMESTAMP " ---- Logging begins on " DATESTAMP " ----\\n" TIMESTAMP
                              "   Obj=/Twe\\?edledum#1/ and I'm the rattle\\n" TIMESTAMP
                              "   Obj=/Tweedledum#1/rattle#2/ and I'm another rattle\\n");
    CHECK(regex_match(result, expected));
}

#ifdef COUCHBASE_ENTERPRISE

TEST_CASE("Log tagging switch", "[Log]") {
    DEFER { setEnabledLogTags(kDefaultLogTags); };  // restore the default, even if a check fails
    CHECK(enabledLogTags() == kDefaultLogTags);     // default
    CHECK(kDefaultLogTags == kLogTagUserData);

    c4log_setTagging(0);
    CHECK(enabledLogTags() == 0);

    c4log_setTagging(kC4LogTagUserData);
    CHECK(enabledLogTags() == kLogTagUserData);

    // The C4 API replaces the whole set, and ignores bits that aren't a category.
    c4log_setTagging(kC4LogTagUserData | kC4LogTagSystemData | kC4LogTagMetaData);
    CHECK(enabledLogTags() == kAllLogTags);
    c4log_setTagging(kC4LogTagSystemData | kC4LogTagMetaData);
    CHECK(enabledLogTags() == (kLogTagSystemData | kLogTagMetadata));
    c4log_setTagging(kC4LogTagUserData);
    CHECK(enabledLogTags() == kLogTagUserData);
    c4log_setTagging(C4LogTagFlags(0xF8 | kC4LogTagMetaData));
    CHECK(enabledLogTags() == kLogTagMetadata);

    // The getter returns what the setter set.
    c4log_setTagging(kC4LogTagUserData | kC4LogTagMetaData);
    CHECK(c4log_getTaggingFlags() == (kC4LogTagUserData | kC4LogTagMetaData));
    c4log_setTagging(0);
    CHECK(c4log_getTaggingFlags() == 0);

    // Internally, each class is switched separately.
    setEnabledLogTags(kAllLogTags);
    setLogTagsEnabled(kLogTagSystemData, false);
    CHECK(enabledLogTags() == (kLogTagUserData | kLogTagMetadata));
    setLogTagsEnabled(kLogTagUserData | kLogTagMetadata, false);
    CHECK(enabledLogTags() == 0);
    setLogTagsEnabled(kLogTagMetadata, true);
    CHECK(enabledLogTags() == kLogTagMetadata);
}

TEST_CASE("logTag", "[Log]") {
    DEFER { setEnabledLogTags(kDefaultLogTags); };  // restore the default, even if a check fails

    setEnabledLogTags(kAllLogTags);
    CHECK(logTag(kLogTagUserData, "doc1") == "<ud>doc1</ud>");
    CHECK(logTag(kLogTagSystemData, "host") == "<sd>host</sd>");
    CHECK(logTag(kLogTagMetadata, "coll") == "<md>coll</md>");

    // Each class follows its own switch.
    setEnabledLogTags(kLogTagSystemData);
    CHECK(logTag(kLogTagUserData, "doc1") == "doc1");
    CHECK(logTag(kLogTagSystemData, "host") == "<sd>host</sd>");
    CHECK(logTag(kLogTagMetadata, "coll") == "coll");

    // Any value that converts to a slice; a tagged value is not altered, except at a NUL byte.
    setEnabledLogTags(kLogTagUserData);
    const char* cstr = "c";
    string      str  = "s";
    slice       slc  = "slice and more";
    slc.setSize(5);  // not null-terminated
    C4Slice c4slc = slc;
    CHECK(logTag(kLogTagUserData, cstr) == "<ud>c</ud>");
    CHECK(logTag(kLogTagUserData, str) == "<ud>s</ud>");
    CHECK(logTag(kLogTagUserData, slc) == "<ud>slice</ud>");
    CHECK(logTag(kLogTagUserData, c4slc) == "<ud>slice</ud>");
    CHECK(logTag(kLogTagUserData, alloc_slice("alloc")) == "<ud>alloc</ud>");
    CHECK(logTag(kLogTagUserData, nullslice) == "<ud></ud>");
    CHECK(logTag(kLogTagUserData, "<ud>x</ud>") == "<ud><ud>x</ud></ud>");
    // A tagged value ends at a NUL byte, as a "%s" argument would, so the closing tag isn't cut off.
    slice withNul("ab\0cd", 5);
    CHECK(logTag(kLogTagUserData, withNul) == "<ud>ab</ud>");
    CHECK(strcmp(LOG_UD(withNul), "<ud>ab</ud>") == 0);
    setEnabledLogTags(0);
    CHECK(logTag(kLogTagUserData, slc) == "slice");
    CHECK(logTag(kLogTagUserData, nullslice).empty());
    CHECK(logTag(kLogTagUserData, "<ud>x</ud>") == "<ud>x</ud>");
    CHECK(logTag(kLogTagUserData, withNul) == "ab");  // untagged, it also ends at the NUL
    CHECK(strcmp(LOG_UD(withNul), "ab") == 0);
}

TEST_CASE("TaggedValue", "[Log]") {
    DEFER { setEnabledLogTags(kDefaultLogTags); };
    setEnabledLogTags(kLogTagUserData | kLogTagMetadata);

    // Integers and sequences are written in decimal.
    CHECK(strcmp(LOG_MD(42), "<md>42</md>") == 0);
    CHECK(strcmp(LOG_MD(-7), "<md>-7</md>") == 0);
    CHECK(strcmp(LOG_MD(uint16_t(4984)), "<md>4984</md>") == 0);
    CHECK(strcmp(LOG_MD(uint8_t(200)), "<md>200</md>") == 0);  // a number, not a character
    CHECK(strcmp(LOG_MD(UINT64_MAX), "<md>18446744073709551615</md>") == 0);
    CHECK(strcmp(LOG_MD(INT64_MIN), "<md>-9223372036854775808</md>") == 0);
    CHECK(strcmp(LOG_MD(C4SequenceNumber(1234)), "<md>1234</md>") == 0);
    CHECK(strcmp(LOG_SD(99), "99") == 0);  // sd is off

    // Every LOG_FMT specifier is "s" here, so the same format a Community Edition build prints as
    // numbers prints the tagged strings.
    CHECK(stringprintf("port %" LOG_FMT_D ", if %" LOG_FMT_U ", seq %" LOG_FMT_U64, LOG_MD(uint16_t(4984)), LOG_SD(7u),
                       LOG_MD(C4SequenceNumber(1234)))
          == "port <md>4984</md>, if 7, seq <md>1234</md>");

    // A length and a pointer, from SPLAT, FMTSLICE or written out, are tagged as one slice.
    slice docID("doc1");
    CHECK(stringprintf("'%" LOG_FMT_DOTS "' '%" LOG_FMT_DOTS "' '%" LOG_FMT_DOTS "'", LOG_UD(SPLAT(docID)),
                       LOG_SD(FMTSLICE(docID)), LOG_UD(3, (const char*)docID.buf))
          == "'<ud>doc1</ud>' 'doc1' '<ud>doc</ud>'");

    // A C string or std::string is copied only when it's tagged.
    const char* cstr = "doc1";
    string      str  = "doc2";
    CHECK(strcmp(LOG_UD(cstr), "<ud>doc1</ud>") == 0);
    CHECK(strcmp(LOG_UD(str), "<ud>doc2</ud>") == 0);
    CHECK(LOG_SD(cstr) == cstr);
    CHECK(LOG_SD(str) == str.c_str());
    CHECK(strcmp(LOG_UD((const char*)nullptr), "<ud></ud>") == 0);
    CHECK(strcmp(LOG_SD((const char*)nullptr), "") == 0);

    // A value ends at its first NUL byte, as it would in a "%s" argument, so that the closing tag
    // is never cut off.
    slice  slcWithNul("ab\0cd", 5);
    string strWithNul("ab\0cd", 5);
    CHECK(strcmp(LOG_UD(slcWithNul), "<ud>ab</ud>") == 0);
    CHECK(strcmp(LOG_UD(strWithNul), "<ud>ab</ud>") == 0);
    CHECK(strcmp(LOG_SD(slcWithNul), "ab") == 0);     // sd is off: copied, ends at the NUL
    CHECK(LOG_SD(strWithNul) == strWithNul.c_str());  // sd is off: passed through,
    CHECK(strcmp(LOG_SD(strWithNul), "ab") == 0);     //   and read as "%s" reads it, like the slice

    // A value that doesn't fit in the inline buffer goes to the heap, whole and with both tags.
    for ( size_t len : {117, 118, 119, 126, 127, 128, 1000} ) {
        INFO("len = " << len);
        string value(len, 'x');
        CHECK(string(LOG_UD(slice(value))) == "<ud>" + value + "</ud>");
        CHECK(string(LOG_SD(slice(value))) == value);
    }
}

TEST_CASE("Log tagging switch publishes prior writes", "[Log]") {
    // Writes made before c4log_setTagging(0) must be visible to any thread that
    // observes tagging disabled. Without that ordering, ThreadSanitizer reports a race on
    // `count`; on hardware alone a failure is unlikely to show up.
    DEFER { c4log_setTagging(kC4LogTagUserData); };  // restore the default, even if a check fails

    REQUIRE((enabledLogTags() & kLogTagUserData));  // default

    constexpr int kNumReaders = 4, kCount = 2000;
    int           count = 0;  // deliberately not atomic
    vector<int>   seen(kNumReaders, -1);
    {
        vector<thread> readers;
        for ( int i = 0; i < kNumReaders; ++i ) {
            readers.emplace_back([&, i] {
                while ( enabledLogTags() & kLogTagUserData ) {}  // spin until disabled
                seen[i] = count;                                 // safe only after observing false
            });
        }

        for ( int n = 0; n < kCount; ++n ) ++count;
        c4log_setTagging(0);
        for ( auto& t : readers ) t.join();
    }  // readers join here
    for ( int v : seen ) CHECK(v == kCount);
}

// The messages logged by the user-data tag tests below, with tagging enabled and disabled.
// The value "<ud>CA" itself contains a tag; it must come out unaltered.
static const char* const kTaggedMessages[]   = {"Purging doc '<ud>doc1</ud>' #7",
                                                "Cert for '<ud>Alice</ud>', issuer '<ud><ud>CA</ud>'"};
static const char* const kStrippedMessages[] = {"Purging doc 'doc1' #7", "Cert for 'Alice', issuer '<ud>CA'"};

// Checks that `log` contains, in order and each on its own line, the messages of 4 rounds of
// logging, alternating tagging enabled and disabled.
static void checkTaggedRounds(const string& log) {
    size_t pos = 0;
    for ( int round = 0; round < 4; ++round ) {
        for ( int m = 0; m < 2; ++m ) {
            string msg = (round % 2 == 0) ? kTaggedMessages[m] : kStrippedMessages[m];
            INFO("Round " << round << ", expecting: " << msg);
            size_t found = log.find(" " + msg + "\n", pos);
            REQUIRE(found != string::npos);
            pos = found + msg.size();
        }
    }
}

// Logs the test messages for 4 rounds, alternating tagging enabled and disabled. Each round logs
// the same format-string literals, so a binary log reuses their tokens and only the tagged
// arguments differ.
template <class LOGFN>
static void logTaggedRounds(LOGFN logMessages) {
    for ( int round = 0; round < 4; ++round ) {
        c4log_setTagging(round % 2 == 0 ? kC4LogTagUserData : 0);
        logMessages();
    }
}

TEST_CASE_METHOD(LogFileTest, "Log files with user-data tags", "[Log]") {
    DEFER { c4log_setTagging(kC4LogTagUserData); };  // restore the default, even if a check fails
    tmpLogDir.mkdir();

    bool plaintext = false;
    SECTION("Binary") { plaintext = false; }
    SECTION("Plaintext") { plaintext = true; }

    // Full path: LogDomain -> LogObservers -> LogFiles -> file on disk.
    LogFiles::Options fileOptions{tmpLogDir.canonicalPath(), "Hello", 1 << 20, 1, plaintext};
    createLogger(fileOptions, LogLevel::Info);
    logTaggedRounds([] {
        LogTo(DBLog, "Purging doc '%s' #%d", LOG_UD("doc1"), 7);
        LogTo(DBLog, "Cert for '%s', issuer '%s'", LOG_UD("Alice"), LOG_UD("<ud>CA"));
    });
    removeLogger();  // flushes and closes the files

    vector<string> infoFiles;
    tmpLogDir.forEachFile([&infoFiles](const FilePath& f) {
        if ( f.path().find("info") != string::npos ) infoFiles.push_back(f.path());
    });
    REQUIRE(infoFiles.size() == 1);

    stringstream contents;
    ifstream     fin(infoFiles[0], ios::binary);
    if ( plaintext ) {
        contents << fin.rdbuf();
    } else {
        LogDecoder decoder(fin);
        decoder.decodeTo(contents, vector<string>{"", "", "INFO", "", ""});
    }
    INFO("Log file contents:\n" << contents.str());
    checkTaggedRounds(contents.str());
}

TEST_CASE("LogEncoder user-data tags", "[Log]") {
    DEFER { c4log_setTagging(kC4LogTagUserData); };  // restore the default, even if a check fails

    stringstream out;
    {
        LogEncoder logger(out, int8_t(LogLevel::Info));
        logTaggedRounds([&] {
            logger.log(nullptr, "Purging doc '%s' #%d", LOG_UD("doc1"), 7);
            logger.log(nullptr, "Cert for '%s', issuer '%s'", LOG_UD("Alice"), LOG_UD("<ud>CA"));
        });
    }
    checkTaggedRounds(dumpLog(out.str(), {}));
}

// A message with one value of each class, and the message logged for each set of enabled classes.
#    define kAllClassesFormat "Doc %s.%s from %s"
#    define kAllClassesArgs   LOG_MD("coll"), LOG_UD("doc1"), LOG_SD("host")

static string expectedAllClasses(LogTags enabled) {
    auto value = [&](LogTag tag, const string& name, const string& v) {
        return (enabled & tag) ? "<" + name + ">" + v + "</" + name + ">" : v;
    };
    return "Doc " + value(kLogTagMetadata, "md", "coll") + "." + value(kLogTagUserData, "ud", "doc1") + " from "
           + value(kLogTagSystemData, "sd", "host");
}

// Logs the message for every set of enabled classes, twice, so that the second pass reuses the
// binary log's tokens.
template <class LOGFN>
static void logEachTagSet(LOGFN logMessage) {
    for ( int pass = 0; pass < 2; ++pass ) {
        for ( LogTags tags = 0; tags <= kAllLogTags; ++tags ) {
            setEnabledLogTags(tags);
            logMessage();
        }
    }
}

// Checks that `log` contains, in order and each on its own line, the messages of logEachTagSet.
static void checkEachTagSet(const string& log) {
    size_t pos = 0;
    for ( int pass = 0; pass < 2; ++pass ) {
        for ( LogTags tags = 0; tags <= kAllLogTags; ++tags ) {
            string msg = expectedAllClasses(tags);
            INFO("Pass " << pass << ", tags " << int(tags) << ", expecting: " << msg);
            size_t found = log.find(" " + msg + "\n", pos);
            REQUIRE(found != string::npos);
            pos = found + msg.size();
        }
    }
}

TEST_CASE_METHOD(LogFileTest, "Log files with tags of each class", "[Log]") {
    DEFER { setEnabledLogTags(kDefaultLogTags); };  // restore the default, even if a check fails
    tmpLogDir.mkdir();

    bool plaintext = false;
    SECTION("Binary") { plaintext = false; }
    SECTION("Plaintext") { plaintext = true; }

    LogFiles::Options fileOptions{tmpLogDir.canonicalPath(), "Hello", 1 << 20, 1, plaintext};
    createLogger(fileOptions, LogLevel::Info);
    logEachTagSet([] { LogTo(DBLog, kAllClassesFormat, kAllClassesArgs); });
    removeLogger();  // flushes and closes the files

    vector<string> infoFiles;
    tmpLogDir.forEachFile([&infoFiles](const FilePath& f) {
        if ( f.path().find("info") != string::npos ) infoFiles.push_back(f.path());
    });
    REQUIRE(infoFiles.size() == 1);

    stringstream contents;
    ifstream     fin(infoFiles[0], ios::binary);
    if ( plaintext ) {
        contents << fin.rdbuf();
    } else {
        LogDecoder decoder(fin);
        decoder.decodeTo(contents, vector<string>{"", "", "INFO", "", ""});
    }
    INFO("Log file contents:\n" << contents.str());
    checkEachTagSet(contents.str());
}

TEST_CASE_METHOD(LogFileTest, "Log file initial message tagging", "[Log]") {
    DEFER { setEnabledLogTags(kDefaultLogTags); };  // restore the default, even if a check fails
    setEnabledLogTags(kLogTagSystemData);
    tmpLogDir.mkdir();

    // The platform's message is tagged as system data, even one that starts like LiteCore's own;
    // LiteCore's own build info isn't.
    bool   provided = true;
    string expected = "---- <sd>Generated by LiteCore UA/1.0</sd> ----";
    SECTION("The platform's message") {}
    SECTION("LiteCore's build info") {
        provided = false;
        expected = "---- Generated by LiteCore UA/1.0 ----";
    }

    LogFiles::Options fileOptions{
            tmpLogDir.canonicalPath(), "Generated by LiteCore UA/1.0", 1 << 20, 1, true, provided};
    createLogger(fileOptions, LogLevel::Info);
    removeLogger();  // flushes and closes the files

    vector<string> infoFiles;
    tmpLogDir.forEachFile([&infoFiles](const FilePath& f) {
        if ( f.path().find("info") != string::npos ) infoFiles.push_back(f.path());
    });
    REQUIRE(infoFiles.size() == 1);
    stringstream contents;
    contents << ifstream(infoFiles[0], ios::binary).rdbuf();
    INFO("Log file contents:\n" << contents.str());
    CHECK(contents.str().find(expected) != string::npos);
}

TEST_CASE("LogEncoder tags of each class", "[Log]") {
    DEFER { setEnabledLogTags(kDefaultLogTags); };  // restore the default, even if a check fails

    stringstream out;
    {
        LogEncoder logger(out, int8_t(LogLevel::Info));
        logEachTagSet([&] { logger.log(nullptr, kAllClassesFormat, kAllClassesArgs); });
    }
    checkEachTagSet(dumpLog(out.str(), {}));
}

#else

TEST_CASE("TaggedValue in CE", "[Log]") {
    // Tagging is never on, so C strings and std::strings are passed through without a copy.
    CHECK(c4log_getTaggingFlags() == 0);
    const char* cstr = "doc1";
    string      str  = "doc2";
    CHECK(LOG_UD(cstr) == cstr);
    CHECK(LOG_UD(str) == str.c_str());
    CHECK(strcmp(LOG_UD(slice("abc")), "abc") == 0);
    CHECK(logTag(kLogTagUserData, "doc1") == "doc1");

    // Numbers are passed as they are, for the usual specifiers that the LOG_FMT macros give.
    uint16_t port = 4984;
    CHECK(LOG_SD(port) == 4984);
    static_assert(std::is_same_v<decltype(LOG_SD(port)), uint16_t>);
    static_assert(std::is_same_v<decltype(LOG_MD(-7)), int>);
    CHECK(LOG_MD(C4SequenceNumber(1234)) == 1234);
    static_assert(std::is_same_v<decltype(LOG_MD(C4SequenceNumber(1234))), uint64_t>);
    CHECK(stringprintf("port %" LOG_FMT_D ", seq %" LOG_FMT_U64, LOG_SD(port), LOG_MD(C4SequenceNumber(1234)))
          == "port 4984, seq 1234");

    // A length and a pointer are passed as they are, for "%.*s".
    slice docID("doc1");
    CHECK(stringprintf("'%" LOG_FMT_DOTS "' '%" LOG_FMT_DOTS "'", LOG_UD(SPLAT(docID)),
                       LOG_UD(3, (const char*)docID.buf))
          == "'doc1' 'doc'");
}

#endif

#ifndef _MSC_VER

TEST_CASE_METHOD(LogFileTest, "Crash Log", "[.LogManual]") {
    tmpLogDir.mkdir();
    LogFiles::Options fileOptions{tmpLogDir.canonicalPath(), "Hello", 1024, 1, false};
    createLogger(fileOptions, LogLevel::Info);
    WARN("This test will crash the process, so you will need to manually inspect "
         << tmpLogDir.canonicalPath() << "/cbl_crash.log to see if things are working");
    c4log_enableFatalExceptionBacktrace();

    raise(SIGABRT);
}
#endif