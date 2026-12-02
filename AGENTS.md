# ProgreSQL

A PostgreSQL 18 fork that adds `GLOBAL` (spanning) unique indexes. The working branch is
`progresql-c1`; spanning is a patch series on top of the upstream fork point.

## The core feature: inheritance plus partitioning plus one GLOBAL index

The point of the fork is **table inheritance at the top, time-partitioned or bucketed leaves
below, and one `GLOBAL` index enforcing uniqueness across all of it**: across time buckets
and across typed children. It is implemented and tested. It is not frozen and not
"structurally impossible": a gap in this area is an enumeration bug in the fork, not a
PostgreSQL limit.

How it works:
- The discriminator (`partseq`) resolves to any leaf relation. Enumeration and leaf-to-root
  resolution walk the full `pg_inherits` tree rather than assuming single-level declarative
  partitioning.
- Build and backfill use `find_all_inheritors`, so every storage leaf at any depth is
  covered.
- Leaf-to-root goes through `progresql_spanning_ancestors()` (`spanning.h`), a generic
  upward `pg_inherits` walk that handles multiple inheritance and detach-pending.
- Executor hooks gate on `RelationHasSpanningAncestor`, not `relispartition`. The `GLOBAL`
  gate admits inheritance parents. Heap-drop cleanup gates on
  `relispartition || has_superclass`, for OID-reuse safety.
- Multi-level declarative partitioning works by the same path.

Covered: build-time and live INSERT/UPDATE enforcement; `CREATE ... INHERITS`;
`ALTER ... INHERIT` (backfill plus attach-time duplicate rejection); `NO INHERIT`; dropping
a leaf; VACUUM over inheritance leaves; dump/restore; crash recovery; master-to-master
logical replication. The regression suite for it is `progresql_inherit`.

## Logical replication with inheritance

Inheritance children are separate logical tables. Publish each leaf explicitly
(`FOR TABLE leaf1, leaf2, ...`, without `publish_via_partition_root`) and set
`REPLICA IDENTITY FULL` on every leaf. `docs/disaster-recovery.md` covers why the leaves
need it.
