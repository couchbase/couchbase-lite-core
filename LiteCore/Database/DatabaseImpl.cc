//
// DatabaseImpl.cc
//
// Copyright 2016-Present Couchbase, Inc.
//
// Use of this software is governed by the Business Source License included
// in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
// in that file, in accordance with the Business Source License, use of this
// software will be governed by the Apache License, Version 2.0, included in
// the file licenses/APL2.txt.
//

#include "DatabaseImpl.hh"
#include "Defer.hh"
#include "CollectionImpl.hh"
#include "c4ExceptionUtils.hh"
#include "c4Internal.hh"
#include "c4Private.h"
#include "c4BlobStore.hh"
#include "BackgroundDB.hh"
#include "DataFile.hh"
#include "Record.hh"
#include "SequenceTracker.hh"
#include "FleeceImpl.hh"
#include "Upgrader.hh"
#include "SecureRandomize.hh"
#include "SQLiteKeyStore.hh"
#include "StringUtil.hh"
#include "UUID.hh"
#include "Version.hh"
#include <functional>
#include <memory>
#include <unordered_set>

namespace litecore::constants {
    const C4Slice kLocalCheckpointStore   = C4STR("checkpoints");
    const C4Slice kPeerCheckpointStore    = C4STR("peerCheckpoints");
    const C4Slice kPreviousPrivateUUIDKey = C4STR("previousPrivateUUID");
}  // namespace litecore::constants

namespace litecore {
    using namespace std;
    using namespace fleece;
    using namespace fleece::impl;


    static constexpr slice    kMaxRevTreeDepthKey     = "maxRevTreeDepth";
    static constexpr uint32_t kDefaultMaxRevTreeDepth = 50;

    static constexpr const char* kStagedBlobDirName = "Attachments_staged";

    static string                     collectionNameToKeyStoreName(C4Database::CollectionSpec);
    static C4Database::CollectionSpec keyStoreNameToCollectionSpec(slice name);


#pragma mark - OPENING / CLOSING:

    Retained<DatabaseImpl> DatabaseImpl::open(const FilePath& path, C4DatabaseConfig config) {
        Retained<DatabaseImpl> db = new DatabaseImpl(path, config);
        db->open(path);
        return db;
    }

    DatabaseImpl::DatabaseImpl(const FilePath& path, C4DatabaseConfig inConfig)
        : C4Database(path.unextendedName(), std::string(path.parentDir()), inConfig), _encoder(new Encoder()) {
        if ( inConfig.flags & kC4DB_FakeVectorClock ) _versionClock.setSource(make_unique<FakeClockSource>(1, 0));
    }

    // `path` is path to bundle; return value is path to db file. Updates config.storageEngine. */
    /*static*/ FilePath DatabaseImpl::findOrCreateBundle(const string& path, bool canCreate,
                                                         C4StorageEngine& storageEngine) {
        FilePath bundle(path, "");
        bool     createdDir = (canCreate && bundle.mkdir());
        if ( !createdDir ) bundle.mustExistAsDir();

        DataFile::Factory* factory = DataFile::factoryNamed(storageEngine);
        if ( !factory ) error::_throw(error::InvalidParameter);

        // Look for the file corresponding to the requested storage engine (defaulting to SQLite):

        FilePath dbPath = bundle["db"].withExtension(factory->filenameExtension());
        if ( createdDir || factory->fileExists(dbPath) ) {
            // Db exists in expected format, or else we just created this blank bundle dir, so exit:
            if ( storageEngine == nullptr ) storageEngine = factory->cname();
            return dbPath;
        }

        if ( storageEngine != nullptr ) {
            // DB exists but not in the format they specified, so fail:
            error::_throw(error::WrongFormat);
        }

        // Not found, but they didn't specify a format, so try the other formats:
        for ( auto otherFactory : DataFile::factories() ) {
            if ( otherFactory != factory ) {
                dbPath = bundle["db"].withExtension(otherFactory->filenameExtension());
                if ( factory->fileExists(dbPath) ) {
                    storageEngine = factory->cname();
                    return dbPath;
                }
            }
        }

        // Weird; the bundle exists but doesn't contain any known type of database, so fail:
        error::_throw(error::WrongFormat);
    }

    void DatabaseImpl::open(const FilePath& bundlePath) {
        bool existentOnEnter = bundlePath.exists();
        // Note: no explicit return statement shall be in this function!
        bool success = false;
        DEFER {
            if ( !success ) try {
                    // We want to remove this directory if the function fails and the
                    // bundle directory did not exist on entering.
                    if ( !existentOnEnter && bundlePath.exists() ) {
                        // A bundle path refers to a directory. If its textual form does not
                        // reflect it, make it so.
                        if ( bundlePath.isDir() ) {
                            bundlePath.delRecursive();
                        } else {
                            FilePath{bundlePath.path(), ""}.delRecursive();
                        }
                    }
                } catch ( ... ) {
                    // ignore.
                }
        };

        FilePath dataFilePath = findOrCreateBundle(std::string(bundlePath), (_configV1.flags & kC4DB_Create) != 0,
                                                   _configV1.storageEngine);
        // Set up DataFile options:
        DataFile::Options options{};
        options.keyStores.sequences = true;
        options.create              = (_config.flags & kC4DB_Create) != 0;
        options.writeable           = (_config.flags & kC4DB_ReadOnly) == 0;
        options.upgradeable         = (_config.flags & kC4DB_NoUpgrade) == 0;
        options.diskSyncFull        = (_config.flags & kC4DB_DiskSyncFull) != 0;
        options.noHousekeeping      = (_config.flags & kC4DB_NoHousekeeping) != 0;
        options.useDocumentKeys     = true;
        options.encryptionAlgorithm = (EncryptionAlgorithm)_config.encryptionKey.algorithm;
        if ( options.encryptionAlgorithm != kNoEncryption ) {
#ifdef COUCHBASE_ENTERPRISE
            options.encryptionKey =
                    alloc_slice(_config.encryptionKey.bytes, kEncryptionKeySize[options.encryptionAlgorithm]);
#else
            error::_throw(error::UnsupportedEncryption);
#endif
        }


        // Determine the storage type and its Factory object:
        const char*        storageEngine  = _configV1.storageEngine ? _configV1.storageEngine : "";
        DataFile::Factory* storageFactory = DataFile::factoryNamed((string)(storageEngine));
        if ( !storageFactory ) error::_throw(error::Unimplemented);

        // Open the DataFile:
        try {
            _dataFile.reset(storageFactory->openFile(dataFilePath, this, &options));
        } catch ( const error& x ) {
            if ( x.domain == error::LiteCore && x.code == error::DatabaseTooOld
                 && UpgradeDatabaseInPlace(dataFilePath.dir(), _configV1) ) {
                // This is an old 1.x database; upgrade it in place, then open:
                _dataFile.reset(storageFactory->openFile(dataFilePath, this, &options));
            } else {
                throw;
            }
        }

        if ( options.useDocumentKeys ) _encoder->setSharedKeys(_dataFile->documentKeys());

        // Validate or upgrade the database's document schema/versioning:
        _configV1.versioning = checkDocumentVersioning();

        if ( _configV1.versioning == kC4VectorVersioning ) _config.flags |= kC4DB_VersionVectors;
        else
            _config.flags &= ~kC4DB_VersionVectors;

        // If a previous rekey was interrupted after its database rekey succeeded but before the
        // attachments swap finished, finish installing the staged attachments store now rather
        // than leaving it around until something happens to access the BlobStore. (On a read-only
        // open this throws instead if that would require modifying files.)
        finishPendingBlobStoreSwap();

        // Start document-expiration tasks for all Collections that need them:
        initCollections();
        startBackgroundTasks();
        success = true;
    }

    C4DocumentVersioning DatabaseImpl::checkDocumentVersioning() {
        //FIXME: This ought to be done _before_ the SQLite userVersion is updated
        // Compare existing versioning against runtime config:
        Record versDoc       = getInfo("versioning");
        auto   curVersioning = C4DocumentVersioning(versDoc.bodyAsUInt());
        auto   newVersioning = _configV1.versioning;
        if ( versDoc.exists() && curVersioning >= newVersioning ) return curVersioning;

        // Mismatch -- could be a race condition. Open a transaction and recheck:
        Transaction t(this);
        versDoc       = getInfo("versioning");
        curVersioning = C4DocumentVersioning(versDoc.bodyAsUInt());
        if ( versDoc.exists() && curVersioning >= newVersioning ) return curVersioning;

        if ( !versDoc.exists() ) {
            if ( _config.flags & kC4DB_Create ) {
                // First-time initialization:
                (void)generateUUID(kPublicUUIDKey);
                (void)generateUUID(kPrivateUUIDKey);
            } else {
                // Should never occur (existing db must have its versioning marked!)
                error::_throw(error::WrongFormat);
            }
        }

        // Store new versioning:
        versDoc.setBodyAsUInt((uint64_t)newVersioning);
        setInfo(versDoc);
        t.commit();
        return newVersioning;
    }

    void DatabaseImpl::rekey(const C4EncryptionKey* newKey) {
        _dataFile->_logInfo("Begining rekey of database...");
        C4EncryptionKey keyBuf{kC4EncryptionNone, {}};
        if ( !newKey ) newKey = &keyBuf;

        mustNotBeInTransaction();
        stopBackgroundTasks();

        // Prevent any new DataFile instances from opening on this file:
        _dataFile->setUnavailable("changing encryption");
        {
            DEFER { _dataFile->setAvailable(); };

            {
                // Make sure there are no other open SQLite handles; they won't be able to read afterwards.
                FilePath dbPath = _dataFile->filePath();
                int      count  = 0;
                size_t   nOpen;
                while ( (nOpen = DataFile::openCountOnPath(dbPath)) > 1 ) {
                    if ( ++count == 1 )
                        _dataFile->_logInfo("Waiting for other %zu other database connection(s) to close...",
                                            nOpen - 1);
                    else if ( count > 50 ) {
                        error::_throw(error::Busy, "Database cannot be rekeyed: %zu other connection(s) are still open",
                                      nOpen - 1);
                    }
                    this_thread::sleep_for(100ms);
                }
            }

            // In case an earlier rekey was interrupted after its database rekey succeeded but before
            // the attachments swap finished, complete that first rather than clobbering it.
            finishPendingBlobStoreSwap();

            // Rekey the attachments into a scratch directory, then publish it as "Attachments_staged"
            // with a single atomic rename *before* the database rekey. The database rekey is the
            // commit point: a crash before it leaves the database on the old key, so the next open
            // finds that the staged blobs don't decrypt with the current key and discards them; a
            // crash after it leaves the database on the new key, so the staged blobs decrypt and
            // the next open installs them.
            // The scratch name matters because copyBlobsTo can itself be interrupted partway: a
            // partial copy must never carry the staged name. If the new key equals the current one,
            // a partial copy would decrypt fine and be installed, silently losing blobs; even for a
            // different key, it would leave a half-written directory on disk.
            static constexpr const char* kRekeyingDirName = "Attachments_rekeying";
            (void)filePath().subdirectoryNamed(kRekeyingDirName).delRecursive();
            auto&    blobStore     = getBlobStore();
            auto     rekeyingStore = createBlobStore(kRekeyingDirName, *newKey, true);
            FilePath stagedDir     = filePath().subdirectoryNamed(kStagedBlobDirName);
            try {
                blobStore.copyBlobsTo(*rekeyingStore);

                // Publish the rekeyed attachments (finishPendingBlobStoreSwap above already cleared
                // any earlier staged directory, so there's nothing to overwrite):
                rekeyingStore.reset();  // release before renaming its directory out from under it
                filePath().subdirectoryNamed(kRekeyingDirName).moveTo(stagedDir);
            } catch ( ... ) {
                (void)filePath().subdirectoryNamed(kRekeyingDirName).delRecursive();
                throw;
            }

            // Rekey the database itself:
            dataFile()->rekey((EncryptionAlgorithm)newKey->algorithm,
                              slice(newKey->bytes, kEncryptionKeySize[newKey->algorithm]));
            _config.encryptionKey = *newKey;

            // After successful rekey, the DataFile needs to be reopened:
            _dataFile->reopen();

            // Finally install the rekeyed BlobStore:
            finishPendingBlobStoreSwap();

            _dataFile->_logInfo("Finished rekeying database!");
        }
        startBackgroundTasks();
    }

    void DatabaseImpl::close() {
        mustNotBeInTransaction();
        stopBackgroundTasks();
        _dataFile->close();
    }

    void DatabaseImpl::closeAndDeleteFile() {
        mustNotBeInTransaction();
        stopBackgroundTasks();
        FilePath bundle = filePath().dir();
        _dataFile->deleteDataFile();
        bundle.delRecursive();
    }

    DatabaseImpl::~DatabaseImpl() {
        Assert(_transactionLevel == 0, "Database being destructed while in a transaction");

        destructExtraInfo(extraInfo);

        // Eagerly close the data file to ensure that no other instances will
        // be trying to use me as a delegate (for example in externalTransactionCommitted)
        // after I'm already in an invalid state.
        //
        // CBL-2364: This needs to happen before closing the collections so that a transaction
        // committed on another database using the same datafile doesn't try to access it.
        if ( _dataFile ) _dataFile->close();

        for ( auto& entry : _collections ) asInternal(entry.second.get())->close();

        FLEncoder_Free(_flEncoder);
    }

#pragma mark - ACCESSORS:

    // Callback that takes a base64 blob digest and returns the blob data
    alloc_slice DatabaseImpl::blobAccessor(const Dict* blobDict) const {
        return getBlobStore().getBlobData(FLDict(blobDict));
    }

    uint32_t DatabaseImpl::maxRevTreeDepth() {
        if ( _maxRevTreeDepth == 0 ) {
            _maxRevTreeDepth = uint32_t(getInfo(kMaxRevTreeDepthKey).bodyAsUInt());
            if ( _maxRevTreeDepth == 0 ) _maxRevTreeDepth = kDefaultMaxRevTreeDepth;
        }
        return _maxRevTreeDepth;
    }

    void DatabaseImpl::setMaxRevTreeDepth(uint32_t depth) {
        if ( depth == 0 ) depth = kDefaultMaxRevTreeDepth;
        Record rec = getInfo(kMaxRevTreeDepthKey);
        if ( depth != rec.bodyAsUInt() ) {
            Transaction t(this);
            rec.setBodyAsUInt(depth);
            setInfo(rec);
            t.commit();
        }
        _maxRevTreeDepth = depth;
    }

    C4BlobStore& DatabaseImpl::getBlobStore() const {
        if ( !_blobStore ) {
            finishPendingBlobStoreSwap();
            _blobStore = createBlobStore("Attachments", _config.encryptionKey);
        }
        return *_blobStore;
    }

    void DatabaseImpl::finishPendingBlobStoreSwap() const {
        FilePath stagedDir = filePath().subdirectoryNamed(kStagedBlobDirName);
        if ( !stagedDir.existsAsDir() ) return;

        // Check whether the staged blobs belong to the key the database is on now: they do if the
        // database rekey committed, and don't if the rekey was interrupted before that.
        // A staged store with no blobs has nothing to verify. It is still needed if this object
        // already has a BlobStore, because installing it is what moves that BlobStore to the
        // database's new key; otherwise blobs created through it would use the old key.
        auto stagedStore = createBlobStore(kStagedBlobDirName, _config.encryptionKey, true);
        auto decrypts    = stagedStore->validateEncryption(true);
        bool needed      = decrypts.value_or(_blobStore != nullptr);

        if ( _config.flags & kC4DB_ReadOnly ) {
            // A read-only database must not have its files modified.
            if ( !needed ) {
                // The database is fine as it is; leave the leftover alone.
                _dataFile->_logInfo("Ignoring leftover staged attachments store '%s' (read-only)",
                                    stagedDir.fileOrDirName().c_str());
                return;
            }
            // The database is on the new key but the live attachments aren't yet; installing the
            // staged ones is required to use it, and modifies files.
            _dataFile->_logWarning("Staged attachments store '%s' must be installed before this database can "
                                   "be used, but it is open read-only",
                                   stagedDir.fileOrDirName().c_str());
            error::_throw(error::NotWriteable, "An interrupted rekey must be finished by opening the database "
                                               "read-write");
        }

        if ( !needed ) {
            if ( decrypts.has_value() )
                _dataFile->_logWarning("Staged attachments store '%s' doesn't decrypt with this database's key, so "
                                       "an earlier rekey did not complete; discarding it",
                                       stagedDir.fileOrDirName().c_str());
            stagedDir.delRecursive();
        } else if ( _blobStore ) {
            // Update the existing BlobStore object in place, rather than replacing it, so a
            // C4BlobStore* a caller already holds (e.g. from an earlier getBlobStore() /
            // c4db_getBlobStore()) stays valid and reflects the new key/content, instead of
            // becoming a dangling pointer.
            _blobStore->replaceWith(*stagedStore);
        } else {
            // Nothing live yet to preserve identity for; the next getBlobStore() call will
            // construct a fresh object correctly.
            stagedDir.moveToReplacingDir(filePath().subdirectoryNamed("Attachments"), true);
        }
    }

    unique_ptr<C4BlobStore> DatabaseImpl::createBlobStore(const string& dirname, C4EncryptionKey encryptionKey,
                                                          bool force) const {
        // Split path into a separate variable to workaround GCC 8 constructor resolution issue
        auto path  = alloc_slice(filePath().subdirectoryNamed(dirname));
        auto flags = _config.flags;
        if ( !(_config.flags & kC4DB_ReadOnly) || force ) { flags |= kC4DB_Create; }

        return make_unique<C4BlobStore>(path, flags, encryptionKey);
    }

#pragma mark - HOUSEKEEPING:


    static_assert(int(kC4Compact) == int(DataFile::kCompact));
    static_assert(int(kC4FullOptimize) == int(DataFile::kFullOptimize));

    void DatabaseImpl::maintenance(C4MaintenanceType what) {
        mustNotBeInTransaction();
        dataFile()->maintenance(DataFile::MaintenanceType(what));
        if ( what == kC4Compact ) garbageCollectBlobs();
    }

    void DatabaseImpl::garbageCollectBlobs() {
        // Lock the database to avoid any other thread creating a new blob, since if it did
        // I might end up deleting it during the sweep phase (deleteAllExcept).
        mustNotBeInTransaction();
        ExclusiveTransaction t(dataFile());

        unordered_set<C4BlobKey> usedDigests;
        auto                     blobCallback = [&](FLDict blob) {
            if ( auto key = C4Blob::keyFromDigestProperty(blob); key ) usedDigests.insert(*key);
            return true;
        };

        forAllCollections([&](C4Collection* coll) { asInternal(coll)->findBlobReferences(blobCallback); });

        // Now delete all blobs that don't have one of the referenced keys:
        auto numDeleted = getBlobStore().deleteAllExcept(usedDigests);
        if ( numDeleted > 0 || !usedDigests.empty() ) {
            LogTo(DBLog, "    ...deleted %u blobs (%zu remaining)", numDeleted, usedDigests.size());
        }
    }

    BackgroundDB* DatabaseImpl::backgroundDatabase() {
        std::call_once(_initBDBFlag, [this]() { _backgroundDB = std::make_unique<BackgroundDB>(this); });
        return _backgroundDB.get();
    }

    void DatabaseImpl::stopBackgroundTasks() {
        // We can't hold the _collectionsMutex while calling stopHousekeeping(), or a deadlock may
        // result. So first enumerate the collections, then make the calls:
        vector<C4Collection*> collections;
        {
            LOCK(_collectionsMutex);
            for ( auto& entry : _collections ) collections.emplace_back(entry.second);
        }
        for ( auto& coll : collections ) asInternal(coll)->stopHousekeeping();

        if ( _backgroundDB ) _backgroundDB->close();
    }

    void DatabaseImpl::startBackgroundTasks() {
        if ( auto flags = getConfiguration().flags; (flags & (kC4DB_ReadOnly | kC4DB_NoHousekeeping)) != 0 ) return;

        Record rec           = getInfo(DataFile::kMaxRowidWithDeletedInDefault);
        bool   sureCompleted = false;
        if ( !rec.exists() ) {
            if ( asInternal(_defaultCollection)->keyStore().lastSequence() == 0_seq ) {
                rec.setBodyAsUInt(0);
                Transaction t(this);
                setInfo(rec);
                t.commit();
                sureCompleted = true;
            }
        }
        if ( !sureCompleted && !isDeletedTableComplete() ) {
            asInternal(_defaultCollection)->startHousekeeping(CollectionImpl::HousekeeperTask::Migrate);
        }

        for ( const string& name : _dataFile->allKeyStoreNames() ) {
            if ( CollectionSpec collSpec = keyStoreNameToCollectionSpec(name); collSpec.name ) {
                if ( _dataFile->getKeyStore(name).nextExpiration() > C4Timestamp::None ) {
                    asInternal(getCollection(collSpec))->startHousekeeping(CollectionImpl::HousekeeperTask::Expiry);
                }
            }
        }
    }

    C4Timestamp DatabaseImpl::nextDocExpiration() const {
        C4Timestamp minTime = C4Timestamp::None;
        forAllCollections([&](C4Collection* coll) {
            auto time = coll->nextDocExpiration();
            if ( time > minTime || minTime == C4Timestamp::None ) minTime = time;
        });
        return minTime;
    }

    bool DatabaseImpl::isDeletedTableComplete() const { return _dataFile->isDeletedTableComplete(); }

#pragma mark - UUIDS:

    bool DatabaseImpl::getUUIDIfExists(slice key, C4UUID& uuid) const {
        Record r = getInfo(key);
        if ( !r.exists() || r.body().size < sizeof(C4UUID) ) return false;
        uuid = *(C4UUID*)r.body().buf;
        return true;
    }

    // must be called within a transaction
    C4UUID DatabaseImpl::generateUUID(slice key, bool overwrite) {
        C4UUID uuid;
        if ( overwrite || !getUUIDIfExists(key, uuid) ) {
            mutable_slice uuidSlice{&uuid, sizeof(uuid)};
            uuid = UUID::generateRandom();
            setInfo(key, uuidSlice);
        }
        return uuid;
    }

    C4UUID DatabaseImpl::getUUID(slice key) const {
        C4UUID uuid;
        if ( !getUUIDIfExists(key, uuid) ) {
            auto        self = const_cast<DatabaseImpl*>(this);
            Transaction t(self);
            uuid = self->generateUUID(key);
            t.commit();
        }
        return uuid;
    }

    void DatabaseImpl::resetUUIDs() {
        Transaction t(this);
        C4UUID      previousPrivate = getUUID(kPrivateUUIDKey);
        setInfo(constants::kPreviousPrivateUUIDKey, {&previousPrivate, sizeof(C4UUID)});
        generateUUID(kPublicUUIDKey, true);
        generateUUID(kPrivateUUIDKey, true);
        t.commit();
    }

    SourceID DatabaseImpl::mySourceID() const {
        if ( _mySourceID.isMe() ) {  // if it's all zero's it's uninitialized
            C4UUID pub = const_cast<DatabaseImpl*>(this)->getUUID(kPublicUUIDKey);
            memcpy(&_mySourceID, &pub, sizeof(_mySourceID));
        }
        return _mySourceID;
    }

    alloc_slice DatabaseImpl::getSourceID() const { return alloc_slice(mySourceID().asASCII()); }

#pragma mark - COLLECTIONS:

    static bool isDefaultCollection(slice id) { return id == kC4DefaultCollectionName; }

    static bool isDefaultScope(slice id) { return !id || isDefaultCollection(id); }

    static bool isDefaultCollection(C4CollectionSpec spec) {
        return isDefaultCollection(spec.name) && isDefaultScope(spec.scope);
    }

    // Scope IDs have the same syntax as collection names.
    static bool isValidScopeNameOrDefault(slice id) {
        return KeyStore::isValidCollectionName(id) || isDefaultScope(id);
    }

    /// Given a collection name and scope ID, returns the corresponding KeyStore name.
    /// Throws InvalidParameter if either is invalid.
    static string collectionNameToKeyStoreName(C4Database::CollectionSpec spec) {
        if ( isDefaultCollection(spec) ) return DataFile::kDefaultKeyStoreName;

        if ( !isValidScopeNameOrDefault(spec.scope) )
            C4Error::raise(LiteCoreDomain, kC4ErrorInvalidParameter, "Invalid scope name '%.*s'", SPLAT(spec.scope));
        if ( !KeyStore::isValidCollectionName(spec.name) )
            C4Error::raise(LiteCoreDomain, kC4ErrorInvalidParameter, "Invalid collection name '%.*s' in scope '%.*s'",
                           SPLAT(spec.name), SPLAT(spec.scope));

        // If scope ID is not "_default", it's prepended to the name with a '.' between.
        // KeyStore name is "." + name; SQLite table name will be "kv_." + name
        string result(KeyStore::kCollectionPrefix);
        if ( !isDefaultScope(spec.scope) ) {
            result.append(slice(spec.scope));
            result.append(1, KeyStore::kScopeCollectionSeparator);
        }
        result.append(slice(spec.name));
        return result;
    }

    /// Given a KeyStore name, returns the scope ID and collection name.
    /// If the KeyStore is not a collection, the collection & scope names will be `nullslice`.
    static C4Database::CollectionSpec keyStoreNameToCollectionSpec(slice name) {
        if ( name == DataFile::kDefaultKeyStoreName ) return {kC4DefaultCollectionName, kC4DefaultScopeID};
        else if ( hasPrefix(name, KeyStore::kCollectionPrefix) ) {
            name.moveStart(KeyStore::kCollectionPrefix.size);
            slice scope = kC4DefaultScopeID;
            if ( auto slash = name.findByte(KeyStore::kScopeCollectionSeparator) ) {
                scope = slice(name.buf, slash);
                DebugAssert(isValidScopeNameOrDefault(scope));
                name.setStart(slash + 1);
            }
            DebugAssert((name == kC4DefaultCollectionName && scope == kC4DefaultScopeID)
                        || KeyStore::isValidCollectionName(name));
            return {name, scope};
        }
        return {nullslice, nullslice};
    }

    void DatabaseImpl::initCollections() {
        LOCK(_collectionsMutex);
        _defaultCollection = getCollection(kC4DefaultCollectionName);
    }

    bool DatabaseImpl::hasCollection(CollectionSpec spec) const {
        string keyStoreName = collectionNameToKeyStoreName(spec);
        LOCK(_collectionsMutex);
        auto found = _collections.find(spec);
        if ( found != _collections.end() && found->second->isValid() ) { return true; }

        return _dataFile->keyStoreExists(keyStoreName);
    }

    bool DatabaseImpl::hasScope(C4String name) const {
        if ( name == kC4DefaultScopeID ) {
            // Default scope always exists
            return true;
        }

        LOCK(_collectionsMutex);
        for ( const auto& coll : _collections ) {
            if ( name == coll.first.scope ) {
                // Found a collection with a matching scope
                auto keyStoreName = collectionNameToKeyStoreName(coll.first);
                if ( _dataFile->keyStoreExists(keyStoreName) ) {
                    // If it actually exists in the DB, then the scope exists
                    return true;
                }
            }
        }

        // CBL-3298: Final fallback to detect scopes added in another handle
        auto allStores = _dataFile->allKeyStoreNames();

        return ranges::any_of(allStores, [&name](const std::string& store) {
            auto spec = keyStoreNameToCollectionSpec(slice(store));
            return spec.scope == name;
        });
    }

    C4Collection* DatabaseImpl::getCollection(CollectionSpec spec) const {
        return const_cast<DatabaseImpl*>(this)->getOrCreateCollection(spec, false);
    }

    C4Collection* DatabaseImpl::createCollection(CollectionSpec spec) { return getOrCreateCollection(spec, true); }

    // This implements both the public getCollection() and createCollection()
    C4Collection* DatabaseImpl::getOrCreateCollection(CollectionSpec spec, bool canCreate) {
        checkOpen();

        // Is there already a C4Collection object for it in _collections?
        LOCK(_collectionsMutex);
        // Validate the name (throws if invalid):
        string keyStoreName = collectionNameToKeyStoreName(spec);
        if ( auto i = _collections.find(spec); i != _collections.end() ) {
            if ( !i->second->isValid() ) {
                // It is time to remove the old invalid entry now that
                // it is reasonably safe to do so.
                asInternal(i->second)->close();
                _collections.erase(i);
            } else {
                return i->second;  // -> Existing object
            }
        }

        // Validate its existence, if canCreate is false:
        if ( (!canCreate || isDefaultCollection(spec)) && !_dataFile->keyStoreExists(keyStoreName) ) {
            if ( canCreate && isDefaultCollection(spec) )
                C4Error::raise(LiteCoreDomain, kC4ErrorInvalidParameter, "You cannot recreate the default collection");
            return nullptr;  //-> NULL
        }

        // If this creates the collection inside a transaction, remember it, since an abort
        // will delete its table:
        bool createdInTransaction = canCreate && isInTransaction() && !_dataFile->keyStoreExists(keyStoreName);

        // Instantiate it, creating the KeyStore on-disk if necessary:
        KeyStore& store      = _dataFile->getKeyStore(keyStoreName);
        auto      collection = make_retained<CollectionImpl>(this, spec, store);
        // Update its state & add it to _collections:
        auto collectionPtr = collection.get();
        if ( createdInTransaction ) _collectionsCreatedInTransaction.emplace_back(collectionPtr);
        _collections.insert({CollectionSpec(collection->getSpec()), std::move(collection)});

        if ( isInTransaction() ) collectionPtr->transactionBegan();
        return collectionPtr;  //-> New object
    }

    void DatabaseImpl::deleteCollection(CollectionSpec spec) {
        if ( isDefaultCollection(spec) ) {
            error::_throw(error::InvalidParameter, "Default collection cannot be deleted.");
        }

        checkOpen();

        // Use the spec _before_ deleting the collection, in case the collection owned the slices,
        // as happens if you call `deleteCollection(coll->spec())`:
        string      keyStoreName = collectionNameToKeyStoreName(spec);
        bool        isDefault    = isDefaultCollection(spec);
        Transaction t(this);

        _dataFile->forOtherDataFiles(
                [&keyStoreName](DataFile* df) { df->delegate()->collectionRemoved(keyStoreName); });

        LOCK(_collectionsMutex);
        if ( auto i = _collections.find(spec); i != _collections.end() ) {
            // Don't close and remove it now, which makes the eventual crash from
            // using this as a dangling pointer delayed a little longer.
            asInternal(i->second.get())->invalidate();
        }
        _dataFile->deleteKeyStore(keyStoreName);
        if ( isDefault )
            // Don't null this because outstanding queries might still be using it
            // in an unretained manner.
            _defaultCollection->invalidate();

        t.commit();
    }

    void DatabaseImpl::forEachCollection(const CollectionSpecCallback& callback) const {
        // allKeyStoreNames does checkOpen
        for ( const string& name : _dataFile->allKeyStoreNames() ) {
            if ( CollectionSpec spec = keyStoreNameToCollectionSpec(name); spec.name ) callback(spec);
        }
    }

    void DatabaseImpl::forAllCollections(const function_ref<void(C4Collection*)>& callback) const {
        forEachCollection([&](CollectionSpec spec) { callback(getCollection(spec)); });
    }

    void DatabaseImpl::forAllOpenCollections(const function_ref<void(C4Collection*)>& callback) const {
        checkOpen();

        LOCK(_collectionsMutex);
        for ( auto& entry : _collections ) callback(entry.second);
    }

    void DatabaseImpl::forEachScope(const ScopeCallback& callback) const {
        unordered_set<slice> seenScopes;
        // Always include the default scope.
        seenScopes.insert(kC4DefaultScopeID);
        callback(kC4DefaultScopeID);

        forEachCollection([&](CollectionSpec spec) {
            if ( seenScopes.insert(spec.scope).second ) callback(spec.scope);
        });
    }

#pragma mark - TRANSACTIONS:

    void DatabaseImpl::beginTransaction() {
        // Extra check open here to avoid the hairiness of having to undo
        // ++transactionLevel later
        checkOpen();

        if ( ++_transactionLevel == 1 ) {
            _transaction = new ExclusiveTransaction(_dataFile.get());
            forAllOpenCollections([&](C4Collection* coll) { asInternal(coll)->transactionBegan(); });
        }
    }

    bool DatabaseImpl::isInTransaction() const noexcept { return _transactionLevel > 0; }

    void DatabaseImpl::mustBeInTransaction() const {
        if ( !isInTransaction() ) error::_throw(error::NotInTransaction);
    }

    void DatabaseImpl::endTransaction(bool commit) {
        checkOpen();

        if ( _transactionLevel == 0 ) error::_throw(error::NotInTransaction);
        if ( --_transactionLevel == 0 ) {
            auto t = _transaction;
            try {
                if ( commit ) t->commit();
                else
                    t->abort();
            } catch ( ... ) {
                _cleanupTransaction(false);
                throw;
            }
            _cleanupTransaction(commit);
        }
    }

    // The cleanup part of endTransaction
    void DatabaseImpl::_cleanupTransaction(bool committed) {
        // checkOpen performed inside forAllOpenCollections
        forAllOpenCollections(
                [&](C4Collection* coll) { asInternal(coll)->transactionEnding(_transaction, committed); });
        delete _transaction;
        _transaction = nullptr;

        // The abort deleted the tables of collections created in the transaction, so invalidate
        // them; the next getOrCreateCollection() removes them from _collections. [CBL-9572]
        LOCK(_collectionsMutex);
        if ( !committed ) {
            for ( auto& coll : _collectionsCreatedInTransaction ) coll->invalidate();
        }
        _collectionsCreatedInTransaction.clear();
    }

    void DatabaseImpl::externalTransactionCommitted(const SequenceTracker& srcTracker) {
        // CAREFUL: This may be called on an arbitrary thread
        LOCK(_collectionsMutex);
        if ( _usuallyFalse(!_dataFile || !_dataFile->isOpen()) ) {
            return;  // Don't throw exception that will trickle up into another object
        }

        forAllOpenCollections([&](C4Collection* coll) {
            // An invalidated collection (deleted, or created in an aborted transaction) stays in
            // `_collections` until its next lookup, but its table is gone and `keyStore()` would
            // throw, so skip it. [CBL-9572]
            if ( !coll->isValid() ) return;
            if ( slice(asInternal(coll)->keyStore().name()) == srcTracker.name() )
                asInternal(coll)->externalTransactionCommitted(srcTracker);
        });
    }

    void DatabaseImpl::collectionRemoved(const string& keyStoreName) {
        // Same as other external callbacks, this may be on an arbitrary thread
        // so don't do anything to affect to collection memory, just make sure
        // any new requests for this collection don't continue to use this object
        LOCK(_collectionsMutex);
        auto spec = keyStoreNameToCollectionSpec(keyStoreName);
        auto c    = _collections.find(spec);
        if ( c != _collections.end() ) {
            auto* coll = asInternal(c->second.get());
            coll->invalidate();
        }

        if ( isDefaultCollection(spec) ) { _defaultCollection->invalidate(); }
    }

    void DatabaseImpl::mustNotBeInTransaction() const {
        if ( isInTransaction() ) error::_throw(error::TransactionNotClosed);
    }

    ExclusiveTransaction& DatabaseImpl::transaction() const {
        auto t = _transaction;
        if ( !t ) error::_throw(error::NotInTransaction);
        return *t;
    }

#pragma mark - INFO / RAW DOCUMENTS:

    KeyStore& DatabaseImpl::infoKeyStore() const { return _dataFile->getKeyStore(kInfoStore, KeyStore::noSequences); }

    Record DatabaseImpl::getInfo(slice key) const { return infoKeyStore().get(key); }

    void DatabaseImpl::setInfo(slice key, slice body) { infoKeyStore().setKV(key, nullslice, body, transaction()); }

    void DatabaseImpl::setInfo(Record& rec) { infoKeyStore().setKV(rec, transaction()); }

    KeyStore& DatabaseImpl::rawDocStore(slice storeName) {
        AssertParam(!keyStoreNameToCollectionSpec(storeName).name, "Invalid raw-doc store name");
        return _dataFile->getKeyStore(storeName, KeyStore::noSequences);
    }

    bool DatabaseImpl::getRawDocument(slice storeName, slice key, function_ref<void(C4RawDocument*)> cb) {
        if ( Record r = rawDocStore(storeName).get(key); r.exists() ) {
            C4RawDocument rawDoc = {r.key(), r.version(), r.body()};
            cb(&rawDoc);
            return true;
        } else {
            cb(nullptr);
            return false;
        }
    }

    void DatabaseImpl::putRawDocument(slice storeName, const C4RawDocument& doc) {
        KeyStore&   store = rawDocStore(storeName);
        Transaction t(this);
        if ( doc.body.buf || doc.meta.buf ) store.setKV(doc.key, doc.meta, doc.body, transaction());
        else
            store.del(doc.key, transaction());
        t.commit();
    }

#pragma mark - DOCUMENTS:

    FLSharedKeys DatabaseImpl::getFleeceSharedKeys() const { return (FLSharedKeys)_dataFile->documentKeys(); }

    fleece::impl::Encoder& DatabaseImpl::sharedEncoder() const {
        _encoder->reset();
        return *_encoder;
    }

    FLEncoder DatabaseImpl::sharedFleeceEncoder() const {
        if ( _flEncoder ) {
            FLEncoder_Reset(_flEncoder);
        } else {
            _flEncoder = FLEncoder_NewWithOptions(kFLEncodeFleece, 512, true);
            FLEncoder_SetSharedKeys(_flEncoder, getFleeceSharedKeys());
        }
        return _flEncoder;
    }

    alloc_slice DatabaseImpl::encodeJSON(slice jsonData) const {
        impl::Encoder&      enc = sharedEncoder();
        impl::JSONConverter jc(enc);
        if ( !jc.encodeJSON(jsonData) ) {
            enc.reset();
            error(error::Fleece, jc.errorCode(), jc.errorMessage())._throw();
        }
        return enc.finish();
    }

    FLEncoder DatabaseImpl::createFleeceEncoder() const {
        FLEncoder enc = FLEncoder_NewWithOptions(kFLEncodeFleece, 512, true);
        FLEncoder_SetSharedKeys(enc, getFleeceSharedKeys());
        return enc;
    }

    // Validate that all dictionary keys in this value behave correctly, i.e. the keys found
    // through iteration also work for element lookup. (This tests the fix for issue #156.)
    // In a debug build this scans the entire collection recursively, while release will stick to
    // the top level
    static void validateKeys(const Value* val, bool atRoot = true) {
        // CBL-862: Need to reject invalid top level keys, even in release
        switch ( val->type() ) {
#if DEBUG
            case kArray:
                for ( Array::iterator j(val->asArray()); j; ++j ) validateKeys(j.value(), false);
                break;
#endif
            case kDict:
                {
                    const Dict* d = val->asDict();
                    for ( Dict::iterator i(d); i; ++i ) {
                        auto key = i.keyString();
                        if ( !key.buf || d->get(key) != i.value() )
                            error::_throw(error::CorruptRevisionData, "Document key is not properly encoded");
                        if ( atRoot && (key == "_id"_sl || key == "_rev"_sl || key == "_deleted"_sl) )
                            error::_throw(error::CorruptRevisionData, "Illegal top-level key `%.*s` in document",
                                          SPLAT(key));
#if DEBUG
                        if ( i.key()->asString() && val->sharedKeys()->couldAdd(key) )
                            error::_throw(error::CorruptRevisionData, "Key `%.*s` should have been shared-key encoded",
                                          SPLAT(key));
                        validateKeys(i.value(), false);
#endif
                    }
                    break;
                }
            default:
                break;
        }
    }

    void DatabaseImpl::validateRevisionBody(slice body) {
        if ( body.size > 0 ) {
            auto         documentKeys = _dataFile->documentKeys();
            Scope        scope(body, documentKeys);
            const Value* v = Value::fromData(body);
            if ( !v ) error::_throw(error::CorruptRevisionData, "Revision body is not parseable as Fleece");
            const Dict* root = v->asDict();
            if ( !root ) error::_throw(error::CorruptRevisionData, "Revision body is not a Dict");
            if ( root->sharedKeys() != documentKeys )
                error::_throw(error::CorruptRevisionData, "Revision uses wrong SharedKeys %p (db's is %p)",
                              root->sharedKeys(), documentKeys);
            validateKeys(v);
        }
    }

    alloc_slice DatabaseImpl::getRevIDGlobalForm(slice revID) {
        revidBuffer buf;
        if ( !buf.tryParse(revID) ) return nullslice;
        else if ( revid id = buf.getRevID(); id.isVersion() ) {
            if ( Version vers = id.asVersion(); vers.author().isMe() ) return vers.asASCII(mySourceID());
        }
        return alloc_slice(revID);
    }

#pragma mark - REPLICATION:


    static const char* kRemoteDBURLsDoc = "remotes";

    C4RemoteID DatabaseImpl::getRemoteDBID(slice remoteAddress, bool canCreate) {
        bool inTransaction = false;
        bool commit        = false;
        DEFER {
            if ( inTransaction ) { endTransaction(commit); }
        };

        C4RemoteID remoteID = 0;

        // Make two passes: In the first, just look up the "remotes" doc and look for an ID.
        // If the ID isn't found, then do a second pass where we either add the remote URL
        // or create the doc from scratch, in a transaction.
        for ( int creating = 0; creating <= 1; ++creating ) {
            if ( creating ) {  // 2nd pass takes place in a transaction
                beginTransaction();
                inTransaction = true;
            }

            // Look up the doc in the db, and the remote URL in the doc:
            Record            doc     = getInfo(kRemoteDBURLsDoc);
            const impl::Dict* remotes = nullptr;
            remoteID                  = 0;
            if ( doc.exists() ) {
                auto body = impl::Value::fromData(doc.body());
                if ( body ) remotes = body->asDict();
                if ( remotes ) {
                    auto idObj = remotes->get(remoteAddress);
                    if ( idObj ) remoteID = C4RemoteID(idObj->asUnsigned());
                }
            }

            if ( remoteID > 0  // Found the remote ID!
                 || !canCreate ) {
                break;
            } else if ( creating ) {
                // Update or create the document, adding the identifier:
                remoteID = 1;
                impl::Encoder enc;
                enc.beginDictionary();
                for ( impl::Dict::iterator i(remotes); i; ++i ) {
                    auto existingID = i.value()->asUnsigned();
                    if ( existingID ) {
                        enc.writeKey(i.keyString());  // Copy existing entry
                        enc.writeUInt(existingID);
                        remoteID = max(remoteID, 1 + C4RemoteID(existingID));  // make sure new ID is unique
                    }
                }
                enc.writeKey(remoteAddress);  // Add new entry
                enc.writeUInt(remoteID);
                enc.endDictionary();
                alloc_slice body = enc.finish();

                // Save the doc:
                setInfo(kRemoteDBURLsDoc, body);
                commit = true;
                break;
            }
        }
        return remoteID;
    }

    alloc_slice DatabaseImpl::getRemoteDBAddress(C4RemoteID remoteID) {
        if ( Record doc = getInfo(kRemoteDBURLsDoc); doc.exists() ) {
            auto body = impl::Value::fromData(doc.body());
            if ( body ) {
                for ( impl::Dict::iterator i(body->asDict()); i; ++i ) {
                    if ( i.value()->asInt() == remoteID ) return alloc_slice(i.keyString());
                }
            }
        }
        return nullslice;
    }
}  // namespace litecore

C4DatabaseTag _c4db_getDatabaseTag(C4Database* db) noexcept { return litecore::asInternal(db)->getDatabaseTag(); }

void _c4db_setDatabaseTag(C4Database* db, C4DatabaseTag dbTag) C4API {
    litecore::asInternal(db)->setDatabaseTag(dbTag);
}
