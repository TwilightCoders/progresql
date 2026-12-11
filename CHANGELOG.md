# Changelog — ProgreSQL spanning indexes

Changes ProgreSQL adds on top of stock PostgreSQL (`REL_18_STABLE`). Vanilla
PostgreSQL behavior is unchanged unless a table opts in with the `GLOBAL` keyword.
Newest first.

## 2026-12-10 (v18.3-0.2.15)

### Fixed
- **`VACUUM` hid a table's `GLOBAL` index from `pg_dump` when it was the
  table's only kind of index.**  Its first `VACUUM` or autovacuum cleared
  `pg_class.relhasindex`, and `pg_dump` reads indexes only for tables with it
  set, so every later dump silently left out the `GLOBAL` key: a restore had no
  cross-leaf uniqueness, and failed only when a foreign key referenced it.  The
  planner skipped the table's indexes too.  Typical victim: an inheritance root
  whose only index is its `GLOBAL` primary key.  `VACUUM` now keeps the flag.
  To find tables an earlier release already cleared:
  `SELECT indrelid::regclass, indexrelid::regclass FROM pg_index i JOIN pg_class c ON c.oid = i.indrelid WHERE i.indnuniqatts > 0 AND NOT c.relhasindex;`
  `REINDEX INDEX` on each listed index sets it again.  Check that dumps taken
  from such a table list its `GLOBAL` index (`pg_restore -l`).

## 2026-12-10 (v18.3-0.2.14)

### Fixed
- **A parallel `pg_restore` could build a `GLOBAL` index before its child
  tables' rows were loaded.**  The index, and any foreign key referencing it,
  waited only for the root's own data, so with `-j` the build could start while
  a child or partition was still loading: the restore failed with `deadlock
  detected`, or with `cannot truncate a table referenced in a foreign key
  constraint` when a later child load began.  `pg_dump` now makes a `GLOBAL`
  index wait for the data of every table it covers.  Dumps taken with an
  earlier `pg_dump` keep the old ordering: restore them with `-j 1`, or one
  section at a time (`--section=pre-data`, then `data`, then `post-data`), or
  dump again with 0.2.14's `pg_dump`.

## 2026-12-04 (v18.3-0.2.13)

### Fixed
- **A savepoint rollback after a `GLOBAL` leaf was dropped, detached or
  truncated in the same transaction could crash the backend** (SIGBUS or
  SIGSEGV in `spanning_retire_subxact_cb`), and the postmaster then restarted
  every connection.  The second rolled-back savepoint, or the final `ROLLBACK`,
  read a list freed by the first.  A `GLOBAL` leaf dropped inside a released
  savepoint is now also retired at commit when a later savepoint rolls back;
  before, its entries stayed live until `VACUUM` reclaimed them.

## 2026-11-20 (v18.3-0.2.12)

### Fixed
- **`VACUUM FULL`, `CLUSTER` or a rewriting `ALTER TABLE` on an inheritance
  child that carries its own `GLOBAL` index unmapped it from that index.**
  Inserts then failed with `spanning index ... has no partseq for relation`.
  `ALTER TABLE ... NO INHERIT` lost the same mapping, so a duplicate was
  accepted, and under multiple inheritance it dropped the table from the other
  parent's index.  A table now leaves only the indexes it is leaving.
  Repair data written by 0.2.11 with `REINDEX INDEX` on each affected index.
- **Parallel `VACUUM` of a table that owns a `GLOBAL` index matched the wrong
  indexes to its workers** (0.2.11).  It failed with `unexpected parallel
  vacuum index status` or `multiple active vacuums for index`, and when it
  completed it could leave a local index pointing at reused heap slots and
  delete other tables' entries from the `GLOBAL` index.  Workers now see the
  same indexes as the leader and error if they ever differ, and a `GLOBAL`
  index refuses a bulk delete by heap TID.  Autovacuum, which never runs in
  parallel, was not affected.  Repair data written by 0.2.11 with
  `REINDEX TABLE` on each table that owns a `GLOBAL` index and was vacuumed
  manually with parallel workers.

### Changed
- **Release builds name the fork release in `version()`:** `PostgreSQL 18.3
  (ProgreSQL 0.2.12) on ...`.  The Homebrew formula and the Docker image now
  configure with `--with-extra-version`, so a tool can read the release from the
  version string and refuse a build older than the data it would open.
- **`src/tools/progresql/release_gate.sh`** runs the seven suites and fails a
  release whose catalog files changed since the last tag without a
  `CATALOG_VERSION_NO` bump, ignoring comment- and prototype-only edits.

### Documentation
- The catalog version cannot tell 0.1.0 from 0.2.x data: 0.2.0 added functions
  without a bump.  Never start an older binary on newer data; check
  `SELECT progresql_version()`.

## 2026-10-22 (v18.3-0.2.11)

### Fixed
- **`VACUUM` of an inheritance root that holds rows of its own could delete
  other tables' index entries.** The root's own spanning index was vacuumed the
  stock way, by heap TID alone, and a child's live row that happened to share a
  heap TID with one of the root's dead rows lost its entry; a duplicate of that
  key was then accepted.  Spanning indexes are now always vacuumed by partseq.
- **`TRUNCATE` of an inheritance child broke the hierarchy's index.** The child
  kept its partseq, so its old entries still resolved to the emptied heap: the
  next insert anywhere in the tree failed with `could not read blocks 0..0`, and
  refilling the child reported false duplicates.  It now takes a fresh partseq,
  as a declarative partition already did.
- **`CREATE TABLE ... PARTITION OF` cloned each foreign key that references the
  spanning key twice**, giving the new partition two copies of the constraint and
  its action triggers.
- **`DETACH PARTITION ... CONCURRENTLY` left the partition's index entries
  behind.** Its final step could not find the spanning indexes once the link was
  marked detach-pending, so the entries were never retired and its queued
  vacuum work never cleared.  Uniqueness was unaffected; the index carried dead
  weight until rebuilt.
- **This fork's `pg_dump` failed against a stock PostgreSQL 18 server**, which
  lacks `pg_index.indnuniqatts`.  It now checks for the column.

## 2026-10-08 (v18.3-0.2.10)

### Fixed
- **`CONCURRENTLY` no longer destroys a spanning index.** The concurrent index
  paths build a replacement by scanning the index's own relation, and a `GLOBAL`
  index's rows are not there — they are in the leaves. `REINDEX INDEX
  CONCURRENTLY` was already refused for that reason, but the guard sat only on
  that one entry point:

  - **`REINDEX TABLE` / `SCHEMA` / `DATABASE CONCURRENTLY` reported success and
    silently de-globalised the index.** On a table-inheritance root the
    replacement was written to `pg_index` without the spanning marker, so a
    `GLOBAL` index became an ordinary unique index on `(key, tableoid)` — empty,
    marked `indisvalid`, with its whole `pg_index_partition` map deleted.
    Cross-child uniqueness was gone permanently, and no check could see it:
    once the marker is absent `amcheck` verifies the ordinary way, against the
    root's own (empty) heap, and passes. A routine `REINDEX SCHEMA CONCURRENTLY`
    was enough to trigger it. These forms now skip a spanning index with a
    warning, as stock already does for an exclusion constraint, so one spanning
    index cannot abort a whole sweep; the table's other indexes are still
    rebuilt.
  - **`CREATE INDEX CONCURRENTLY ... GLOBAL` failed with a bare storage error.**
    `CONCURRENTLY` defers the build, so the population step ran against an index
    whose relation file had not been initialised: `could not read blocks 0..0 in
    file ...`. Stock refuses `CONCURRENTLY` on a partitioned table, which covers
    a declarative root, but an inheritance root is an ordinary table and reached
    the build. Now refused with `cannot create a spanning (GLOBAL) index
    concurrently`.

  A declarative root was never affected: stock's own refusals cover it. Both
  defects were the inheritance half of a rule applied only to partitioning.

- **`VACUUM FULL`, `CLUSTER` and a rewriting `ALTER TABLE` now work on a tree
  deeper than one level.** Each failed outright with `duplicate key value
  violates unique constraint` on a key that was in fact unique — the first row
  of the rewritten relation's *child*. The rewrite retired the entries of the one
  relation it rewrote, then re-inserted that relation's whole subtree. A
  descendant was not rewritten, keeps its `partseq`, and still has its entries,
  so the re-insertion met the identical entry it was about to write. Present
  since the rewrite rebuild was introduced in June; it failed loudly, so nothing
  was ever corrupted, but offline compaction of a multi-level inheritance tree
  was impossible. The rewrite now re-inserts only the relation it rewrote; the
  `ATTACH`/`INHERIT` path still takes the whole subtree, which is correct there.

- **A spanning index can no longer be separated from its rows' persistence.** A
  `GLOBAL` index describes rows in every table of its hierarchy, so it and all of
  them must be logged or unlogged together. Stock never states that invariant
  because an ordinary index describes only its own table and changes persistence
  with it; `SET LOGGED` / `UNLOGGED` does not recurse through inheritance, so
  changing one member left the two disagreeing. An unlogged index over logged
  leaves is truncated by crash recovery while the leaves keep every row — the
  index comes back **empty**, with its `pg_index_partition` map and spanning
  marker intact and `indisvalid` set, so nothing looks wrong and cross-table
  uniqueness is silently unenforced. A logged index over unlogged leaves keeps
  entries for rows recovery discarded, so a key that no longer exists still
  collides.

  Both ways in are now refused: `SET LOGGED`/`UNLOGGED` on a table a spanning
  index covers (or on the root carrying one, when it covers others), and joining
  a table of the opposite persistence via `INHERIT` or `CREATE TABLE ...
  INHERITS`. A hierarchy of one still changes freely — index and table move
  together — and a plain inheritance tree with no `GLOBAL` index still mixes
  persistence as before. A declarative root was never exposed: stock already
  refuses to make a partitioned table unlogged.

- **A rewriting `ALTER TABLE` no longer corrupts or crashes on a spanning
  index.** A rewriting `ALTER TABLE` drops each index, re-creates it with the
  build skipped, rewrites the heap, and lets the rewrite rebuild the index from
  the relation it rewrote. A `GLOBAL` index's entries come from the leaves
  instead, and nothing after the rewrite repopulates one, so
  `ALTER TABLE ... ALTER COLUMN TYPE` on a spanning key column failed — in one
  of two ways, depending on the target type. For a type with the same storage
  layout (`int` → `bigint`), a bare `could not read blocks 0..0` from the
  per-leaf rebuild, which fires while the re-created index still has no
  metapage. For one with a different layout (`bigint` → `numeric`), a **backend
  abort** in `slot_deform_heap_tuple`, reading pre-rewrite tuples against the
  new tuple descriptor. Declarative and inheritance roots were equally affected.

  The rewrite is now refused for a table carrying a spanning index, with the
  workaround in the hint: drop the index, make the change, recreate the index.
  A binary-coercible change is still supported and still works — the existing
  index contents carry over verbatim — so an ordinary column's type can be
  changed on a spanning tree as before.

- **The spanning backfill no longer runs when the index build was skipped.**
  `CREATE INDEX`'s population step ignored `skip_build`, so when `ALTER TABLE`
  had handed it the old index's relfilenumber to reuse, it inserted every row a
  second time — 120 entries for 60 rows. (The duplicates were inert rather than
  wrong: the uniqueness probe resolves entries by `partseq`. But the index was
  twice the size it should be.)

- **`bt_index_check(idx, heapallindexed => true)` no longer passes a leaf whose
  rows it cannot verify.** A leaf with no `pg_index_partition` row has no entries
  in the index, so its rows are unenforced; the check reported that only when
  `reltuples` was non-zero. `reltuples` is a planner estimate — `-1` before the
  first `ANALYZE`, and `0` for a leaf analysed while empty however many rows it
  holds now — so the report was skipped in the case it exists for. The decision
  is now made on the leaf's actual storage.

## 2026-09-15 (v18.3-0.2.9)

### Fixed
- **Building a spanning index from existing rows no longer misses rows.** Every
  path that fills a `GLOBAL` index from rows already in its leaves — `CREATE
  INDEX`, `ADD CONSTRAINT`, `REINDEX`, `ATTACH PARTITION`, `INHERIT`, and the
  rebuild after `VACUUM FULL` / `CLUSTER` / a rewriting `ALTER TABLE` — had two
  defects, both of which left rows without index entries and so let a duplicate
  key into another leaf:

  - **HOT-updated rows were indexed at the wrong TID.** The leaves were read with
    an ordinary scan, which returns an updated row at its heap-only tuple's own
    TID. No index fetch can start from such a TID, so the uniqueness probe treated
    the row as gone. Any row whose non-key columns had been updated before the
    build was unprotected afterwards.
  - **Leaves stayed writable during the build.** Only the root was locked, but a
    spanning index's rows live in the leaves. A row inserted into a leaf while
    `REINDEX` ran was missing from the rebuilt index (measured: 409,508 entries
    for 430,000 rows after 30,000 concurrent inserts into one child), and a row
    written during `CREATE INDEX` went to a backend that could not yet see the
    index. In a `REPEATABLE READ` transaction, rows committed after its snapshot
    were missed as well.

  The leaves are now read the way a stock index build reads its table
  (`table_index_build_scan`: HOT chain root TIDs, every live and recently-dead
  version), and each leaf is held in `ShareLock` until commit. `REINDEX INDEX`
  takes those leaf locks before it locks the index, matching the order a writer
  uses, so a concurrent writer waits rather than deadlocking.

  An index built by an earlier release can be missing entries for either reason.
  `bt_index_check(idx, heapallindexed => true)` reports them; after upgrading,
  `REINDEX` repairs them.

- **`ALTER TABLE ... NO INHERIT` now removes the departing child's foreign-key
  clones.** A child joining a spanning tree acquires the referenced-side clone of
  every foreign key targeting a spanning ancestor; nothing removed them when it
  left. The child then could not be dropped — `DROP TABLE` reported the clone's
  *parent* constraint as dependent (a clone is an internal dependency of its
  parent, so the dependency walker names the owner), and `CASCADE` therefore
  dropped that parent along with every one of its clones on other tables,
  silently removing referential integrity from tables unrelated to the one being
  dropped. Every new child was effectively a one-way door, which inverts the
  usual expectation that an additive migration is reversible.

  A child now leaves the way a declarative partition detaches: the clones are
  un-parented, their internal dependencies dropped, and the constraints deleted —
  mirroring `DetachPartitionFinalize`. A *standalone* foreign key aimed at the
  child is the user's own and is left alone; re-`INHERIT` restores the clones.

  Note the `DROP`/`CASCADE` behaviour around this is stock PostgreSQL, reproducible
  with declarative partitioning and no `GLOBAL` index; only the missing
  counterpart was the fork's.

  This deliberately does **not** reuse stock's `GetParentedForeignKeyRefs()`,
  which early-returns for a relation with no indexes of its own — sound for
  declarative partitioning, where the parent's index is cloned to every partition,
  and false for a spanning tree, where the index lives on the root and a leaf
  commonly has no local index at all. Reusing it would have found nothing and left
  the clones in place.

### Added
- **`heapallindexed` verification now works on a spanning (`GLOBAL`) index.**
  `bt_index_check(idx, heapallindexed => true)` and `bt_index_parent_check` were
  refused outright: a spanning index's table is the root, which for a declarative
  parent has no storage at all, so the fingerprint pass would have dereferenced a
  NULL table AM. The refusal was correct but its consequence was that the **only**
  check available on this index class was structural — and an empty spanning index
  is structurally valid, so `bt_index_check` certified a hollow index as clean. On
  a production node that let a genuine coverage deficit (333,602 of 1,595,088 rows
  unindexed, cross-child uniqueness silently unenforced for them) go unnoticed for
  weeks, while the nightly integrity check reported healthy throughout.

  The fingerprint pass now walks the tree's **leaves** rather than the root — the
  same traversal `spanning_backfill_leaf` uses to populate the index, probing the
  Bloom filter instead of inserting. Per leaf it resolves the index-local partseq,
  remaps the index's root-relative key attnums and (for a partial index) its
  predicate onto that leaf by column name, and stamps the partseq into the key it
  probes, since no heap column holds that value. An inheritance root has storage
  of its own and is part of the leaf set rather than skipped; non-storage members
  (a declarative root, sub-partitioned mid-level nodes) are skipped. A missing
  tuple is reported against the **leaf** that holds it, not the root — a TID is
  meaningless without knowing which of a tree's tables it addresses.

  Verified in both directions: it passes on healthy spanning indexes over
  declarative roots, inheritance roots with their own rows, three-level trees,
  reordered-column children, partial predicates and `INCLUDE` columns — and it
  **catches** an index hollowed by the pre-0.2.7 `REINDEX` defect, where the
  structural check still reports clean. Covered by `contrib/amcheck`'s own suite.

## 2026-09-10 (v18.3-0.2.8)

### Fixed
- **`ALTER TABLE ... ADD CONSTRAINT ... USING INDEX` now accepts a spanning
  (`GLOBAL`) index.** The validation walks `indnkeyatts` columns insisting each
  has default opclass, collation and sort options; on a spanning index
  `indnkeyatts` counts the trailing partseq discriminator, an internal system
  column with no default opclass. Every spanning index was therefore rejected
  with `column number N does not have default sorting behavior` — and had it
  passed, it would have built `UNIQUE (userkey, tableoid)` rather than the
  declared `UNIQUE (userkey) GLOBAL`. The walk now uses `indnuniqatts` for a
  spanning index and skips the discriminator, which is neither a key nor an
  `INCLUDE` column.

  This matters because it is the **only** way to add the `pg_constraint` row
  without building a second index. `ADD CONSTRAINT ... GLOBAL` works but builds,
  which on a large tree is an index build under concurrent writes; `USING INDEX`
  is a catalog change — verified to leave `relfilenode` and index size unchanged.
  For an installation whose spanning indexes exist without constraint rows, that
  is the difference between a repair needing a maintenance window and one that
  does not.

- **`INCLUDE` columns were silently dropped from a `GLOBAL` index.**
  `CREATE UNIQUE INDEX ... (id) INCLUDE (x) GLOBAL` was accepted and built an
  index with no `x` in it. Appending the partseq discriminator set
  `ii_NumIndexAttrs` to the key count plus one — discarding every `INCLUDE`
  column, which lives *after* the key attributes — and shrank the per-attribute
  arrays (sized to the total, not the key count) to match. The discriminator is
  now inserted at the end of the *key* columns with the `INCLUDE` columns and
  their array entries shifted up, so both survive. A non-spanning index was
  never affected.

  Note an `INCLUDE` payload on a spanning index is not readable by a query — the
  planner skips spanning indexes entirely — so this is about the DDL meaning what
  it says, and about dump/restore and schema comparison round-tripping, rather
  than about index-only scans.

Pinned by a clause-fidelity matrix in `progresql_ddl` asserting that every clause
the parser accepts survives into the built index: `INCLUDE`, `WHERE`, `DESC`,
`NULLS FIRST`, a non-default opclass, `COLLATE`, `fillfactor` and
`NULLS NOT DISTINCT`, plus the attribute ordering that puts the discriminator
between the key columns and the `INCLUDE` columns. Three defects have now shared
one shape — the DDL layer answering a question it did not evaluate — so the
matrix asserts the whole set at once rather than one clause at a time.

## 2026-09-03 (v18.3-0.2.7)

### Fixed
- **`REINDEX` of a spanning (`GLOBAL`) index rooted on an inheritance parent
  rebuilt it EMPTY**, silently disabling cross-child uniqueness. `btbuild`
  deliberately skips the root heap scan for any spanning index (a leaf's rows
  must carry a partseq discriminator the ordinary build callback would not
  store), so repopulating from the leaf set is not an optimisation -- it is the
  only thing that puts entries in the index at all. That repopulation was gated
  on the root's relkind being `RELKIND_PARTITIONED_TABLE`, so a root that is an
  ordinary `INHERITS` parent (`RELKIND_RELATION`) fell through it and was left
  hollow. The gate now keys on the spanning marker alone, exactly as
  `nbtsort.c` already keys the scan skip.

  The failure was undetectable from inside: an empty btree is structurally
  valid, so `bt_index_check` reported it clean, and `heapallindexed` -- the check
  that would have caught it -- is unsupported on spanning indexes.

  **To detect a damaged spanning index, compare its live entry count to the row
  count of its tree, and flag when entries are FEWER than rows.** A unique index
  holding fewer entries than rows means those rows are not indexed, so uniqueness
  is not enforced for them; there is no benign explanation. Count with
  `pageinspect`, excluding the high key that `bt_page_items` reports on every
  non-rightmost leaf:

  ```sql
  SELECT sum(s.live_items) AS entries
    FROM generate_series(1, pg_relation_size($1)/8192 - 1) b
    CROSS JOIN LATERAL bt_page_stats($1, b) s
   WHERE s.type = 'l';
  ```

  Do **not** rely on emptiness alone (`leaf_pages = 0`, size, page count, tree
  level): those detect only a *freshly* hollowed index, and once inserts have
  re-armed their own entries a hollow index regains pages and passes every
  structural measure while still missing every pre-existing row. Nor on
  `pg_class.relpages`/`reltuples`, which are stale until `ANALYZE`. The same
  comparison run the other way -- entries far exceeding rows -- indicates
  deferred-drain debris (see 0.2.5); both conditions are cleared by a rebuild.

  **Recovering an index hollowed by an earlier `REINDEX`:** upgrading fixes the
  rebuild path but does not repopulate an already-hollow index. Recreate it --
  `DROP INDEX` + `CREATE UNIQUE INDEX ... GLOBAL`, or for a constraint-backed
  one `ALTER TABLE ... DROP CONSTRAINT` + `ALTER TABLE ... ADD PRIMARY KEY (...)
  GLOBAL` -- inside a transaction, so a failure rolls the drop back rather than
  leaving no index at all. The rebuild doubles as an audit: if rows violating
  uniqueness accumulated while the index was hollow, `CREATE` refuses and names
  the key.
- **A table rewrite of an inheritance child corrupted the spanning index.**
  `VACUUM FULL`, `CLUSTER`, and rewriting `ALTER TABLE` forms move every TID, so
  the leaf's index entries must be retired and rebuilt. That was gated on
  `relispartition`, true only for *declarative* partitions, so an `INHERITS`
  child kept its pre-rewrite entries: the uniqueness probe would follow one into
  a block compaction had removed and raise a bare `could not read blocks ...` from
  an ordinary `INSERT`, and a deleted key could never be reused. Plain `VACUUM`
  did not heal it. The gate now matches the one the DROP/DETACH cleanup path
  already used (declarative partition **or** inheritance child), and the leaf's
  old entries are now retired rather than orphaned under a discarded partseq --
  which previously left every rewrite adding a full set of entries that nothing
  would ever reclaim.
- **A parallel index build of a spanning index on an inheritance root produced a
  malformed duplicate entry per root row.** `btbuild` skips the root heap scan
  for spanning indexes only on the *serial* path; the parallel heap scan has no
  such guard. A declarative root is excluded because it has no storage to scan,
  but an inheritance root does, so a build large enough to go parallel indexed
  the root's own rows with the ordinary callback -- storing the raw `tableoid`
  instead of a `partseq` -- and the backfill then indexed them again correctly.
  Measured at 241,083 entries for 120,100 rows. Spanning index builds are now
  never parallelised. Enforcement was not lost, so the only symptom was an index
  roughly twice the size it should be.
- **`REINDEX ... CONCURRENTLY` was not refused** for a spanning index on an
  inheritance root. The refusal was gated on the same relkind test, so instead
  of erroring it produced the same hollow index by a path that has no
  repopulation step at all. It now keys on the index being spanning.

These four share one root cause: a predicate that is true only for declarative
partitions (`relispartition`, or `relkind = RELKIND_PARTITIONED_TABLE`) standing
in for "is this under a spanning root", which is equally true of `INHERITS`
children. `nbtsort.c` had already reached the correct rule and says so in its own
comment -- key on the spanning marker, not the root's relkind -- and the other
paths did not ask. Every such predicate in spanning-reachable code has now been
audited against that rule.

Pinned by `progresql_reindex`, covering both root kinds, `REINDEX TABLE`, the
root's own rows, the `CONCURRENTLY` refusal, rewrite-then-probe (including that a
deleted key stays reusable), and a parallel-eligible build.

## 2026-08-13 (v18.3-0.2.6)

### Fixed
- **A `WHERE` predicate on a `GLOBAL` index is now enforced.** It was parsed,
  recorded in `pg_index.indpred`, and echoed back by `pg_get_indexdef` — but
  never evaluated, so every row got an index entry and uniqueness applied across
  all of them. That is a strictly **tighter** constraint than the one declared,
  and it failed silently: rows the predicate excludes still collided, and
  `CREATE INDEX` could fail over pre-existing data that was perfectly legal under
  the declared predicate. The predicate is now evaluated on all three paths that
  maintain a spanning index — the executor insert path, the logical-replication
  apply path, and the `CREATE INDEX` / `ATTACH` backfill. Because a spanning
  index lives on the root while its predicate is evaluated against a *leaf*
  tuple, the predicate's `Var`s are remapped to the leaf by column name, the same
  way the key attnums already were; a leaf whose columns are ordered differently
  from the root would otherwise have tested the wrong column entirely.
- **A partial spanning index's predicate columns now block HOT updates on the
  leaves**, as its key columns already did. An update that moves a row across the
  predicate boundary changes whether the row belongs in the index at all; if it
  went HOT the old entry would survive as a redirect and resolve through the HOT
  chain to the new tuple, raising a phantom `duplicate key` violation on exactly
  the "close this version, insert its replacement" pattern partial indexes exist
  to serve. Stock gets this via `ii_Predicate`'s varattnos; a spanning index is
  not in the leaf's own index list, so the fork must contribute them itself.
  Expect a change to a predicate column to cost a cold (non-HOT) update.
- **Upgrading:** new writes are correct immediately, but an index **built** under
  the old behavior still holds entries for rows its predicate rejects. `REINDEX`
  any partial `GLOBAL` index created before 0.2.6 to drop them.

Pinned by `progresql_partial`, which covers both directions at every path —
rows the predicate rejects must coexist across leaves, rows it accepts must still
collide — plus supersede/replace churn and inheritance children whose column
order diverges from the root and from each other.

## 2026-08-02 (v18.3-0.2.5)

### Fixed
- **The deferred VACUUM drain corrupted the spanning index under churn; it is now
  disabled by default** (`spanning_defer_vacuum` defaults to `off`). Under
  sustained UPDATE-heavy churn — both delete+recreate and repeated cold-UPDATE —
  the coalesced drain failed to retire some dead spanning-index entries. Duplicate
  entries accumulated for a single live `(id, partseq)`, and once a stale entry's
  heap slot was reused by a live tuple, the cross-partition uniqueness probe
  examined it and raised a **phantom `duplicate key` violation on a legitimate
  UPDATE**. It also wedged the logical-replication apply worker and, on
  `--enable-cassert` builds, tripped page-split assertions. `bt_index_check`
  reports `item order invariant violated`. The heap was never wrong — the damage
  is index-only — but it is permanent until `REINDEX`. This is a pre-existing
  defect in the deferred path, not a regression in this release. The **eager**
  path (each leaf's VACUUM retires its own entries before the heap slots are
  reaped) is correct and is now the default; it costs ~740µs/row on a rebuild
  burst, which is bounded and not a correctness concern. Existing installations
  should set `spanning_defer_vacuum = off` and `REINDEX` any spanning index that
  `bt_index_check` reports as damaged. Pinned by `progresql_churn_vacuum`;
  full analysis in `docs/plans/spanning-dedup-corruption.md`.
- **The apply worker's cross-partition conflict probe crashed on assert-enabled
  builds.** Resolving the conflicting tuple fetched it from its leaf with an
  *unregistered* snapshot, tripping
  `Assert("snapshot->regd_count > 0 || snapshot->active_count > 0")` in
  `HeapTupleSatisfiesMVCC` and crash-looping the server on any spanning conflict.
  The probe now pushes the snapshot active for the duration of the fetch, mirroring
  `FindConflictTuple`. Assert-disabled builds were not affected in practice, but
  the snapshot could in principle be invalidated mid-fetch. Guarded by
  `033_spanning_conflict.pl` run against a `--enable-cassert` build — the
  configuration that catches it.
- **A cross-partition (spanning / `GLOBAL`) uniqueness conflict hit by the
  logical-replication apply worker is now classified as a conflict**
  (`confl_insert_exists` / `confl_update_exists` in
  `pg_stat_subscription_stats`), the same as an ordinary unique index — instead
  of being raised as a raw, unclassified `apply_error` that the worker retried
  forever. A spanning leaf has no local unique index, so uniqueness is enforced
  only by the spanning index on the partitioned root, which the apply worker
  maintains out-of-band; that path previously raised a bare violation *outside*
  `CheckAndReportConflict`, so the conflict never reached PG 18's conflict
  detection (every `confl_*` counter stayed 0) and was neither observable nor
  resolvable. The apply worker now maintains the spanning index with a
  non-blocking `UNIQUE_CHECK_PARTIAL` and, on a flagged conflict, resolves the
  conflicting cross-partition tuple (by the stored `partseq`) and reports it
  through the normal conflict path. The local-executor path is unchanged (a
  direct duplicate still raises immediately). Only affects tables with a spanning
  index under logical replication; pinned by `033_spanning_conflict.pl`.

## 2026-06-25 (v18.3-0.2.4)

### Fixed
- **A `FOREIGN KEY` referencing a spanning (`GLOBAL`) inheritance root failed to
  validate when the referencing table already held rows**, which broke
  `pg_dump` → restore: a restore loads the data first and *then* re-adds the
  foreign keys, and that bulk re-validation rejected every referencing row. The
  spanning rule "descend into the leaves rather than scanning `ONLY` the root"
  had been applied to the per-row referential checks (`RI_FKey_check`,
  `ri_Check_Pk_Match`) but not to `RI_Initial_Check`, the bulk validator that
  `ALTER TABLE ... ADD CONSTRAINT ... FOREIGN KEY` runs. It now descends into the
  leaves there too, so adding such a key to a populated table — and the full
  dump → restore round-trip — succeeds. Cross-leaf FK cloning was confirmed
  deterministic and order-independent in the process. Pinned by a new `pg_dump`
  round-trip case (`006_spanning_roundtrip.pl`) and a determinism regress test
  (`progresql_fk_clone`).

## 2026-06-25 (v18.3-0.2.3)

### Changed
- **`progresql_version()` now returns the fork *release* version** (`'0.2.3'`,
  matching the `v18.3-X.Y.Z` tag) instead of a separate, hand-maintained
  "feature-set" number that had silently stayed at `'1.0'` across several feature
  releases. There is now one coherent fork version that can't drift from the
  tag / tap / image: clients still fork-detect (the function exists at all) and
  now version-gate on a number that actually moves (e.g. `>= '0.2.0'`). The
  `progresql_global` regress test pins the value so future changes stay visible.

## 2026-06-25 (v18.3-0.2.2)

### Fixed
- **Rare hang in cross-partition uniqueness checks under concurrent partition
  DDL.** When enforcing a `GLOBAL` unique/PK, `_bt_check_unique` opened a
  conflicting candidate's (and the new tuple's) partition with a heavyweight
  `AccessShareLock` while holding the index leaf's buffer content lock. If a
  `DROP` / `DETACH` / `TRUNCATE` held that partition's `AccessExclusiveLock` while
  inserts collided on its keys, the buffer content lock landed inside the wait
  cycle — invisible to the deadlock detector — and could hang. The self side now
  opens with `NoLock` (the executor already holds the partition's lock), and the
  candidate side acquires the lock non-blocking (`ConditionalLockRelationOid`),
  releasing the buffer and re-descending if a concurrent DDL holds it. (audit #2)

### Changed
- Internal: the ATTACH-time and CREATE-index-on-populated-root backfill paths now
  share a single `spanning_backfill_leaf()` helper. No behavior change. (audit #9)

## 2026-06-22

### Added
- **Spanning over table inheritance (`INHERITS`)** — a `GLOBAL` index on an
  inheritance root enforces cross-leaf uniqueness over the whole tree (across
  time buckets *and* typed children), with build/live INSERT-UPDATE enforcement,
  dynamic `CREATE…INHERITS` / `ALTER…INHERIT` / `NO INHERIT` / `DROP`, VACUUM +
  DHR drain, dump/restore, crash recovery, logical-rep + master↔master mesh, and
  multi-level declarative partitioning. Root-first DDL (`PRIMARY KEY (id) GLOBAL`
  before children) is supported; a heap-bearing root enforces its own direct rows.
- **Cross-child foreign keys** — a FK referencing a spanning root resolves into
  any typed child; `RESTRICT`/`CASCADE`/`SET NULL` fire on child DML; children
  added after the FK are enforced.
- **Public introspection contract for client tooling** (ORM adapters,
  schema-dump tools): `progresql_version()` returns the fork's
  feature-set version (the supported fork-detection hook — vanilla reports the
  same `server_version`); `pg_index_is_global(regclass)` reports whether an
  existing index is a spanning index; and `pg_index_global_columns(regclass)`
  returns an index's user-facing key columns (excluding the internal partseq
  discriminator) for the schema-dump round-trip. Clients depend on this
  documented API rather than the internal catalog representation.

### Changed
- `GLOBAL` is now accepted on any ordinary table (previously required existing
  children), enabling the root-first DDL pattern. It is still rejected on views,
  materialized views, foreign tables, partitions, and for exclusion constraints.

### Fixed
- The spanning TAP tests (`recovery/050_spanning_inherit_crash`,
  `subscription/031_spanning`, `subscription/032_spanning_inherit`) are now
  registered in `meson.build`; previously they ran only under the Makefile build
  (`prove` auto-discovers `t/*.pl`) and were silently skipped by a meson build.

## 2026-06-13

### Added
- **Foreign keys referencing a spanning (`GLOBAL`) primary/unique key** (#33).
  `REFERENCES parent (cols)` against a spanning key is accepted and fully
  enforced — insert-time existence checks plus `ON DELETE`/`ON UPDATE`
  `RESTRICT` / `NO ACTION` / `CASCADE` / `SET NULL` / `SET DEFAULT`, on operations
  through the partitioned root *and* on individual leaf partitions. New regress
  suite `progresql_fk`.
- **Backup / disaster-recovery runbook** ([`docs/disaster-recovery.md`](docs/disaster-recovery.md)):
  run the fork on the primary, logically replicate to a stock-PostgreSQL replica
  as the supported backup/DR target, and rebuild a ProgreSQL master from that
  data. Validated end-to-end.
- Soak harness knobs: `--local-index` (#38 deferred local-index oracle, with
  `heapallindexed` amcheck) and `--ddl-churn` (#41 concurrent index DROP/CREATE
  during a drain).

### Changed
- **`spanning_defer_vacuum` now defaults to `on`** (#39). Leaf VACUUM enqueues to
  the coalesced drain instead of an O(N²) per-leaf full index scan.
- **Deferred spanning vacuum now applies to leaves with local indexes** (#38),
  not just no-local-index leaves: the coalesced drain vacuums each leaf's local
  indexes for the dead set before reaping, so the deferral is universal.

### Fixed
- Deferred-drain corruption with multiple spanning indexes on one root (#40): the
  drain is now root-coordinated (frees a heap slot only after every spanning index
  on the root has retired its entry).
- Leaf relcaches are invalidated when a spanning index is built (#42), closing a
  latent stale-`rd_hotblockingattr` window.

### Verified (no code change)
- Crash recovery: `recovery/049_spanning_crash` TAP (17/17) + 25 kill-9/recover
  soak cycles.
- Logical replication: `subscription/031_spanning` TAP (7/7). `UPDATE`/`DELETE`
  replication of spanning-indexed tables requires `REPLICA IDENTITY FULL` on the
  leaves (documented).

## Earlier (campaign highlights)

### Added
- The **spanning index**: a single btree on the partitioned root keyed
  `(user_cols…, partseq)` that enforces uniqueness on the user columns across all
  partitions. Opt in via `GLOBAL` — table constraint, `CREATE UNIQUE INDEX …
  GLOBAL`, or `ALTER TABLE … ADD CONSTRAINT … GLOBAL`.
- Index-local `partseq` discriminator + `pg_index_partition` catalog (replacing an
  earlier `tableoid`-based scheme), making dump/restore and `pg_upgrade` correct
  by construction.
- DHR deferred coalesced VACUUM drain (`pg_spanning_drainq`,
  `pg_drain_spanning_index()`, autovacuum work-item trigger + launcher sweep).
- Catalog/DDL coverage: ATTACH backfill, DETACH/DROP retirement, REINDEX,
  TRUNCATE re-map, COPY, `pg_dump`/restore, `pg_upgrade`. `amcheck` made safe on
  spanning indexes.

### Fixed
- Cross-partition uniqueness race under concurrency (#34) — a value lock at the
  `_bt_doinsert` choke point.
- HOT key-change corruption (E7) — spanning keys are HOT-blocking on leaves.
- btree page-recycle crash under autovacuum (#35).
- partseq reuse on highest-partition detach (#2); drain-queue cleanup on
  DETACH/DROP (#4); TRUNCATE retirement crash-durability (#8).

See [`PRODUCTION_READINESS.md`](PRODUCTION_READINESS.md) for the full disposition
and [`docs/plans/`](docs/plans) for design records.
