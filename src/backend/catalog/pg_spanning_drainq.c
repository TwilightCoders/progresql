/*-------------------------------------------------------------------------
 *
 * pg_spanning_drainq.c
 *	  routines to support manipulation of the pg_spanning_drainq catalog
 *
 * ProgreSQL: pg_spanning_drainq is the durable work queue for deferred
 * spanning-index VACUUM (the DHR design).  A leaf-partition VACUUM enqueues a
 * row here --- one per (spanning index, partseq) with pending dead heap entries
 * --- instead of eagerly scanning the whole spanning index, and a later
 * coalesced drain retires all queued entries in a single scan.  See
 * pg_spanning_drainq.h for the full rationale.
 *
 * Portions Copyright (c) 1996-2025, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * IDENTIFICATION
 *	  src/backend/catalog/pg_spanning_drainq.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/genam.h"
#include "access/htup_details.h"
#include "access/table.h"
#include "access/xact.h"
#include "catalog/indexing.h"
#include "catalog/pg_spanning_drainq.h"
#include "utils/fmgroids.h"
#include "utils/rel.h"
#include "utils/syscache.h"

/*
 * SpanningDrainqEnqueue
 *		Record that partseq P of spanningIndex has ndead newly-dead heap entries
 *		pending a coalesced drain.  UPSERT on the (sdq_idxid, sdq_partseq) key:
 *		if the row already exists, accumulate sdq_ndead in place; otherwise insert
 *		a fresh row witnessed by this (vacuum) transaction's xid.
 *
 * The pre-existing row always carries the OLDER enqueue witness --- it was
 * written by a strictly earlier transaction (a partition maps to one partseq and
 * is vacuumed by one transaction at a time, so re-enqueue of the same
 * (index, partseq) only happens in a later run) --- so we deliberately leave
 * sdq_enqueue_xid untouched on update: it is already the oldest, which is exactly
 * the age of the oldest pending work.
 *
 * Caller holds at least AccessShareLock on spanningIndex (to read its relcache
 * entry / partseq); the RowExclusiveLock taken here on the queue catalog plus the
 * unique PK index serialize concurrent enqueues, and different partitions of the
 * same root touch different rows so they do not conflict.  Forces assignment of a
 * top-level xid (this is a catalog write, which needs one anyway), making that
 * xid the durable witness for the LP_DEAD marks this vacuum produced.
 */
void
SpanningDrainqEnqueue(Relation spanningIndex, int32 partseq, int64 ndead)
{
	Oid			spanningIndexOid = RelationGetRelid(spanningIndex);
	Relation	catalog;
	HeapTuple	tup;

	Assert(RelationIsSpanning(spanningIndex));
	Assert(partseq >= 0);

	catalog = table_open(SpanningDrainqRelationId, RowExclusiveLock);

	tup = SearchSysCacheCopy2(SPANNINGDRAINQ,
							  ObjectIdGetDatum(spanningIndexOid),
							  Int32GetDatum(partseq));
	if (HeapTupleIsValid(tup))
	{
		Form_pg_spanning_drainq form = (Form_pg_spanning_drainq) GETSTRUCT(tup);

		/* Accumulate the dead count; keep the (older) existing witness xid. */
		form->sdq_ndead += ndead;
		CatalogTupleUpdate(catalog, &tup->t_self, tup);
		heap_freetuple(tup);
	}
	else
	{
		Datum		values[Natts_pg_spanning_drainq];
		bool		nulls[Natts_pg_spanning_drainq];

		memset(nulls, 0, sizeof(nulls));
		values[Anum_pg_spanning_drainq_sdq_idxid - 1] =
			ObjectIdGetDatum(spanningIndexOid);
		values[Anum_pg_spanning_drainq_sdq_partseq - 1] = Int32GetDatum(partseq);
		values[Anum_pg_spanning_drainq_sdq_enqueue_xid - 1] =
			TransactionIdGetDatum(GetTopTransactionId());
		values[Anum_pg_spanning_drainq_sdq_ndead - 1] = Int64GetDatum(ndead);

		tup = heap_form_tuple(RelationGetDescr(catalog), values, nulls);
		CatalogTupleInsert(catalog, tup);
		heap_freetuple(tup);
	}

	table_close(catalog, RowExclusiveLock);
}

/*
 * SpanningDrainqListDirty
 *		Return the list of partseqs (as a List of int) that currently have
 *		pending un-drained rows for this spanning index.  This is the drain's
 *		snapshot of "which partitions need draining".
 *
 * Scans by the leading column of the PK index.  The drain calls this before
 * taking any lock, then locks each partition the snapshot names; that lock
 * blocks the partition's only enqueuer, so its row stays stable until the drain
 * deletes it.  A row removed concurrently by DETACH or DROP leaves a partseq
 * that no longer resolves, and the drain skips it.
 */
List *
SpanningDrainqListDirty(Oid spanningIndexOid)
{
	Relation	catalog;
	ScanKeyData skey;
	SysScanDesc scan;
	HeapTuple	tup;
	List	   *result = NIL;

	catalog = table_open(SpanningDrainqRelationId, AccessShareLock);

	ScanKeyInit(&skey,
				Anum_pg_spanning_drainq_sdq_idxid,
				BTEqualStrategyNumber, F_OIDEQ,
				ObjectIdGetDatum(spanningIndexOid));

	scan = systable_beginscan(catalog, SpanningDrainqIdxidSeqIndexId,
							  true, NULL, 1, &skey);

	while (HeapTupleIsValid(tup = systable_getnext(scan)))
	{
		Form_pg_spanning_drainq form = (Form_pg_spanning_drainq) GETSTRUCT(tup);

		result = lappend_int(result, form->sdq_partseq);
	}

	systable_endscan(scan);
	table_close(catalog, AccessShareLock);

	return result;
}

/*
 * SpanningDrainqListAllIndexes
 *		Return the distinct set of spanning-index OIDs (as a List of Oid) that
 *		currently have any pending drain rows in this database.
 *
 * This is the durability backstop's reader: an autovacuum worker calls it once
 * per do_autovacuum cycle to rediscover every spanning index that still owes a
 * drain, independent of whether the best-effort AutoVacuumRequestWork nudge from
 * the enqueuing leaf vacuum survived (the shmem work-item array is bounded and
 * lossy, and no nudge is issued at all if autovacuum was off at enqueue time).
 * The durable queue --- not the shmem request --- is the source of truth.
 *
 * A full catalog scan: the queue is tiny (O(#partitions) rows).
 */
List *
SpanningDrainqListAllIndexes(void)
{
	Relation	catalog;
	SysScanDesc scan;
	HeapTuple	tup;
	List	   *result = NIL;

	catalog = table_open(SpanningDrainqRelationId, AccessShareLock);

	scan = systable_beginscan(catalog, InvalidOid, false, NULL, 0, NULL);

	while (HeapTupleIsValid(tup = systable_getnext(scan)))
	{
		Form_pg_spanning_drainq form = (Form_pg_spanning_drainq) GETSTRUCT(tup);

		result = list_append_unique_oid(result, form->sdq_idxid);
	}

	systable_endscan(scan);
	table_close(catalog, AccessShareLock);

	return result;
}

/*
 * drainq_delete
 *		Delete this spanning index's queue rows: every one if all, else those
 *		whose partseq is in partseqs.  Scans by the leading column of the
 *		(sdq_idxid, sdq_partseq) primary-key index.
 */
static void
drainq_delete(Oid spanningIndexOid, List *partseqs, bool all)
{
	Relation	catalog;
	ScanKeyData skey;
	SysScanDesc scan;
	HeapTuple	tup;

	catalog = table_open(SpanningDrainqRelationId, RowExclusiveLock);

	ScanKeyInit(&skey,
				Anum_pg_spanning_drainq_sdq_idxid,
				BTEqualStrategyNumber, F_OIDEQ,
				ObjectIdGetDatum(spanningIndexOid));

	scan = systable_beginscan(catalog, SpanningDrainqIdxidSeqIndexId,
							  true, NULL, 1, &skey);

	while (HeapTupleIsValid(tup = systable_getnext(scan)))
	{
		Form_pg_spanning_drainq form = (Form_pg_spanning_drainq) GETSTRUCT(tup);

		if (all || list_member_int(partseqs, form->sdq_partseq))
			CatalogTupleDelete(catalog, &tup->t_self);
	}

	systable_endscan(scan);
	table_close(catalog, RowExclusiveLock);
}

/*
 * SpanningDrainqDeleteList
 *		Delete the (spanningIndexOid, partseq) rows for each partseq in the list.
 *		Called by the drain after it has retired those partitions' spanning
 *		entries and reaped their heap slots.
 *
 * Deletes only the listed partseqs --- never the whole index's rows --- so a
 * partition that enqueued during this drain (a partseq not in the snapshot) is
 * left for the next drain.
 */
void
SpanningDrainqDeleteList(Oid spanningIndexOid, List *partseqs)
{
	if (partseqs != NIL)
		drainq_delete(spanningIndexOid, partseqs, false);
}

/*
 * RemoveSpanningDrainqForPartseq
 *		Drop the pg_spanning_drainq row for one (spanning index, partseq), if
 *		present.  Called when a partition departs (DETACH/DROP), so its pending
 *		obligation does not outlive its membership.  Transactional: it rolls
 *		back with an aborted DETACH.
 */
void
RemoveSpanningDrainqForPartseq(Oid spanningIndexOid, int32 partseq)
{
	drainq_delete(spanningIndexOid, list_make1_int(partseq), false);
}

/*
 * RemoveSpanningDrainqForIndex
 *		Drop all pg_spanning_drainq rows belonging to a spanning index.  Called
 *		from index_drop so the queue does not outlive the index it references.
 */
void
RemoveSpanningDrainqForIndex(Oid spanningIndexOid)
{
	drainq_delete(spanningIndexOid, NIL, true);
}
