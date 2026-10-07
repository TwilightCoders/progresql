# Monitoring a spanning (GLOBAL) index

A spanning index breaks three assumptions that ordinary index monitoring is built
on. Each one leads a reasonable operator to a wrong conclusion, and two of them
have already caused damage in production. This page is what to watch, what the
numbers mean, and what not to do.

Everything below was measured on a build of the current `progresql-c1` branch,
which reports `progresql_version() = 0.2.9` plus the fixes listed under
*Unreleased* in `CHANGELOG.md`. Where behaviour depends on which of those a
cluster has, it says so.

## 1. It is never read by a query, so scan counts do not mean what they usually do

The planner skips spanning indexes outright: the rows live in the leaves, the
index exists only to enforce uniqueness across them. No query will ever use one.
What the statistics views do with that depends on the root:

| root | in `pg_stat_user_indexes` / `pg_stat_all_indexes`? |
|---|---|
| declarative (`PARTITION BY`, relkind `p`) | **absent entirely** — those views admit only tables of relkind `r`/`t`/`m` |
| table inheritance (relkind `r`) | present, with `idx_scan` |

So on a declarative root the index is **invisible** to index-statistics
monitoring: it will never show up in an "unused indexes" report, and a query that
inventories indexes through `pg_stat_*` will not see it at all. Use
`pg_stat_get_numscans(indexrelid)`, which works on both, or the inventory query
in §2.

On an inheritance root, `idx_scan` is **not** identically zero, which is the part
worth knowing. Query traffic never increments it, but maintenance that retires a
departing leaf's entries performs a genuine index scan and is counted. Measured:

| operation | `idx_scan` |
|---|---|
| `INSERT` / `UPDATE` / `DELETE`, including a rejected duplicate | unchanged |
| `SELECT` by the spanning key, `EXPLAIN` | unchanged |
| `VACUUM` of a leaf, `bt_index_check`, `REINDEX` | unchanged |
| `TRUNCATE` of a leaf | unchanged |
| `DROP` of a leaf | **+1** |
| `ALTER TABLE ... NO INHERIT` | **+1** |
| `VACUUM FULL` / `CLUSTER` of a leaf | **+1** |

The practical rules:

- **Never drop a spanning index because a dashboard calls it unused.** It is
  always unused by that measure and always load-bearing.
- **Do not read a non-zero `idx_scan` as evidence a query used it.** It counts
  maintenance, never reads.
- **Do not alert on `idx_scan = 0`** for these indexes. Zero is the healthy
  steady state.

## 2. Finding every spanning index

`pg_index_is_global(regclass)` is the supported test. The join to `pg_stat_*` has
to be a `LEFT JOIN`, for the reason in §1 — a declarative root contributes no row.

```sql
SELECT c.relname                                    AS index,
       t.relname                                    AS root,
       t.relkind,
       (SELECT count(*) FROM pg_index_partition p
         WHERE p.indpartidxid = i.indexrelid)       AS leaves,
       pg_stat_get_numscans(i.indexrelid)           AS scans,
       pg_size_pretty(pg_relation_size(i.indexrelid)) AS size
  FROM pg_index i
  JOIN pg_class t ON t.oid = i.indrelid
  JOIN pg_class c ON c.oid = i.indexrelid
 WHERE pg_index_is_global(i.indexrelid)
 ORDER BY 1;
```

`leaves` is the number of tables the index currently covers. A leaf with no row
in `pg_index_partition` holds rows the index cannot describe; §3 reports that.

## 3. Verifying one — the only check that works

```sql
CREATE EXTENSION IF NOT EXISTS amcheck;
SELECT bt_index_check(i.indexrelid, heapallindexed => true)
  FROM pg_index i
 WHERE pg_index_is_global(i.indexrelid);
```

**`heapallindexed => true` is not optional here.** It defaults to false, and the
structural check alone passes on a spanning index that is *completely empty* — an
empty btree is perfectly well-formed. Every silent failure this feature has had
was invisible to the default call.

Two traps:

- **`bt_index_check` returns `void`.** Success is no output. `WHERE
  bt_index_check(...) IS NULL` is not a test of anything — it is true whenever the
  function did not raise, which is exactly the "passed" case. If it finds
  corruption it raises an error; that is the signal.
- **It cannot see an index that stopped being a spanning index.** With the marker
  gone, amcheck verifies it the ordinary way — against the root's own, usually
  empty, heap — and passes. `pg_index_is_global` flipping to false is therefore
  worth watching in its own right. (The one operation that did that,
  `REINDEX ... CONCURRENTLY`, is refused by the *Unreleased* fixes in
  `CHANGELOG.md`; on 0.2.9 and earlier it is not.)

## 4. Cross-checking entries against rows

Useful as an independent reading when amcheck says something surprising.

A root's row count already recurses through inheritance, which is the count you
want. `ONLY` gives the root's own rows and is almost never what you mean — two
separate consumers have reported a tree's size as its depth-1 children and
missed a deep child holding most of the volume.

```sql
SELECT count(*) FROM my_root;        -- the whole tree
SELECT count(*) FROM ONLY my_root;   -- just the root's own rows
```

For the index side, count live entries across **every leaf page**:

```sql
CREATE EXTENSION IF NOT EXISTS pageinspect;

WITH blks AS (
  SELECT b AS blkno
    FROM generate_series(1, (pg_relation_size('my_root_gidx')
                             / current_setting('block_size')::bigint) - 1) AS b
)
SELECT count(*) AS live_entries
  FROM blks
  CROSS JOIN LATERAL bt_page_stats('my_root_gidx', blks.blkno::int) st
  CROSS JOIN LATERAL bt_page_items('my_root_gidx', blks.blkno::int) it
 WHERE st.type = 'l' AND NOT it.dead;
```

**Do not use `bt_page_items(idx, 1)` on its own.** It reads one page. On an index
of 80,000 rows it returned 262 — a number that looks like a catastrophic
shortfall and is simply the first leaf page. The query above returned exactly
80,000, and exactly 60,000 after deleting 20,000 rows and vacuuming.

### Size and entry count after a rewrite

An entry count of roughly twice the row count right after a leaf rewrite
(`VACUUM FULL`, `CLUSTER`, a rewriting `ALTER TABLE`) is **expected and not
bloat**: the leaf's old entries are retired by an `LP_DEAD` hint and reclaimed
lazily, so both sets are briefly present. It is bounded — repeated rewrites hold
at the same figure rather than growing. Filter on `NOT it.dead`, as above, and the
count matches the rows.

## 5. Never pair a check with an automatic repair

A monitoring layer once ran `bt_index_check` and automatically `REINDEX`ed
anything it called corrupt. On the build of the day `REINDEX` rebuilt the index
**empty**, and the structural check then returned clean on the empty index. The
remedy caused the damage and the check certified it. It fired twice and never
alarmed again, because a hollow index passes forever.

Both underlying defects are fixed, but the shape of the mistake is not specific
to them: **do not wire detect-and-repair together on this index class.** Have the
check page a human. A spanning index is never in the read path, so there is no
latency argument for repairing it unattended.

## 6. `REINDEX` — and why a `CONCURRENTLY` sweep silently skips it

`REINDEX INDEX <spanning index>` is correct and safe with writes live, as of
0.2.9: it locks every leaf in `ShareLock` for the duration and reads them the way
a stock index build reads its table.

`CONCURRENTLY` is not supported, because the concurrent paths build a replacement
from the index's own relation and a spanning index's rows are not there.

- `REINDEX INDEX ... CONCURRENTLY` **errors**.
- `REINDEX TABLE` / `SCHEMA` / `DATABASE CONCURRENTLY` **skip it with a
  warning** and rebuild everything else.

That second line is the operational consequence: **a routine concurrent reindex
sweep never rebuilds your spanning indexes.** If a maintenance job uses
`CONCURRENTLY`, the spanning indexes need a separate, explicit
`REINDEX INDEX` without it, and the job should not treat its own success as
covering them.

The skip-with-a-warning behaviour is one of the *Unreleased* fixes in
`CHANGELOG.md`. **On 0.2.9 and earlier these forms did not skip** — they rebuilt
the index as an ordinary unique index on `(key, tableoid)`, empty and marked
valid, with its whole `pg_index_partition` map deleted, and reported success. If a
cluster on such a build has ever run a concurrent reindex sweep, check
`pg_index_is_global` and §3 rather than assuming.

## 7. One persistence per hierarchy

A spanning index and every table it covers must be logged or unlogged together.
The operations that would split them (`SET LOGGED`/`UNLOGGED` on a covered table,
or joining one of the opposite persistence) are refused by the *Unreleased* fixes
in `CHANGELOG.md`. The reason, which still matters on an earlier build: an unlogged index over logged leaves is truncated
by crash recovery while the leaves keep every row, leaving the index empty with
its map and marker intact and uniqueness unenforced. `heapallindexed` reports it;
nothing else does.

## 8. What to actually alert on

| signal | meaning |
|---|---|
| `bt_index_check(..., heapallindexed => true)` raises | real: investigate, do not auto-repair |
| `pg_index_is_global` false for an index you expect to span | the index has stopped enforcing anything |
| a leaf with no `pg_index_partition` row | its rows are not covered; §3 reports it |
| live entries ≠ recursive row count | real; cross-check with §4 before acting |
| `idx_scan = 0` | **normal.** Not a signal. |
| index absent from `pg_stat_user_indexes` | **normal** on a declarative root. Not a signal. |

## See also

- `README.md` → Limitations, for the design constraints behind all of this.
- `docs/ops/upgrading-a-data-directory.md` for moving a cluster to a newer build.
- `docs/plans/spanning-amcheck-heapallindexed.md` for the detector's design and a
  `pageinspect`-only substitute.
