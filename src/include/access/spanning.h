/*-------------------------------------------------------------------------
 *
 * spanning.h
 *	  ProgreSQL: public entry points for cross-partition ("spanning")
 *	  unique-index maintenance.  Implementation in src/backend/access/spanning/.
 *
 * Portions Copyright (c) 1996-2025, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * src/include/access/spanning.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef SPANNING_H
#define SPANNING_H

#include "access/itup.h"
#include "access/tidstore.h"
#include "nodes/execnodes.h"
#include "nodes/parsenodes.h"
#include "replication/conflict.h"
#include "storage/buf.h"
#include "storage/itemptr.h"
#include "storage/lock.h"
#include "utils/relcache.h"
#include "utils/snapshot.h"

/*
 * ProgreSQL fork release version -- the X.Y.Z that follows the PostgreSQL base
 * in the release tag (v18.3-X.Y.Z), independent of the PostgreSQL base version
 * itself (server_version reports that as plain "18.3").  Exposed to SQL via the
 * built-in progresql_version() -- the supported hook for client tooling (e.g.
 * an ORM adapter) to detect the fork and version-gate features.
 *
 * This is the one in-tree source of truth for the fork version; bump it in
 * lockstep with the release tag (it is part of cutting a release, alongside the
 * CHANGELOG/tag/formula/image), and the progresql_global regress test pins it so
 * a change is always visible in the diff.
 */
#define PROGRESQL_VERSION_STR "0.2.12"

extern void ExecInsertSpanningIndexTuples(TupleTableSlot *slot,
										  ItemPointer tupleid,
										  Relation partition,
										  EState *estate);

extern void ExecInsertSpanningIndexTuplesApply(ResultRelInfo *resultRelInfo,
											   TupleTableSlot *slot,
											   EState *estate,
											   ConflictType type,
											   TupleTableSlot *searchslot);
extern void ProgresqlReleasePartitionCache(EState *estate);

/*
 * spanning_lock.c — the cross-partition "value lock".
 *
 * Stock btree enforces uniqueness under concurrency by holding the write lock
 * on the leaf page the key belongs to: any other inserter of the same key must
 * take the same page lock, so the check-and-insert is serialized.  A spanning
 * index breaks that invariant -- the same USER key inserted into two different
 * partitions forms two different full keys (userkey, partseq_a) and
 * (userkey, partseq_b) that can sit on different btree pages -- so the page
 * lock no longer serializes them.  SpanningLockUserKey restores the invariant
 * by taking a short-duration heavyweight lock keyed on (index, hash(userkey))
 * around the check-and-insert; SpanningUnlockUserKey releases it once the new
 * entry is physically in the tree (whereupon it serves as the SnapshotDirty
 * conflict marker for the next inserter, exactly as in stock btree).
 */
extern void SpanningLockUserKey(Relation indexRel, IndexTuple itup,
								LOCKTAG *locktag);
extern void SpanningUnlockUserKey(const LOCKTAG *locktag);
extern bool SpanningIndexFetchTupleCheck(Relation indexRel, IndexTuple itup,
										 ItemPointer tid, Snapshot snapshot,
										 bool *all_dead, Oid *retryRelid);

/* spanning_ddl.c — partition-lifecycle maintenance (ATTACH/DETACH/DROP/TRUNCATE) */
extern void progresql_clean_spanning_indexes_for_partition(Relation partRel,
														   Relation parentRel,
														   bool drop_map);
extern void progresql_backfill_spanning_indexes_for_attached_partition(Relation attachrel);
extern void progresql_rebuild_spanning_for_rewritten_partition(Oid relid);
extern bool BuildSpanningIndexFromPartitions(Relation rel, Oid indexRelationId,
											 bool isreindex);
/* true if the given index OID is a spanning (GLOBAL) index -- cheap syscache probe */
extern bool RelidIsSpanningIndex(Oid indexOid);
extern void RemoveSpanningIndexCatalogs(Oid indexOid);
extern void progresql_check_spanning_persistence(Relation rel);
extern void progresql_remove_referenced_fks_from_child(Relation childRel);
extern void SpanningCheckIndexStmt(Relation rel, IndexStmt *stmt,
								   bool exclusion, bool concurrent);
extern void SpanningAddPartseqColumn(IndexInfo *indexInfo, Oid **collationIds,
									 Oid **opclassIds, int16 **coloptions,
									 Datum **opclassOptions,
									 List **indexColNames);
extern const struct FormData_pg_attribute *SpanningPartseqAttribute(void);
/*
 * Remap a spanning index's root-relative user-key attnums -- and, for a partial
 * index, its root-relative predicate -- to a leaf, by column name.
 */
extern void spanning_remap_keyatts_to_leaf(IndexInfo *idxInfo,
										   const AttrNumber *rootKeyAtts,
										   List *rootPredicate,
										   Oid rootOid, Oid leafOid);


/* spanning_vacuum.c — leaf VACUUM and the coalesced drain */
extern PGDLLIMPORT bool spanning_defer_vacuum;
extern bool progresql_vacuum_omit_spanning_indexes(Relation rel,
												   Relation *indrels,
												   int *nindexes);
extern void progresql_vacuum_spanning_indexes(Relation rel, TidStore *dead_items,
											  BufferAccessStrategy bstrategy);
extern void progresql_enqueue_spanning_drain(Relation rel, int64 ndead);
extern void SpanningRequestPendingDrains(void);
extern int64 progresql_drain_spanning_index(Oid spanningIndexOid);

/* spanning_relcache.c — leaf->root resolution + HOT-blocking attrs */
extern List *progresql_spanning_ancestors(Oid relid);
extern List *progresql_spanning_roots(Oid relid);
extern void progresql_add_spanning_hotblocking_attrs(Relation relation,
													 Bitmapset **hotblockingattrs);
extern bool progresql_leaf_has_spanning_ancestor(Relation relation);
extern bool RelationHasSpanningAncestor(Relation relation);
/* true if relation has a spanning (GLOBAL) index of its own (FK referenced-side) */
extern bool RelationHasSpanningIndex(Relation relation);
extern Oid	RelationGetSpanningIndex(Relation relation);

/*
 * RelationCanBeSpanningLeaf
 *		Could this relation hold rows covered by a spanning (GLOBAL) index on
 *		some ancestor?
 *
 * THE RULE, and the reason this is a function rather than an open-coded test:
 * a spanning leaf is a declarative partition OR an inheritance child.  Never
 * assume the former stands for both.  `relispartition` and
 * `relkind == RELKIND_PARTITIONED_TABLE` are true only under declarative
 * partitioning, and a spanning index's root is equally often an ordinary
 * INHERITS parent -- so either one used as a proxy for "is this under a
 * spanning root" silently excludes every inheritance tree.  Call this, or key
 * on the spanning marker itself (RelationIsSpanning / IndexFormIsSpanning /
 * RelidIsSpanningIndex).
 *
 * The same asymmetry shows up a second way: every partition operation with a
 * spanning effect (ATTACH, DETACH) has an inheritance counterpart (INHERIT,
 * NO INHERIT) that needs the same effect.  When adding any spanning behaviour,
 * ask what the inheritance case does -- and what the *undo* does.
 *
 * Note this asks only whether the relation participates in a hierarchy.  A
 * caller that also needs the leaf to have storage of its own must check
 * relkind == RELKIND_RELATION separately -- an inheritance root has storage, a
 * declarative root does not.
 */
extern bool RelationCanBeSpanningLeaf(Relation relation);

#endif							/* SPANNING_H */
