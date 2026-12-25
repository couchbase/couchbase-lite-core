//
// Pusher.cc
//
// Copyright 2017-Present Couchbase, Inc.
//
// Use of this software is governed by the Business Source License included
// in the file licenses/BSL-Couchbase.txt.  As of the Change Date specified
// in that file, in accordance with the Business Source License, use of this
// software will be governed by the Apache License, Version 2.0, included in
// the file licenses/APL2.txt.
//
//  https://github.com/couchbase/couchbase-lite-core/wiki/Replication-Protocol

#include "Pusher.hh"
#include "DBAccess.hh"
#include "ReplicatorTuning.hh"
#include "Error.hh"
#include "Increment.hh"
#include "StringUtil.hh"
#include "c4ExceptionUtils.hh"
#include <algorithm>

using namespace std;
using namespace fleece;
using namespace litecore::blip;

namespace litecore::repl {

    Pusher::Pusher(Replicator* replicator, Checkpointer& checkpointer, CollectionIndex collIndex)
        : Worker(replicator, "Push", collIndex)
        , _continuous(_options->push(collectionIndex()) == kC4Continuous)
        , _changesFeed(*this, _options, *_db, &checkpointer)
        , _checkpointer(checkpointer) {
        setParentObjectRef(replicator->getObjectRef());
        if ( _options->push(collectionIndex()) <= kC4Passive ) {
            _proposeChanges      = false;
            _proposeChangesKnown = true;
        } else {
            // Default: always send "proposeChanges"
            _proposeChanges      = true;
            _proposeChangesKnown = true;
        }
        replicator->registerWorkerHandler(this, "subChanges", &Pusher::handleSubChanges);
        replicator->registerWorkerHandler(this, "getAttachment", &Pusher::handleGetAttachment);
        replicator->registerWorkerHandler(this, "proveAttachment", &Pusher::handleProveAttachment);
    }

    // Begins active push, starting from the next sequence after sinceSequence
    void Pusher::_start() {
        auto sinceSequence = _checkpointer.localMinSequence();
        logInfo("Starting %spush from local seq #%" LOG_FMT_U64, (_continuous ? "continuous " : ""),
                LOG_MD(sinceSequence + 1));
        _started = true;
        startSending(sinceSequence);
    }

    // Handles an incoming "subChanges" message: starts passive push (i.e. the peer is pulling).
    void Pusher::handleSubChanges(Retained<MessageIn> req) {
        if ( !passive() ) {
            warn("Ignoring 'subChanges' request from peer; I'm already pushing");
            req->respondWithError({"LiteCore"_sl, 501, "Not implemented."_sl});
            return;
        }

        slice versioning = req->property("versioning");
        bool  vv         = _db->usingVersionVectors();
        if ( (vv && versioning != "version-vectors") || (!vv && versioning && versioning != "rev-trees") ) {
            req->respondWithError({"LiteCore"_sl, 501, "Incompatible document versioning."_sl});
            return;
        }

        auto since  = C4SequenceNumber(max(req->intProperty("since"_sl), 0l));
        _continuous = req->boolProperty("continuous"_sl);
        _changesFeed.setContinuous(_continuous);
        _changesFeed.setSkipDeletedDocs(req->boolProperty("activeOnly"_sl));
        logInfo("Peer is pulling %schanges from seq #%" LOG_FMT_U64, (_continuous ? "continuous " : ""), LOG_MD(since));

        auto filter = req->property("filter"_sl);
        if ( filter ) {
            logInfo("Peer requested filter '%" LOG_FMT_DOTS "'", LOG_MD(SPLAT(filter)));
            req->respondWithError({"LiteCore"_sl, kC4ErrorUnsupported, "Filtering not supported"_sl});
            return;
        }

        _changesFeed.filterByDocIDs(req->JSONBody().asDict()["docIDs"].asArray());

        _sendReplacementRevs = req->boolProperty("sendReplacementRevs");
        logInfo("Peer subChanges message %s request the pusher to send replacementRevs",
                _sendReplacementRevs ? "did" : "did not");

        req->respond();
        startSending(since);
    }

#pragma mark - GETTING CHANGES FROM THE DB:

    // Starts active or passive push from the given sequence number.
    void Pusher::startSending(C4SequenceNumber sinceSequence) {
        _lastSequenceRead = sinceSequence;
        _changesFeed.setLastSequence(_lastSequenceRead);
        _changesFeed.setFindForeignAncestors(getForeignAncestors());
        _maybeGetMoreChanges();
    }

    // Request another batch of changes from the db, if there aren't too many in progress
    void Pusher::_maybeGetMoreChanges() {
        if ( (!_caughtUp || !_continuousCaughtUp)
             && _changeListsInFlight < (_caughtUp ? 1 : tuning::kMaxChangeListsInFlight)
             && _revQueue.size() < tuning::kMaxRevsQueued && connected() ) {
            _continuousCaughtUp = true;
            gotChanges(_changesFeed.getMoreChanges(tuning::kDefaultChangeBatchSize));
        }
    }

    void Pusher::gotChanges(ChangesFeed::Changes changes) {
        if ( changes.err.code ) return gotError(changes.err);

        // Add the revs in `changes` to `_pushingDocs`. If there's a collision that means we're
        // already sending an earlier revision of that document; in that case, put the newer
        // rev in the earlier one's `nextRev` field so it'll be processed later.
        for ( auto iChange = changes.revs.begin(); iChange != changes.revs.end(); ) {
            auto rev           = *iChange;
            auto [iDoc, isNew] = _pushingDocs.insert({rev->docID, rev});
            if ( isNew ) {
                ++iChange;
            } else {
                // This doc already has a revision being sent; wait till that one is done
                logInfo("Holding off on change '%" LOG_FMT_DOTS "' %" LOG_FMT_DOTS " till earlier rev %" LOG_FMT_DOTS
                        " is done",
                        LOG_UD(SPLAT(rev->docID)), LOG_MD(SPLAT(rev->revID)), LOG_MD(SPLAT(iDoc->second->revID)));
                auto& nextRev = iDoc->second->nextRev;
                if ( nextRev && !passive() ) revToSendIsObsolete(*nextRev, nullptr);
                nextRev = std::move(rev);
                iChange = changes.revs.erase(iChange);  // remove from `changes`
            }
        }

        _lastSequenceRead = max(_lastSequenceRead, changes.lastSequence);

        if ( changes.revs.empty() ) {
            logInfo("Found 0 changes up to #%" LOG_FMT_U64, LOG_MD(changes.lastSequence));
        } else {
            uint64_t bodySize = 0;
            for ( auto& change : changes.revs ) bodySize += change->bodySize;
            addProgress({0, bodySize});

            logInfo("Read %zu local changes up to #%" LOG_FMT_U64 ": sending '%-s' with sequences #%" LOG_FMT_U64
                    " - #%" LOG_FMT_U64,
                    changes.revs.size(), LOG_MD(changes.lastSequence), (_proposeChanges ? "proposeChanges" : "changes"),
                    LOG_MD(changes.revs.front()->sequence), LOG_MD(changes.revs.back()->sequence));
#if DEBUG
            if ( willLog(LogLevel::Debug) ) {
                for ( auto& change : changes.revs )
                    logDebug("    - %" LOG_FMT_U64 ": '%" LOG_FMT_DOTS "' #%" LOG_FMT_DOTS " (remote #%" LOG_FMT_DOTS
                             ")",
                             LOG_MD(change->sequence), LOG_UD(SPLAT(change->docID)), LOG_MD(SPLAT(change->revID)),
                             LOG_MD(SPLAT(change->remoteAncestorRevID)));
            }
#endif
        }

        // Send the "changes" request:
        auto changeCount = changes.revs.size();
        sendChanges(changes.revs);

        if ( !changes.askAgain ) {
            // ChangesFeed says there are not currently any more changes, i.e. we've caught up.
            if ( !_caughtUp ) {
                logInfo("Caught up, at lastSequence #%" LOG_FMT_U64, LOG_MD(changes.lastSequence));
                _caughtUp = true;
                if ( _continuous ) _continuousCaughtUp = false;
                if ( changeCount > 0 && passive() ) {
                    // The protocol says catching up is signaled by an empty changes list, so send
                    // one if we didn't already:
                    RevToSendList empty;
                    sendChanges(empty);
                }
            }
        } else if ( _continuous ) {
            // ChangesFeed says there may be more changes; clear `_continuousCaughtUp` so that
            // `maybeGetMoreChanges` will ask for more, assuming I'm not otherwise busy.
            _continuousCaughtUp = false;
        }

        maybeGetMoreChanges();
    }

    // Async call from the ChangesFeed when it observes new database changes in continuous mode
    void Pusher::_dbHasNewChanges() {
        if ( !connected() ) return;
        _continuousCaughtUp = false;
        _maybeGetMoreChanges();
    }

    void Pusher::onError(C4Error err) {
        // If the database closes on replication stop, this error might happen
        // but it is inconsequential so suppress it.  It will still be logged, but
        // not in the worker's error property.
        if ( err.domain != LiteCoreDomain || err.code != kC4ErrorNotOpen ) { Worker::onError(err); }
    }

#pragma mark - SENDING A "CHANGES" MESSAGE & HANDLING RESPONSE:

    // Sends a "changes" or "proposeChanges" message.
    void Pusher::sendChanges(RevToSendList& changes) {
        MessageBuilder req(_proposeChanges ? "proposeChanges"_sl : "changes"_sl);
        assignCollectionToMsg(req, collectionIndex());
        if ( _proposeChanges ) { req[kConflictIncludesRevProperty] = "true"_sl; }

        req.urgent     = tuning::kChangeMessagesAreUrgent;
        req.compressed = !changes.empty();

        // Generate the JSON array of changes:
        auto& enc = req.jsonBody();
        enc.beginArray();
        for ( RevToSend* change : changes ) {
            // Write the info array for this change:
            enc.beginArray();
            if ( _proposeChanges ) {
                enc << change->docID;
                encodeRevID(enc, change->revID);
                slice remoteAncestorRevID = change->remoteAncestorRevID;
                if ( remoteAncestorRevID || change->bodySize > 0 ) encodeRevID(enc, remoteAncestorRevID);
            } else {
                enc << uint64_t(change->sequence) << change->docID;
                encodeRevID(enc, change->revID);
                if ( change->deleted() || change->bodySize > 0 ) enc << change->deleted();
            }
            if ( change->bodySize > 0 ) enc << change->bodySize;
            enc.endArray();
        }
        enc.endArray();

        if ( changes.empty() ) {
            // Empty == just announcing 'caught up', so no need to get a reply
            req.noreply = true;
            sendRequest(req);
            return;
        }

        bool proposedChanges = _proposeChanges;

        increment(_changeListsInFlight);
        sendRequest(req,
                    [this, changes = std::move(changes), proposedChanges](const MessageProgress& progress) mutable {
                        if ( progress.state == MessageProgress::kComplete )
                            handleChangesResponse(changes, progress.reply, proposedChanges);
                    });
    }

    void Pusher::encodeRevID(Encoder& enc, slice revID) {
        if ( _db->usingVersionVectors() && revID.findByte('*') ) enc << _db->convertVersionToAbsolute(revID);
        else
            enc << revID;
    }

    // Handles the peer's response to a "changes" or "proposeChanges" message:
    void Pusher::handleChangesResponse(RevToSendList& changes, MessageIn* reply, bool proposedChanges) {
        // Got reply to the "changes" or "proposeChanges":
        if ( !changes.empty() ) {
            logInfo("Got response for %zu local changes (sequences from %" LOG_FMT_U64 ")", changes.size(),
                    LOG_MD(changes.front()->sequence));
        }
        decrement(_changeListsInFlight);
        _changesFeed.setFindForeignAncestors(getForeignAncestors());
        if ( !proposedChanges && reply->isError() ) {
            auto err = reply->getError();
            if ( err.code == 409 && (err.domain == "BLIP"_sl || err.domain == "HTTP"_sl) ) {
                if ( !_proposeChanges && !_proposeChangesKnown ) {
                    // Caller is in no-conflict mode, wants 'proposeChanges' instead; retry
                    logInfo("Server requires 'proposeChanges'; retrying...");
                    _proposeChanges = true;
                    _changesFeed.setFindForeignAncestors(getForeignAncestors());
                    sendChanges(changes);
                } else {
                    logError("Server does not allow '%s'; giving up", (_proposeChanges ? "proposeChanges" : "changes"));
                    for ( RevToSend* change : changes ) doneWithRev(change, false, false);
                    gotError(C4Error::make(LiteCoreDomain, kC4ErrorRemoteError,
                                           "Incompatible with server replication protocol (changes)"_sl));
                }
                return;
            }
        }
        _proposeChangesKnown = true;

        // Request another batch of changes from the db:
        maybeGetMoreChanges();

        if ( reply->isError() ) {
            for ( RevToSend* change : changes ) doneWithRev(change, false, false);
            gotError(reply);
            return;
        }

        // OK, now look at the successful response:
        // Depth of rev history we should send to SG
        int  maxHistory        = (int)max(1l, reply->intProperty("maxHistory"_sl, tuning::kDefaultMaxHistory));
        bool legacyAttachments = !reply->boolProperty("blobs"_sl);
        if ( !_deltasOK && reply->boolProperty("deltas"_sl)
             && !_options->properties[kC4ReplicatorOptionDisableDeltas].asBool() )
            _deltasOK = true;

            // re; CBL-5680, CBL-5681. Currently replacementRevs only concerns the passive pusher (active puller).
            // We can enable this code in future to enable the feature on the active pusher.
#ifdef ACTIVE_PUSH_REPLACEMENTREVS
        _sendReplacementRevs = reply->boolProperty("sendReplacementRevs"_sl);
        logInfo("Peer changes response %s request the pusher to send replacementRevs",
                _sendReplacementRevs ? "did" : "did not");
#endif

        // The response body consists of an array that parallels the `changes` array I sent:
        Array::iterator iResponse(reply->JSONBody().asArray());
        for ( RevToSend* change : changes ) {
            change->maxHistory        = maxHistory;
            change->legacyAttachments = legacyAttachments;
            change->deltaOK           = _deltasOK;
            bool queued               = proposedChanges ? handleProposedChangeResponse(change, *iResponse)
                                                        : handleChangeResponse(change, *iResponse);
            if ( queued ) {
                logVerbose("Queueing rev '%" LOG_FMT_DOTS "' #%" LOG_FMT_DOTS " (seq #%" LOG_FMT_U64 ") [%zu queued]",
                           LOG_UD(SPLAT(change->docID)), LOG_MD(SPLAT(change->revID)), LOG_MD(change->sequence),
                           _revQueue.size());
            }
            if ( iResponse ) ++iResponse;
        }
        maybeSendMoreRevs();
    }

    // Handles peer's response to a single rev in a "changes" message. Returns true if queued.
    bool Pusher::handleChangeResponse(RevToSend* change, Value response) {
        if ( Array ancestorArray = response.asArray(); ancestorArray ) {
            // Array of the peer's known ancestors:
            for ( Value a : ancestorArray ) change->addRemoteAncestor(a.asString());
            _revQueue.emplace_back(change);
            return true;
        } else if ( int64_t status = response.asInt(); status != 0 ) {
            // A nonzero integer is an error status, probably conflict:
            return handleProposedChangeResponse(change, response);
        } else {
            // Zero or null means the peer doesn't want the revision:
            doneWithRev(change, true, false);  // not queued, so we're done with it
            return false;
        }
    }

    // Handles peer's response to a single rev in a "proposeChanges" message. Returns true if queued.
    bool Pusher::handleProposedChangeResponse(RevToSend* change, Value response) {
        bool completed = true, synced = false;
        // Entry in "proposeChanges" response is a status code, with 0 for OK:
        int   status      = 0;
        slice serverRevID = nullslice;
        if ( response.isInteger() ) {
            status = (int)response.asInt();
        } else if ( auto dict = response.asDict(); dict ) {
            status      = (int)dict["status"].asInt();
            serverRevID = dict["rev"].asString();
        }

        if ( status == 0 ) {
            change->noConflicts = true;
            _revQueue.emplace_back(change);
            return true;
        } else if ( status == 304 ) {
            // 304 means server has my rev already
            change->alreadyExisted = true;
            synced                 = true;
        } else if ( status == 409 ) {
            // 409 means a push conflict
            if ( _proposeChanges ) {
                logInfo("Proposed rev '%" LOG_FMT_DOTS "' #%" LOG_FMT_DOTS " (ancestor %" LOG_FMT_DOTS
                        ") conflicts with server revision (%" LOG_FMT_DOTS ")",
                        LOG_UD(SPLAT(change->docID)), LOG_MD(SPLAT(change->revID)),
                        LOG_MD(SPLAT(change->remoteAncestorRevID)), LOG_MD(SPLAT(serverRevID)));
            } else {
                logInfo("Rev '%" LOG_FMT_DOTS "' #%" LOG_FMT_DOTS " conflicts with newer server revision",
                        LOG_UD(SPLAT(change->docID)), LOG_MD(SPLAT(change->revID)));
            }

            if ( shouldRetryConflictWithNewerAncestor(change, serverRevID) ) {
                // Retry this revision with its updated remoteAncestorRevID:
                RevToSendList changes = {change};
                sendChanges(changes);
                return true;  // return early, w/o caling doneWithRev()
            } else if ( _options->pull(collectionIndex()) <= kC4Passive ) {
                // I'm not pulling, so there's no way to get the server revision. Give up.
                C4Error error = C4Error::make(WebSocketDomain, 409, "conflicts with newer server revision"_sl);
                finishedDocumentWithError(change, error, false);
            } else {
                // The current server rev will be pulled soon, either updating the doc or creating
                // a conflict that the app will merge (creating a new rev.)
                // Either way, this rev is done, so leave `completed` true.
            }
        } else {
            // Other error:
            if ( _proposeChanges ) {
                logError("Proposed rev '%" LOG_FMT_DOTS "' #%" LOG_FMT_DOTS " (ancestor %" LOG_FMT_DOTS
                         ") rejected with status %d",
                         LOG_UD(SPLAT(change->docID)), LOG_MD(SPLAT(change->revID)),
                         LOG_MD(SPLAT(change->remoteAncestorRevID)), status);
            } else {
                logError("Rev '%" LOG_FMT_DOTS "' #%" LOG_FMT_DOTS " rejected with status %d",
                         LOG_UD(SPLAT(change->docID)), LOG_MD(SPLAT(change->revID)), status);
            }
            auto err = C4Error::make(WebSocketDomain, status, "rejected by server"_sl);
            finishedDocumentWithError(change, err, !completed);
        }

        // If I haven't returned true, above, then it's not queued so we're done with this rev:
        doneWithRev(change, completed, synced);
        return false;
    }

#pragma mark - CONFLICTS & OUT-OF-ORDER CHANGES:

    // Called after a proposed revision gets a 409 Conflict response from the server.
    // Check the document's current remote rev, and retry if it's different now.
    bool Pusher::shouldRetryConflictWithNewerAncestor(RevToSend* rev, slice receivedRevID) {
        if ( !_proposeChanges ) return false;
        try {
            Retained<C4Document> doc = _db->getDoc(collectionSpec(), rev->docID, kDocGetAll);
            if ( doc && C4Document::equalRevIDs(doc->revID(), rev->revID) ) {
                if ( receivedRevID && receivedRevID != rev->remoteAncestorRevID ) {
                    // Remote ancestor received in proposeChanges response, so try with
                    // this one instead
                    if ( doc->currentRevDescendsFrom(receivedRevID) ) {
                        logInfo("Remote reported different rev of '%" LOG_FMT_DOTS "' (mine: %" LOG_FMT_DOTS
                                " theirs: %" LOG_FMT_DOTS "); retrying push",
                                LOG_UD(SPLAT(rev->docID)), LOG_MD(SPLAT(rev->remoteAncestorRevID)),
                                LOG_MD(SPLAT(receivedRevID)));
                        rev->remoteAncestorRevID = receivedRevID;
                        return true;
                    }
                }

                if ( _options->pull(collectionIndex()) <= kC4Passive ) {
                    // None of this other stuff is relevant if there's
                    // no puller getting stuff from the server
                    return false;
                }

                alloc_slice foreignAncestor = _db->getDocRemoteAncestor(doc);
                if ( foreignAncestor && foreignAncestor != rev->remoteAncestorRevID ) {
                    // Remote ancestor has changed, so retry if it's not a conflict:
                    doc->selectRevision(foreignAncestor, false);
                    if ( !(doc->selectedRev().flags & kRevIsConflict) ) {
                        logInfo("I see the remote rev of '%" LOG_FMT_DOTS "' is now #%" LOG_FMT_DOTS "; retrying push",
                                LOG_UD(SPLAT(rev->docID)), LOG_MD(SPLAT(foreignAncestor)));
                        rev->remoteAncestorRevID = foreignAncestor;
                        return true;
                    }
                } else {
                    // No change to remote ancestor, but try again later if it changes.
                    // (if an earlier rev of the doc was in this state, overwrite it & mark its seq complete.)
                    logInfo("Will try again if remote rev of '%" LOG_FMT_DOTS "' is updated",
                            LOG_UD(SPLAT(rev->docID)));
                    if ( auto i = _conflictsIMightRetry.find(rev->docID); i != _conflictsIMightRetry.end() ) {
                        if ( i->second->sequence < rev->sequence ) {
                            revToSendIsObsolete(*i->second);
                            i->second = rev;
                        }
                    } else {
                        _conflictsIMightRetry.emplace(rev->docID, rev);
                    }
                }
            } else {
                // Doc has changed, so this rev is obsolete
                revToSendIsObsolete(*rev);
            }
        }
        catchAndWarn();
        return false;
    }

    // Notified (by the Puller) that the remote revision of a document has changed:
    void Pusher::_docRemoteAncestorChanged(alloc_slice docID, alloc_slice foreignAncestor) {
        DebugAssert(_proposeChanges);  // Only used with proposeChanges mode
        if ( status().level == kC4Stopped || !connected() ) return;
        auto i = _conflictsIMightRetry.find(docID);
        if ( i != _conflictsIMightRetry.end() ) {
            // OK, this is a potential conflict I noted in shouldRetryConflictWithNewerAncestor().
            // See if the doc is unchanged, by getting it by sequence:
            Retained<RevToSend> rev = i->second;
            _conflictsIMightRetry.erase(i);
            auto                 coll = _db->useCollection(collectionSpec());
            Retained<C4Document> doc  = coll->getDocumentBySequence(rev->sequence);
            if ( !doc || !C4Document::equalRevIDs(doc->revID(), rev->revID) ) {
                // Local document has changed, so stop working on this revision:
                logVerbose("Notified that remote rev of '%" LOG_FMT_DOTS "' of '%" LOG_FMT_DOTS ".%" LOG_FMT_DOTS
                           "' is now #%" LOG_FMT_DOTS ", "
                           "but local doc has changed",
                           LOG_UD(SPLAT(docID)), LOG_MD(SPLAT(collectionSpec().scope)),
                           LOG_MD(SPLAT(collectionSpec().name)), LOG_MD(SPLAT(foreignAncestor)));
                revToSendIsObsolete(*rev, nullptr);
            } else if ( doc->selectRevision(foreignAncestor, false) && !(doc->selectedRev().flags & kRevIsConflict) ) {
                // The remote rev is an ancestor of my revision, so retry it:
                doc->selectCurrentRevision();
                logInfo("Notified that remote rev of '%" LOG_FMT_DOTS "' of '%" LOG_FMT_DOTS ".%" LOG_FMT_DOTS
                        "' is now #%" LOG_FMT_DOTS "; "
                        "retrying push of #%" LOG_FMT_DOTS,
                        LOG_UD(SPLAT(docID)), LOG_MD(SPLAT(collectionSpec().scope)),
                        LOG_MD(SPLAT(collectionSpec().name)), LOG_MD(SPLAT(foreignAncestor)),
                        LOG_MD(SPLAT(doc->revID())));
                rev->remoteAncestorRevID = foreignAncestor;
                gotOutOfOrderChange(rev);
            } else {
                // Nope, this really is a conflict:
                C4Error error = C4Error::make(WebSocketDomain, 409, "conflicts with server document"_sl);
                finishedDocumentWithError(rev, error, false);
            }
        }
    }

    // Called when DBWorker was holding up a revision until an ancestor revision finished.
    void Pusher::gotOutOfOrderChange(RevToSend* change) {
        if ( !connected() ) return;
        logInfo("Read delayed local change '%" LOG_FMT_DOTS "' #%" LOG_FMT_DOTS " (remote #%" LOG_FMT_DOTS
                "): sending '%-s' with sequence #%" LOG_FMT_U64,
                LOG_UD(SPLAT(change->docID)), LOG_MD(SPLAT(change->revID)), LOG_MD(SPLAT(change->remoteAncestorRevID)),
                (_proposeChanges ? "proposeChanges" : "changes"), LOG_MD(change->sequence));
        _pushingDocs.insert({change->docID, change});
        if ( !passive() ) _checkpointer.addPendingSequence(change->sequence);
        addProgress({0, change->bodySize});
        RevToSendList changes = {change};
        sendChanges(changes);
    }

#pragma mark - PROGRESS:

    void Pusher::_connectionClosed() {
        auto conflicts = std::move(_conflictsIMightRetry);
        if ( !conflicts.empty() ) {
            // OK, now I must report these as conflicts:
            _conflictsIMightRetry.clear();
            C4Error error = C4Error::make(WebSocketDomain, 409, "conflicts with server document"_sl);
            for ( auto& entry : conflicts ) finishedDocumentWithError(entry.second, error, false);
        }

        Worker::_connectionClosed();
    }

    bool Pusher::isBusy(std::string* reason) const {
        std::string parentReason;
        auto        workerLevel = Worker::computeActivityLevel(reason ? &parentReason : nullptr);
        bool        ret         = workerLevel == kC4Busy || (_started && (!_caughtUp || !_continuousCaughtUp))
                   || _changeListsInFlight > 0 || _revisionsInFlight > 0 || _blobsInFlight > 0 || !_revQueue.empty()
                   || !_pushingDocs.empty() || _revisionBytesAwaitingReply > 0;
        if ( ret && reason ) {
            if ( workerLevel == kC4Busy ) *reason = std::move(parentReason);
            else if ( _started && (!_caughtUp || !_continuousCaughtUp) )
                *reason = "notCaughtUp";
            else if ( _changeListsInFlight > 0 )
                *reason = stringprintf("changeListsInFlight/%u", _changeListsInFlight);
            else if ( _revisionsInFlight > 0 )
                *reason = stringprintf("revisionsInFlight/%u", _revisionsInFlight);
            else if ( _blobsInFlight > 0 )
                *reason = stringprintf("blobsInFlight/%u", _blobsInFlight);
            else if ( !_revQueue.empty() )
                *reason = stringprintf("revQueue/%zu", _revQueue.size());
            else if ( !_pushingDocs.empty() )
                *reason = stringprintf("pushingDocs/%zu", _pushingDocs.size());
            else
                *reason = stringprintf("revisionBytesAwaitingReply/%llu", _revisionBytesAwaitingReply);
        }
        return ret;
    }

    namespace {
        enum ReasonCode : uint8_t {
            rcNotConnected,
            rcIsBusy,
            rcContinuous,
            rcOpenServer,
            rcConflictsMightRetry,
            rcOneShotFinished,

            rcEnd
        };

        const char* const reasonTable[rcEnd]{"notConnected",
                                             nullptr,  // dynamically available in delegateReason.
                                             "continuous",   "openServer", "conflictsMightRetry", "oneShotFinished"};
    }  // namespace

    Worker::ActivityLevel Pusher::computeActivityLevel(std::string* reason) const {
        ActivityLevel                              level;
        ReasonCode                                 rc = rcEnd;
        std::string                                delegateReason;
        std::vector<std::pair<ReasonCode, size_t>> counters;
        counters.reserve(1);
        if ( !connected() ) {
            // Does this need a similar guard to what Puller has?  It doesn't
            // seem so since the Puller has stuff that happens even after the
            // connection is closed, while the Pusher does not seem to.
            level = kC4Stopped;
            rc    = rcNotConnected;
        } else if ( isBusy(reason ? &delegateReason : nullptr) ) {
            level = kC4Busy;
            rc    = rcIsBusy;
        } else if ( _continuous || isOpenServer() || !_conflictsIMightRetry.empty() ) {
            level = kC4Idle;
            rc    = (_continuous ? rcContinuous : (isOpenServer() ? rcOpenServer : rcConflictsMightRetry));
            if ( rc == rcConflictsMightRetry ) counters.emplace_back(rc, _conflictsIMightRetry.size());
        } else {
            level = kC4Stopped;
            rc    = rcOneShotFinished;
        }

        if ( reason ) {
            *reason = reasonTable[rc] ? reasonTable[rc] : delegateReason;
            for ( const auto& counter : counters ) {
                if ( counter.first == rc ) {
                    *reason = stringprintf("%s/%zu", reason->c_str(), counter.second);
                    break;
                }
            }
        }

        if ( SyncBusyLog.willLog(LogLevel::Info) ) {
            size_t pendingSequences = _parent ? _checkpointer.pendingSequenceCount() : 0;
            logInfo("activityLevel=%-s: pendingResponseCount=%d, caughtUp=%d, changeLists=%u, revsInFlight=%u, "
                    "blobsInFlight=%u, awaitingReply=%" PRIu64
                    ", revsToSend=%zu, pushingDocs=%zu, pendingSequences=%zu",
                    kC4ReplicatorActivityLevelNames[level], pendingResponseCount(), _caughtUp, _changeListsInFlight,
                    _revisionsInFlight, _blobsInFlight, _revisionBytesAwaitingReply, _revQueue.size(),
                    _pushingDocs.size(), pendingSequences);
        }

        return level;
    }

    void Pusher::changedStatus() {
        if ( status().level == kC4Stopped ) _changesFeed.stopObserving();
        Worker::changedStatus();
    }

    void Pusher::afterEvent() {
        // If I would otherwise go idle or stop, but there are revs I want to retry, restart them:
        if ( !_revsToRetry.empty() && connected() && !isBusy() ) retryRevs(std::move(_revsToRetry), false);
        Worker::afterEvent();
    }

    void Pusher::retryRevs(RevToSendList revsToRetry, bool immediate) {
        // immediate means I want to resend as soon as possible, bypassing another changes feed entry
        // (for example in the case of a failed delta merge)
        logInfo("%d documents failed to push and will be retried now", int(revsToRetry.size()));
        if ( immediate ) {
            for ( const auto& revToRetry : revsToRetry ) {
                _pushingDocs.insert({revToRetry->docID, revToRetry});
                addProgress({0, revToRetry->bodySize});
            }
            _revQueue.insert(_revQueue.begin(), revsToRetry.begin(), revsToRetry.end());
        } else {
            _caughtUp                    = false;
            ChangesFeed::Changes changes = {};
            changes.revs                 = std::move(revsToRetry);
            changes.lastSequence         = _lastSequenceRead;
            gotChanges(std::move(changes));
        }
    }

}  // namespace litecore::repl
