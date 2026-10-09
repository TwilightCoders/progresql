# Spanning cleanup — shrinking the fork's footprint

A pass over the fork's own diff (`git diff ac3b97db380a..HEAD`, the merge-base with
upstream `REL_18_STABLE`) for cleaner ways to do what it already does. Behaviour is
unchanged unless an item says otherwise. Each phase landed on a green seven-suite
gate.

**Status: done.** Changed lines in stock files went from 4,148 (0.2.10) to 1,853,
across 51 stock files instead of 54; the logic moved into fork-owned files (3,280
to 4,076 lines), and the whole footprint shrank by about 1,500 lines.  The pass
also found four defects, listed below with their fixes.

## Phase 1 — comments, cruft, test redundancy (no code behaviour)

- Untrack the generated `src/include/catalog/pg_index_d.h`.
- `postgresql.conf.sample`: `#spanning_defer_vacuum = off` (the default).
- Comments that state history, tracker tags (`#38`, `E7`, `C1-D`, `P0-5`, …) or a
  superseded design (`tableoid` / `child_relid` discriminator → `partseq`) are
  rewritten as current truth: `pg_index.h`, `rel.h`, `execnodes.h`, `plancat.c`,
  `nbtinsert.c`, `nodeModifyTable.c`, `spanning.h`, `spanning_exec.c`,
  `spanning_relcache.c`, `pg_index_partition.{c,h}`, `pg_spanning_drainq.{c,h}`,
  `pg_spanning_seq.{c,h}`, `catversion.h`, the regress / TAP headers.
- `SpanningDrainqListDirty`'s comment claims a lock and an add-only invariant that
  are both false.
- Tests: drop three single-line `REINDEX INDEX CONCURRENTLY` refusals that the
  dedicated section covers, the duplicate sub-partition refusal in
  `progresql_global.sql`, and an assertion that cannot fail.
- Subscription TAP files `031`–`033_spanning*` collide with stock numbers; renumber.

## Phase 2 — move logic out of stock files

- `vacuumlazy.c`: the drain, the reap, the eager per-leaf pass and the SQL entry
  point (~790 lines) touch no `LVRelState` internals; move them to
  `access/spanning/spanning_vacuum.c`, with `spanning_defer_vacuum`. Restores
  `lazy_vacuum`'s header comment to its function.
- `nbtinsert.c` `_bt_check_unique`: the spanning lookup/lock/fetch for the candidate
  and for the self-check becomes one owned helper, so the stock chain returns to its
  original indentation (~-280 stock lines). The key width is truncated once, and the
  partition-retry path folds into the stock xwait block.
- `execReplication.c`: the identical INSERT/UPDATE conflict reports move into
  `spanning_exec.c`.
- `index.c` `index_drop`: one `RemoveSpanningIndexCatalogs()` call.
- `pg_upgrade/info.c`: leave the stock query lines untouched; append the spanning
  branch separately.

## Phase 3 — dedup inside fork-owned code

- DDL incisions: `RemoveInheritance` does the departure cleanup for DETACH and
  NO INHERIT alike (two detach call sites go); `index_is_spanning` duplicates
  `RelidIsSpanningIndex`; `addFkRecurseReferenced`'s inheritance branch repeats the
  partition loop body; one helper returns the ancestors that carry a spanning
  index, replacing six open-and-filter walks; `index_build`'s relkind test is
  covered by the spanning test; dead includes and the `progresql_bypass` alias in
  `indexcmds.c`; `parsenodes.h` fields sit beside their related flags.
- Probe `RelidIsSpanningIndex()` before `index_open` in every ancestor-index walk, so
  non-spanning indexes are never opened or locked.
- `progresql_rel_has_spanning_ancestor` duplicates
  `progresql_leaf_has_spanning_ancestor`.
- Eager per-leaf vacuum is a one-slot drain; `bt_spanning_bulkdelete` and its
  `BTVacState` fields go.
- `BuildIndexValueDescription`: the stock `pg_get_indexdef_columns` already omits the
  discriminator; the hand-rolled loop goes.
- Shared helpers: read-and-resolve a tuple's partseq; capture a root's key
  attributes for `spanning_remap_keyatts_to_leaf`; the two insert loops in
  `spanning_exec.c`; the catalog scan-and-delete bodies; the drain's sort/dedup
  (`list_sort` + `list_deduplicate_oid`).

## Defects found during the pass

Each is reproduced on 0.2.10 and fixed with a regression test.

1. **`VACUUM` of an inheritance root that holds its own rows deletes children's
   entries.** The root's own spanning index is in its index list, so stock
   `lazy_vacuum_all_indexes` bulk-deletes it with a TID-only callback; a child's
   live entry whose heap TID equals one of the root's dead TIDs is removed, and a
   duplicate of that key is then accepted.
2. **`CREATE TABLE ... PARTITION OF` clones each referenced-side foreign key
   twice** (two constraints, four action triggers): stock `CloneForeignKeyConstraints`
   already clones from the parent, and the fork's inheritance clone runs again for
   declarative partitions.
3. **`TRUNCATE` of an inheritance child does not re-map its partseq.** The call is
   gated on `relispartition`, the declarative-only proxy. The child's stale entries
   then point past its new end of file: the next insert in the tree fails with
   `could not read blocks 0..0`, and refilling the child reports false duplicates.
4. **`DETACH ... CONCURRENTLY` left the partition's entries unretired.** The ancestor
   walk skips detach-pending links, so the final step found no spanning index.
   Uniqueness was unaffected; the entries were dead weight until a rebuild.

## Not taken here (behaviour or catalog changes)

- Dropping the write-only `pg_spanning_drainq.sdq_ndead` / `sdq_enqueue_xid`
  columns: needs a catalog-version bump.
- Merging the crash-recovery and logical-replication TAP pairs (`049`/`050`,
  `036`/`037`): each pair runs separate clusters for the declarative and
  inheritance cases; folding them saves a cluster cycle but couples the cases.
