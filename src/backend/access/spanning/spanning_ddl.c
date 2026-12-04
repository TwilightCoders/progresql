/*-------------------------------------------------------------------------
 *
 * spanning_ddl.c
 *	  ProgreSQL: partition-lifecycle maintenance for cross-partition
 *	  ("spanning") unique indexes.
 *
 * The ATTACH backfill and the DROP/DETACH/TRUNCATE cleanup of spanning index
 * entries, called as thin hooks from tablecmds.c.  Kept out of tablecmds.c so
 * the incision there stays the call sites plus the inline DDL guards.
 *
 * Portions Copyright (c) 1996-2025, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * IDENTIFICATION
 *	  src/backend/access/spanning/spanning_ddl.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/genam.h"
#include "access/relation.h"
#include "access/stratnum.h"
#include "access/table.h"
#include "access/tableam.h"
#include "access/toast_compression.h"
#include "access/xact.h"
#include "catalog/dependency.h"
#include "catalog/index.h"
#include "catalog/indexing.h"
#include "catalog/pg_am.h"
#include "catalog/partition.h"
#include "catalog/pg_constraint.h"
#include "catalog/pg_index.h"
#include "catalog/pg_index_partition.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_spanning_drainq.h"
#include "catalog/pg_spanning_seq.h"
#include "catalog/pg_type.h"
#include "commands/defrem.h"
#include "fmgr.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/inval.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"

#include "access/spanning.h"

/*
 * progresql_version
 *
 * SQL-callable fork identity + version.  Returns the fork RELEASE version (the
 * X.Y.Z in the v18.3-X.Y.Z tag), not a separate number -- so it matches the tag,
 * tap, and image, and can't drift from them.  The supported public hook for
 * client tooling (e.g. an ORM adapter) to
 * (a) detect that the server is the ProgreSQL fork rather than vanilla
 * PostgreSQL -- the underlying server_version reports plain "18.3" either way --
 * via `to_regproc('progresql_version') IS NOT NULL`, and (b) version-gate
 * features on the returned release version (e.g. `>= '0.2.0'`) as the fork evolves.
 */
PG_FUNCTION_INFO_V1(progresql_version);
Datum
progresql_version(PG_FUNCTION_ARGS)
{
	PG_RETURN_TEXT_P(cstring_to_text(PROGRESQL_VERSION_STR));
}

/*
 * RelidIsSpanningIndex
 *		True if the given index OID is a ProgreSQL spanning (GLOBAL) index.
 *		Cheap syscache probe, for callers that hold only the index's OID and
 *		must not key off the *table's* relkind -- a spanning index's root may be
 *		a declarative partitioned table OR an ordinary inheritance parent, and
 *		the two have different relkinds.
 */
bool
RelidIsSpanningIndex(Oid indexOid)
{
	HeapTuple	tup = SearchSysCache1(INDEXRELID, ObjectIdGetDatum(indexOid));
	bool		result;

	if (!HeapTupleIsValid(tup))
		return false;			/* index vanished; not our problem here */
	result = IndexFormIsSpanning((Form_pg_index) GETSTRUCT(tup));
	ReleaseSysCache(tup);
	return result;
}

/*
 * SpanningCheckIndexStmt
 *		Reject a GLOBAL index that cannot be a spanning index, with a clear error
 *		rather than a confusing downstream failure.
 *
 * The root may be a declaratively partitioned table, or an ordinary table that
 * is or will become an inheritance root: children need not exist yet, since the
 * natural order creates the root with its key first and adds children after,
 * each backfilled as it joins.
 *
 * CONCURRENTLY defers the build to phases that populate an index from its own
 * relation, where a spanning index's rows are not; stock refuses it on a
 * partitioned table already, and an inheritance root is refused here.
 */
void
SpanningCheckIndexStmt(Relation rel, IndexStmt *stmt, bool exclusion,
					   bool concurrent)
{
	if (rel->rd_rel->relkind != RELKIND_RELATION &&
		rel->rd_rel->relkind != RELKIND_PARTITIONED_TABLE)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_TABLE_DEFINITION),
				 errmsg("GLOBAL index is only supported on ordinary or partitioned tables")));
	if (rel->rd_rel->relispartition)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_TABLE_DEFINITION),
				 errmsg("GLOBAL index must be created on the partitioned root, not on a partition")));
	if (exclusion)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("GLOBAL is not supported for exclusion constraints")));
	if (!stmt->unique && !stmt->primary)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("GLOBAL is only supported for UNIQUE or PRIMARY KEY indexes")));
	if (concurrent)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("cannot create a spanning (GLOBAL) index concurrently"),
				 errhint("Use CREATE INDEX without CONCURRENTLY.")));
}

/*
 * SpanningAddPartseqColumn
 *		Append the partseq discriminator to a spanning index being defined, as
 *		the key column after the user keys and before any INCLUDE columns.
 *
 * Its value carrier is the tableoid system-attribute slot, so indkey records
 * it there; every write overwrites the value with the leaf's partseq, and
 * SpanningPartseqAttribute gives it an int4 shape.  The per-attribute arrays
 * are sized to the total column count and grow and shift with it.
 */
void
SpanningAddPartseqColumn(IndexInfo *indexInfo, Oid **collationIds,
						 Oid **opclassIds, int16 **coloptions,
						 Datum **opclassOptions, List **indexColNames)
{
	int			nkey = indexInfo->ii_NumIndexKeyAttrs;
	int			total = indexInfo->ii_NumIndexAttrs;	/* key + INCLUDE */

	Assert(total < INDEX_MAX_KEYS);

	indexInfo->ii_NumUniqKeyAtts = nkey;

	*collationIds = repalloc(*collationIds, (total + 1) * sizeof(Oid));
	*opclassIds = repalloc(*opclassIds, (total + 1) * sizeof(Oid));
	*coloptions = repalloc(*coloptions, (total + 1) * sizeof(int16));
	*opclassOptions = repalloc(*opclassOptions, (total + 1) * sizeof(Datum));

	for (int j = total; j > nkey; j--)
	{
		indexInfo->ii_IndexAttrNumbers[j] = indexInfo->ii_IndexAttrNumbers[j - 1];
		(*collationIds)[j] = (*collationIds)[j - 1];
		(*opclassIds)[j] = (*opclassIds)[j - 1];
		(*coloptions)[j] = (*coloptions)[j - 1];
		(*opclassOptions)[j] = (*opclassOptions)[j - 1];
	}

	indexInfo->ii_IndexAttrNumbers[nkey] = TableOidAttributeNumber;
	indexInfo->ii_NumIndexKeyAttrs = nkey + 1;
	indexInfo->ii_NumIndexAttrs = total + 1;
	(*collationIds)[nkey] = InvalidOid;
	(*opclassIds)[nkey] = GetDefaultOpClass(INT4OID, BTREE_AM_OID);
	(*coloptions)[nkey] = 0;
	(*opclassOptions)[nkey] = (Datum) 0;
	*indexColNames = list_insert_nth(*indexColNames, nkey, "partseq");
}

/*
 * SpanningPartseqAttribute
 *		The pg_attribute shape of a spanning index's trailing partseq column.
 *		It occupies the tableoid system-attribute slot in indkey, but holds an
 *		int4 sequence number, compared with int4_ops; int4 and oid are
 *		byte-identical on disk.
 */
const FormData_pg_attribute *
SpanningPartseqAttribute(void)
{
	static const FormData_pg_attribute attr = {
		.atttypid = INT4OID,
		.attlen = sizeof(int32),
		.atttypmod = -1,
		.attbyval = true,
		.attalign = TYPALIGN_INT,
		.attstorage = TYPSTORAGE_PLAIN,
		.attcompression = InvalidCompressionMethod,
	};

	return &attr;
}

/*
 * RemoveSpanningIndexCatalogs
 *		Drop a spanning index's partseq map, partseq counter and drain-queue
 *		rows, so none dangles against a recycled OID.  A no-op for any other
 *		index.  Called from index_drop.
 */
void
RemoveSpanningIndexCatalogs(Oid indexOid)
{
	RemoveSpanningPartitionMapForIndex(indexOid);
	RemoveSpanningDrainqForIndex(indexOid);
	RemoveSpanningSeqForIndex(indexOid);
}

/*
 * pg_index_is_global
 *
 * SQL-callable: is the given index a ProgreSQL spanning (GLOBAL) index?  The
 * supported introspection hook for tooling that must recover `GLOBAL` from an
 * existing index (e.g. a schema dumper round-trip),
 * so clients depend on this rather than on the internal indnuniqatts/indnkeyatts
 * key-padding representation.  Returns NULL if the argument is not an index.
 */
PG_FUNCTION_INFO_V1(pg_index_is_global);
Datum
pg_index_is_global(PG_FUNCTION_ARGS)
{
	Oid			indexoid = PG_GETARG_OID(0);
	HeapTuple	tup;
	bool		result;

	tup = SearchSysCache1(INDEXRELID, ObjectIdGetDatum(indexoid));
	if (!HeapTupleIsValid(tup))
		PG_RETURN_NULL();		/* not an index, or it does not exist */

	result = IndexFormIsSpanning((Form_pg_index) GETSTRUCT(tup));
	ReleaseSysCache(tup);

	PG_RETURN_BOOL(result);
}

/*
 * pg_index_global_columns
 *
 * SQL-callable: the user-facing key column NAMES of an index, as text[].  For a
 * spanning (GLOBAL) index this is the leading indnuniqatts key columns -- it
 * EXCLUDES the trailing partseq discriminator, which has no pg_attribute name
 * and makes stock catalog introspection (e.g. ActiveRecord's indexes(), which
 * maps every indkey entry to a name) choke on the unnamed column.  For an
 * ordinary index it is simply all key columns, so callers can use it uniformly.
 * Returns NULL if the argument is not an index, or if a user key is an
 * expression (callers should fall back to pg_get_indexdef in that case).
 */
PG_FUNCTION_INFO_V1(pg_index_global_columns);
Datum
pg_index_global_columns(PG_FUNCTION_ARGS)
{
	Oid			indexoid = PG_GETARG_OID(0);
	HeapTuple	tup;
	Form_pg_index pgidx;
	Oid			indrelid;
	int			nuser;
	int			i;
	Datum	   *elems;
	ArrayType  *arr;

	tup = SearchSysCache1(INDEXRELID, ObjectIdGetDatum(indexoid));
	if (!HeapTupleIsValid(tup))
		PG_RETURN_NULL();		/* not an index, or it does not exist */

	pgidx = (Form_pg_index) GETSTRUCT(tup);
	/* spanning: user columns are the leading indnuniqatts; ordinary: all keys */
	nuser = IndexFormIsSpanning(pgidx) ? pgidx->indnuniqatts : pgidx->indnkeyatts;
	indrelid = pgidx->indrelid;

	elems = (Datum *) palloc(sizeof(Datum) * nuser);
	for (i = 0; i < nuser; i++)
	{
		AttrNumber	attno = pgidx->indkey.values[i];
		char	   *name;

		if (attno <= 0)			/* expression/system column: not representable here */
		{
			ReleaseSysCache(tup);
			PG_RETURN_NULL();
		}
		name = get_attname(indrelid, attno, false);
		elems[i] = CStringGetTextDatum(name);
		pfree(name);
	}
	ReleaseSysCache(tup);

	arr = construct_array(elems, nuser, TEXTOID, -1, false, TYPALIGN_INT);
	PG_RETURN_ARRAYTYPE_P(arr);
}

/*
 * Deferred, abort-safe retirement of a partition's spanning-index entries.
 *
 * Retirement marks the matching index entries LP_DEAD (see
 * spanning_retire_entries below).  An LP_DEAD page hint is NOT transactional:
 * once set it survives a ROLLBACK, which would leave a still-attached
 * partition's keys invisible to _bt_check_unique.  So (indexOid, partseq) is
 * queued during the command and marked from an XACT_EVENT_PRE_COMMIT callback,
 * only if the transaction commits; an aborting (sub)transaction discards its
 * queued entries.
 *
 * Caveats (both conservative -- they over-enforce or no-op, never corrupt):
 *  - Marking is deferred to commit, so within the SAME transaction a DETACH/DROP
 *    leaves the departed partition's entries present-but-unresolvable until the
 *    pre-commit pass.  _bt_check_unique skips an entry whose partseq no longer
 *    resolves (nbtinsert.c) rather than probing the storage-less root, so a
 *    same-transaction reinsert of the freed key succeeds.
 *  - PREPARE TRANSACTION discards the queue (a committed-prepared detach leaves
 *    stale-but-live entries that VACUUM reclaims); like a lost LP_DEAD hint
 *    after a crash, the only effect is a spurious conflict, not lost rows.
 */
typedef struct SpanningPendingRetire
{
	Oid			indexOid;
	int32		partseq;
	SubTransactionId subid;		/* owning subtransaction; moves to the
								 * parent when the subtransaction commits */
} SpanningPendingRetire;

/* pending list lives in TopTransactionContext; reset at end of every xact */
static List *spanning_pending_retire = NIL;
static bool spanning_retire_cb_registered = false;

static void spanning_retire_entries(Oid indexOid, int32 partseq);
static void spanning_backfill_into_ancestors(Relation attachrel, List *leafoids);

/*
 * XACT callback: mark queued entries LP_DEAD at pre-commit; discard on abort.
 */
static void
spanning_retire_xact_cb(XactEvent event, void *arg)
{
	ListCell   *lc;

	switch (event)
	{
		case XACT_EVENT_PRE_COMMIT:
			foreach(lc, spanning_pending_retire)
			{
				SpanningPendingRetire *p = (SpanningPendingRetire *) lfirst(lc);

				spanning_retire_entries(p->indexOid, p->partseq);
			}
			spanning_pending_retire = NIL;	/* freed with TopTransactionContext */
			break;

		case XACT_EVENT_ABORT:
		case XACT_EVENT_PARALLEL_ABORT:
		case XACT_EVENT_PREPARE:
			/* discard without marking (see caveats above) */
			spanning_pending_retire = NIL;
			break;

		default:
			break;
	}
}

/*
 * Sub-XACT callback: a rolled-back subtransaction drops the entries it queued,
 * otherwise a savepoint rollback of a DETACH would still retire the partition's
 * entries at top-level commit; a released one hands its entries to its parent,
 * so a later rollback of a sibling savepoint leaves them queued.
 *
 * The list is edited in place.  It must not be rebuilt here: during
 * AbortSubTransaction CurrentMemoryContext is TransactionAbortContext, which is
 * reset when the subtransaction is cleaned up, and a list allocated in it is
 * freed under the next walk (a SIGBUS at the next savepoint rollback or at
 * ROLLBACK).
 */
static void
spanning_retire_subxact_cb(SubXactEvent event, SubTransactionId mySubid,
						   SubTransactionId parentSubid, void *arg)
{
	ListCell   *lc;

	switch (event)
	{
		case SUBXACT_EVENT_ABORT_SUB:
			foreach(lc, spanning_pending_retire)
			{
				SpanningPendingRetire *p = (SpanningPendingRetire *) lfirst(lc);

				if (p->subid == mySubid)
					spanning_pending_retire =
						foreach_delete_current(spanning_pending_retire, lc);
			}
			break;

		case SUBXACT_EVENT_COMMIT_SUB:
			foreach(lc, spanning_pending_retire)
			{
				SpanningPendingRetire *p = (SpanningPendingRetire *) lfirst(lc);

				if (p->subid == mySubid)
					p->subid = parentSubid;
			}
			break;

		default:
			break;
	}
}

/*
 * Queue one (spanning index, partseq) pair for pre-commit retirement.
 */
static void
spanning_queue_retire(Oid indexOid, int32 partseq)
{
	MemoryContext old;
	SpanningPendingRetire *p;

	if (!spanning_retire_cb_registered)
	{
		RegisterXactCallback(spanning_retire_xact_cb, NULL);
		RegisterSubXactCallback(spanning_retire_subxact_cb, NULL);
		spanning_retire_cb_registered = true;
	}

	old = MemoryContextSwitchTo(TopTransactionContext);
	p = (SpanningPendingRetire *) palloc(sizeof(SpanningPendingRetire));
	p->indexOid = indexOid;
	p->partseq = partseq;
	p->subid = GetCurrentSubTransactionId();
	spanning_pending_retire = lappend(spanning_pending_retire, p);
	MemoryContextSwitchTo(old);
}

/*
 * Mark LP_DEAD every entry in the given spanning index whose trailing partseq
 * key equals partseq.  Tolerates the index (or its root) having been dropped
 * in the same committing transaction (e.g. DROP of the whole partitioned root).
 */
static void
spanning_retire_entries(Oid indexOid, int32 partseq)
{
	Relation		idxRel;
	Relation		rootRel;
	IndexScanDesc	scan;
	ScanKeyData		skey;

	idxRel = try_index_open(indexOid, RowExclusiveLock);
	if (idxRel == NULL)
		return;					/* index dropped in this txn */

	if (!RelationIsSpanning(idxRel))
	{
		index_close(idxRel, RowExclusiveLock);
		return;
	}

	/*
	 * The spanning index lives on the partitioned root; open it as the
	 * heapRelation for index_beginscan.  The root has no table AM
	 * (rd_tableam == NULL); index_beginscan skips table_index_fetch_begin in
	 * that case and we only call index_getnext_tid (TID-only), so
	 * xs_heapfetch is never dereferenced.
	 */
	rootRel = try_table_open(idxRel->rd_index->indrelid, AccessShareLock);
	if (rootRel == NULL)
	{
		index_close(idxRel, RowExclusiveLock);
		return;
	}

	ScanKeyInit(&skey,
				idxRel->rd_index->indnkeyatts,
				BTEqualStrategyNumber,
				F_INT4EQ,
				Int32GetDatum(partseq));

	scan = index_beginscan(rootRel, idxRel, SnapshotAny, NULL, 1, 0);
	index_rescan(scan, &skey, 1, NULL, 0);

	while (index_getnext_tid(scan, ForwardScanDirection) != NULL)
	{
		/*
		 * Mark this entry LP_DEAD on the next index_getnext_tid call (or on
		 * index_endscan).  _bt_check_unique skips LP_DEAD items, so future
		 * inserts won't see these retired entries as conflicts; they're
		 * physically reclaimed when the page is next modified or VACUUMed.
		 */
		scan->kill_prior_tuple = true;
	}

	index_endscan(scan);
	table_close(rootRel, AccessShareLock);
	index_close(idxRel, RowExclusiveLock);
}

/*
 * Clean all ProgreSQL spanning index entries that reference partRel.
 * Called after a partition's heap storage is gone (TRUNCATE, DROP, or
 * DETACH); any stale entries in spanning indexes on ancestor partitioned
 * roots are removed so they don't dangle to a now-invalid heap TID.
 *
 * Implementation: resolve each spanning index's partseq for this partition
 * and queue (indexOid, partseq) for pre-commit retirement (see
 * spanning_queue_retire / spanning_retire_entries).  Retirement marks the
 * matching entries LP_DEAD; _bt_check_unique skips LP_DEAD items
 * (nbtinsert.c, the !ItemIdIsDead test in the leaf scan loop), so future
 * uniqueness checks correctly ignore them.  VACUUM removes them physically.
 *
 * The marking is deferred to commit because an LP_DEAD page hint is not
 * transactional: doing it here would leave a live partition's keys retired
 * if the command's transaction later rolled back.  Filtering by
 * (key, partseq) via the index scan key is exact: no false positives,
 * no false negatives.
 *
 * drop_map: DROP/DETACH/NO INHERIT and a rewrite pass true, deleting the
 * relation's map row in each index cleaned here and no other; TRUNCATE passes
 * false, re-mapping it to a fresh partseq (below).
 *
 * parentRel: the parent being left (DETACH, NO INHERIT), whose ancestry is
 * walked instead of partRel's -- a concurrent DETACH has already marked that
 * link detach-pending, which partRel's own ancestor walk does not follow.
 * NULL otherwise.
 */
void
progresql_clean_spanning_indexes_for_partition(Relation partRel,
											   Relation parentRel,
											   bool drop_map)
{
	List	   *ancestors;
	ListCell   *lc;
	Oid			partOid = RelationGetRelid(partRel);

	if (parentRel != NULL)
		ancestors = lcons_oid(RelationGetRelid(parentRel),
							  progresql_spanning_ancestors(RelationGetRelid(parentRel)));
	else if (RelationCanBeSpanningLeaf(partRel))
		ancestors = progresql_spanning_ancestors(partOid);
	else
		return;

	foreach(lc, ancestors)
	{
		Oid			parentOid = lfirst_oid(lc);
		Relation	parentRel;
		List	   *indexoidlist;
		ListCell   *il;

		parentRel = table_open(parentOid, AccessShareLock);
		indexoidlist = RelationGetIndexList(parentRel);

		foreach(il, indexoidlist)
		{
			Oid				indexOid = lfirst_oid(il);
			Relation		idxRel;
			int32			partseq;

			if (!RelidIsSpanningIndex(indexOid))
				continue;
			idxRel = index_open(indexOid, RowExclusiveLock);

			/*
			 * Resolve this partition's index-local partseq while its map row
			 * still exists (drop_map removes it at the end of this pass).  If the
			 * partition was never mapped to this index there is nothing to
			 * clean.
			 */
			partseq = SpanningLookupPartseqByRelid(idxRel, partOid);
			if (partseq < 0)
			{
				index_close(idxRel, RowExclusiveLock);
				continue;
			}

			/*
			 * Queue the LP_DEAD marking for pre-commit rather than doing it
			 * inline: the marking is a non-transactional page hint and must
			 * not survive a rollback of this command (spanning_queue_retire).
			 */
			spanning_queue_retire(indexOid, partseq);

			/*
			 * Reap this (now-retired) partseq's deferred-drain queue row: its
			 * pending obligation is satisfied by the retirement above and the
			 * number is leaving (DROP/DETACH) or being superseded (TRUNCATE
			 * re-maps below).  A transactional catalog delete --- safe inline,
			 * unlike the LP_DEAD hint.
			 */
			RemoveSpanningDrainqForPartseq(indexOid, partseq);

			if (!drop_map)
			{
				/*
				 * TRUNCATE: the partition stays attached, but its heap is
				 * now a fresh relfilenode whose TIDs restart at (0,1).  The old
				 * spanning entries are retired above only by a non-durable
				 * LP_DEAD page hint; a crash that loses it would resurrect them,
				 * and because the partition kept its partseq they would still
				 * RESOLVE to the refilled partition and alias a reused TID --- a
				 * spurious unique violation or silently lost enforcement.
				 *
				 * Make TRUNCATE crash-safe by the same mechanism as DETACH:
				 * re-map the partition to a FRESH partseq.  Deleting the old
				 * (index, partition) map row is a WAL-logged, crash-durable
				 * catalog change, after which the old entries are unresolvable
				 * and safely skipped by _bt_check_unique (the LP_DEAD hint is
				 * then only a space optimisation).  The still-attached partition
				 * gets a new partseq from the no-reuse counter for future
				 * inserts.
				 */
				RemoveSpanningPartitionMapEntry(indexOid, partOid);
				CommandCounterIncrement();	/* make the delete visible below */
				(void) SpanningGetOrAllocPartseq(idxRel, partOid);
			}
			else
			{
				/*
				 * Drop only this index's map row.  The relation may also be
				 * mapped in indexes that are not being left: its own GLOBAL
				 * indexes (a rewrite or NO INHERIT must keep them), and, under
				 * multiple inheritance, those of a parent it stays under.
				 */
				RemoveSpanningPartitionMapEntry(indexOid, partOid);
			}

			index_close(idxRel, RowExclusiveLock);
		}

		list_free(indexoidlist);
		table_close(parentRel, AccessShareLock);
	}

	list_free(ancestors);
}

/*
 * spanning_remap_keyatts_to_leaf
 *
 * A spanning index records its user-key columns as attribute numbers of the
 * root the index lives on.  A leaf may order those columns differently -- a
 * declarative partition attached with a divergent layout, or (more commonly for
 * inheritance) a standalone table whose columns are in a different order that is
 * later ALTER ... INHERIT'd.  Before reading a leaf tuple with FormIndexDatum we
 * translate each user-key attnum from the root to this leaf by column name, into
 * idxInfo->ii_IndexAttrNumbers.  The trailing discriminator key is left as the
 * root's value -- it is overwritten with the partseq and never read from the
 * heap.  Spanning indexes never have expression keys, so every user-key attnum
 * is a plain (positive) column number.
 *
 * rootKeyAtts holds the index's original (root-relative) key attnums, captured
 * once before the per-leaf loop, so the translation is always root -> leaf.
 */
void
spanning_remap_keyatts_to_leaf(IndexInfo *idxInfo, const AttrNumber *rootKeyAtts,
							   List *rootPredicate, Oid rootOid, Oid leafOid)
{
	int			nkey = idxInfo->ii_NumIndexKeyAttrs;
	int			i;

	for (i = 0; i < nkey - 1; i++)
	{
		AttrNumber	ratt = rootKeyAtts[i];
		char	   *name;

		if (ratt <= 0)
			continue;			/* not expected for spanning user keys */
		name = get_attname(rootOid, ratt, false);
		idxInfo->ii_IndexAttrNumbers[i] = get_attnum(leafOid, name);
		pfree(name);
	}
	idxInfo->ii_IndexAttrNumbers[nkey - 1] = rootKeyAtts[nkey - 1];

	/*
	 * A partial index's predicate is root-relative too, and is evaluated
	 * against a *leaf* tuple, so its Vars need the same by-name translation --
	 * otherwise a leaf whose columns are ordered differently would test the
	 * wrong column.  Always re-derive from the caller's root-relative copy
	 * rather than from ii_Predicate: this runs once per leaf, and mapping an
	 * already-mapped predicate would compound the translation.
	 *
	 * map_partition_varattnos does the by-name Var mapping (index predicates
	 * are stored with varno 1).  Both relations are already lock-held by the
	 * caller, hence NoLock.
	 */
	if (rootPredicate != NIL)
	{
		if (rootOid == leafOid)
			idxInfo->ii_Predicate = rootPredicate;
		else
		{
			Relation	rootRel = relation_open(rootOid, NoLock);
			Relation	leafRel = relation_open(leafOid, NoLock);

			idxInfo->ii_Predicate = map_partition_varattnos(rootPredicate, 1,
														   leafRel, rootRel);
			relation_close(leafRel, NoLock);
			relation_close(rootRel, NoLock);
		}

		/* the cached ExprState was compiled against the pre-remap expression */
		idxInfo->ii_PredicateState = NULL;
	}
}

/* per-leaf state for spanning_backfill_callback */
typedef struct SpanningBackfillState
{
	Relation	idxRel;
	Relation	heapRel;
	IndexInfo  *idxInfo;
	int32		partseq;
} SpanningBackfillState;

/* table_index_build_scan callback for spanning_backfill_leaf */
static void
spanning_backfill_callback(Relation index, ItemPointer tid, Datum *values,
						   bool *isnull, bool tupleIsAlive, void *state)
{
	SpanningBackfillState *bstate = (SpanningBackfillState *) state;
	int			k;

	/* Trailing key column: this leaf's partseq. */
	k = bstate->idxInfo->ii_NumIndexKeyAttrs - 1;
	values[k] = Int32GetDatum(bstate->partseq);
	isnull[k] = false;

	/*
	 * UNIQUE_CHECK_YES so pre-existing cross-leaf duplicates are caught.  A
	 * tuple version that is not alive (recently dead, or deleted earlier in
	 * this transaction) is indexed for the snapshots that can still see it but
	 * must not be checked, as a stock build leaves such tuples out of its
	 * uniqueness pass.
	 */
	index_insert(bstate->idxRel, values, isnull, tid, bstate->heapRel,
				 tupleIsAlive ? UNIQUE_CHECK_YES : UNIQUE_CHECK_NO,
				 false, bstate->idxInfo);
}

/*
 * spanning_backfill_leaf
 *
 * Backfill one storage-bearing leaf's existing rows into a spanning index.
 * Shared by the ATTACH backfill, the CREATE-index-on-populated-root build, and
 * the post-rewrite rebuild that routes through the former: each walks a set of
 * leaves and, for every live tuple in each, inserts a
 * (user_columns..., partseq) key so cross-partition uniqueness sees the
 * pre-existing rows.
 *
 *   idxRel       the spanning index being populated (RowExclusiveLock held)
 *   idxInfo      its IndexInfo; ii_IndexAttrNumbers is remapped per leaf here
 *   rootKeyAtts  the key attnums relative to rootOid (the caller snapshots
 *                these before the first remap, since the remap mutates idxInfo)
 *   rootOid      the relation idxInfo's key attnums are expressed against
 *   leafOid      the leaf to scan
 *   heapRel      passed as index_insert's heapRelation -- the spanning root,
 *                NOT leafRel.  nbtinsert keys its heap-liveness skip
 *                (_bt_simpledel_pass / _bt_bottomupdel_pass, which cannot
 *                safely process TIDs spread across multiple partitions) on the
 *                index being spanning, and resolves the real heap from the
 *                stored partseq.
 *
 * The leaf is scanned the way a stock CREATE INDEX scans its heap, via
 * table_index_build_scan: under SnapshotAny, so every tuple version some
 * transaction may still see is indexed (recently-dead ones without a uniqueness
 * check), and with heap-only tuples indexed at their HOT chain's root TID.  An
 * ordinary MVCC scan got both wrong.  It indexed a HOT-updated row at the
 * heap-only tuple's own TID, which no index fetch can follow, so the row was
 * invisible to the uniqueness probe and a duplicate key was accepted; and it
 * saw only rows committed as of its snapshot.
 *
 * The leaf is locked in ShareLock and the lock is kept until end of
 * transaction, as stock index builds hold ShareLock on their heap.  A spanning
 * index's rows live in the leaves, not in the relation the index is defined on,
 * so the root's lock alone excludes no writer: a row inserted into a leaf while
 * the build ran was missing from the result (REINDEX), or was written by a
 * backend that could not yet see the new index (CREATE INDEX, ATTACH).
 *
 * The caller must have an active snapshot pushed (partseq allocation and the
 * uniqueness probe read catalogs).  Only relations with physical storage are
 * spanning leaves; intermediate parents the tree-walk returns (the declarative
 * root, sub-partitioned mid-level nodes, abstract inheritance parents) hold no
 * rows of their own and are skipped here.  If the scan meets a broken HOT chain
 * it sets idxInfo->ii_BrokenHotChain, exactly as for a stock build.
 */
static void
spanning_backfill_leaf(Relation idxRel, IndexInfo *idxInfo,
					   const AttrNumber *rootKeyAtts, List *rootPredicate,
					   Oid rootOid, Oid leafOid, Relation heapRel)
{
	Relation	leafRel;
	SpanningBackfillState bstate;

	leafRel = table_open(leafOid, ShareLock);

	if (leafRel->rd_rel->relkind != RELKIND_RELATION)
	{
		table_close(leafRel, NoLock);
		return;
	}

	/*
	 * This leaf's index-local partseq (get-or-allocate; stable across
	 * rebuilds): the trailing discriminator stored in each backfilled entry.
	 * For a freshly created, still-empty leaf this just allocates the partseq
	 * so later INSERTs resolve; the scan below is then a no-op.
	 */
	bstate.idxRel = idxRel;
	bstate.heapRel = heapRel;
	bstate.idxInfo = idxInfo;
	bstate.partseq = SpanningGetOrAllocPartseq(idxRel, leafOid);

	/*
	 * Read this leaf's columns by name (layout may differ from the root).  The
	 * build scan evaluates a partial index's predicate itself, so only rows the
	 * predicate accepts reach the callback.
	 */
	spanning_remap_keyatts_to_leaf(idxInfo, rootKeyAtts, rootPredicate,
								   rootOid, leafOid);

	table_index_build_scan(leafRel, idxRel, idxInfo, true, false,
						   spanning_backfill_callback, &bstate, NULL);

	/*
	 * Reset this leaf's cached relcache state.  Adding a spanning index changes
	 * every leaf's HOT-blocking attribute set (the spanning key columns become
	 * HOT-blocking via progresql_add_spanning_hotblocking_attrs), so a
	 * spanning-key UPDATE must be forced cold.  ALTER TABLE / CREATE INDEX
	 * invalidate the partitioned root but not its leaves, so a backend that
	 * cached a leaf's rd_hotblockingattr BEFORE this build would keep the stale
	 * (pre-spanning) set, treat a spanning-key UPDATE as HOT, drop the spanning
	 * entry, and silently break cross-partition uniqueness.  This also
	 * re-arms the executor maintenance hook for subsequent DML on the leaf.
	 */
	CacheInvalidateRelcacheByRelid(leafOid);

	/* keep ShareLock until commit; see above */
	table_close(leafRel, NoLock);
}

/*
 * progresql_backfill_spanning_indexes_for_attached_partition
 *
 * When a relation joins a hierarchy (ATTACH PARTITION, INHERIT, CREATE TABLE
 * ... PARTITION OF / INHERITS), give every storage-bearing leaf of its subtree
 * a partseq in each spanning index above it and enter its existing rows.
 * Called once pg_inherits has the new row, which the ancestor walk needs.
 */
void
progresql_backfill_spanning_indexes_for_attached_partition(Relation attachrel)
{
	List	   *leafoids;

	/*
	 * The attaching relation may be a single leaf (a declarative partition or an
	 * inheritance child) or the root of a subtree being grafted in at once; in
	 * every case the storage-bearing leaves of its own subtree are what must be
	 * registered (partseq) and backfilled into the ancestor spanning indexes.
	 */
	leafoids = find_all_inheritors(RelationGetRelid(attachrel), ShareLock, NULL);

	spanning_backfill_into_ancestors(attachrel, leafoids);

	list_free(leafoids);
}

/*
 * spanning_backfill_into_ancestors
 *
 * Insert entries for every relation in leafoids into each spanning index on an
 * ancestor of attachrel.
 *
 * The caller chooses the scope, and the two callers need different ones.  A join
 * (ATTACH / INHERIT) grafts in a whole subtree, none of which is registered yet,
 * so it passes the subtree.  A table rewrite relocated the tuples of exactly ONE
 * relation and must pass only that one: its descendants were not rewritten, their
 * entries still point at live TIDs, and re-inserting them is not a no-op -- the
 * backfill probes with UNIQUE_CHECK_YES, and because the descendant keeps its
 * partseq (get-or-allocate finds the existing map row) the probe meets the
 * identical entry it is about to write and raises a spurious "duplicate key"
 * on a key that is in fact unique.
 */
static void
spanning_backfill_into_ancestors(Relation attachrel, List *leafoids)
{
	List	   *ancestors;
	ListCell   *lc;

	/*
	 * Spanning roots above the attaching relation -- declarative partition roots
	 * and/or inheritance (INHERITS) parents, at any depth.
	 */
	ancestors = progresql_spanning_ancestors(RelationGetRelid(attachrel));

	foreach(lc, ancestors)
	{
		Oid			parentOid = lfirst_oid(lc);
		Relation	parentRel;
		List	   *indexoidlist;
		ListCell   *il;

		parentRel = table_open(parentOid, AccessShareLock);
		indexoidlist = RelationGetIndexList(parentRel);

		foreach(il, indexoidlist)
		{
			Oid			indexOid = lfirst_oid(il);
			Relation	idxRel;
			IndexInfo  *idxInfo;
			AttrNumber	rootKeyAtts[INDEX_MAX_KEYS];
			List	   *rootPredicate;
			ListCell   *ll;

			if (!RelidIsSpanningIndex(indexOid))
				continue;
			idxRel = index_open(indexOid, RowExclusiveLock);

			/*
			 * A spanning index describes rows in every relation it covers, so
			 * the index and all of them must share one persistence -- the
			 * invariant ATPrepChangePersistence keeps for SET LOGGED/UNLOGGED.
			 * Joining is the other way in: grafting a relation of the opposite
			 * persistence under this root reaches the same unsound state, where
			 * crash recovery truncates one side and leaves the other intact.
			 * The index's persistence is the root's.
			 */
			foreach(ll, leafoids)
			{
				Oid			leafOid = lfirst_oid(ll);
				Relation	leafRel = table_open(leafOid, NoLock);
				char		leafpersist = leafRel->rd_rel->relpersistence;
				char		*leafname = pstrdup(RelationGetRelationName(leafRel));

				table_close(leafRel, NoLock);

				if (leafpersist != parentRel->rd_rel->relpersistence)
					ereport(ERROR,
							(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							 errmsg("cannot add table \"%s\" to the hierarchy of \"%s\" because their persistence differs",
									leafname, RelationGetRelationName(parentRel)),
							 errdetail("Spanning (GLOBAL) index \"%s\" covers every table in the hierarchy, and it and they must have the same persistence.",
									   RelationGetRelationName(idxRel))));
				pfree(leafname);
			}

			idxInfo = BuildIndexInfo(idxRel);
			/* key attnums and predicate are root-relative; remapped per leaf */
			memcpy(rootKeyAtts, idxInfo->ii_IndexAttrNumbers,
				   idxInfo->ii_NumIndexKeyAttrs * sizeof(AttrNumber));
			rootPredicate = idxInfo->ii_Predicate;

			foreach(ll, leafoids)
			{
				Oid			leafOid = lfirst_oid(ll);

				/*
				 * spanning_backfill_leaf scans under the active snapshot, which
				 * DDL does not push automatically, so wrap each leaf.  (partseq
				 * allocation and key remap touch only catalogs, so running them
				 * under the snapshot too is harmless.)
				 */
				PushActiveSnapshot(GetTransactionSnapshot());
				spanning_backfill_leaf(idxRel, idxInfo, rootKeyAtts,
									   rootPredicate, parentOid, leafOid,
									   parentRel);
				PopActiveSnapshot();
			}

			index_close(idxRel, RowExclusiveLock);
		}

		list_free(indexoidlist);
		table_close(parentRel, AccessShareLock);
	}

	list_free(ancestors);
}

/*
 * progresql_rebuild_spanning_for_rewritten_partition
 *
 * A table rewrite (CLUSTER, VACUUM FULL, or an ALTER TABLE that rewrites the
 * heap) of a LEAF partition gives it a new relfilenode and relocates every live
 * tuple to a new TID.  The spanning (GLOBAL) index lives on the partitioned
 * ROOT, not as a local index of the leaf, so the rewrite's reindex_relation
 * (which only rebuilds the leaf's own indexes) leaves the spanning index full of
 * entries pointing at the freed old storage -- stale TIDs that alias dead/other
 * rows AND the relocated tuples missing entirely.  Either way cross-partition
 * uniqueness is silently broken.
 *
 * Rebuild the leaf's spanning entries with the same crash-safe re-map mechanism
 * TRUNCATE/DETACH use: drop the leaf's (now-stale) partseq map rows so its old
 * entries become unresolvable (and are skipped by _bt_check_unique), then
 * backfill fresh entries for the relocated tuples under a freshly-allocated
 * partseq.  No-op for non-partition relations and for partitions with no
 * spanning ancestor.  Called from finish_heap_swap after the swap+reindex.
 */
void
progresql_rebuild_spanning_for_rewritten_partition(Oid relid)
{
	Relation	rel;

	/* The rewrite holds AccessExclusiveLock on relid already. */
	rel = try_table_open(relid, AccessShareLock);
	if (rel == NULL)
		return;

	/* A storage-bearing leaf: a declarative partition or inheritance child. */
	if (rel->rd_rel->relkind == RELKIND_RELATION &&
		RelationCanBeSpanningLeaf(rel))
	{
		/*
		 * Retire this leaf's entries, so they do not accumulate across
		 * rewrites.  Retirement is applied at pre-commit, and the backfill
		 * below allocates a fresh partseq because the map was dropped, so it
		 * can never reach the new entries.
		 */
		progresql_clean_spanning_indexes_for_partition(rel, NULL, true);
		CommandCounterIncrement();	/* make the map delete visible to the backfill */

		/*
		 * Only this relation was rewritten, so only its entries are re-entered;
		 * its descendants keep their partseq and their entries.
		 */
		spanning_backfill_into_ancestors(rel,
										 list_make1_oid(RelationGetRelid(rel)));
	}

	table_close(rel, AccessShareLock);
}

/*
 * BuildSpanningIndexFromPartitions
 *
 * After creating a ProgreSQL spanning index on a partitioned root, populate
 * it with entries for all existing tuples in all leaf child partitions.
 * Without this step the spanning index is empty after ALTER TABLE ADD
 * CONSTRAINT on a non-empty table, so cross-partition uniqueness checks
 * miss pre-existing rows.
 *
 * Each leaf is scanned as a stock index build scans its heap and is left
 * ShareLocked until commit (see spanning_backfill_leaf); UNIQUE_CHECK_YES on
 * the live tuples catches pre-existing duplicates.
 *
 * isreindex is false when the index is new.  Then, as index_build does, a
 * broken HOT chain marks the index indcheckxmin so that transactions older than
 * the build do not use it.  A REINDEX leaves that decision to its caller, so
 * the broken-HOT-chain result is also returned.
 */
bool
BuildSpanningIndexFromPartitions(Relation rel, Oid indexRelationId,
								 bool isreindex)
{
	Relation	idxRel;
	IndexInfo  *idxInfo;
	AttrNumber	rootKeyAtts[INDEX_MAX_KEYS];
	List	   *rootPredicate;
	List	   *leafoids;
	ListCell   *lc;
	Snapshot	snapshot;
	bool		brokenHotChain;

	idxRel = index_open(indexRelationId, RowExclusiveLock);
	idxInfo = BuildIndexInfo(idxRel);
	idxInfo->ii_BrokenHotChain = false;
	/* key attnums and predicate are root-relative; remapped per leaf by name */
	memcpy(rootKeyAtts, idxInfo->ii_IndexAttrNumbers,
		   idxInfo->ii_NumIndexKeyAttrs * sizeof(AttrNumber));
	rootPredicate = idxInfo->ii_Predicate;

	/*
	 * Enumerate every storage-bearing leaf beneath this root, at any depth,
	 * whether the tree is built from declarative partitions, table inheritance
	 * (INHERITS), or a mix of both.  find_all_inheritors walks pg_inherits
	 * recursively and returns the root plus all descendants; spanning_backfill_leaf
	 * skips the non-storage parents among them (only leaves actually hold rows).
	 * Lock them in ShareLock straight away rather than upgrading later.
	 */
	leafoids = find_all_inheritors(RelationGetRelid(rel), ShareLock, NULL);

	/*
	 * Push the transaction snapshot as active so that the catalog lookups and
	 * the btree uniqueness check path can satisfy the snapshot active_count
	 * assertions.  DDL commands do not push a snapshot automatically, so we must
	 * do it explicitly here.
	 */
	snapshot = GetTransactionSnapshot();
	PushActiveSnapshot(snapshot);

	foreach(lc, leafoids)
	{
		Oid			partOid = lfirst_oid(lc);

		spanning_backfill_leaf(idxRel, idxInfo, rootKeyAtts, rootPredicate,
							   RelationGetRelid(rel), partOid, rel);
	}

	list_free(leafoids);

	PopActiveSnapshot();

	brokenHotChain = idxInfo->ii_BrokenHotChain;

	if (brokenHotChain && !isreindex)
	{
		Relation	pg_index;
		HeapTuple	indexTuple;
		Form_pg_index indexForm;

		pg_index = table_open(IndexRelationId, RowExclusiveLock);
		indexTuple = SearchSysCacheCopy1(INDEXRELID,
										 ObjectIdGetDatum(indexRelationId));
		if (!HeapTupleIsValid(indexTuple))
			elog(ERROR, "cache lookup failed for index %u", indexRelationId);
		indexForm = (Form_pg_index) GETSTRUCT(indexTuple);
		if (!indexForm->indcheckxmin)
		{
			indexForm->indcheckxmin = true;
			CatalogTupleUpdate(pg_index, &indexTuple->t_self, indexTuple);
		}
		heap_freetuple(indexTuple);
		table_close(pg_index, RowExclusiveLock);
	}

	index_close(idxRel, RowExclusiveLock);

	return brokenHotChain;
}

/*
 * progresql_check_spanning_persistence
 *
 * A spanning (GLOBAL) index describes rows in every relation of its hierarchy,
 * not only the relation it lives on, so the index and everything it covers must
 * share one persistence.  Stock keeps the analogous invariant for foreign keys
 * (a permanent table may not reference an unlogged one) and gets the index case
 * for free, because an ordinary index only ever describes its own table and
 * changes persistence with it.
 *
 * SET LOGGED / UNLOGGED does not recurse through an inheritance hierarchy, so
 * changing one member leaves the index and the rows it covers disagreeing, and
 * the result is unsound in whichever direction the mismatch runs:
 *
 *   unlogged index over logged leaves -- crash recovery truncates the index
 *   while every leaf keeps its rows.  The index comes back EMPTY with its
 *   partseq map and spanning marker intact, so nothing looks wrong, and
 *   cross-partition uniqueness is silently unenforced.
 *
 *   logged index over unlogged leaves -- recovery truncates the leaf and the
 *   index keeps entries for rows that no longer exist, so a key that is gone
 *   still collides.
 *
 * A declarative root cannot reach either state: stock already refuses to make a
 * partitioned table unlogged.  This is the inheritance counterpart.
 *
 * Refuse the change.  A hierarchy really does need one persistence throughout,
 * which means dropping the spanning index, changing every member, and
 * recreating it.
 */
void
progresql_check_spanning_persistence(Relation rel)
{
	Oid			relid = RelationGetRelid(rel);
	List	   *roots;

	/*
	 * A leaf beneath a spanning root: only this relation would move, so its
	 * rows would end up described by an index of a different persistence.
	 */
	roots = progresql_spanning_roots(relid);
	if (roots != NIL)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("cannot change logged status of table \"%s\" because a spanning (GLOBAL) index on \"%s\" covers it",
						RelationGetRelationName(rel),
						get_rel_name(linitial_oid(roots))),
				 errdetail("A spanning index and every table it covers must have the same persistence."),
				 errhint("Drop the spanning index, change every table in the hierarchy, then recreate the index."),
				 errtable(rel)));

	/*
	 * The root carrying the index: the index moves with it, so every other
	 * relation in the hierarchy would be left behind.  A hierarchy of one is
	 * fine -- index and table move together and nothing else is covered.
	 */
	if (RelationHasSpanningIndex(rel))
	{
		List	   *members = find_all_inheritors(relid, AccessShareLock, NULL);
		bool		coversOthers = list_length(members) > 1;

		list_free(members);

		if (coversOthers)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("cannot change logged status of table \"%s\" because its spanning (GLOBAL) index covers other tables",
							RelationGetRelationName(rel)),
					 errdetail("A spanning index and every table it covers must have the same persistence."),
					 errhint("Drop the spanning index, change every table in the hierarchy, then recreate the index."),
					 errtable(rel)));
	}
}

/*
 * progresql_remove_referenced_fks_from_child
 *
 * The counterpart of progresql_clone_referenced_fks_to_child: undo, on the way
 * out, what joining a spanning tree did on the way in.
 *
 * A child that joins acquires the referenced-side clone of every foreign key
 * targeting a spanning ancestor.  Nothing removed them when it left, so
 * ALTER TABLE ... NO INHERIT left the departing child still referenced by every
 * such clone.  The child then could not be dropped: DROP TABLE reported the
 * clone's PARENT constraint as dependent (a clone is an internal dependency of
 * its parent, so the dependency walker names the owner), and CASCADE therefore
 * dropped that parent along with every one of its clones on other tables --
 * silently removing referential integrity from tables unrelated to the one being
 * dropped.  A child could not leave the way a declarative partition can DETACH.
 *
 * This mirrors what DetachPartitionFinalize does for a partition: un-parent each
 * clone, drop the internal dependency that makes it undroppable on its own, then
 * delete it.
 *
 * NB: it deliberately does NOT use GetParentedForeignKeyRefs().  That helper
 * early-returns NIL for a relation with no indexes of its own -- a sound
 * assumption for declarative partitioning, where the parent's index is cloned to
 * every partition, and false for a spanning tree, where the index lives on the
 * ROOT and a leaf commonly has no local index at all.  Reusing it here would
 * have found nothing and silently left the clones in place.
 */
void
progresql_remove_referenced_fks_from_child(Relation childRel)
{
	Relation	pg_constraint;
	SysScanDesc scan;
	ScanKeyData key[2];
	HeapTuple	tuple;
	List	   *clones = NIL;
	ListCell   *cell;

	ScanKeyInit(&key[0], Anum_pg_constraint_confrelid, BTEqualStrategyNumber,
				F_OIDEQ, ObjectIdGetDatum(RelationGetRelid(childRel)));
	ScanKeyInit(&key[1], Anum_pg_constraint_contype, BTEqualStrategyNumber,
				F_CHAREQ, CharGetDatum(CONSTRAINT_FOREIGN));

	pg_constraint = table_open(ConstraintRelationId, AccessShareLock);
	/* seqscan, as GetParentedForeignKeyRefs also notes: no usable index here */
	scan = systable_beginscan(pg_constraint, InvalidOid, true, NULL, 2, key);
	while ((tuple = systable_getnext(scan)) != NULL)
	{
		Form_pg_constraint conform = (Form_pg_constraint) GETSTRUCT(tuple);

		/* only clones -- a standalone FK aimed at this child is the user's own */
		if (!OidIsValid(conform->conparentid))
			continue;

		clones = lappend_oid(clones, conform->oid);
	}
	systable_endscan(scan);
	table_close(pg_constraint, AccessShareLock);

	foreach(cell, clones)
	{
		Oid				constrOid = lfirst_oid(cell);
		ObjectAddress	constraint;

		ConstraintSetParentConstraint(constrOid, InvalidOid, InvalidOid);
		deleteDependencyRecordsForClass(ConstraintRelationId, constrOid,
										ConstraintRelationId,
										DEPENDENCY_INTERNAL);
		CommandCounterIncrement();

		ObjectAddressSet(constraint, ConstraintRelationId, constrOid);
		performDeletion(&constraint, DROP_RESTRICT, 0);
	}

	list_free(clones);
}
