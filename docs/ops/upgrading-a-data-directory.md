# Moving an existing data directory to a newer ProgreSQL build

Swapping the binaries under a live cluster — a container image swap, a `brew upgrade`, a
new `make install` — is safe only when the new build's catalog layout matches what created
the data directory. This is the procedure for checking that, and for the swap itself.

Applies to a server-only upgrade (same `PGDATA`, same major PostgreSQL base). Changing the
PostgreSQL base version (18 → 19) is a `pg_upgrade` job and is not covered here.

## 1. Check compatibility before stopping anything

All five checks are read-only. Run them against the *running* cluster.

```sql
-- 1. Catalog version. Must be identical to the new build's CATALOG_VERSION_NO
--    (src/include/catalog/catversion.h). If it differs, a binary swap is not
--    possible: that is a dump/restore or pg_upgrade.
SELECT pg_control_system();

-- 2. Fork builtins. See the warning below — this is the check people skip.
SELECT proname FROM pg_proc
 WHERE proname IN ('progresql_version', 'pg_index_is_global',
                   'pg_index_global_columns', 'pg_drain_spanning_index')
 ORDER BY proname;

-- 3. Locale provider. The published images and the Homebrew formula are built
--    --without-icu. A cluster or database using the ICU provider CANNOT start
--    under them: expect 'ICU is not supported in this build'.
SELECT datname, datlocprovider, datcollate, datctype FROM pg_database;
SELECT DISTINCT collprovider FROM pg_collation;

-- 4. Installed extension versions, so you know what needs ALTER EXTENSION after.
SELECT extname, extversion FROM pg_extension ORDER BY extname;

-- 5. Spanning catalogs are present and the expected shape.
\d pg_index_partition
SELECT count(*) FROM pg_index_partition;
```

Also record, for rollback: the image tag or keg version currently running, and
`SELECT slot_name, plugin, confirmed_flush_lsn FROM pg_replication_slots;` plus
`SELECT subname, subenabled FROM pg_subscription;` on every node of a replication mesh.

### ⚠ The fork builtins can be missing even when the catalog version matches

`progresql_version()`, `pg_index_is_global()` and `pg_index_global_columns()` were added
in **0.2.0** and `pg_drain_spanning_index()` earlier, each as a built-in function in
`pg_proc.dat` — but **0.2.0 did not bump `CATALOG_VERSION_NO`**. Built-in functions are
written into `pg_proc` by `initdb` and never appear afterwards, so:

- a data directory created by **0.1.0 or earlier** has no rows for them;
- the catalog version still matches, so a newer server **starts without complaint**;
- every call then fails with `function pg_index_is_global(...) does not exist`.

That function is what client tooling uses to detect a spanning index (the
`active_record-progresql` mesh dialect calls it), so the failure shows up as a consumer
reporting a healthy index as unverifiable, not as a server error.

Check 2 above is the test. If rows are missing, pick one:

- **Dump and restore** into a cluster initialised by the new build. Correct, and the only
  option that leaves `pg_proc` exactly as `initdb` would.
- **Declare the functions by hand.** They are `LANGUAGE internal`, so the symbols are
  already in the new binary and can be bound to fresh OIDs:

  ```sql
  CREATE FUNCTION progresql_version() RETURNS text
      AS 'progresql_version' LANGUAGE internal STRICT IMMUTABLE PARALLEL SAFE;
  CREATE FUNCTION pg_index_is_global(regclass) RETURNS boolean
      AS 'pg_index_is_global' LANGUAGE internal STRICT STABLE PARALLEL SAFE;
  CREATE FUNCTION pg_index_global_columns(regclass) RETURNS text[]
      AS 'pg_index_global_columns' LANGUAGE internal STRICT STABLE PARALLEL SAFE;
  ```

  Faster and avoids a reload, but these live in whatever schema you create them in and
  will collide with the real built-ins after a later dump/restore. Treat it as a stopgap
  and note it where the next operator will see it.

## 2. The swap

1. **Rehearse on a copy.** Snapshot or clone the data directory (on ZFS,
   `zfs snapshot` then `zfs clone`) and run the whole procedure against the clone on a
   spare port first. Never rehearse on the live directory.
2. **Quiesce.** Stop the application writers. On a replication mesh, leave the
   subscriptions alone — do not drop or disable them; they resume from their stored
   origin after restart.
3. **Clean shutdown.** `pg_ctl -D <dir> -m fast stop`, or stop the container. Confirm
   the cluster is down cleanly: `pg_controldata <dir>` must report
   `Database cluster state: shut down`. A swap after an immediate or crashed shutdown
   recovers under the new binary — avoid it; you want recovery under the build that
   wrote the WAL.
4. **Swap the binaries only.** New image tag or new keg; same `PGDATA`, same port, same
   owning uid. Pin an exact version (`18.3-0.2.15`), not a moving tag, so a rollback is
   a known target.
5. **Start and verify, in this order:**

   ```sql
   SELECT progresql_version();         -- the new version
   SELECT count(*) FROM pg_index_partition;  -- spanning map intact
   SELECT slot_name, active FROM pg_replication_slots;
   SELECT subname, subenabled FROM pg_subscription;
   ```

   Then confirm replication is actually moving again (lag falling, not just slots
   present).
6. **Verify every spanning index.** A binary swap does not touch index contents, so any
   entry missing before is still missing:

   ```sql
   CREATE EXTENSION IF NOT EXISTS amcheck;
   SELECT bt_index_check(indexrelid, true)   -- heapallindexed
     FROM pg_index WHERE pg_index_is_global(indexrelid);
   ```

   `REINDEX` whatever that flags. On **0.2.9 or later** `REINDEX` is safe with writes
   live; on earlier builds it is not — see the CHANGELOG for 0.2.9. This is the step that
   matters when upgrading *from* a pre-0.2.9 build, because those builds could leave
   entries missing.

## 3. Rollback

Rolling back the image or keg is enough *only* while nothing has been written under the
new build that the old one cannot read. For a server-only swap within the same catalog
version that is normally true, but the dependable rollback is the snapshot taken in step
1 — restore it and start the old version.

Decide the rollback trigger before starting: usually "the cluster does not reach
`SELECT 1` within N minutes" or "replication lag does not begin falling". Do not debug a
production cluster forward through a failed swap when a snapshot is one command away.

## 4. Why a straight binary swap usually works here

ProgreSQL releases carry the catalog version `202606031` from 0.1.0 through 0.2.15 — the
spanning catalogs (`pg_index_partition`, `pg_spanning_drainq`, `pg_spanning_seq`) and the
`pg_index.indnuniqatts` column all landed before 0.1.0. The one catalog change since is the
three built-in functions 0.2.0 added to `pg_proc` without a bump (§1), so the catalog version
cannot tell 0.1.0 from 0.2.x. Other releases have been bug fixes in C.

Because of that missed bump, nothing stops an **older** binary from opening data written by a
newer release, and that direction is never safe: 0.1.0 starts on a 0.2.x directory but has no
code behind its `pg_proc` rows, and any release brings back the index bugs fixed after it. Check
`SELECT progresql_version()` on the running server, and never start a binary older than that.

The other exception is a locally built image, whose provenance is unknown — a build from an
uncommitted working tree can differ from any released version while still reporting a
matching catalog version. For a locally built image, run check 5.
