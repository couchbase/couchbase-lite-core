//
// DataFile_Test.cc
//
// Copyright 2014-Present Couchbase, Inc.
//
// Use of this software is governed by the Business Source License included
// in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
// in that file, in accordance with the Business Source License, use of this
// software will be governed by the Apache License, Version 2.0, included in
// the file licenses/APL2.txt.
//

#include "DataFile.hh"
#include "SQLiteKeyStore.hh"
#include "RecordEnumerator.hh"
#include "Error.hh"
#include "FilePath.hh"
#include "FleeceImpl.hh"
#include "SecureRandomize.hh"
#ifndef _MSC_VER
#    include <sys/stat.h>
#endif

#include "LiteCoreTest.hh"
#include <set>
#include <sstream>
#include <cinttypes>

using namespace litecore;
using namespace fleece::impl;
using namespace std;

class KeyStoreTestFixture : public DataFileTestFixture {
  public:
    static constexpr int         numberOfOptions               = 2;
    static constexpr const char* nameOfOption[numberOfOptions] = {"SQLiteKeyStore", "BothKeyStore"};

    KeyStoreTestFixture(int option) {
        if ( int(option) == 0 ) {
            // On the first pass use a non-Both KeyStore
            keyStoreName = "test";
            store        = &db->getKeyStore(keyStoreName);
        } else {
            keyStoreName = store->name();
        }
        Log("    ---- Using KeyStore '%s', a %s", keyStoreName.c_str(), typeid(*store).name());
    }

    string keyStoreName;
};

// Clang-Tidy suggests to make the parameters `const&`, but the parameters are modified on Windows.
static void check_parent(string full, string parent) {  // NOLINT(performance-unnecessary-value-param)
#ifdef _MSC_VER
    replace(full.begin(), full.end(), '/', '\\');
    replace(parent.begin(), parent.end(), '/', '\\');
#endif

    CHECK(FilePath(full).parentDir().path() == parent);
}

N_WAY_TEST_CASE_METHOD(KeyStoreTestFixture, "DbInfo", "[DataFile]") {
    REQUIRE(db->isOpen());
    REQUIRE(&store->dataFile() == db.get());
    REQUIRE(store->recordCount() == 0);
    REQUIRE(store->lastSequence() == 0_seq);
}

N_WAY_TEST_CASE_METHOD(KeyStoreTestFixture, "Delete DB", "[DataFile]") {
    auto path = db->filePath();
    deleteDatabase();
    path.forEachMatch(
            [](const FilePath& file) { FAIL("Leftover file(s) '" << file.path() << "' after deleting database"); });
}

N_WAY_TEST_CASE_METHOD(KeyStoreTestFixture, "DataFile CreateDoc", "[DataFile]") {
    alloc_slice key("key");
    {
        ExclusiveTransaction t(db);
        RecordUpdate         rec(key, "body"_sl);
        rec.version = "version"_sl;
        rec.extra   = "extra"_sl;
        CHECK(store->set(rec, KeyStore::kUpdateSequence, t) == 1_seq);
        t.commit();
    }
    CHECK(store->lastSequence() == 1_seq);

    // Get by key:
    Record rec = store->get(key, kMetaOnly);
    REQUIRE(rec.exists());
    CHECK(rec.key() == key);
    CHECK(rec.body() == nullslice);
    CHECK(rec.bodySize() == 4);
    CHECK(rec.version() == "version"_sl);
    CHECK(rec.extra() == nullslice);
    CHECK(rec.sequence() == 1_seq);

    rec = store->get(key, kCurrentRevOnly);
    REQUIRE(rec.exists());
    CHECK(rec.key() == key);
    CHECK(rec.body() == "body"_sl);
    CHECK(rec.bodySize() == 4);
    CHECK(rec.version() == "version"_sl);
    CHECK(rec.extra() == nullslice);
    CHECK(rec.sequence() == 1_seq);

    rec = store->get(key, kEntireBody);
    REQUIRE(rec.exists());
    CHECK(rec.key() == key);
    CHECK(rec.body() == "body"_sl);
    CHECK(rec.bodySize() == 4);
    CHECK(rec.version() == "version"_sl);
    CHECK(rec.extra() == "extra"_sl);
    CHECK(rec.sequence() == 1_seq);

    // Get by sequence:
    rec = store->get(1_seq);
    REQUIRE(rec.exists());
    CHECK(rec.key() == key);
    CHECK(rec.body() == "body"_sl);
    CHECK(rec.bodySize() == 4);
    CHECK(rec.version() == "version"_sl);
    CHECK(rec.extra() == "extra"_sl);
    CHECK(rec.sequence() == 1_seq);
}

N_WAY_TEST_CASE_METHOD(KeyStoreTestFixture, "DataFile SaveDocs", "[DataFile]") {
    {
        //WORKAROUND: Add a rec before the main transaction so it doesn't start at sequence 0
        ExclusiveTransaction t(db);
        Record               rec("a"_sl);
        rec.setBody("A"_sl);
        store->set(rec, true, t);
        t.commit();
    }

    unique_ptr<DataFile> aliased_db{newDatabase(db->filePath())};
    REQUIRE(aliased_db->getKeyStore(keyStoreName).get("a"_sl).body() == alloc_slice("A"));

    {
        ExclusiveTransaction t(db);
        Record               rec("rec"_sl);
        rec.setVersion("m-e-t-a"_sl);
        rec.setBody("THIS IS THE BODY"_sl);
        store->set(rec, true, t);

        REQUIRE(rec.sequence() == 2_seq);
        REQUIRE(store->lastSequence() == 2_seq);
        auto doc_alias = store->get(rec.sequence());
        REQUIRE(doc_alias.key() == rec.key());
        REQUIRE(doc_alias.version() == rec.version());
        REQUIRE(doc_alias.body() == rec.body());

        doc_alias.setBody("NU BODY"_sl);
        store->set(doc_alias, true, t);

        REQUIRE(store->read(rec));
        REQUIRE(rec.sequence() == 3_seq);
        REQUIRE(rec.version() == doc_alias.version());
        REQUIRE(rec.body() == doc_alias.body());

        // Record shouldn't exist outside transaction yet:
        REQUIRE(aliased_db->getKeyStore(keyStoreName).get("rec"_sl).sequence() == 0_seq);
        t.commit();
    }

    REQUIRE(store->get("rec"_sl).sequence() == 3_seq);
    REQUIRE(aliased_db->getKeyStore(keyStoreName).get("rec"_sl).sequence() == 3_seq);
}

static void createNumberedDocs(KeyStore* store, int n = 100, bool withAssertions = true) {
    ExclusiveTransaction t(store->dataFile());
    for ( int i = 1; i <= n; i++ ) {
        string       docID = stringWithFormat("rec-%03d", i);
        RecordUpdate rec(docID, docID);
        sequence_t   seq = store->set(rec, KeyStore::kUpdateSequence, t);
        if ( withAssertions ) {
            REQUIRE(seq == (sequence_t)i);
            REQUIRE(store->get(slice(docID)).body() == slice(docID));
        }
    }
    t.commit();
}

N_WAY_TEST_CASE_METHOD(KeyStoreTestFixture, "DataFile EnumerateDocs", "[DataFile]") {
    {
        INFO("Enumerate empty db");
        int              i = 0;
        RecordEnumerator e(*store);
        for ( ; e.next(); ++i ) { FAIL("Shouldn't have found any docs"); }
        REQUIRE_FALSE(e.hasRecord());
    }

    createNumberedDocs(store);

    for ( int metaOnly = 0; metaOnly <= 1; ++metaOnly ) {
        INFO("Enumerate over all docs, metaOnly=" << metaOnly);
        RecordEnumerator::Options opts;
        opts.contentOption = metaOnly ? kMetaOnly : kEntireBody;

        {
            int              i = 1;
            RecordEnumerator e(*store, opts);
            for ( ; e.next(); ++i ) {
                string expectedDocID = stringWithFormat("rec-%03d", i);
                REQUIRE(e->key() == alloc_slice(expectedDocID));
                REQUIRE(e->sequence() == (sequence_t)i);
                REQUIRE(e->bodySize() > 0);  // even metaOnly should set the body size
            }
            REQUIRE(i == 101);
            REQUIRE_FALSE(e.hasRecord());
        }
    }
}

N_WAY_TEST_CASE_METHOD(KeyStoreTestFixture, "DataFile EnumerateDocsDescending", "[DataFile]") {
    RecordEnumerator::Options opts;
    opts.sortOption = kDescending;

    createNumberedDocs(store);

    SECTION("Enumerate over all docs, descending key:") {
        int i = 100;
        for ( RecordEnumerator e(*store, opts); e.next(); --i ) {
            alloc_slice expectedDocID(stringWithFormat("rec-%03d", i));
            REQUIRE(e->key() == expectedDocID);
            REQUIRE(e->sequence() == (sequence_t)i);
        }
        REQUIRE(i == 0);
    }
}

N_WAY_TEST_CASE_METHOD(KeyStoreTestFixture, "DataFile EnumerateDocs Deleted", "[DataFile]") {
    RecordEnumerator::Options opts;

    createNumberedDocs(store);
    {
        // Delete docs 10, 20, ... 100
        ExclusiveTransaction t(db);
        for ( int i = 10; i <= 100; i += 10 ) {
            string       docID = stringWithFormat("rec-%03d", i);
            RecordUpdate update(docID, "", DocumentFlags::kDeleted);
            update.sequence = sequence_t(i);
            update.version  = "2-0000";
            sequence_t seq  = store->set(update, KeyStore::kUpdateSequence, t);
            CHECK(seq == sequence_t(100 + i / 10));
        }
        t.commit();
    }

    CHECK(store->recordCount(false) == 90);
    CHECK(store->recordCount(true) == 100);

    for ( int includeDeleted = 0; includeDeleted <= 1; ++includeDeleted ) {
        Log("    ---- includeDeleted = %d", includeDeleted);
        opts.includeDeleted = includeDeleted;
        int              i  = 1;
        RecordEnumerator e(*store, opts);
        for ( ; e.next(); ++i ) {
            if ( !includeDeleted && (i % 10 == 0) ) ++i;
            cout << i << " ";
            string expectedDocID = stringWithFormat("rec-%03d", i);
            CHECK(e->key() == expectedDocID);
            if ( i % 10 != 0 ) {
                CHECK(e->sequence() == (sequence_t)i);
                CHECK(e->bodySize() == 7);
                CHECK(e->flags() == DocumentFlags::kNone);
            } else {
                CHECK(e->sequence() == sequence_t(100 + (i / 10)));
                CHECK(e->bodySize() == 0);
                CHECK(e->flags() == DocumentFlags::kDeleted);
            }
        }
        cout << "\n";
        if ( !includeDeleted && (i % 10 == 0) ) ++i;
        CHECK(i == 101);
        REQUIRE_FALSE(e.hasRecord());
    }
}

N_WAY_TEST_CASE_METHOD(KeyStoreTestFixture, "DataFile AbortTransaction", "[DataFile]") {
    // Initial record:
    Record a("a");
    a.setBody("A");
    {
        ExclusiveTransaction t(db);
        store->set(a, true, t);
        t.commit();
    }
    {
        ExclusiveTransaction t(db);
        createDoc("x"_sl, "X"_sl, t);
        a.setBody("Z");
        store->set(a, true, t);
        REQUIRE(store->get("a"_sl).body() == alloc_slice("Z"));
        REQUIRE(store->get("a"_sl).body() == alloc_slice("Z"));
        t.abort();
    }
    REQUIRE(store->get("a"_sl).body() == alloc_slice("A"));
    REQUIRE(store->get("x"_sl).sequence() == 0_seq);
}

// Test for MB-12287
N_WAY_TEST_CASE_METHOD(KeyStoreTestFixture, "DataFile TransactionsThenIterate", "[DataFile]") {
    unique_ptr<DataFile> db2{newDatabase(db->filePath())};

    const unsigned kNTransactions = 42;  // 41 is ok, 42+ fails
    const unsigned kNDocs         = 100;

    for ( unsigned t = 1; t <= kNTransactions; t++ ) {
        ExclusiveTransaction trans(db);
        for ( unsigned d = 1; d <= kNDocs; d++ ) {
            string docID = stringWithFormat("%03lu.%03lu", (unsigned long)t, (unsigned long)d);
            createDoc(slice(docID), "some record content goes here"_sl, trans);
        }
        trans.commit();
    }

    int i = 0;
    for ( RecordEnumerator iter(db2->defaultKeyStore()); iter.next(); ) {
        slice key = ((const litecore::Record*)iter)->key();
        //INFO("key = %s", key);
        unsigned t = (i / kNDocs) + 1;
        unsigned d = (i % kNDocs) + 1;
        REQUIRE(key == slice(stringWithFormat("%03lu.%03lu", (unsigned long)t, (unsigned long)d)));
        i++;
    }
}

N_WAY_TEST_CASE_METHOD(KeyStoreTestFixture, "DataFile DeleteKey", "[DataFile]") {
    slice key("a");
    {
        ExclusiveTransaction t(db);
        createDoc(key, "A"_sl, t);
        t.commit();
    }
    REQUIRE(store->lastSequence() == 1_seq);
    {
        ExclusiveTransaction t(db);
        store->del(key, t);
        t.commit();
    }
    Record rec = store->get(key);
    REQUIRE_FALSE(rec.exists());
    REQUIRE(store->lastSequence() == 1_seq);
}

N_WAY_TEST_CASE_METHOD(KeyStoreTestFixture, "DataFile DeleteDoc", "[DataFile]") {
    slice key("a");
    {
        ExclusiveTransaction t(db);
        createDoc(key, "A"_sl, t);
        t.commit();
    }

    {
        ExclusiveTransaction t(db);
        Record               rec = store->get(key);
        store->del(rec, t);
        t.commit();
    }

    Record rec = store->get(key);
    //    REQUIRE(rec.deleted());
    REQUIRE_FALSE(rec.exists());
}

// Tests workaround for ForestDB bug MB-18753
N_WAY_TEST_CASE_METHOD(KeyStoreTestFixture, "DataFile DeleteDocAndReopen", "[DataFile]") {
    slice key("a");
    {
        ExclusiveTransaction t(db);
        createDoc(key, "A"_sl, t);
        t.commit();
    }

    {
        ExclusiveTransaction t(db);
        Record               rec = store->get(key);
        store->del(rec, t);
        t.commit();
    }

    Record rec = store->get(key);
    //    REQUIRE(rec.deleted());
    REQUIRE_FALSE(rec.exists());

    reopenDatabase();

    Record doc2 = store->get(key);
    //    REQUIRE(doc2.deleted());
    REQUIRE_FALSE(doc2.exists());
}

N_WAY_TEST_CASE_METHOD(KeyStoreTestFixture, "DataFile KeyStoreInfo", "[DataFile]") {
    REQUIRE(store->lastSequence() == 0_seq);
    REQUIRE(store->name() == keyStoreName);

    REQUIRE(store->recordCount() == 0);
    REQUIRE(store->lastSequence() == 0_seq);
}

N_WAY_TEST_CASE_METHOD(KeyStoreTestFixture, "DataFile KeyStore Create-Then-Abort", "[DataFile]") {
    {
        ExclusiveTransaction t(db);
        KeyStore&            s = db->getKeyStore("store", KeyStore::noSequences);
        s.setKV("key"_sl, "value"_sl, t);
        t.abort();
    }
    // KeyStore's table `kv_store` doesn't exist on disk because the transaction was aborted.
    // Now try to write to it again -- the KeyStore should repeat the CREATE TABLE command.
    {
        ExclusiveTransaction t(db);
        KeyStore&            s = db->getKeyStore("store", KeyStore::noSequences);
        s.setKV("key"_sl, "value"_sl, t);
        t.commit();
    }
}

N_WAY_TEST_CASE_METHOD(KeyStoreTestFixture, "DataFile KeyStoreWrite", "[DataFile]") {
    alloc_slice key("key");
    {
        ExclusiveTransaction t(db);
        createDoc(*store, key, "value"_sl, t);
        t.commit();
    }
    REQUIRE(store->lastSequence() == 1_seq);
    Record rec = store->get(key);
    REQUIRE(rec.key() == key);
    REQUIRE(rec.exists());
    REQUIRE(rec.body() == "value"_sl);
}

N_WAY_TEST_CASE_METHOD(KeyStoreTestFixture, "DataFile Conditional Write", "[DataFile]") {
    alloc_slice key("key");
    sequence_t  oldSeq = 0_seq;
    sequence_t  newSeq;
    {
        ExclusiveTransaction t(db);
        RecordUpdate         rec(key, "initialvalue"_sl);
        rec.sequence = oldSeq;
        newSeq       = store->set(rec, KeyStore::kUpdateSequence, t);
        CHECK(newSeq == 1_seq);

        rec.body     = "wronginitialvalue"_sl;
        rec.sequence = oldSeq;
        auto badSeq  = store->set(rec, KeyStore::kUpdateSequence, t);
        CHECK(badSeq == 0_seq);
        t.commit();
    }

    REQUIRE(store->lastSequence() == 1_seq);
    REQUIRE(store->get(key).body() == "initialvalue"_sl);

    {
        ExclusiveTransaction t(db);
        RecordUpdate         rec(key, "updatedvalue"_sl);
        rec.sequence = newSeq;
        newSeq       = store->set(rec, KeyStore::kUpdateSequence, t);
        CHECK(newSeq == 2_seq);
        t.commit();
    }

    REQUIRE(store->lastSequence() == 2_seq);
    Record rec2 = store->get(key);
    REQUIRE(rec2.body() == "updatedvalue"_sl);

    // Now mark it as deleted:
    {
        ExclusiveTransaction t(db);
        RecordUpdate         rec(key, "", DocumentFlags::kDeleted);
        rec.version  = "3-00";
        rec.sequence = 0_seq;
        CHECK(store->set(rec, KeyStore::kUpdateSequence, t) == 0_seq);
        rec.sequence = 666_seq;
        CHECK(store->set(rec, KeyStore::kUpdateSequence, t) == 0_seq);
        rec.sequence = newSeq;
        newSeq       = store->set(rec, KeyStore::kUpdateSequence, t);
        CHECK(newSeq == 3_seq);
        t.commit();
    }

    CHECK(store->lastSequence() == 3_seq);
    Record rec3 = store->get(key);
    CHECK(rec3.flags() == DocumentFlags::kDeleted);
    CHECK(rec3.body() == ""_sl);
    CHECK(rec3.version() == "3-00"_sl);

    // Update deleted:
    {
        ExclusiveTransaction t(db);
        RecordUpdate         rec(key, "", DocumentFlags::kDeleted);
        rec.version  = "4-000";
        rec.sequence = 0_seq;
        CHECK(store->set(rec, KeyStore::kUpdateSequence, t) == 0_seq);
        rec.sequence = 2_seq;
        CHECK(store->set(rec, KeyStore::kUpdateSequence, t) == 0_seq);
        rec.sequence = newSeq;
        newSeq       = store->set(rec, KeyStore::kUpdateSequence, t);
        CHECK(newSeq == 4_seq);
        t.commit();
    }

    CHECK(store->lastSequence() == 4_seq);
    Record rec4 = store->get(key);
    CHECK(rec4.flags() == DocumentFlags::kDeleted);
    CHECK(rec4.version() == "4-000"_sl);

    // Un-delete:
    {
        ExclusiveTransaction t(db);
        RecordUpdate         rec(key, "recreated");
        rec.sequence = 0_seq;
        CHECK(store->set(rec, KeyStore::kUpdateSequence, t) == 0_seq);
        rec.sequence = 2_seq;
        CHECK(store->set(rec, KeyStore::kUpdateSequence, t) == 0_seq);
        rec.sequence = newSeq;
        newSeq       = store->set(rec, KeyStore::kUpdateSequence, t);
        CHECK(newSeq == 5_seq);
        t.commit();
    }

    CHECK(store->lastSequence() == 5_seq);
    Record rec5 = store->get(key);
    CHECK(rec5.flags() == DocumentFlags::kNone);
    CHECK(rec5.body() == "recreated");
}

TEST_CASE_METHOD(DataFileTestFixture, "DataFile Move Record", "[DataFile]") {
    {
        ExclusiveTransaction t(db);
        createDoc("xxx", "x", t);

        RecordUpdate rec("key", "value", DocumentFlags::kHasAttachments);
        rec.version    = "version";
        rec.extra      = "extra";
        sequence_t seq = store->set(rec, KeyStore::kUpdateSequence, t);
        CHECK(seq == 2_seq);
        t.commit();
    }
    CHECK(store->lastSequence() == 2_seq);
    CHECK(store->purgeCount() == 0);

    KeyStore& otherStore = db->getKeyStore("other");
    CHECK(otherStore.lastSequence() == 0_seq);
    CHECK(otherStore.purgeCount() == 0);

    {
        ExclusiveTransaction t(db);
        store->moveTo("key", otherStore, t, "newKey");
        t.commit();
    }

    Record rec = otherStore.get("newKey");
    REQUIRE(rec.exists());
    CHECK(rec.key() == "newKey");
    CHECK(rec.body() == "value");
    CHECK(rec.version() == "version");
    CHECK(rec.extra() == "extra");
    CHECK(rec.flags() == DocumentFlags::kHasAttachments);
    CHECK(rec.sequence() == 1_seq);
    CHECK(otherStore.lastSequence() == 1_seq);

    rec = store->get("key");
    CHECK_FALSE(rec.exists());
    CHECK(store->lastSequence() == 2_seq);
    CHECK(store->purgeCount() == 1);

    {
        ExclusiveTransaction t(db);

        // Moving a nonexistent record:
        try {
            ExpectingExceptions x;
            store->moveTo("key", otherStore, t, "bogus");
            FAIL_CHECK("Moving nonexistent record didn't throw");
        } catch ( const error& x ) {
            CHECK(x.domain == error::LiteCore);
            CHECK(x.code == error::NotFound);
        }

        // Moving onto an existing record:
        try {
            ExpectingExceptions x;
            store->moveTo("xxx", otherStore, t, "newKey");
        } catch ( const error& x ) {
            CHECK(x.domain == error::LiteCore);
            CHECK(x.code == error::Conflict);
        }
    }
}

TEST_CASE_METHOD(DataFileTestFixture, "DataFile KeyStoreAfterClose", "[DataFile][!throws]") {
    alloc_slice key("key");
    db->close();
    ExpectException(error::LiteCore, error::NotOpen, [&] { Record rec = store->get(key); });
}

TEST_CASE_METHOD(DataFileTestFixture, "DataFile ReadOnly", "[DataFile][!throws]") {
    {
        ExclusiveTransaction t(db);
        createDoc("key"_sl, "value"_sl, t);
        t.commit();
    }
    // Reopen db as read-only:
    auto options      = db->options();
    options.writeable = false;
    options.create    = false;
    reopenDatabase(&options);

    auto rec = store->get("key"_sl);
    REQUIRE(rec.exists());

    // Attempt to change a rec:
    ExpectException(error::LiteCore, error::NotWriteable, [&] {
        ExclusiveTransaction t(db);
        createDoc("key"_sl, "somethingelse"_sl, t);
        t.commit();
    });

    // Now try to open a nonexistent db, read-only:
    ExpectException(error::LiteCore, error::CantOpenFile,
                    [&] { (void)newDatabase(FilePath("/tmp/db_non_existent"), &options); });
}

TEST_CASE_METHOD(DataFileTestFixture, "DataFile Compact", "[DataFile]") {
    createNumberedDocs(store, 10000, false);

    {
        ExclusiveTransaction t(db);
        for ( int i = 2000; i <= 7000; i++ ) {
            auto   docID = stringWithFormat("rec-%03d", i);
            Record rec   = store->get((slice)docID);
            store->del(rec, t);
        }
        t.commit();
    }

    uint64_t oldSize = db->fileSize();

    SECTION("Close & reopen (incremental vacuum on close)") { reopenDatabase(); }
    SECTION("Compact database (vacuum)") { db->maintenance(DataFile::kCompact); }

    uint64_t newSize = db->fileSize();
    Log("File size went from %" PRIu64 " to %" PRIu64, oldSize, newSize);
    CHECK((oldSize > 100000 && newSize < oldSize - 100000));
}

TEST_CASE("CanonicalPath") {
#ifdef _MSC_VER
    const char* startPath = "C:\\folder\\..\\subfolder\\";
    string      endPath   = "C:\\subfolder";
#else
    auto tmpPath   = TestFixture::sTempDir.path();
    auto startPath = tmpPath + "/folder/";
    ::mkdir(startPath.c_str(), 777);
    startPath += "../subfolder/";
    auto endPath = tmpPath + "/subfolder";
    ::mkdir(endPath.c_str(), 777);
#    if __APPLE__ && !TARGET_OS_IPHONE
    endPath   = "/private" + endPath;
#    endif
#endif

    FilePath path(startPath);
    CHECK(path.canonicalPath() == endPath);

#ifdef _MSC_VER
    startPath = (const char*)u8"C:\\日本語";
    endPath   = startPath;
#else
    startPath = tmpPath + (const char*)u8"日本語";
    ::mkdir(startPath.c_str(), 777);
    endPath = startPath;
#    if __APPLE__ && !TARGET_OS_IPHONE
    endPath = "/private" + endPath;
#    endif
#endif

    path = FilePath(startPath);
    CHECK(path.canonicalPath() == endPath);
}

TEST_CASE("ParentDir") {
#ifdef _MSC_VER
    CHECK(FilePath("C:\\").parentDir().path() == "C:\\");
    CHECK(FilePath("D:\\folder\\subfolder\\file").parentDir().path() == "D:\\folder\\subfolder");
    CHECK(FilePath("C:\\folder\\subfolder\\").parentDir().path() == "C:\\folder");
    CHECK(FilePath("C:\\folder\\file").parentDir().path() == "C:\\folder");
#else
    CHECK(FilePath("/").parentDir().path() == "/");
    CHECK(FilePath("/folder/subfolder/file").parentDir().path() == "/folder/subfolder");
    CHECK(FilePath("/folder/subfolder/").parentDir().path() == "/folder");
    CHECK(FilePath("/folder/file").parentDir().path() == "/folder");
#endif

    check_parent("folder/subfolder", "folder");
    check_parent("folder/file", "folder");
    check_parent("./file", ".");
    check_parent("./folder/", ".");
    check_parent("file", ".");
    check_parent("folder/", ".");
    ExpectException(error::POSIX, EINVAL, [&] {
        stringstream ss;
        ss << "." << FilePath::kSeparator;
        auto success = FilePath(ss.str()).parentDir();
    });
}

TEST_CASE("FilePath mkdir", "[FilePath]") {
    FilePath base = TestFixture::sTempDir["FilePathTest_"].mkTempDir();

    FilePath sub = base["sub"];
    // Reports whether the directory was created, so a caller can tell a new one from an existing one:
    CHECK(sub.mkdir());
    CHECK(!sub.mkdir());
    CHECK(sub.existsAsDir());

#ifndef _MSC_VER
    // The mode is applied when the directory is created, so it can't be wider than requested:
    struct stat st {};

    REQUIRE(::stat(sub.path().c_str(), &st) == 0);
    CHECK((st.st_mode & 077) == 0);
#endif

    CHECK(base.delRecursive());
    CHECK(!base.exists());
}

TEST_CASE("FilePath directory intent", "[FilePath]") {
    FilePath base = TestFixture::sTempDir["FilePathTest_"].mkTempDir();

    // A trailing separator marks a directory even though it doesn't exist yet:
    FilePath notYet(base.path() + FilePath::kSeparator + "new" + FilePath::kSeparator);
    CHECK(!notYet.exists());
    CHECK(notYet.isDir());
    FilePath child = notYet.subdirectoryNamed("child");
    CHECK(child.isDir());
    CHECK(!FilePath(base.path() + FilePath::kSeparator + "plain").isDir());

    // A directory that was created as such, but is missing, can't be enumerated. (If it were taken for a
    // file, this would enumerate the directory that contains it.)
    FilePath missing = FilePath::directory(base.path() + FilePath::kSeparator + "missing");
    CHECK(missing.isDir());
    ExpectException(error::LiteCore, error::NotFound, [&] { missing.forEachFile([](const FilePath&) {}); });

    // A name with a root is placed inside the directory, not in the root:
    CHECK(base[FilePath::kSeparator + "elsewhere" + FilePath::kSeparator + "victim"].path().find(base.path()) == 0);

    // Appending to a directory's name keeps it a directory:
    FilePath sibling = notYet.appendingToName("_copy");
    CHECK(!sibling.exists());
    CHECK(sibling.isDir());
    CHECK(sibling.subdirectoryNamed("child").isDir());

    // dirName() is the whole directory path, with a trailing separator:
    FilePath file = base["db.sqlite3"];
    CHECK(file.dirName() == base.path() + FilePath::kSeparator);
    CHECK(file.fileName() == "db.sqlite3");
    CHECK(file.dir().path() == base.path());

    CHECK(base.delRecursive());
}

TEST_CASE("FilePath errors", "[FilePath]") {
    FilePath base = TestFixture::sTempDir["FilePathTest_"].mkTempDir();

    // A missing path is not the same as a path that isn't a directory:
    // (ENOENT is reported as the LiteCore error NotFound)
    ExpectException(error::LiteCore, error::NotFound, [&] { base["missing"].mustExistAsDir(); });
    FILE*    f    = nullptr;
    FilePath file = base["file_"].mkTempFile(&f);
    fclose(f);
    ExpectException(error::POSIX, ENOTDIR, [&] { file.mustExistAsDir(); });

    CHECK(!base["missing"].del());
    CHECK(base["missing"].lastModified() == -1);
    CHECK(base["missing"].dataSize() == -1);

    // A fresh file's modification time is its real (Unix) time:
    CHECK(std::abs((long long)(file.lastModified() - time(nullptr))) < 60);

    CHECK(base.delRecursive());
}

TEST_CASE("FilePath temp files", "[FilePath]") {
    FilePath base = TestFixture::sTempDir["FilePathTest_"].mkTempDir();

    FILE*    f1 = nullptr;
    FilePath t1 = base["tmp_"].mkTempFile(&f1);
    FilePath t2 = base["tmp_"].mkTempFile();
    CHECK(t1.path() != t2.path());
    REQUIRE(f1);
    fclose(f1);

    FilePath td = base["tmpdir_"].mkTempDir();
    CHECK(td.existsAsDir());
    CHECK(td.isDir());

#ifndef _MSC_VER
    struct stat st {};

    REQUIRE(::stat(t1.path().c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0600);
    REQUIRE(::stat(td.path().c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0700);
#endif

    // Copying onto an existing file replaces it:
    FilePath copy = base["copy.txt"];
    t2.copyTo(copy);
    t2.copyTo(copy);
    CHECK(copy.exists());

    // Moving onto an existing file replaces it:
    t1.moveTo(t2);
    CHECK(!t1.exists());
    CHECK(t2.exists());

    CHECK(base.delRecursive());
}

TEST_CASE("FilePath enumeration", "[FilePath]") {
    // Relative directories: the entries must not have the directory prefixed twice.
    FilePath rel = FilePath("FilePathEnumTest_").mkTempDir();
    REQUIRE(!std::filesystem::path(rel.path()).is_absolute());
    FilePath file = rel["abc_"].mkTempFile();
    FilePath sub  = rel["subdir"];
    CHECK(sub.mkdir());

    set<string> found;
    rel.forEachFile([&](const FilePath& f) {
        CHECK(f.exists());
        found.insert(f.fileOrDirName());
    });
    CHECK(found == set<string>{file.fileOrDirName(), "subdir"});

    found.clear();
    rel["abc_"].forEachMatch([&](const FilePath& f) {
        CHECK(f.exists());
        found.insert(f.fileOrDirName());
    });
    CHECK(found == set<string>{file.fileOrDirName()});

    // A name with no directory part, which doesn't exist itself, matches in the current directory:
    bool sawIt = false;
    FilePath("FilePathEnumTest_").forEachMatch([&](const FilePath& f) {
        sawIt = sawIt || f.fileOrDirName() == rel.fileOrDirName();
    });
    CHECK(sawIt);

    CHECK(rel.delRecursive());
}

TEST_CASE("FilePath non-ASCII names", "[FilePath]") {
    // Paths are UTF-8 strings; on Windows they must not be read in the ANSI code page.
    FilePath base = TestFixture::sTempDir["FilePathTest_"].mkTempDir();

    string   name = (const char*)u8"日本語_";
    FilePath dir  = base[name].mkTempDir();
    CHECK(dir.existsAsDir());
    CHECK(dir.fileOrDirName().find(name) == 0);

    FilePath file = dir[name].mkTempFile();
    CHECK(file.exists());

    FilePath copy = dir["copy.txt"];
    file.copyTo(copy);
    CHECK(copy.exists());

    set<string> found;
    dir.forEachFile([&](const FilePath& f) { found.insert(f.fileOrDirName()); });
    CHECK(found.count(file.fileOrDirName()) == 1);
    CHECK(found.count("copy.txt") == 1);
    CHECK(std::filesystem::path(dir.canonicalPath()).is_absolute());

    CHECK(base.delRecursive());
    CHECK(!base.exists());
}

TEST_CASE("FilePath splitPath", "[FilePath]") {
    using P          = pair<string, string>;
    const string sep = FilePath::kSeparator;
    CHECK(FilePath::splitPath("file.sqlite3") == P{".", "file.sqlite3"});
    CHECK(FilePath::splitPath("folder" + sep + "file.sqlite3") == P{"folder", "file.sqlite3"});
    CHECK(FilePath::splitPath("a" + sep + "b" + sep + "file") == P{"a" + sep + "b", "file"});
    CHECK(FilePath::splitPath("a" + sep + "b" + sep) == P{"a" + sep + "b", ""});
#ifndef _MSC_VER
    CHECK(FilePath::splitPath("/folder/file") == P{"/folder", "file"});
    CHECK(FilePath::splitPath("/") == P{"/", ""});
#endif
}

TEST_CASE("FilePath canonicalPath of relative path", "[FilePath]") {
    // A file that doesn't exist yet, in a directory that does:
    FilePath rel("does_not_exist_yet");
    CHECK(!rel.exists());
    CHECK(std::filesystem::path(rel.canonicalPath()).is_absolute());
#ifndef _MSC_VER
    // (Unlike realpath, Windows doesn't require the directory to exist.)
    ExpectException(error::LiteCore, error::NotFound, [&] { (void)FilePath("no_such_dir/file").canonicalPath(); });
#endif
}

#pragma mark - ENCRYPTION:


#ifdef COUCHBASE_ENTERPRISE


TEST_CASE_METHOD(DataFileTestFixture, "DataFile Unsupported Encryption", "[DataFile][Encryption][!throws]") {
    REQUIRE(factory().encryptionEnabled(kNoEncryption));
    REQUIRE(!factory().encryptionEnabled((EncryptionAlgorithm)2));
    DataFile::Options options   = db->options();
    options.encryptionAlgorithm = (EncryptionAlgorithm)2;
    options.encryptionKey       = "12345678901234567890123456789012"_sl;
    ExpectException(error::LiteCore, error::UnsupportedEncryption, [&] { reopenDatabase(&options); });
}

TEST_CASE_METHOD(DataFileTestFixture, "DataFile Open Unencrypted With Key", "[DataFile][Encryption][!throws]") {
    REQUIRE(factory().encryptionEnabled(kNoEncryption));
    DataFile::Options options   = db->options();
    options.encryptionAlgorithm = kAES256;
    options.encryptionKey       = "12345678901234567890123456789012"_sl;
    ExpectException(error::LiteCore, error::NotADatabaseFile, [&] { reopenDatabase(&options); });
}

TEST_CASE_METHOD(DataFileTestFixture, "DataFile Encryption", "[DataFile][Encryption][!throws]") {
    REQUIRE(factory().encryptionEnabled(kAES256));
    DataFile::Options options   = db->options();
    options.encryptionAlgorithm = kAES256;
    options.encryptionKey       = "12345678901234567890123456789012"_sl;
    auto dbPath                 = databasePath();
    // Invariant: dbPath == db->filePath()
    // We wont use db created by the fixture in this test. So, delete it before
    // we go on to create encrypted database at the same path.
    db->deleteDataFile();
    db.reset();
    try {
        {
            // Create encrypted db:
            unique_ptr<DataFile> encryptedDB{newDatabase(dbPath, &options)};
            ExclusiveTransaction t(*encryptedDB);
            createDoc(encryptedDB->defaultKeyStore(), "k"_sl, "value"_sl, t);
            t.commit();
        }
        {
            // Reopen with correct key:
            unique_ptr<DataFile> encryptedDB{newDatabase(dbPath, &options)};
            auto                 rec = encryptedDB->defaultKeyStore().get("k"_sl);
            REQUIRE(rec.body() == alloc_slice("value"));
        }
        {
            // Reopen without key:
            options.encryptionAlgorithm = kNoEncryption;
            ExpectException(error::LiteCore, error::NotADatabaseFile,
                            [&] { unique_ptr<DataFile> encryptedDB{newDatabase(dbPath, &options)}; });
        }
    } catch ( ... ) {
        deleteDatabase(dbPath);
        throw;
    }
    deleteDatabase(dbPath);
}

TEST_CASE_METHOD(DataFileTestFixture, "DataFile Rekey", "[DataFile][Encryption]") {
    REQUIRE(factory().encryptionEnabled(kAES256));
    auto dbPath  = db->filePath();
    auto options = db->options();
    createNumberedDocs(store);

    options.encryptionAlgorithm = kAES256;
    options.encryptionKey       = alloc_slice(kEncryptionKeySize[kAES256]);
    SecureRandomize(mutable_slice(options.encryptionKey));

    db->rekey(options.encryptionAlgorithm, options.encryptionKey);

    reopenDatabase(&options);

    Record rec = store->get((slice) "rec-001");
    REQUIRE(rec.exists());

    // Change encryption key
    SecureRandomize(mutable_slice(options.encryptionKey));
    db->rekey(options.encryptionAlgorithm, options.encryptionKey);

    reopenDatabase(&options);

    Record rec2 = store->get((slice) "rec-001");
    REQUIRE(rec2.exists());

    // Remove encryption
    options.encryptionAlgorithm = kNoEncryption;
    options.encryptionKey       = nullslice;
    db->rekey(options.encryptionAlgorithm, options.encryptionKey);

    reopenDatabase(&options);

    Record rec3 = store->get((slice) "rec-001");
    REQUIRE(rec3.exists());

    // No-op, adding no encryption to a database with no encryption
    db->rekey(options.encryptionAlgorithm, options.encryptionKey);

    reopenDatabase(&options);

    Record rec4 = store->get((slice) "rec-001");
    REQUIRE(rec4.exists());
}


#else  //!COUCHBASE_ENTERPRISE


TEST_CASE_METHOD(DataFileTestFixture, "Verify Encryption Unsupported", "[DataFile][Encryption][!throws]") {
    REQUIRE(factory().encryptionEnabled(kNoEncryption));
    REQUIRE(!factory().encryptionEnabled(kAES256));

    DataFile::Options options   = db->options();
    options.encryptionAlgorithm = kAES256;
    options.encryptionKey       = "1234567890123456"_sl;
    ExpectException(error::LiteCore, error::UnsupportedEncryption, [&] { reopenDatabase(&options); });
}


#endif  // COUCHBASE_ENTERPRISE


#pragma mark - MISC.

TEST_CASE_METHOD(DataFileTestFixture, "JSON null chars", "[Upgrade]") {
    // For https://github.com/couchbase/couchbase-lite-core/issues/528
    Encoder       enc;
    JSONConverter converter(enc);
    bool          ok = converter.encodeJSON(R"({"foo":"Hello\u0000There"})");
    INFO("JSONConverter error " << converter.errorCode() << " '" << converter.errorMessage() << "' at pos "
                                << converter.errorPos());
    REQUIRE(ok);
    auto data = enc.finish();
    REQUIRE(data);
    auto root = Value::fromData(data);
    REQUIRE(root);
    CHECK(root->asDict()->get("foo"_sl)->asString() == "Hello\0There"_sl);
}

TEST_CASE_METHOD(DataFileTestFixture, "Index table creation", "[Upgrade]") {
    // https://issues.couchbase.com/browse/CBL-550

    // Create an index, which triggers the logic to upgrade to version 301, which should not happen (and was)
    // if the version is already higher
    IndexSpec::FTSOptions options{"en", true};
    store->createIndex("num", alloc_slice("[[\".num\"]]"), IndexSpec::kValue, options);

    // Before the fix, this would throw
    reopenDatabase();
}

TEST_CASE_METHOD(DataFileTestFixture, "Case-sensitive collections", "[DataFile]") {
    auto& lower = db->getKeyStore("keystore");
    CHECK(db->keyStoreExists("keystore"));
    CHECK(!db->keyStoreExists("KEYSTORE"));
    auto names = db->allKeyStoreNames();
    CHECK(find(names.begin(), names.end(), "keystore") != names.end());
    CHECK(find(names.begin(), names.end(), "KEYSTORE") == names.end());

    auto& upper = db->getKeyStore("KEYSTORE");
    CHECK(db->keyStoreExists("keystore"));
    CHECK(db->keyStoreExists("KEYSTORE"));
    names = db->allKeyStoreNames();
    CHECK(find(names.begin(), names.end(), "keystore") != names.end());
    CHECK(find(names.begin(), names.end(), "KEYSTORE") != names.end());

    {
        ExclusiveTransaction t(db);
        createDoc(lower, "A1"_sl, "foo"_sl, t);
        createDoc(upper, "A2"_sl, "bar"_sl, t);
        t.commit();
    }

    auto a1 = upper.get("A1"_sl);
    CHECK(a1.sequence() == 0_seq);
    a1 = lower.get("A1"_sl);
    CHECK(a1.body() == "foo"_sl);

    auto a2 = lower.get("A2");
    CHECK(a2.sequence() == 0_seq);
    a2 = upper.get("A2"_sl);
    CHECK(a2.body() == "bar"_sl);

    CHECK(lower.recordCount() == 1);
    CHECK(upper.recordCount() == 1);

    {
        ExclusiveTransaction t(db);
        REQUIRE(upper.del(a2, t));
        t.commit();
    }

    CHECK(upper.recordCount() == 0);
    CHECK(lower.recordCount() == 1);

    {
        ExclusiveTransaction t(db);
        REQUIRE(lower.del(a1, t));
        t.commit();
    }

    CHECK(upper.recordCount() == 0);
    CHECK(lower.recordCount() == 0);

    {
        ExclusiveTransaction t(db);
        db->deleteKeyStore("KEYSTORE");
        t.commit();
    }
    CHECK(db->keyStoreExists("keystore"));
    CHECK(!db->keyStoreExists("KEYSTORE"));

    // Should be no-op
    {
        ExclusiveTransaction t(db);
        db->deleteKeyStore("KEYSTORE");
        t.commit();
    }
    CHECK(db->keyStoreExists("keystore"));
    CHECK(!db->keyStoreExists("KEYSTORE"));

    {
        ExclusiveTransaction t(db);
        db->deleteKeyStore("keystore");
        t.commit();
    }
    CHECK(!db->keyStoreExists("keystore"));
    CHECK(!db->keyStoreExists("KEYSTORE"));
}

TEST_CASE_METHOD(DataFileTestFixture, "Check name mangling", "[DataFile]") {
    string input, expectedOutput, expectedFinal;

    SECTION("All lower case is unchanged") {
        input          = "input";
        expectedOutput = expectedFinal = input;
    }

    SECTION("Upper case is mangled with a backslash") {
        input          = "InpuT";
        expectedOutput = "\\Inpu\\T";
        expectedFinal  = input;
    }

    SECTION("Already mangled names are not remangled") {
        input          = "\\Inpu\\T";
        expectedOutput = "\\Inpu\\T";
        expectedFinal  = "InpuT";
    }

    SECTION("Numeric characters are not mangled") {
        input          = "12345";
        expectedOutput = expectedFinal = input;
    }

    SECTION("Invalid characters are not mangled") {
        input          = "!!!$$$";
        expectedOutput = expectedFinal = input;
    }

    string output = SQLiteKeyStore::transformCollectionName(input, true);
    REQUIRE(output == expectedOutput);
    output = SQLiteKeyStore::transformCollectionName(output, false);
    CHECK(output == expectedFinal);
}
