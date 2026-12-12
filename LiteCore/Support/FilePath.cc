//
// FilePath.cc
//
// Copyright 2016-Present Couchbase, Inc.
//
// Use of this software is governed by the Business Source License included
// in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
// in that file, in accordance with the Business Source License, use of this
// software will be governed by the Apache License, Version 2.0, included in
// the file licenses/APL2.txt.
//

#include "FilePath.hh"
#include "Base.hh"
#include "Logging.hh"
#include "Error.hh"
#include "StringUtil.hh"
#include "PlatformIO.hh"
#include "betterassert.hh"
#include <sqlite3.h>  // for sqlite3_temp_directory
#include <fcntl.h>
#include <sys/stat.h>
#ifdef _MSC_VER
#    include <io.h>
#endif
#include <cerrno>
#include <cstdio>
#include <chrono>
#include <thread>
#include <algorithm>
#include <mutex>
#include <random>
#include <fstream>
#include <system_error>

using namespace std;
using namespace fleece;
using namespace litecore;

namespace litecore {

    static int to_errno(const std::error_code& ec) {
        if ( ec.category() == std::generic_category() ) { return ec.value(); }

        return ec.default_error_condition().value();
    }

    static std::string randomSuffix(size_t len = 12) {
        static const char         kChars[] = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
        thread_local std::mt19937 rng{std::random_device{}()};
        std::uniform_int_distribution<size_t> dist(0, sizeof(kChars) - 2);
        std::string                           s;
        s.reserve(len);
        for ( size_t i = 0; i < len; ++i ) s.push_back(kChars[dist(rng)]);
        return s;
    }

#ifdef _MSC_VER
    const string                 FilePath::kSeparator = "\\";
    static const char            kSeparatorChar       = '\\';
    static const char            kQuotedSeparatorChar = ':';
    static constexpr const char* kCurrentDir          = ".";
    typedef struct _stat64       lc_stat_t;
#else
    const string                 FilePath::kSeparator = "/";
    static const char            kSeparatorChar       = '/';
    static const char            kQuotedSeparatorChar = ':';
    static constexpr const char* kCurrentDir          = ".";
    typedef struct stat          lc_stat_t;
#endif

    // std::filesystem::path treats '/' as a separator for parsing purposes on every platform,
    // but it does not rewrite it to the native separator in the stored string. Many call sites
    // in this codebase build directory paths with a literal trailing '/' regardless of platform,
    // so trailing-separator trimming must recognize '/' as well as the native separator.
    static bool endsWithSeparator(const string& pathStr) {
        if ( pathStr.empty() ) return false;
        char c = pathStr.back();
#ifdef _MSC_VER
        return c == '/' || c == kSeparatorChar;
#else
        return c == kSeparatorChar;
#endif
    }

    // Remembers whether `path` had a trailing separator (i.e. denotes a directory), and removes it
    // unless the path is a root, because otherwise it messes with the parentDir() logic. A root
    // (such as "/" or "C:\") keeps its separator: "C:" alone means the current directory of drive C.
    static void trimTrailingSeparator(filesystem::path& path, bool& dirIntent) {
        auto pathStr = pathToUTF8(path);
        dirIntent    = endsWithSeparator(pathStr);
        if ( !dirIntent ) return;

        auto root    = pathToUTF8(path.root_path());
        bool trimmed = false;
        while ( pathStr.size() > 1 && pathStr != root && endsWithSeparator(pathStr) ) {
            pathStr.pop_back();
            trimmed = true;
        }
        if ( trimmed ) path = pathFromUTF8(pathStr);
    }

    FilePath::FilePath(std::filesystem::path&& path) : _path(std::move(path)) {
        trimTrailingSeparator(_path, _dirIntent);
    }

    FilePath::FilePath(const std::filesystem::path& path) : _path(path) { trimTrailingSeparator(_path, _dirIntent); }

    FilePath::FilePath(const std::string& path) : FilePath(pathFromUTF8(path)) {}

    FilePath::FilePath(std::string_view path) : FilePath(pathFromUTF8(path)) {}

    FilePath::FilePath(const char* path) : FilePath(pathFromUTF8(path)) {}

    FilePath::FilePath() : FilePath(filesystem::path(kCurrentDir)) { _dirIntent = true; }

    FilePath FilePath::directory(const std::string& path) { return FilePath(path).asDirectory(); }

    FilePath FilePath::asDirectory() const {
        FilePath result(*this);
        result._dirIntent = true;
        return result;
    }

    FilePath::operator alloc_slice() const { return alloc_slice(pathToUTF8(_path)); }

    pair<string, string> FilePath::splitPath(string_view path) {
        // A purely textual split, like FilePath itself: a trailing separator marks a directory.
        FilePath fp(path);
        if ( fp._dirIntent ) return {fp.path(), ""};

        filesystem::path fsPath = pathFromUTF8(path);
        if ( !fsPath.has_parent_path() ) { return {kCurrentDir, string(path)}; }
        return {pathToUTF8(fsPath.parent_path()), pathToUTF8(fsPath.filename())};
    }

    pair<string, string> FilePath::splitExtension(const string& file) {
        filesystem::path fsPath = pathFromUTF8(file);
        return {pathToUTF8(fsPath.stem()), pathToUTF8(fsPath.extension())};
    }

    string FilePath::sanitizedFileName(string name) {
        for ( auto& c : name ) {
            if ( c == kSeparatorChar ) c = kQuotedSeparatorChar;
        }
        return name;
    }

    static filesystem::path addExtension(const filesystem::path& name, const string& ext) {
        auto base = pathToUTF8(name.filename());
        return pathFromUTF8((ext[0] == '.') ? base + ext : base + "." + ext);
    }

    FilePath FilePath::withExtension(const string& ext) const {
        auto name = pathFromUTF8(unextendedName());
        if ( ext.empty() ) return filesystem::path(_path.parent_path()) / name;
        else
            return filesystem::path(_path.parent_path()) / addExtension(name, ext);
    }

    FilePath FilePath::withExtensionIfNone(const string& ext) const {
        if ( extension().empty() ) return addingExtension(ext);
        else
            return *this;
    }

    FilePath FilePath::addingExtension(const string& ext) const {
        if ( ext.empty() ) return *this;
        return filesystem::path(_path.parent_path()) / addExtension(_path.filename(), ext);
    }

    FilePath FilePath::appendingToName(const std::string& suffix) const {
        auto otherPath = _path;
        otherPath += pathFromUTF8(suffix);
        FilePath result(std::move(otherPath));
        result._dirIntent = isDir();
        return result;
    }

    string FilePath::dirName() const {
        auto   d = isDir() ? _path : _path.parent_path();
        string s = d.empty() ? string(kCurrentDir) : pathToUTF8(d);
        if ( !endsWithSeparator(s) ) s += kSeparatorChar;
        return s;
    }

    string FilePath::canonicalPath() const {
#ifdef _MSC_VER
        // Like GetFullPathName: makes the path absolute and removes "." and "..", but does not
        // resolve links, and doesn't require the path to exist.
        error_code ec;
        auto       abs = filesystem::absolute(_path, ec);
        if ( ec ) error::_throw(error::POSIX, to_errno(ec));
        return pathToUTF8(abs.lexically_normal());
#else
        // (realpath, unlike std::filesystem::weakly_canonical, resolves ".." without needing to
        // access the directory it removes.)
        if ( char* canon = ::realpath(path().c_str(), nullptr) ) {
            string canonStr(canon);
            free(canon);
            return canonStr;
        }

        if ( errno == ENOENT && !isDir() ) {
            // A file that doesn't exist (yet) has the canonical path of its directory.
            return pathToUTF8(pathFromUTF8(dir().canonicalPath()) / _path.filename());
        }
        error::_throwErrno();
#endif
    }

    int64_t FilePath::dataSize() const {
        error_code ec;
        auto       size = filesystem::file_size(_path, ec);
        if ( ec ) {
            if ( to_errno(ec) == ENOENT ) return -1;
            error::_throw(error::POSIX, to_errno(ec));
        }
        return fleece::narrow_cast<int64_t>(size);
    }

    time_t FilePath::lastModified() const {
        error_code ec;
        auto       t = filesystem::last_write_time(_path, ec);
        if ( ec ) {
            if ( to_errno(ec) == ENOENT ) return -1;
            error::_throw(error::POSIX, to_errno(ec));
        }
        // file_time_type's clock has an unspecified epoch, so it can't be converted by counting ticks.
        auto sysTime = chrono::time_point_cast<chrono::system_clock::duration>(
                t - filesystem::file_time_type::clock::now() + chrono::system_clock::now());
        return chrono::system_clock::to_time_t(sysTime);
    }

    // Appends `name` to `base`. A name that is absolute is taken to be relative to `base`, so a caller
    // can't make a path escape from the directory it is joined to.
    static filesystem::path joinPath(const filesystem::path& base, const string& name) {
        return base / pathFromUTF8(name).relative_path();
    }

    FilePath FilePath::operator[](const string& name) const {
        assert_precondition(isDir());
        if ( name.empty() ) return *this;
        return FilePath(joinPath(_path, name));
    }

    FilePath FilePath::fileNamed(const std::string& filename) const {
        assert_precondition(isDir());
        auto       retVal = joinPath(_path, filename);
        error_code ec;
        if ( filesystem::exists(retVal, ec) ) { assert_postcondition(!filesystem::is_directory(retVal, ec)); }
        return FilePath(std::move(retVal));
    }

    FilePath FilePath::subdirectoryNamed(const std::string& dirname) const {
        assert_precondition(isDir());
        auto       retVal = joinPath(_path, dirname);
        error_code ec;
        if ( filesystem::exists(retVal, ec) ) { assert_postcondition(filesystem::is_directory(retVal, ec)); }
        return FilePath(std::move(retVal)).asDirectory();
    }

    FilePath FilePath::parentDir() const {
        auto parent = _path.parent_path();
        if ( parent == _path ) {
            return *this;  // root directory
        }
        if ( parent.empty() ) {
            if ( _path == kCurrentDir ) { error::_throw(error::POSIX, EINVAL); }

            // relative path with no parent
            return FilePath(filesystem::path(kCurrentDir)).asDirectory();
        }

        return FilePath(std::move(parent)).asDirectory();
    }

    /* static */ FilePath FilePath::sharedTempDirectory(const string& location) {
        FilePath alternate(location);
        alternate = alternate.dir();

        // Hardcode tmp name so that a new directory doesn't get created every time
        alternate = alternate.subdirectoryNamed(".cblite");
        (void)alternate.mkdir(0755);
        return alternate;
    }

#pragma mark - ENUMERATION:

    // Calls `fn` with the full path of each item in this path's directory whose name starts with `prefix`.
    static void forEachEntry(const filesystem::path& dirPath, const string& prefix,
                             function_ref<void(const FilePath&)> fn) {
        // A bare filename has an empty parent, which can't be enumerated.
        filesystem::path dir = dirPath.empty() ? filesystem::path(kCurrentDir) : dirPath;

        error_code                     ec;
        filesystem::directory_iterator it(dir, ec);
        if ( ec ) error::_throw(error::POSIX, to_errno(ec));
        for ( filesystem::directory_iterator end; it != end; it.increment(ec) ) {
            if ( ec ) break;
            // The entry's path already includes `dir`, so it must not be joined to it again.
            const auto& entryPath = it->path();
            if ( !prefix.empty() && pathToUTF8(entryPath.filename()).find(prefix) != 0 ) continue;
            fn(FilePath(entryPath));
        }
        if ( ec ) error::_throw(error::POSIX, to_errno(ec));
    }

    void FilePath::forEachMatch(function_ref<void(const FilePath&)> fn) const {
        if ( isDir() ) forEachEntry(_path, "", fn);
        else
            forEachEntry(_path.parent_path(), pathToUTF8(_path.filename()), fn);
    }

    void FilePath::forEachFile(function_ref<void(const FilePath&)> fn) const {
        forEachEntry(isDir() ? _path : _path.parent_path(), "", fn);
    }

#pragma mark - OPERATIONS:

    void FilePath::mustExistAsDir() const {
        error_code ec;
        auto       st = filesystem::status(_path, ec);
        if ( filesystem::is_directory(st) ) return;
        if ( ec && to_errno(ec) != ENOENT ) error::_throw(error::POSIX, to_errno(ec));
        // Missing is not the same as not being a directory:
        error::_throw(error::POSIX, filesystem::exists(st) ? ENOTDIR : ENOENT);
    }

    bool FilePath::mkdir(int mode) const {
        // Not std::filesystem::create_directory: that would need the permissions to be set
        // afterwards, bypassing the umask.
        if ( mkdir_u8(path().c_str(), mode) != 0 ) {
            if ( errno != EEXIST ) error::_throwErrno();
            return false;
        }
        return true;
    }

    static string makePathTemplate(const FilePath* fp) {
        string path = fp->path();
        return path + randomSuffix();
    }

    FilePath FilePath::mkTempFile(FILE** outHandle) const {
        for ( int attempt = 0; attempt < 100; ++attempt ) {
            auto pathTemplate = makePathTemplate(this);
            // Exclusive creation, owner-only access, like mkstemp. (_O_BINARY: blobs must be
            // written verbatim, without LF -> CRLF translation.)
#ifdef _MSC_VER
            int fd = open_u8(pathTemplate.c_str(), _O_RDWR | _O_CREAT | _O_EXCL | _O_BINARY, _S_IREAD | _S_IWRITE);
#else
            int fd = open_u8(pathTemplate.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
#endif
            if ( fd < 0 ) {
                if ( errno == EEXIST ) continue;
                error::_throwErrno();
            }

            if ( outHandle ) {
                *outHandle = fdopen(fd, "wb+");
                if ( !*outHandle ) {
                    int err = errno;
                    fdclose(fd);
                    error::_throw(error::POSIX, err);
                }
            } else {
                fdclose(fd);
            }

            return FilePath(pathTemplate);
        }

        error::_throw(error::POSIX, EEXIST);
    }

    FilePath FilePath::mkTempDir() const {
        for ( int attempt = 0; attempt < 100; ++attempt ) {
            auto pathTemplate = makePathTemplate(this);
            if ( mkdir_u8(pathTemplate.c_str(), 0700) == 0 ) return FilePath(pathTemplate).asDirectory();
            if ( errno != EEXIST ) error::_throwErrno();
        }

        error::_throw(error::POSIX, EEXIST);
    }

    bool FilePath::del() const {
        error_code ec;
        if ( filesystem::remove(_path, ec) ) return true;

        int err = to_errno(ec);
        if ( err == 0 || err == ENOENT ) return false;  // (remove returns false if there was nothing to remove)

#ifdef _MSC_VER
        if ( err == EACCES ) {
            setReadOnly(false);
            ec.clear();
            if ( filesystem::remove(_path, ec) ) return true;
            err = to_errno(ec);
            if ( err == 0 || err == ENOENT ) return false;
        }
#endif

        error(error::POSIX, err, "Couldn't delete file")._throw(1);
    }

    static void _delRecursive(const FilePath& path) {
        // Don't follow symbolic links: delete the link, not what it points to.
        error_code ec;
        if ( filesystem::is_directory(filesystem::symlink_status(pathFromUTF8(path.path()), ec)) ) {
            // (As a directory, so that if it is removed meanwhile, this fails instead of enumerating
            // the directory that contained it.)
            FilePath::directory(path.path()).forEachFile([](const FilePath& f) { f.delRecursive(); });
        }
        path.del();
    }

    bool FilePath::delRecursive() const {
        error_code ec;
        if ( !filesystem::exists(filesystem::symlink_status(_path, ec)) ) return false;
        _delRecursive(*this);
        return true;
    }

    void FilePath::copyTo(const string& to) const {
        error_code ec;
        filesystem::copy(_path, pathFromUTF8(to),
                         filesystem::copy_options::recursive | filesystem::copy_options::overwrite_existing, ec);
        if ( ec ) error::_throw(error::POSIX, to_errno(ec));
    }

    void FilePath::moveTo(const string& to) const {
        auto       dest = pathFromUTF8(to);
        error_code ec;
#ifdef _MSC_VER
        // MoveFileEx(..., MOVEFILE_REPLACE_EXISTING), which std::filesystem::rename uses on Windows,
        // is known to intermittently fail with ERROR_ACCESS_DENIED on a file that was just created
        // and closed (observed on Windows Server 2022 CI runners), so retry a few times.
        // It also fails if the destination is a directory or a read-only file. Only when it has failed,
        // and the source exists, clear the way: remove an empty destination directory, or make the
        // destination file writable. (A non-empty directory can't be removed, so the rename will
        // report the failure.)
        constexpr int kMaxAttempts = 5;
        for ( int attempt = 1; attempt <= kMaxAttempts; ++attempt ) {
            ec.clear();
            filesystem::rename(_path, dest, ec);
            if ( !ec || attempt == kMaxAttempts ) break;
            if ( ec != errc::permission_denied && ec != errc::file_exists ) break;

            error_code ec2;
            if ( filesystem::exists(_path, ec2) && filesystem::exists(dest, ec2)
                 && !filesystem::equivalent(_path, dest, ec2) ) {
                if ( filesystem::is_directory(dest, ec2) ) {
                    filesystem::remove(dest, ec2);
                } else {
                    filesystem::permissions(dest, filesystem::perms::owner_write, filesystem::perm_options::add, ec2);
                }
            }
            this_thread::sleep_for(chrono::milliseconds(50 * attempt));
        }
#else
        filesystem::rename(_path, dest, ec);
#endif
        if ( ec ) { error::_throw(error::POSIX, to_errno(ec)); }
    }

    void FilePath::moveToReplacingDir(const FilePath& to, bool asyncCleanup) const {
#ifdef _MSC_VER
        bool overwriting = to.exists();
#else
        bool overwriting = to.existsAsDir();
#endif
        if ( !overwriting ) {
            // Simple case; can do an atomic move
            moveTo(to);
            return;
        }

        // Move the old item aside, to be deleted later:
        auto     parent = to.parentDir().path();
        FilePath trashDir(FilePath::sharedTempDirectory(parent)["CBL_Obsolete-"].mkTempDir());
        FilePath trashPath = trashDir[to.fileOrDirName()];
        to.moveTo(trashPath);

        try {
            // Move to the destination:
            moveTo(to);
        } catch ( ... ) {
            // Crap! Put the old item back and fail:
            trashPath.moveTo(to);
            throw;
        }

        // Finally delete the old item:
        if ( asyncCleanup ) {
            thread([=] {
                trashDir.delRecursive();
                Log("Finished async delete of replaced <%s>", trashPath.path().c_str());
            }).detach();
        } else {
            trashDir.delRecursive();
        }
    }

    void FilePath::setReadOnly(bool readOnly) const {
        filesystem::perms p = readOnly ? filesystem::perms::owner_read
                                       : (filesystem::perms::owner_read | filesystem::perms::owner_write);
        error_code        ec;
        filesystem::permissions(_path, p, ec);
        if ( ec ) { error::_throw(error::POSIX, to_errno(ec)); }
    }


}  // namespace litecore
