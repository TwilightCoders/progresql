/*-------------------------------------------------------------------------
 *
 * spanning_vacuum.c
 *	  ProgreSQL: VACUUM support for spanning (GLOBAL) indexes.
 *
 * A spanning index lives on the root of a hierarchy, but its entries point
 * at heap tuples in the leaves.  Vacuuming a leaf therefore has an index to
 * clean that is not among the leaf's own indexes, and that index is shared
 * with every sibling leaf.  Heap TIDs are leaf-local and collide across
 * leaves, so an entry is identified by (partseq, TID): the partseq names the
 * leaf, the TID the slot within it.
 *
 * Two strategies retire a leaf's dead entries, chosen by spanning_defer_vacuum:
 *
 *	eager	the leaf's VACUUM scans each ancestor spanning index itself, before
 *			reaping its heap (index-before-heap, as the two-pass strategy
 *			requires).  Correct, but a sweep over N leaves scans the shared
 *			index N times.
 *
 *	defer	the leaf's VACUUM records the obligation in pg_spanning_drainq and
 *			leaves its LP_DEAD slots un-reaped; a later coalesced drain retires
 *			every queued leaf's entries in ONE scan of the index, vacuums those
 *			leaves' local indexes for the same slots, and only then reaps them.
 *
 * Both remove entries through btree's WAL-logged _bt_delitems_vacuum path, so
 * either is crash-safe.
 *
 * Portions Copyright (c) 1996-2025, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * IDENTIFICATION
 *	  src/backend/access/spanning/spanning_vacuum.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/genam.h"
#include "access/heapam.h"
#include "access/heapam_xlog.h"
#include "access/nbtree.h"
#include "access/spanning.h"
#include "access/table.h"
#include "access/tidstore.h"
#include "access/xlog.h"
#include "catalog/index.h"
#include "catalog/pg_index_partition.h"
#include "catalog/pg_spanning_drainq.h"
#include "commands/vacuum.h"
#include "miscadmin.h"
#include "postmaster/autovacuum.h"
#include "storage/bufmgr.h"
#include "storage/freespace.h"
#include "utils/acl.h"
#include "utils/fmgrprotos.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"

/* GUC: retire spanning-index entries through the coalesced drain */
bool		spanning_defer_vacuum = false;

/*
 * One dirty leaf for a coalesced drain: the relation (NULL if it was dropped
 * since its partseq was resolved) and the set of its currently-LP_DEAD heap
 * TIDs, which serves as BOTH the index-scan kill set AND the heap-reap set.
 */
typedef struct SpanningDrainEntry
{
	Oid			partOid;
	Relation	partRel;
	TidStore   *dead;
} SpanningDrainEntry;

static void
spanning_init_ivinfo(IndexVacuumInfo *iv, Relation idx, Relation heap,
					 BufferAccessStrategy bs)
{
	iv->index = idx;
	iv->heaprel = heap;
	iv->analyze_only = false;
	iv->report_progress = false;
	iv->estimated_count = true;
	iv->message_level = DEBUG2;
	iv->num_heap_tuples = -1;
	iv->strategy = bs;
}

/* Bulk-delete callback: is this heap TID one of the collected dead items? */
static bool
spanning_tid_reaped(ItemPointer tid, void *state)
{
	return TidStoreIsMember((TidStore *) state, tid);
}

/*
 * progresql_vacuum_omit_spanning_indexes
 *		Remove spanning indexes from the index array vac_open_indexes built for
 *		rel, and report whether rel is covered by any spanning index, its own or
 *		an ancestor's.
 *
 * Stock index vacuuming deletes by heap TID alone, which on a spanning index
 * would also delete other leaves' entries that happen to share a dead TID.
 * A relation's own spanning index (an inheritance root that holds rows) is
 * instead vacuumed with its ancestors', below.  The omitted indexes stay
 * locked until the end of the transaction.
 */
bool
progresql_vacuum_omit_spanning_indexes(Relation rel, Relation *indrels,
									   int *nindexes)
{
	bool		own = false;
	int			n = 0;

	for (int i = 0; i < *nindexes; i++)
	{
		if (RelationIsSpanning(indrels[i]))
		{
			index_close(indrels[i], NoLock);
			own = true;
		}
		else
			indrels[n++] = indrels[i];
	}
	*nindexes = n;

	return own || progresql_leaf_has_spanning_ancestor(rel);
}

/*
 * spanning_vacuum_leaf
 *		For every spanning index on rel or an ancestor that maps rel, either
 *		retire rel's dead entries now (defer = false) or queue them for the
 *		coalesced drain (defer = true).
 *
 * Eager retirement opens the index with ShareUpdateExclusiveLock: it is
 * self-conflicting, which serializes leaf vacuums of the same shared index
 * (_bt_start_vacuum allows one active vacuum per index), and it does not
 * conflict with the RowExclusiveLock of concurrent DML on sibling leaves.
 * Queueing only reads the index's partseq map, so AccessShareLock suffices.
 *
 * heaprel for the scan is rel itself: btree's page-recycle test needs a real
 * table to pick a visibility horizon, and the root may have no storage.  Any
 * leaf of the hierarchy yields the same horizon class.
 */
static void
spanning_vacuum_leaf(Relation rel, TidStore *dead_items, int64 ndead,
					 BufferAccessStrategy bstrategy, bool defer)
{
	Oid			partOid = RelationGetRelid(rel);
	LOCKMODE	lockmode = defer ? AccessShareLock : ShareUpdateExclusiveLock;
	List	   *ancestors = lcons_oid(partOid, progresql_spanning_ancestors(partOid));

	foreach_oid(parentOid, ancestors)
	{
		Relation	parentRel = table_open(parentOid, AccessShareLock);
		List	   *indexoidlist = RelationGetIndexList(parentRel);

		foreach_oid(indexOid, indexoidlist)
		{
			Relation	idxRel;
			int32		partseq;

			if (!RelidIsSpanningIndex(indexOid))
				continue;

			idxRel = index_open(indexOid, lockmode);
			partseq = SpanningLookupPartseqByRelid(idxRel, partOid);

			if (partseq < 0)
				;				/* rel was never mapped into this index */
			else if (defer)
			{
				SpanningDrainqEnqueue(idxRel, partseq, ndead);

				/*
				 * Ask autovacuum to drain soon.  Best-effort: the queue row is
				 * the source of truth, and autovacuum rediscovers it if this
				 * request is dropped (see SpanningRequestPendingDrains).
				 */
				AutoVacuumRequestWork(AVW_SpanningIndexDrain, indexOid,
									  InvalidBlockNumber);
			}
			else
			{
				BTSpanningDrainKill kill;
				IndexVacuumInfo ivinfo;
				IndexBulkDeleteResult *istat;

				kill.maxpartseq = partseq;
				kill.deadbypartseq = (struct TidStore **)
					palloc0((partseq + 1) * sizeof(struct TidStore *));
				kill.deadbypartseq[partseq] = (struct TidStore *) dead_items;

				spanning_init_ivinfo(&ivinfo, idxRel, rel, bstrategy);
				istat = bt_spanning_drain(&ivinfo, NULL, &kill);
				if (istat != NULL)
					pfree(istat);
				pfree(kill.deadbypartseq);
			}

			index_close(idxRel, lockmode);
		}

		list_free(indexoidlist);
		table_close(parentRel, AccessShareLock);
	}

	list_free(ancestors);
}

/*
 * progresql_vacuum_spanning_indexes
 *		Retire a leaf's dead entries from its ancestors' spanning indexes.
 *		Called from lazy_vacuum with dead_items populated and BEFORE the heap
 *		is reaped.
 */
void
progresql_vacuum_spanning_indexes(Relation rel, TidStore *dead_items,
								  BufferAccessStrategy bstrategy)
{
	spanning_vacuum_leaf(rel, dead_items, 0, bstrategy, false);
}

/*
 * progresql_enqueue_spanning_drain
 *		Queue a leaf's ndead dead entries for the coalesced drain.  The caller
 *		must leave the leaf's LP_DEAD slots un-reaped: an LP_DEAD slot is never
 *		handed to a new tuple, which is what makes the deferral safe.
 */
void
progresql_enqueue_spanning_drain(Relation rel, int64 ndead)
{
	spanning_vacuum_leaf(rel, NULL, ndead, NULL, true);
}

/*
 * SpanningRequestPendingDrains
 *		Request a drain for every spanning index that has queued work.
 *
 * The per-leaf AutoVacuumRequestWork is lossy (the shared work-item array is
 * bounded, and no request is made while autovacuum is off), so autovacuum
 * calls this each cycle to rediscover pending work from the durable queue.
 * AutoVacuumRequestWork de-duplicates against requests already pending.
 */
void
SpanningRequestPendingDrains(void)
{
	List	   *pending = SpanningDrainqListAllIndexes();

	foreach_oid(indexOid, pending)
		AutoVacuumRequestWork(AVW_SpanningIndexDrain, indexOid,
							  InvalidBlockNumber);
	list_free(pending);
}

/*
 * spanning_drain_build_lpdead_store
 *		Scan a leaf heap and collect every currently-LP_DEAD line pointer into
 *		a TidStore.  Reads line-pointer state only, under a share lock;
 *		LP_DEAD is the authoritative deadness proof.
 */
static TidStore *
spanning_drain_build_lpdead_store(Relation rel, BufferAccessStrategy bstrategy)
{
	BlockNumber nblocks = RelationGetNumberOfBlocks(rel);
	TidStore   *store;
	OffsetNumber offsets[MaxOffsetNumber];

	store = TidStoreCreateLocal(maintenance_work_mem * (size_t) 1024, false);

	for (BlockNumber blkno = 0; blkno < nblocks; blkno++)
	{
		Buffer		buf;
		Page		page;
		OffsetNumber maxoff;
		int			noff = 0;

		vacuum_delay_point(false);

		buf = ReadBufferExtended(rel, MAIN_FORKNUM, blkno, RBM_NORMAL, bstrategy);
		LockBuffer(buf, BUFFER_LOCK_SHARE);
		page = BufferGetPage(buf);
		maxoff = PageGetMaxOffsetNumber(page);

		for (OffsetNumber off = FirstOffsetNumber; off <= maxoff;
			 off = OffsetNumberNext(off))
		{
			if (ItemIdIsDead(PageGetItemId(page, off)))
				offsets[noff++] = off;
		}

		if (noff > 0)
			TidStoreSetBlockOffsets(store, blkno, offsets, noff);

		UnlockReleaseBuffer(buf);
	}

	return store;
}

/*
 * spanning_drain_reap_partition
 *		Turn a leaf's now-safe LP_DEAD slots (those in `dead`, whose index
 *		entries the drain has already retired) into LP_UNUSED.  Standalone
 *		analogue of lazy_vacuum_heap_page's second pass.  The caller holds
 *		ShareUpdateExclusiveLock on the leaf, so no concurrent vacuum is also
 *		reaping; a slot that is no longer a storage-less LP_DEAD is skipped.
 *
 * Must run AFTER the index entries have been removed: those WAL records then
 * precede these, so redo can never reap a slot before its entry is gone.
 *
 * Like lazy_vacuum_heap_page this takes only an exclusive (not cleanup)
 * buffer lock and logs a cleanup_lock=false PRUNE_VACUUM_CLEANUP record,
 * which is valid because storage-less LP_DEAD slots can't be referenced by a
 * live scan.  It does not touch the visibility map: a page holding LP_DEAD
 * items was never all-visible, so no VM bit is stale after reaping.
 */
static void
spanning_drain_reap_partition(Relation rel, TidStore *dead,
							  BufferAccessStrategy bstrategy)
{
	TidStoreIter *iter = TidStoreBeginIterate(dead);
	TidStoreIterResult *res;
	OffsetNumber offsets[MaxOffsetNumber];

	while ((res = TidStoreIterateNext(iter)) != NULL)
	{
		BlockNumber blkno = res->blkno;
		int			noff = TidStoreGetBlockOffsets(res, offsets, lengthof(offsets));
		Buffer		buf;
		Page		page;
		OffsetNumber unused[MaxHeapTuplesPerPage];
		int			nunused = 0;
		Size		freespace = 0;

		Assert(noff <= MaxHeapTuplesPerPage);

		vacuum_delay_point(false);

		buf = ReadBufferExtended(rel, MAIN_FORKNUM, blkno, RBM_NORMAL, bstrategy);
		LockBuffer(buf, BUFFER_LOCK_EXCLUSIVE);
		page = BufferGetPage(buf);

		START_CRIT_SECTION();

		for (int k = 0; k < noff; k++)
		{
			ItemId		itemid = PageGetItemId(page, offsets[k]);

			if (ItemIdIsDead(itemid) && !ItemIdHasStorage(itemid))
			{
				ItemIdSetUnused(itemid);
				unused[nunused++] = offsets[k];
			}
		}

		if (nunused > 0)
		{
			PageTruncateLinePointerArray(page);
			MarkBufferDirty(buf);

			if (RelationNeedsWAL(rel))
				log_heap_prune_and_freeze(rel, buf,
										  InvalidTransactionId,
										  false,	/* no cleanup lock required */
										  PRUNE_VACUUM_CLEANUP,
										  NULL, 0,	/* frozen */
										  NULL, 0,	/* redirected */
										  NULL, 0,	/* dead */
										  unused, nunused);
		}

		END_CRIT_SECTION();

		if (nunused > 0)
			freespace = PageGetHeapFreeSpace(page);

		UnlockReleaseBuffer(buf);

		if (nunused > 0)
			RecordPageWithFreeSpace(rel, blkno, freespace);
	}

	TidStoreEndIterate(iter);
}

/*
 * spanning_drain_vacuum_local_indexes
 *		Retire, from every local index on a leaf, the entries that point at the
 *		leaf's LP_DEAD slots in `dead` --- the set the drain is about to reap.
 *
 * A deferred leaf queued its work without scanning ANY index, so its local
 * indexes still reference those slots; reaping them first would let a reused
 * slot collide with a surviving local entry.  A spanning index in the list
 * (a root that holds rows of its own) is skipped: the caller's partseq-gated
 * scan retires its entries, and a TID-only bulk delete would hit siblings'.
 * ambulkdelete WAL-logs its deletions, and the caller runs this before the
 * reap.
 */
static void
spanning_drain_vacuum_local_indexes(Relation partRel, TidStore *dead,
									BufferAccessStrategy bstrategy)
{
	List	   *indexoidlist = RelationGetIndexList(partRel);

	foreach_oid(indexOid, indexoidlist)
	{
		Relation	idxRel;
		IndexVacuumInfo ivinfo;
		IndexBulkDeleteResult *istat;

		if (RelidIsSpanningIndex(indexOid))
			continue;

		idxRel = index_open(indexOid, RowExclusiveLock);
		spanning_init_ivinfo(&ivinfo, idxRel, partRel, bstrategy);
		istat = index_bulk_delete(&ivinfo, NULL, spanning_tid_reaped,
								  (void *) dead);
		if (istat != NULL)
			pfree(istat);

		index_close(idxRel, RowExclusiveLock);
	}
	list_free(indexoidlist);
}

/*
 * progresql_drain_spanning_index
 *
 * The coalesced drain: retire, in a SINGLE scan of each spanning index on the
 * root, the dead entries queued by every leaf VACUUM since the last drain, and
 * reap the now-safe LP_DEAD heap slots.
 *
 * The reap frees a slot for every index at once, so it is safe only after
 * EVERY spanning index on the root has retired its entry for that slot.  The
 * drain therefore processes the root's whole set of spanning indexes, not just
 * the one it was asked for, against one LP_DEAD set per leaf.
 *
 * Lock order is leaf-before-index, matching eager vacuum (which holds the
 * leaf's VACUUM lock and then opens the index), so the two cannot deadlock:
 *   1. Snapshot each spanning index's queued partseqs and resolve them to
 *      leaves (syscache; no locks).
 *   2. ShareUpdateExclusiveLock each leaf in OID order, which also makes
 *      drains of different indexes sharing leaves deadlock-free.  That lock
 *      excludes the leaf's own VACUUM, its only enqueuer, so its queue rows
 *      stay stable.  Build each leaf's LP_DEAD set.
 *   3. ShareUpdateExclusiveLock each index and scan it once.
 *   4. Vacuum each leaf's local indexes against the same set.
 *   5. Reap each leaf's slots (WAL-logged after the index removals).
 *   6. Delete the drained queue rows.
 *
 * Returns the number of spanning index entries retired.
 */
int64
progresql_drain_spanning_index(Oid spanningIndexOid)
{
	Oid			rootOid;
	Relation	rootRel;
	List	   *allidx;
	List	   *spanidx = NIL;	/* spanning index OIDs on the root */
	List	  **idxdirty;		/* per-index queued partseq lists */
	int			nspan;
	int			s;
	List	   *partoids = NIL; /* the union of queued leaves */
	int			npart;
	SpanningDrainEntry *entries;
	int32	   *partseqs;
	BufferAccessStrategy bstrategy;
	Relation	heaprel = NULL;
	int64		retired = 0;

	/* The drain writes WAL (index delitems + heap reap). */
	if (RecoveryInProgress())
		ereport(ERROR,
				(errcode(ERRCODE_READ_ONLY_SQL_TRANSACTION),
				 errmsg("cannot drain a spanning index during recovery")));

	/* No lock on the index yet: leaves are locked first. */
	if (!RelidIsSpanningIndex(spanningIndexOid))
		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("\"%s\" is not a spanning index",
						get_rel_name(spanningIndexOid))));

	rootOid = IndexGetRelation(spanningIndexOid, false);
	rootRel = table_open(rootOid, AccessShareLock);
	allidx = RelationGetIndexList(rootRel);
	foreach_oid(indexOid, allidx)
	{
		if (RelidIsSpanningIndex(indexOid))
			spanidx = lappend_oid(spanidx, indexOid);
	}
	list_free(allidx);
	table_close(rootRel, AccessShareLock);

	nspan = list_length(spanidx);
	if (nspan == 0)
		return 0;

	/* 1. Queued partseqs per index, and the leaves they name. */
	idxdirty = (List **) palloc0(nspan * sizeof(List *));
	for (s = 0; s < nspan; s++)
	{
		Oid			indexOid = list_nth_oid(spanidx, s);

		idxdirty[s] = SpanningDrainqListDirty(indexOid);
		foreach_int(ps, idxdirty[s])
		{
			Oid			po = SpanningResolvePartseqRelidByOid(indexOid, ps);

			if (OidIsValid(po))
				partoids = lappend_oid(partoids, po);
		}
	}

	if (partoids == NIL)
	{
		for (s = 0; s < nspan; s++)
			list_free(idxdirty[s]);
		pfree(idxdirty);
		list_free(spanidx);
		return 0;
	}

	list_sort(partoids, list_oid_cmp);
	list_deduplicate_oid(partoids);

	bstrategy = GetAccessStrategy(BAS_VACUUM);

	/* 2. Lock leaves in OID order; one LP_DEAD set per leaf. */
	npart = list_length(partoids);
	entries = (SpanningDrainEntry *) palloc0(npart * sizeof(SpanningDrainEntry));
	partseqs = (int32 *) palloc(npart * sizeof(int32));
	for (int i = 0; i < npart; i++)
	{
		entries[i].partOid = list_nth_oid(partoids, i);
		entries[i].partRel = try_table_open(entries[i].partOid,
											ShareUpdateExclusiveLock);
		if (entries[i].partRel == NULL)
			continue;			/* dropped; just drop its queue rows below */

		entries[i].dead =
			spanning_drain_build_lpdead_store(entries[i].partRel, bstrategy);
		if (heaprel == NULL)
			heaprel = entries[i].partRel;	/* a real table for ivinfo */
	}

	if (heaprel != NULL)
	{
		/* 3. One scan per spanning index against the shared kill sets. */
		for (s = 0; s < nspan; s++)
		{
			/*
			 * A sibling index may have been dropped since the snapshot; its
			 * entries and queue rows went with it, so the reap cannot orphan
			 * anything of its.
			 */
			Relation	idxRel = try_index_open(list_nth_oid(spanidx, s),
												ShareUpdateExclusiveLock);
			BTSpanningDrainKill kill;
			IndexVacuumInfo ivinfo;
			IndexBulkDeleteResult *istat;

			if (idxRel == NULL)
				continue;

			kill.maxpartseq = 0;
			for (int i = 0; i < npart; i++)
			{
				partseqs[i] = entries[i].partRel == NULL ? -1 :
					SpanningLookupPartseqByRelid(idxRel, entries[i].partOid);
				kill.maxpartseq = Max(kill.maxpartseq, partseqs[i]);
			}
			kill.deadbypartseq = (struct TidStore **)
				palloc0((kill.maxpartseq + 1) * sizeof(struct TidStore *));
			for (int i = 0; i < npart; i++)
			{
				if (partseqs[i] >= 0)
					kill.deadbypartseq[partseqs[i]] =
						(struct TidStore *) entries[i].dead;
			}

			spanning_init_ivinfo(&ivinfo, idxRel, heaprel, bstrategy);
			istat = bt_spanning_drain(&ivinfo, NULL, &kill);
			if (istat != NULL)
			{
				retired += istat->tuples_removed;
				pfree(istat);
			}
			pfree(kill.deadbypartseq);
			index_close(idxRel, NoLock);	/* keep the lock until commit */
		}

		/* 4. Local indexes, then 5. the reap, both against the same sets. */
		for (int i = 0; i < npart; i++)
		{
			if (entries[i].partRel != NULL)
				spanning_drain_vacuum_local_indexes(entries[i].partRel,
													entries[i].dead, bstrategy);
		}
		for (int i = 0; i < npart; i++)
		{
			if (entries[i].partRel != NULL)
				spanning_drain_reap_partition(entries[i].partRel,
											  entries[i].dead, bstrategy);
		}
	}

	/* 6. Drop the drained queue rows. */
	for (s = 0; s < nspan; s++)
		SpanningDrainqDeleteList(list_nth_oid(spanidx, s), idxdirty[s]);

	/* Keep all locks until commit. */
	for (int i = 0; i < npart; i++)
	{
		if (entries[i].partRel != NULL)
		{
			TidStoreDestroy(entries[i].dead);
			table_close(entries[i].partRel, NoLock);
		}
	}
	for (s = 0; s < nspan; s++)
		list_free(idxdirty[s]);
	pfree(idxdirty);
	pfree(entries);
	pfree(partseqs);
	list_free(partoids);
	list_free(spanidx);
	FreeAccessStrategy(bstrategy);

	return retired;
}

/*
 * pg_drain_spanning_index(regclass) -> bigint
 *		Force a coalesced drain of one spanning index, returning the number of
 *		entries retired.
 */
Datum
pg_drain_spanning_index(PG_FUNCTION_ARGS)
{
	Oid			idxoid = PG_GETARG_OID(0);

	/*
	 * Must own the index, as for VACUUM and brin_summarize_range: the drain
	 * rewrites index and heap pages and locks leaves.
	 */
	if (!object_ownercheck(RelationRelationId, idxoid, GetUserId()))
		aclcheck_error(ACLCHECK_NOT_OWNER, OBJECT_INDEX, get_rel_name(idxoid));

	PG_RETURN_INT64(progresql_drain_spanning_index(idxoid));
}
