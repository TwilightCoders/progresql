# Hardening the spanning-index feature: why none of it announces itself

**Status: active program. Items below are individually tracked; this document is
the pattern behind them.**

Most of the spanning feature's test coverage is synthetic — suites written
alongside the code, exercising what the author already had in mind. This document
records what found the rest, and it was a different class of thing. First a
*production* workload: an inheritance tree of ~25 tables and ~1.6M rows carrying
~21 polymorphic foreign keys, under seven weeks of uninterrupted writes, with a
monitoring layer actively trying to verify itself. Then two deliberate sweeps of
the same ground — auditing for the predicate in section 2, and walking the
command surface asking what each command does to a spanning index.

Fourteen defects have come out of it so far (counting 3.3, 3.5 and 3.6 as the
multiple instances each of them is), and **all but two were silent — no error, no
slowdown, no log line.** That is the finding worth carrying forward, more than any
individual bug.

The two loud ones are 3.8 and 3.10, and each is here for a reason beyond itself.
3.8's obvious fix would have made it silent. 3.10 was the first thing the
invariant suite found, which is the evidence for §4 item 2 that the rest of this
document could only argue for.

---

## 1. The meta-finding: these failures are silent by construction

Not "easy to miss" — *structurally incapable* of announcing themselves. Each has a
specific reason it cannot surface:

| failure | why nothing reports it |
|---|---|
| Spanning index rebuilt **empty** | no error; no slowdown (the planner never reads it); and the verification tool **refuses to run** on this index class |
| Index entries **doubled** by a parallel build | enforcement stays *correct* — the only symptom is an index twice the size it should be |
| Entries left pointing at **pre-rewrite TIDs** | surfaces arbitrarily later, as a bare `could not read blocks` from an unrelated `INSERT` |
| `NO INHERIT` leaving **FK clones** behind | the command succeeds; the failure appears only at a later `DROP` |
| `REINDEX CONCURRENTLY` **not refused** | the operation an operator chooses *because* they are being careful about locks |
| A build indexing **HOT-updated rows at an unfollowable TID** | the probe treats the row as absent, so the index looks consistent and simply does not enforce |
| `REINDEX ... CONCURRENTLY` **removing the spanning marker** | the index stops being spanning, so every check verifies it the ordinary way and passes — including `heapallindexed` |
| The missing-leaf detector gated on **`reltuples`** | a stale estimate reads as "nothing to report"; the check returns clean |
| A rewriting `ALTER TABLE` **leaving the index unbuilt** | this one does *not* hide (3.8) — but the first fix for it would have, by swallowing the error and leaving the index empty and `indisvalid` |
| An **unlogged** index over **logged** leaves | the command succeeds and nothing is wrong *yet*; a crash, arbitrarily later, truncates the index and leaves every catalog field looking correct |

The practical consequence: **a hardening program for this feature cannot be built
out of symptom detection.** There is no symptom. It has to assert invariants
directly and continuously —

- live index entries vs. a **recursive** row count of the tree
- FK clone counts before and after `INHERIT` / `NO INHERIT`
- index size against what the row count implies
- entry count stable across a rebuild

- the spanning marker (`pg_index_is_global`) still set on every index that should
  carry it

— because every one was found by measuring an invariant, by auditing for a
pattern, or by sweeping the command surface, and **none** by a report from the
field. The marker is on that list because of `REINDEX ... CONCURRENTLY`: a check
that trusts the index to still be spanning cannot see it stop being spanning.

## 2. The predictive theme: declarative supported, inheritance left behind

The fork consistently implements spanning support for **declarative
partitioning** and leaves **table inheritance** behind. It shows up two ways:

1. **A declarative-only predicate** (`relispartition`, or
   `relkind = RELKIND_PARTITIONED_TABLE`) used as a proxy for "is this under a
   spanning root", which is equally true of `INHERITS` children. Four separate
   sites did this independently.
2. **An inheritance counterpart never written** for a partition operation that
   has one — e.g. `DETACH PARTITION` cleans up FK clones; `NO INHERIT` does not.
3. **A guard placed on one entry point and not its siblings.** `REINDEX INDEX
   CONCURRENTLY` was refused; `REINDEX TABLE` / `SCHEMA` / `DATABASE
   CONCURRENTLY` reach the same code and were not (3.6). Stock's own refusal of
   `CONCURRENTLY` on a partitioned table hides this: it covers the declarative
   root, so the gap only shows on an inheritance root.

Section 1 says *what the failures look like*; this says *where to look for them*.
Together they are the search: **for any spanning behaviour, ask what the
inheritance case does — and what the undo does.** The rule is stated at the code
site in `RelationCanBeSpanningLeaf()` (`access/spanning.h`), which exists so the
next author meets it rather than reconstructing a proxy.

## 3. The findings, with what each cost

Cost is recorded deliberately. "REINDEX rebuilds spanning indexes empty" is a bug
report; what follows is what makes it possible to prioritise correctly — including
by whoever reads this once the context is gone.

### 3.1 `amcheck` cannot verify a spanning index at all — **FIXED in 0.2.9**

`bt_index_check(idx, heapallindexed => true)` refuses: a spanning index's table is
the storage-less root (`rd_tableam == NULL`), so the fingerprint scan would
dereference NULL and crash the backend. The refusal is correct.

**But it is not a privilege check — superuser raises the identical error.** The
verification designed to catch "a row is missing from the index" is unavailable to
*every* caller on *every* spanning index, permanently. And the trap is the
default: `bt_index_check(idx)` defaults `heapallindexed => false`, so the ordinary
call does not error — it returns *clean*, having verified only that a possibly
empty btree is well-formed. Which it is.

**Cost:** this is why 3.2 survived seven weeks. Every other item here is a bug
with a workaround; this is the absence of the thing that would have caught them.
Scoped in [`spanning-amcheck-heapallindexed.md`](./spanning-amcheck-heapallindexed.md),
which also documents the working `pageinspect` substitute.

### 3.2 `REINDEX` rebuilt an inheritance-rooted spanning index empty — **fixed**

Repopulation was gated on the root's relkind being `RELKIND_PARTITIONED_TABLE`;
an `INHERITS` root is `RELKIND_RELATION` and fell through.

**Cost, measured on a live corpus:** one index missing **333,602 of 1,595,088
rows** (20.9%); a second in the same tree missing 6,925 of 26,245. Cross-child
uniqueness unenforced on those rows for **seven weeks**, undetected, on a
1.6M-row production dataset. Detected only when someone measured entries against
rows by hand.

### 3.3 Three more instances of the same predicate — **fixed**

Found by auditing for the pattern in 2.1 rather than by any report:

- **`REINDEX CONCURRENTLY` not refused** on an inheritance root — produced the
  same hollow index via a path with *no* repopulation step at all.
- **Table rewrite** (`VACUUM FULL`, `CLUSTER`, rewriting `ALTER`) on an
  inheritance child left entries on pre-rewrite TIDs; an ordinary `INSERT` then
  raised `could not read blocks ...`, and a deleted key could never be reused.
  Plain `VACUUM` did not heal it.
- **Parallel index build** on an inheritance root: **241,083 entries for 120,100
  rows**, a malformed duplicate per root row. Enforcement stayed correct.

**Cost:** none realised — all three were found before they fired in production.
That is the argument for auditing over waiting: the parallel-build one has no
symptom a human would ever report, so its expected discovery time was unbounded.

### 3.4 `NO INHERIT` does not undo what `INHERIT` did — **FIXED in 0.2.9**

A child joining a spanning tree acquires the referenced-side FK clones of every
key targeting a spanning ancestor (`progresql_clone_referenced_fks_to_child`).
Nothing removes them when it leaves, so a child cannot be detached and dropped the
way a partition can.

Note the surrounding behaviour is **stock PostgreSQL, not a fork defect**:
`DROP TABLE` names the *base* constraint (the clone is an internal dependency of
the base, so Postgres reports the owner), and `CASCADE` therefore drops the base
with all its clones on other tables. Reproducible with plain declarative
partitioning and no `GLOBAL` index anywhere. The fork's gap is only the missing
counterpart.

**Cost:** every new child table is a one-way door, which inverts the normally-safe
"additive migrations are cheap and reversible". Workaround verified — drop each
affected base FK, drop the table, recreate the FKs, in a single transaction (see
README Limitations). Ranked below 3.1 because a workaround exists.

### 3.5 Index builds read the leaves wrongly, twice — **FIXED in 0.2.9**

Both defects sat in the one step that puts entries in a spanning index at all
(there is no other: `btbuild` skips the root heap scan), so both affected every
path that fills one — `CREATE INDEX`, `ADD CONSTRAINT`, `REINDEX`, `ATTACH`,
`INHERIT`, and the post-rewrite rebuild.

- **HOT-updated rows were indexed at the heap-only tuple's TID.** The leaves were
  read with an ordinary MVCC scan, which returns an updated row at its own TID;
  no index fetch can start from one, so the uniqueness probe treated the row as
  gone and accepted a duplicate of its key. Any row whose non-key columns had
  been updated before the build was unprotected afterwards.
- **Leaves stayed writable during the build.** Only the root was locked, and a
  spanning index's rows are in the leaves, so the root's lock excluded no writer.
  **Measured: 409,508 entries for 430,000 rows** after 30,000 concurrent inserts
  into one child during a `REINDEX`. Under `REPEATABLE READ` the build also
  missed rows committed after its snapshot.

Fixed by reading each leaf exactly as a stock index build reads its table
(`table_index_build_scan`) and holding every leaf in `ShareLock` to commit.
The lock order is load-bearing: a writer takes its leaf then the index, so
`REINDEX INDEX` must take the leaf locks during name lookup, before the index's
`AccessExclusiveLock` — taking them afterwards deadlocked.

**Cost:** this is 3.2's sibling and was found the same way, by measuring entries
against a recursive row count. Note that the first defect is invisible to any
test that does not `UPDATE` before building, and the second to any test that is
not concurrent; the original suite did neither.

### 3.6 `CONCURRENTLY` de-globalised the index — **FIXED**

`REINDEX INDEX CONCURRENTLY` was refused because the concurrent path builds a
replacement from the index's own relation and never reaches the repopulation
step. The guard was placed on that one entry point, and **`REINDEX TABLE` /
`SCHEMA` / `DATABASE CONCURRENTLY` walked straight past it.**

On an inheritance root the result was not merely hollow. The replacement was
written to `pg_index` **without the spanning marker** (`indnuniqatts` 1 → 0), so
a `GLOBAL` index became an ordinary unique index on `(key, tableoid)`, empty,
marked `indisvalid`, with its entire `pg_index_partition` map deleted. The
command reported success.

This is the worst instance of section 1 found so far, because it **defeats the
detector built for section 3.1**: once the marker is gone `amcheck` verifies the
ordinary way — against the inheritance root's own, empty, heap — and passes
`heapallindexed`. Entry counts, index size and `pg_index_is_global` are the only
observables that move, and nothing watches the last one.

`CREATE INDEX CONCURRENTLY ... GLOBAL` had the matching gap: it reached the
population step with an uninitialised index relation and failed with a bare
`could not read blocks 0..0`.

**Cost:** none realised — found by sweeping the command surface rather than by a
report. Worth noting how it would have been found in production: a routine
`REINDEX SCHEMA CONCURRENTLY`, chosen *because* it avoids locks, with no error
and nothing to see afterwards.

### 3.7 The missing-leaf detector decided on a planner estimate — **FIXED**

The `heapallindexed` path added in 0.2.9 reports a leaf that has no
`pg_index_partition` row, since its rows cannot be covered by the index — but it
gated the report on `reltuples != 0`. `reltuples` is an estimate: `-1` before the
first `ANALYZE`, and `0` for a leaf analysed while empty however many rows it
holds now. A leaf analysed empty and filled afterwards was skipped silently,
which is the exact shape of the case the branch exists for. It now decides on the
leaf's actual storage.

**Cost:** none realised. It belongs here as section 1's lesson applied to the
detector itself: a verification step keyed on a statistic is not a verification
step.

### 3.8 A rewriting `ALTER TABLE` could not rebuild the index — **FIXED**

Found by continuing the command-surface sweep that produced 3.6. A rewriting
`ALTER TABLE` drops each index, re-creates it with the build skipped, rewrites
the heap in phase 3, and lets the rewrite rebuild the index from the relation it
rewrote. A spanning index's entries are not in that relation, and **no step after
the rewrite repopulates one**.

What saved it from being silent is the per-leaf rebuild `finish_heap_swap` runs:
it fires while the re-created index still has no storage, so it fails. How it
fails depends on the column's target type:

| target type | failure |
|---|---|
| same storage layout (`int` → `bigint`) | bare `could not read blocks 0..0` — the re-created index has no metapage yet |
| different storage layout (`bigint` → `numeric`) | **backend abort**: `Assert(false)` in `slot_deform_heap_tuple`, reading pre-rewrite tuples against the new descriptor |

Declarative and inheritance roots alike — the one finding here that is not
inheritance-specific.

**The first fix was worse than the bug.** Making the per-leaf rebuild skip an
index with no storage is a two-line change, and it works: the command succeeds.
It also leaves the spanning index empty, `indisvalid`, with its partseq map
deleted and uniqueness silently unenforced — the exact failure of 3.2, delivered
by the repair. Reverted.

The fix is a refusal, as for `REINDEX CONCURRENTLY` and sub-partitioning: the
operation was never implemented, and there is nowhere in the rewrite sequence to
implement it. **Given a choice between a loud failure and a quiet one on this
feature, take the loud one** — section 1 is the whole reason.

A binary-coercible change is supported and still works: `TryReuseIndex` hands
the old relfilenumber over and the contents carry across verbatim, so an
ordinary column's type can still be changed on a spanning tree.

The sweep also found the population step ignoring `skip_build`, which had been
inserting a second copy of every row whenever that reuse happened (120 entries
for 60 rows). Inert — the probe resolves by `partseq` — but twice the size.

**Cost:** none realised, and this is the one finding here a user would have
reported — `ALTER COLUMN id TYPE numeric`, an ordinary migration, takes the
cluster down. The lasting value is the rejected fix: it is the clearest available
demonstration that on this feature a repair must be checked for whether it
silences the symptom rather than removing the cause.

### 3.9 `SET UNLOGGED` split the index's persistence from its rows' — **FIXED**

A spanning index describes rows in every table of its hierarchy, so the index and
everything it covers must share one persistence. Stock never has to state that
invariant: an ordinary index describes only its own table and changes persistence
with it. `SET LOGGED` / `UNLOGGED` does not recurse through inheritance, so
changing one member left the two disagreeing — and both directions are unsound.

- **Unlogged index over logged leaves.** Crash recovery truncates the index while
  every leaf keeps its rows. Measured: 60 rows in the leaves, **0 entries**, the
  `pg_index_partition` map and the spanning marker both intact, `indisvalid`
  true, and a duplicate across two children accepted. Nothing in the catalog
  looks wrong.
- **Logged index over unlogged leaves.** Recovery truncates the leaf and the
  index keeps entries for rows that no longer exist, so a key that is gone still
  collides.

Three routes reached it: `SET UNLOGGED` on the root, `SET UNLOGGED` on a leaf,
and `INHERIT`-ing a relation of the other persistence. A declarative root cannot
— stock already refuses to make a partitioned table unlogged — so this is section
2's theme once more: the invariant exists upstream for partitioning and was never
written for inheritance.

Fixed by enforcing the invariant at both ways in. `ATPrepChangePersistence`
covers the two `SET LOGGED`/`UNLOGGED` routes, beside stock's foreign-key check,
which is there for the same reason; the backfill that every join funnels through
(`progresql_backfill_spanning_indexes_for_attached_partition`) covers `INHERIT`
and `CREATE TABLE ... INHERITS`. Two things stay allowed, and both are checked by
the tests: a hierarchy of one may change persistence, since index and table move
together and nothing else is covered; and a plain inheritance tree with no
spanning index may still mix persistence freely, which is stock behaviour.

**Cost:** none realised, and it needs a crash to bite, but `SET UNLOGGED` is an
ordinary thing to do to a bulk-load table. Note which check caught it:
`heapallindexed` reported `heap tuple (0,1) from table "pz_a" lacks matching
index tuple` — 3.1's work doing exactly its job, on the one finding here whose
damage arrives long after the command that caused it.

### 3.10 A rewrite re-inserted the subtree it had not retired — **FIXED**

The first finding of the invariant suite (§4 item 2), on its first run.

`VACUUM FULL`, `CLUSTER` and a rewriting `ALTER TABLE` all failed on a spanning
tree deeper than one level:

```
ERROR:  duplicate key value violates unique constraint "mt_g"
DETAIL:  Key (id)=(11) already exists.
```

— on a key that is unique. Id 11 is the first row of the rewritten relation's
*child*.

The rewrite retires the entries of the one relation it rewrote, then called the
join path to re-insert them. That path takes a whole **subtree**, correctly, since
`ATTACH` and `INHERIT` graft in a subtree none of which is registered yet. A
rewrite relocated exactly one relation's tuples; its descendants were untouched,
keep their `partseq` (the get-or-allocate finds a map row the clean never
deleted), and still hold their entries — so re-inserting them met the identical
entry it was about to write, under `UNIQUE_CHECK_YES`.

Present since `d561fbc5f84` (2026-06-03), the commit that added the rewrite
rebuild. **Four months, on the one operation an operator reaches for to reclaim
space, on the exact tree shape this feature exists for** — the production corpus
is a ~25-table inheritance tree. It failed loudly, so nothing was corrupted; what
it cost was the ability to compact that tree at all.

**Cost:** none to data, and it is the only finding in this document that a user
would certainly have reported. It is listed anyway because of *how* it was found.
Every earlier entry came from a pattern audit or a hand measurement, each of
which had to be thought of first. This one fell out of a suite that simply
asserts four properties after every operation — which is precisely the argument
§4 item 2 was making, now with evidence.

### 3.11 Scan counts do not mean what an operator expects — **DOCUMENTED**

`plancat.c` skips spanning indexes outright: rows live in the leaves, the root has
no storage, and the appended discriminator makes the key shape useless for
planning. A spanning index is **never** read by a query.

**Cost:** two compounding hazards. First, a broken spanning index costs *nothing*
in read performance and *everything* in enforcement — so no query ever gets
slower to warn you. Second, an operator reading "unused index, 0 scans" on a
monitoring dashboard would draw exactly the wrong conclusion and might drop it.

Writing the operator page for this corrected the statement it had been carrying,
which was wrong in both directions:

- On a **declarative** root the index is **absent from `pg_stat_user_indexes` and
  `pg_stat_all_indexes` altogether** — those views admit only tables of relkind
  `r`/`t`/`m`, and a partitioned root is `p`. It can never appear in an
  "unused indexes" report, because it does not appear at all.
  `pg_stat_get_numscans(indexrelid)` works on both kinds of root.
- On an **inheritance** root it is present and `idx_scan` is **not identically
  zero**. Query traffic never moves it, but the retirement scan that removes a
  departing leaf's entries is a real index scan and is counted: `DROP` of a leaf,
  `NO INHERIT`, and `VACUUM FULL`/`CLUSTER` of a leaf each add 1. `TRUNCATE` of a
  leaf does not.

Neither fact changes the advice, but both change what a monitoring rule can
assert. Written up in [`docs/ops/monitoring-spanning-indexes.md`](../ops/monitoring-spanning-indexes.md),
with the measurements.

### 3.12 The self-heal pathology — a warning owed to consumers

A monitoring layer paired `bt_index_check` with automatic `REINDEX` of anything
it called corrupt. `REINDEX` rebuilt the index empty; `bt_index_check` returns
clean on an empty index. **The remedy caused the damage and the check then
certified it.** It fired twice and never alarmed again, because a hollow index
passes forever.

The bug was in the consumer, but 3.1 and 3.2 together made it inevitable, and any
consumer pairing detect-with-auto-repair against this fork can reproduce it.
**Do not auto-repair a spanning index on the basis of a structural check.** Until
3.1 lands, verification and repair must not be wired to each other.

### 3.13 Non-recursive row counts against an inheritance tree

Two independent consumers each counted a root's depth-1 children and missed a
deep child holding most of the volume — one reported 1,105,275 rows against a real
1,595,088.

**Cost:** no data harm, but it makes every reading look untrustworthy even when
the verdict is sound, which is precisely how a monitor loses its audience. Two
independent parties making the identical mistake suggests the ergonomics invite
it; the corrected recipe is documented alongside the detector in
[`spanning-amcheck-heapallindexed.md`](./spanning-amcheck-heapallindexed.md).

## 4. Where the program goes next

In priority order, on the argument that absence-of-verification outranks
individual bugs:

1. ~~**Make `heapallindexed` work for spanning indexes** (3.1).~~ **Done in
   0.2.9** — the traversal was indeed already solved by `spanning_backfill_leaf`;
   the fingerprint pass now walks the same leaf set and probes instead of
   inserting. This retires 3.12 as a hazard (a structural check is no longer the
   only check available) and gives 3.13 a supported answer.
2. ~~**An invariant assertion suite** rather than symptom detection, per section
   1.~~ **Done** — `src/test/regress/sql/progresql_invariants.sql`: 24 assertion
   points over an inheritance tree (three levels) and a declarative one,
   asserting after every mutating operation that the marker is set, every
   storage-bearing leaf is mapped, there is no entry shortfall against a
   recursive row count, and `heapallindexed` passes. A healthy step prints
   nothing, so a regression names the operation, the invariant and the
   measurement.

   It found 3.10 on its first run. Two notes from building it. The obvious
   assertion, `entries == rows`, is **wrong** — `DETACH`, `TRUNCATE` and a
   rewrite leave retired entries in place by design, so only a *shortfall* is a
   failure. And the marker check earns its place from 3.6: that is the one
   finding the best available check certified as healthy, because once the marker
   is gone there is nothing left to check.
3. ~~**The `NO INHERIT` counterpart** (3.4).~~ **Done in 0.2.9.**
4. ~~**Operator-facing documentation** of 3.11 and 3.12, where someone reading a
   dashboard will meet it.~~ **Done** —
   [`docs/ops/monitoring-spanning-indexes.md`](../ops/monitoring-spanning-indexes.md).
   Writing it corrected 3.11's own claim (see there) and produced the two
   recipes that were missing: the full-index live-entry count, and the warning
   that `bt_page_items(idx, 1)` reads a single page — it reported 262 entries for
   an index of 80,000 rows, which reads as catastrophic loss and is nothing.
5. **Finish the command-surface sweep.** 3.6 came from asking of each command
   what it does to a spanning index. Covered so far: `REINDEX` (all forms),
   `CREATE INDEX`, `DROP INDEX` (incl. `CONCURRENTLY`), `CLUSTER`, `VACUUM FULL`
   on root and leaf, `TRUNCATE`, `DETACH` (incl. `CONCURRENTLY`), `NO INHERIT`,
   `ATTACH`, `INHERIT`, `DROP TABLE`, `ALTER COLUMN TYPE` (3.8), `ADD`/`DROP`/
   `RENAME COLUMN`, `ALTER INDEX RENAME`, `SET TABLESPACE`, `SET ACCESS METHOD`,
   `SET LOGGED`/`UNLOGGED` (3.9), `ADD COLUMN` with a volatile default,
   `ALTER INDEX ... ATTACH PARTITION` (stock refuses it on an index),
   `pg_upgrade` (covered by `src/bin/pg_upgrade/t/007_spanning_upgrade.pl`), and
   `pg_restore` section ordering — verified clean for all four of the orders
   worth trying: the normal pre-data/data/post-data, the adversarial
   pre-data/post-data/data where the index exists before the rows arrive, a
   plain text dump through `psql`, and `--schema-only` followed by
   `--data-only`. Each restored 70 of 70 entries with the map, the marker,
   enforcement and `heapallindexed` all intact.

   **The sweep is complete.** Three results from it are worth not
   rediscovering. A rewrite that does *not* re-create the index is safe, because
   `reindex_relation` repopulates a spanning index correctly — that is why `SET
   UNLOGGED` and `SET ACCESS METHOD` were fine where `ALTER COLUMN TYPE` was
   not. An entry count of twice the row count after a rewrite is **not** a
   defect: it is live entries plus retired `LP_DEAD` ones, and it stays put
   across repeated rewrites rather than growing. And `007_spanning_upgrade.pl`
   was missing from the gate this program had been running, which is how it
   went unrun for a day of changes that touched the binary-upgrade path's
   neighbourhood; the README now lists all seven suites.

## 5. The durable lesson

Three were found by measuring an invariant by hand, one by a suite that asserts
those invariants automatically, and the rest by auditing for a pattern or sweeping
the command surface. **None** by a report from the field. A feature whose failures are silent by construction cannot be hardened by
waiting — only by asserting, and by asking of every new behaviour what the
inheritance case does, what the undo does, and which sibling entry points reach
the same code.

One corollary earned the hard way in 3.6: **a check can only see failures that
leave the thing it checks intact.** The detector built in 0.2.9 to catch a hollow
spanning index passes cleanly on an index that stopped being spanning, because
there is then nothing for it to check. Verification has to assert that the object
is still the object.
