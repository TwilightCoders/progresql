/*-------------------------------------------------------------------------
 *
 * spanning_exec.c
 *	  ProgreSQL: executor-side maintenance of cross-partition ("spanning")
 *	  unique indexes.
 *
 * Holds the per-statement partition cache and ExecInsertSpanningIndexTuples,
 * which every write path (INSERT, cold UPDATE, COPY, logical apply) calls to
 * give a new leaf tuple its entries in the spanning indexes above it.  Kept
 * out of execIndexing.c so each incision into the executor stays a thin call
 * plus one EState field.
 *
 * Portions Copyright (c) 1996-2025, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * IDENTIFICATION
 *	  src/backend/access/spanning/spanning_exec.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/genam.h"
#include "access/relscan.h"
#include "access/table.h"
#include "access/tableam.h"
#include "catalog/index.h"
#include "catalog/pg_index_partition.h"
#include "executor/executor.h"
#include "replication/conflict.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"

#include "access/spanning.h"

/*
 * ProgreSQL spanning-index per-statement cache.
 *
 * For every leaf partition that this statement inserts/updates rows in, we
 * cache: the open ancestor partitioned relations (AccessShareLock), the open
 * spanning indexes on those ancestors (RowExclusiveLock), and a precomputed
 * IndexInfo per spanning index.  The cache is built lazily on the first
 * tuple landing in a given partition and torn down by FreeExecutorState.
 *
 * Without it, every inserted tuple would pay for an ancestor walk, a lock on
 * each ancestor, and an index_open plus BuildIndexInfo per spanning index.
 */
typedef struct ProgresqlSpanningEntry
{
	Relation	parentRel;		/* root the spanning index lives on
								 * (AccessShareLock held) */
	Relation	indexRel;		/* the spanning index (RowExclusiveLock) */
	IndexInfo  *indexInfo;
	int			discrimKeyPos;	/* 0-based position of the trailing discriminator
								 * column in indexInfo->ii_IndexAttrNumbers */
	int32		partseq;		/* this partition's index-local partseq from
								 * pg_index_partition; -1 if unmapped.  Stored as
								 * the trailing discriminator key on write. */
} ProgresqlSpanningEntry;

typedef struct ProgresqlPartitionCacheEntry
{
	Oid			partOid;		/* hash key */
	List	   *entries;		/* of ProgresqlSpanningEntry * */
} ProgresqlPartitionCacheEntry;

static ProgresqlPartitionCacheEntry *
progresql_build_partition_cache_entry(EState *estate, Relation partition)
{
	ProgresqlPartitionCacheEntry *pe;
	Oid			partOid = RelationGetRelid(partition);
	List	   *ancestors;
	MemoryContext oldcxt;
	bool		found;

	if (estate->es_progresql_partition_cache == NULL)
	{
		HASHCTL		ctl;

		ctl.keysize = sizeof(Oid);
		ctl.entrysize = sizeof(ProgresqlPartitionCacheEntry);
		ctl.hcxt = estate->es_query_cxt;
		estate->es_progresql_partition_cache =
			hash_create("ProgreSQL partition spanning-index cache",
						32, &ctl,
						HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
	}

	pe = (ProgresqlPartitionCacheEntry *)
		hash_search(estate->es_progresql_partition_cache,
					&partOid, HASH_ENTER, &found);
	if (found)
		return pe;

	pe->entries = NIL;

	oldcxt = MemoryContextSwitchTo(estate->es_query_cxt);

	/*
	 * Resolve this relation's spanning roots by walking the full pg_inherits
	 * tree upward (declarative partitions and/or table inheritance, any depth).
	 * Include the relation ITSELF first: a heap-bearing root that carries its
	 * own spanning index and receives direct inserts is a leaf of its own index
	 * (its own partseq), so it must be maintained here too -- not just leaves
	 * under an ancestor.
	 */
	ancestors = lcons_oid(partOid, progresql_spanning_ancestors(partOid));
	foreach_oid(parentOid, ancestors)
	{
		Relation	parentRel = table_open(parentOid, AccessShareLock);
		List	   *indexoidlist = RelationGetIndexList(parentRel);

		foreach_oid(indexOid, indexoidlist)
		{
			ProgresqlSpanningEntry *se;

			if (!RelidIsSpanningIndex(indexOid))
				continue;

			se = palloc_object(ProgresqlSpanningEntry);
			se->indexRel = index_open(indexOid, RowExclusiveLock);
			se->indexInfo = BuildIndexInfo(se->indexRel);
			se->discrimKeyPos = se->indexInfo->ii_NumIndexKeyAttrs - 1;

			/*
			 * The index's key attnums -- and a partial index's predicate --
			 * are relative to the root the index lives on; remap them to this
			 * leaf by column name so FormIndexDatum reads the right columns,
			 * and the predicate tests the right ones, when the leaf orders them
			 * differently (a reordered inheritance child, or a partition with a
			 * divergent layout).  Done once per cached (leaf, index) entry, on
			 * a freshly built IndexInfo, so passing ii_Predicate as the
			 * root-relative source cannot compound across leaves.
			 */
			{
				AttrNumber	rootKeyAtts[INDEX_MAX_KEYS];

				memcpy(rootKeyAtts, se->indexInfo->ii_IndexAttrNumbers,
					   se->indexInfo->ii_NumIndexKeyAttrs * sizeof(AttrNumber));
				spanning_remap_keyatts_to_leaf(se->indexInfo, rootKeyAtts,
											   se->indexInfo->ii_Predicate,
											   parentOid, partOid);
			}
			/*
			 * Stamp the entry with this partition's index-local partseq; the
			 * write path below stores it as the trailing discriminator key.
			 */
			se->partseq = SpanningLookupPartseqByRelid(se->indexRel, partOid);
			/*
			 * Take an independent table_open for each entry so cleanup can
			 * pair each open with a close.  Lock-manager fast path makes
			 * repeat opens of the same OID effectively free.
			 */
			se->parentRel = table_open(parentOid, AccessShareLock);
			pe->entries = lappend(pe->entries, se);
		}

		list_free(indexoidlist);
		table_close(parentRel, AccessShareLock);
	}
	list_free(ancestors);

	MemoryContextSwitchTo(oldcxt);
	return pe;
}

void
ProgresqlReleasePartitionCache(EState *estate)
{
	HASH_SEQ_STATUS scan;
	ProgresqlPartitionCacheEntry *pe;

	if (estate->es_progresql_partition_cache == NULL)
		return;

	hash_seq_init(&scan, estate->es_progresql_partition_cache);
	while ((pe = hash_seq_search(&scan)) != NULL)
	{
		foreach_ptr(ProgresqlSpanningEntry, se, pe->entries)
		{
			index_close(se->indexRel, RowExclusiveLock);
			table_close(se->parentRel, AccessShareLock);
		}
	}

	hash_destroy(estate->es_progresql_partition_cache);
}

/*
 * spanning_index_predicate_holds
 *
 * A partial index covers only the rows satisfying its predicate, so a row the
 * predicate rejects must get no entry at all -- otherwise the index enforces
 * uniqueness over rows it does not describe, which is a strictly tighter
 * constraint than the one declared, and silently so.  Mirrors the partial-index
 * test stock does in ExecInsertIndexTuples.
 *
 * idxInfo must already have been remapped to this leaf
 * (spanning_remap_keyatts_to_leaf), since the predicate is evaluated against a
 * leaf tuple.  The prepared ExprState is cached on the IndexInfo, whose
 * lifetime is the per-statement partition cache entry.
 *
 * The caller's ecxt_scantuple is saved and restored: this runs inside another
 * node's index-maintenance work, and clobbering it would corrupt that.
 */
static bool
spanning_index_predicate_holds(IndexInfo *idxInfo, TupleTableSlot *slot,
							   EState *estate)
{
	ExprContext	   *econtext;
	TupleTableSlot *save_scantuple;
	bool			result;

	if (idxInfo->ii_Predicate == NIL)
		return true;

	if (idxInfo->ii_PredicateState == NULL)
		idxInfo->ii_PredicateState =
			ExecPrepareQual(idxInfo->ii_Predicate, estate);

	econtext = GetPerTupleExprContext(estate);
	save_scantuple = econtext->ecxt_scantuple;
	econtext->ecxt_scantuple = slot;

	result = ExecQual(idxInfo->ii_PredicateState, econtext);

	econtext->ecxt_scantuple = save_scantuple;
	return result;
}

/*
 * spanning_form_entry
 *		Form the spanning index entry for the leaf tuple in slot: its user-key
 *		columns plus the leaf's partseq.  Returns false if a partial index's
 *		predicate rejects the row, which then takes no entry.
 */
static bool
spanning_form_entry(ProgresqlSpanningEntry *se, TupleTableSlot *slot,
					EState *estate, Datum *values, bool *isnull)
{
	if (!spanning_index_predicate_holds(se->indexInfo, slot, estate))
		return false;

	FormIndexDatum(se->indexInfo, slot, estate, values, isnull);

	/* Every covered leaf is mapped when the index is built or it joins. */
	if (se->partseq < 0)
		elog(ERROR, "spanning index \"%s\" has no partseq for relation %u",
			 RelationGetRelationName(se->indexRel), slot->tts_tableOid);
	values[se->discrimKeyPos] = Int32GetDatum(se->partseq);
	isnull[se->discrimKeyPos] = false;
	return true;
}

/*
 * ExecInsertSpanningIndexTuples
 *
 * Insert an entry for the given tuple into every spanning index covering
 * partition.  Callers gate on RelationHasSpanningAncestor(partition).
 *
 * Callers invoke this exactly where a leaf-local index would receive a new
 * entry for a new physical tuple version: on INSERT, and on a COLD (non-HOT)
 * UPDATE.  A HOT UPDATE must NOT call this -- its existing spanning entry stays
 * valid because heap_hot_search_buffer follows the on-page HOT chain from the
 * original root TID to the live tuple, and inserting a duplicate-key entry would
 * self-conflict.  (Spanning-key changes are forced cold via HOT-blocking on
 * leaves, so they too arrive here as cold updates.)
 */
void
ExecInsertSpanningIndexTuples(TupleTableSlot *slot,
							   ItemPointer tupleid,
							   Relation partition,
							   EState *estate)
{
	ProgresqlPartitionCacheEntry *pe;
	Datum		values[INDEX_MAX_KEYS];
	bool		isnull[INDEX_MAX_KEYS];

	pe = progresql_build_partition_cache_entry(estate, partition);
	foreach_ptr(ProgresqlSpanningEntry, se, pe->entries)
	{
		if (spanning_form_entry(se, slot, estate, values, isnull))
			index_insert(se->indexRel, values, isnull, tupleid,
						 se->parentRel, UNIQUE_CHECK_YES, false,
						 se->indexInfo);
	}
}

/*
 * spanning_probe_conflict
 *		Find a live tuple, in a partition OTHER than (myPartseq, myTid), whose
 *		user key equals the just-written row's -- the cross-partition duplicate
 *		that stock per-leaf uniqueness cannot see.  Returns a materialized slot
 *		holding that conflicting local tuple (with its leaf left open, released
 *		by the caller's ensuing abort), or NULL if the UNIQUE_CHECK_PARTIAL flag
 *		was a false alarm (the other side aborted / was vacuumed away).
 *
 *		The root carries no table AM, so we scan TID-only and fetch each
 *		candidate from its own leaf, reading the stored partseq out of the index
 *		tuple to resolve which leaf owns it -- exactly as _bt_check_unique does
 *		on the raising path.
 */
static TupleTableSlot *
spanning_probe_conflict(ProgresqlSpanningEntry *se, EState *estate,
						Datum *values, bool *isnull,
						int32 myPartseq, ItemPointer myTid)
{
	Relation		idxRel = se->indexRel;
	Relation		rootRel = se->parentRel;
	IndexInfo	   *ii = se->indexInfo;
	int				nuniqs = se->discrimKeyPos;		/* user cols precede partseq */
	ScanKeyData		scankeys[INDEX_MAX_KEYS];
	IndexScanDesc	scan;
	ItemPointer		tid;
	TupleTableSlot *result = NULL;

	/* A NULL in any user-key column is distinct under standard UNIQUE rules. */
	for (int i = 0; i < nuniqs; i++)
		if (isnull[i])
			return NULL;

	/*
	 * The equality operators/strategies for the scan keys live in the unique
	 * index info, which BuildIndexInfo does not populate; build it once (the
	 * probe is only reached on a flagged conflict, so this is off the hot path).
	 */
	if (ii->ii_UniqueOps == NULL)
		BuildSpeculativeIndexInfo(idxRel, ii);

	for (int i = 0; i < nuniqs; i++)
		ScanKeyEntryInitialize(&scankeys[i], 0, i + 1,
							   ii->ii_UniqueStrats[i], InvalidOid,
							   idxRel->rd_indcollation[i],
							   ii->ii_UniqueProcs[i], values[i]);

	/*
	 * The conflicting tuple is fetched from its leaf with a fresh MVCC
	 * snapshot, which must be registered (pushed active) before the heap
	 * visibility check: HeapTupleSatisfiesMVCC asserts regd_count/active_count
	 * under cassert, and an unregistered snapshot could be invalidated mid-fetch
	 * otherwise.  Mirrors FindConflictTuple.  (The index scan itself uses
	 * SnapshotAny, passed explicitly, and is unaffected by the active snapshot.)
	 */
	PushActiveSnapshot(GetLatestSnapshot());

	scan = index_beginscan(rootRel, idxRel, SnapshotAny, NULL, nuniqs, 0);
	scan->xs_want_itup = true;		/* we need the stored partseq */
	index_rescan(scan, scankeys, nuniqs, NULL, 0);

	while ((tid = index_getnext_tid(scan, ForwardScanDirection)) != NULL)
	{
		bool			seqnull;
		Datum			seqval;
		int32			partseq;
		Oid				leafOid;
		Relation		leafRel;
		TupleTableSlot *cslot;

		seqval = index_getattr(scan->xs_itup, se->discrimKeyPos + 1,
							   RelationGetDescr(idxRel), &seqnull);
		if (seqnull)
			continue;
		partseq = DatumGetInt32(seqval);

		/* The entry we just wrote for this very row is not a conflict. */
		if (partseq == myPartseq && ItemPointerEquals(tid, myTid))
			continue;

		leafOid = SpanningResolvePartseqRelid(idxRel, partseq);
		if (!OidIsValid(leafOid))
			continue;			/* partition detached out from under us */

		leafRel = table_open(leafOid, AccessShareLock);
		cslot = table_slot_create(leafRel, NULL);

		/*
		 * Only a tuple visible to a fresh snapshot is a real conflict; a stale
		 * index entry pointing at a since-dead tuple is not.
		 */
		if (table_tuple_fetch_row_version(leafRel, tid, GetActiveSnapshot(),
										  cslot))
		{
			ExecMaterializeSlot(cslot);
			result = cslot;
			/*
			 * Leave leafRel open: the caller reports the conflict at ERROR and
			 * the ensuing abort releases the lock and drops the slot.
			 */
			break;
		}

		ExecDropSingleTupleTableSlot(cslot);
		table_close(leafRel, AccessShareLock);
	}

	index_endscan(scan);
	PopActiveSnapshot();
	return result;
}

/*
 * ExecInsertSpanningIndexTuplesApply
 *		The logical-replication apply path's ExecInsertSpanningIndexTuples.
 *
 * A cross-partition conflict is reported through conflict detection
 * (CT_INSERT_EXISTS / CT_UPDATE_EXISTS), as for an ordinary unique index,
 * instead of being raised as an opaque, retry-looping apply error.  Each entry
 * is inserted with UNIQUE_CHECK_PARTIAL, which flags a possible duplicate
 * without raising or taking the blocking value lock; a flagged one is then
 * confirmed against the leaf.  searchslot is the old tuple, for an UPDATE.
 */
void
ExecInsertSpanningIndexTuplesApply(ResultRelInfo *resultRelInfo,
								   TupleTableSlot *slot, EState *estate,
								   ConflictType type,
								   TupleTableSlot *searchslot)
{
	ProgresqlPartitionCacheEntry *pe;
	Datum		values[INDEX_MAX_KEYS];
	bool		isnull[INDEX_MAX_KEYS];

	pe = progresql_build_partition_cache_entry(estate,
											   resultRelInfo->ri_RelationDesc);
	foreach_ptr(ProgresqlSpanningEntry, se, pe->entries)
	{
		TupleTableSlot *cslot;
		ConflictTupleInfo *conflicttuple;

		if (!spanning_form_entry(se, slot, estate, values, isnull))
			continue;

		if (index_insert(se->indexRel, values, isnull, &slot->tts_tid,
						 se->parentRel, UNIQUE_CHECK_PARTIAL, false,
						 se->indexInfo))
			continue;

		cslot = spanning_probe_conflict(se, estate, values, isnull,
										se->partseq, &slot->tts_tid);
		if (cslot == NULL)
			continue;			/* a false alarm; the entry stands */

		conflicttuple = palloc0_object(ConflictTupleInfo);
		conflicttuple->slot = cslot;
		conflicttuple->indexoid = RelationGetRelid(se->indexRel);
		GetTupleTransactionInfo(cslot, &conflicttuple->xmin,
								&conflicttuple->origin, &conflicttuple->ts);
		ReportApplyConflict(estate, resultRelInfo, ERROR, type,
							searchslot, slot, list_make1(conflicttuple));
	}
}
