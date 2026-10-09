# Spanning-index stress / soak harness

`spanning_soak.sh` is the scale/concurrency counterpart to the deterministic
spanning suites (`src/test/regress/sql/progresql_*`, the isolation specs
`spanning-unique` / `spanning-detach`, and the recovery / subscription /
pg_upgrade TAP tests). It exists because **a functional test only catches what it
asserts** — silent corruption has to be caught by an independent oracle run over
a stressed system — here, the cross-partition uniqueness race that the
`LOCKTAG_SPANNING_KEY` value lock closes.

## What it does

Spins up a throwaway cluster, hammers a spanning-indexed partitioned table with
concurrent DML via `pgbench`, then checks **two independent oracles**:

1. **The application invariant** — no cross-partition duplicates on *either*
   spanning key. The table carries an `int` `PRIMARY KEY (id) GLOBAL` **and** a
   `text` `UNIQUE (tag) GLOBAL` (with `tag = 't'||id`), so one logical key is
   enforced by two spanning indexes — and the text key exercises the
   collation-aware hash in the `LOCKTAG_SPANNING_KEY` value lock.
2. **`amcheck`** — `bt_index_check` + `bt_index_parent_check` on every spanning
   index, to catch *structural / ordering* corruption.

> **Why both?** `amcheck` validates that the btree is well-ordered on its actual
> key `(user_cols…, partseq)`. A cross-partition duplicate is well-ordered at that
> level — the violation is only at the *user-key* level — so **`amcheck` passes
> even with duplicates present** (a build without the value lock fails the
> invariant while `amcheck` reports OK). The invariant catches the uniqueness
> violation; `amcheck` catches the page/ordering corruption faulty insert
> positioning would cause. Neither alone is sufficient.

The workload mix is weighted toward the dup-producing operations (single INSERT +
cross-partition MOVE of a contended key), with DELETE / batch-INSERT / HOT-UPDATE
for path coverage. **Autovacuum is disabled on purpose**: under heavy churn a hot
key's dead spanning entries must be allowed to accumulate so its run grows across
btree leaf pages — that is the geometry the race needs (two same-user-key inserts
into different partitions landing on *different* pages, so the stock leaf-page
write lock no longer serializes them). Aggressive autovacuum keeps the run on one
page and masks the race; a real workload hits the condition transiently between
vacuum cycles.

## Usage

```sh
# default: reliable detector (16 clients, 60s, idspace 500, 4 partitions)
src/test/spanning/spanning_soak.sh

# crash-recovery torture: kill -9 mid-load on a durable cluster, recover, verify
src/test/spanning/spanning_soak.sh --crash

# milder, more "realistic" soak (wider key space, fewer clients)
src/test/spanning/spanning_soak.sh --clients 8 --idspace 50000 --secs 300

# deferred-drain path: autovacuum-driven coalesced drains under load,
# verifying every --round-secs (long runs)
src/test/spanning/spanning_soak.sh --defer-vacuum --autovacuum on \
    --secs 21600 --round-secs 600

# deferred local-index path: per-leaf local index + heapallindexed amcheck
src/test/spanning/spanning_soak.sh --defer-vacuum --autovacuum on --local-index

# DDL-vs-drain: drop/recreate the tag spanning index under load + drains
src/test/spanning/spanning_soak.sh --defer-vacuum --autovacuum on --ddl-churn

# connection churn: extra clients that reconnect every txn (-C)
src/test/spanning/spanning_soak.sh --churn 8
```

Flags:

| flag | meaning |
|---|---|
| `--clients N` / `--jobs N` / `--secs N` | persistent pgbench clients / threads / duration |
| `--partitions N` / `--idspace N` | partition count / user-key space (tight = stronger detector) |
| `--autovacuum on\|off` | off (default) is the race detector; on bounds bloat for long runs + drives the deferred drain |
| `--round-secs N` | verify every N seconds (catch corruption when it happens, not just at the end) |
| `--churn N` | N extra clients that open a fresh connection per txn (`pgbench -C`) |
| `--defer-vacuum` | `spanning_defer_vacuum=on` — soak the coalesced-drain path |
| `--local-index` | add a per-leaf local index + `heapallindexed` amcheck it (the deferred local-index oracle) |
| `--ddl-churn` | drop/recreate the tag spanning index under load (the drain-vs-DROP oracle) |
| `--crash` | kill -9 mid-load on a durable (fsync) cluster, recover, then verify |
| `--keep` / `--bindir DIR` | keep the throwaway cluster / point at a specific `bin/` |

Exit status is 0 only if every oracle passes. Run against an `--enable-cassert`
build so backend assertions are a third oracle.

The defaults are tuned to be a **detector**, not a gentle soak: a tight key space
+ high client count maximizes same-key cross-partition collisions. Widen
`--idspace` / drop `--clients` for a longer realistic run.

## Validated as a real oracle

A soak that cannot fail proves nothing, so the harness was checked against a
build without the value lock: at idspace 100–300 with 16–24 clients it reports
duplicate ids and tags within 30 seconds, while the same settings (and
`--crash`) pass with zero duplicates and clean `amcheck` on a build with it.

## How this maps to how PostgreSQL itself is tested at scale

PostgreSQL does not run beta in production. It (a) runs the deterministic suites
on a ~100-machine buildfarm + Cirrus CI for every commit; (b) makes races
deterministic with the isolation tester and **injection points**
(`--enable-injection-points`); (c) **stresses, then verifies with independent
oracles** — `amcheck`, page checksums, assertions — rather than trusting "it
didn't crash"; (d) fuzzes with `sqlsmith`; (e) runs torture builds
(`--enable-cassert`, `debug_discard_caches` / `CLOBBER_CACHE_ALWAYS`, valgrind,
ASAN/UBSan); and (f) ships a long opt-in beta. This harness is item (c) for the
spanning feature. A natural complement (item b) is a `--enable-injection-points`
isolation test that wedges two backends into the exact check/insert window for a
*deterministic* concurrency proof — not yet added.
