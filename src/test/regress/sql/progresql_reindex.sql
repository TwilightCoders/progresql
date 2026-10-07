--
-- ProgreSQL: REINDEX of a spanning (GLOBAL) index
--
-- btbuild deliberately skips the root heap scan for ANY spanning index
-- (nbtsort.c), because a leaf's rows must carry a partseq discriminator that the
-- ordinary build callback would not store.  Repopulating from the leaf set is
-- therefore not an optimisation -- it is the only thing that puts entries in the
-- index at all.
--
-- The failure this pins was silent: the repopulation was gated on the ROOT's
-- relkind being RELKIND_PARTITIONED_TABLE, so a spanning index rooted on an
-- ordinary INHERITS parent was rebuilt EMPTY.  Cross-child uniqueness was then
-- unenforced, and because an empty btree is structurally valid, amcheck
-- reported it clean -- the verification path could not observe the failure the
-- operation caused.
--

-- ------------------------------------------------------- inheritance root
CREATE TABLE rx (id int NOT NULL, v text);
CREATE TABLE rx_a (x text) INHERITS (rx);
CREATE TABLE rx_b (y text) INHERITS (rx);
CREATE UNIQUE INDEX rx_id_global ON rx (id) GLOBAL;
INSERT INTO rx_a (id, v, x) SELECT g, 'a', 'x' FROM generate_series(1, 100) g;
INSERT INTO rx_b (id, v, y) SELECT 100 + g, 'b', 'y' FROM generate_series(1, 100) g;
-- an inheritance root has storage of its own; those rows must be indexed too
INSERT INTO rx (id, v)      SELECT 200 + g, 'root' FROM generate_series(1, 50) g;

REINDEX INDEX rx_id_global;

-- the index must not be empty afterwards
SELECT pg_relation_size('rx_id_global') > 8192 AS repopulated;

-- cross-child uniqueness still enforced
INSERT INTO rx_b (id, v, y) VALUES (1, 'dup', 'y');
-- and against the root's own rows
INSERT INTO rx_a (id, v, x) VALUES (201, 'dup', 'x');
-- a genuinely new key is still accepted
INSERT INTO rx_a (id, v, x) VALUES (9001, 'new', 'x');

-- REINDEX TABLE reaches the same path
REINDEX TABLE rx;
SELECT pg_relation_size('rx_id_global') > 8192 AS still_populated;
INSERT INTO rx_b (id, v, y) VALUES (2, 'dup', 'y');

-- CONCURRENTLY is unsupported and must be refused, not silently hollow the index
REINDEX INDEX CONCURRENTLY rx_id_global;

-- ------------------------------------------------------- declarative root
CREATE TABLE rp (id int NOT NULL, t date NOT NULL, PRIMARY KEY (id) GLOBAL)
  PARTITION BY RANGE (t);
CREATE TABLE rp_a PARTITION OF rp FOR VALUES FROM ('2025-01-01') TO ('2026-01-01');
CREATE TABLE rp_b PARTITION OF rp FOR VALUES FROM ('2026-01-01') TO ('2027-01-01');
INSERT INTO rp SELECT g, '2025-06-01' FROM generate_series(1, 100) g;

REINDEX INDEX rp_pkey;
SELECT pg_relation_size('rp_pkey') > 8192 AS repopulated;
INSERT INTO rp VALUES (1, '2026-06-01');   -- cross-partition dup, must fail
REINDEX INDEX CONCURRENTLY rp_pkey;

-- ------------------------------------------------- rewrite (VACUUM FULL etc.)
-- A table rewrite moves every TID, so the spanning index's entries for that leaf
-- must be retired and rebuilt.  That was gated on relispartition -- true only for
-- DECLARATIVE partitions -- so an INHERITS child kept pre-rewrite entries: the
-- uniqueness probe would follow one into a block compaction had removed and raise
-- a bare "could not read blocks" error from an ordinary INSERT, and a deleted key
-- could never be reused.
CREATE TABLE rw (id int NOT NULL, v text);
CREATE TABLE rw_c (x text) INHERITS (rw);
CREATE UNIQUE INDEX rw_g ON rw (id) GLOBAL;
INSERT INTO rw_c (id, v, x) SELECT g, 'a', 'x' FROM generate_series(1, 600) g;
DELETE FROM rw_c WHERE id % 2 = 0;          -- leave gaps so compaction shifts TIDs
VACUUM rw, rw_c;

VACUUM FULL rw_c;

-- a surviving row whose TID moved: must be a clean duplicate error, not an I/O error
INSERT INTO rw_c (id, v, x) VALUES (599, 'dup', 'x');
-- a deleted id must be reusable, not permanently claimed by a stale entry
INSERT INTO rw_c (id, v, x) VALUES (2, 'reuse', 'x');
SELECT count(*) FROM rw WHERE id = 2;
-- cross-leaf enforcement still holds after the rewrite
INSERT INTO rw (id, v) VALUES (599, 'dup');

-- ------------------------------------------------------- parallel index build
-- btbuild's skip of the root heap scan lives only on the SERIAL path; the
-- parallel heap scan has no such guard.  A declarative root is excluded already
-- (no storage to scan), but an inheritance root has storage, so a parallel build
-- would index its rows with the ordinary callback -- storing the raw tableoid
-- rather than a partseq -- and the backfill would then index them again, leaving
-- a malformed duplicate per root row.  The GUCs below make a small table
-- parallel-eligible so the guard is actually exercised.
CREATE TABLE pb (id int NOT NULL, v text);
CREATE TABLE pb_c (x text) INHERITS (pb);
INSERT INTO pb (id, v)      SELECT g, 'r' FROM generate_series(1, 5000) g;
INSERT INTO pb_c (id, v, x) SELECT 100000 + g, 'c', 'x' FROM generate_series(1, 50) g;
SET min_parallel_table_scan_size = 0;
SET max_parallel_maintenance_workers = 2;

CREATE UNIQUE INDEX pb_g ON pb (id) GLOBAL;

-- one entry per row, not two
SELECT (SELECT count(*) FROM pb) AS rows,
       (SELECT count(*) FROM pb WHERE id = 1) AS one_row;
INSERT INTO pb_c (id, v, x) VALUES (1, 'dup', 'x');   -- root row, dup from child
INSERT INTO pb (id, v) VALUES (100001, 'dup');        -- child row, dup from root
RESET min_parallel_table_scan_size;
RESET max_parallel_maintenance_workers;

-- ------------------------------------------------------- HOT-updated rows
-- Every path that fills a spanning index from existing rows (CREATE / ADD
-- CONSTRAINT, REINDEX, INHERIT, ATTACH, and the post-rewrite rebuild) must index
-- a HOT-updated row at its HOT chain's root TID, as a stock build does.  An
-- MVCC scan indexed it at the heap-only tuple's own TID instead; no index fetch
-- can follow such a TID, so the uniqueness probe treated the row as gone and
-- accepted a duplicate of its key.  "v" is not a key column, so each UPDATE
-- below is HOT.
CREATE TABLE ht (id int NOT NULL, v int);
CREATE TABLE ht_a () INHERITS (ht);
CREATE TABLE ht_b () INHERITS (ht);
INSERT INTO ht_a SELECT g, 0 FROM generate_series(1, 10) g;
UPDATE ht_a SET v = 1 WHERE id = 1;
ALTER TABLE ht ADD PRIMARY KEY (id) GLOBAL;
INSERT INTO ht_b VALUES (1, 9);                  -- dup (ADD CONSTRAINT)
UPDATE ht_a SET v = 1 WHERE id = 2;
REINDEX INDEX ht_pkey;
INSERT INTO ht_b VALUES (2, 9);                  -- dup (REINDEX INDEX)
UPDATE ht_a SET v = 1 WHERE id = 3;
REINDEX TABLE ht;
INSERT INTO ht_b VALUES (3, 9);                  -- dup (REINDEX TABLE)
CREATE TABLE ht_x (id int NOT NULL, v int);
INSERT INTO ht_x SELECT g, 0 FROM generate_series(101, 110) g;
UPDATE ht_x SET v = 1 WHERE id = 101;
ALTER TABLE ht_x INHERIT ht;
INSERT INTO ht_b VALUES (101, 9);                -- dup (INHERIT)
UPDATE ht_x SET v = 2 WHERE id = 102;
VACUUM FULL ht_x;
INSERT INTO ht_b VALUES (102, 9);                -- dup (rewrite)
SELECT count(*) AS rows FROM ht;

CREATE TABLE hd (id int NOT NULL, k int NOT NULL, v int,
    PRIMARY KEY (id) GLOBAL) PARTITION BY LIST (k);
CREATE TABLE hd0 PARTITION OF hd FOR VALUES IN (0);
CREATE TABLE hd1 (id int NOT NULL, k int NOT NULL, v int);
INSERT INTO hd1 SELECT g, 1, 0 FROM generate_series(1, 10) g;
UPDATE hd1 SET v = 1 WHERE id = 1;
ALTER TABLE hd ATTACH PARTITION hd1 FOR VALUES IN (1);
INSERT INTO hd VALUES (1, 0, 9);                 -- dup (ATTACH)
UPDATE hd1 SET v = 1 WHERE id = 2;
REINDEX INDEX hd_pkey;
INSERT INTO hd VALUES (2, 0, 9);                 -- dup (REINDEX, declarative)
SELECT count(*) AS rows FROM hd;

DROP TABLE hd CASCADE;
DROP TABLE ht CASCADE;
DROP TABLE pb_c, pb CASCADE;
DROP TABLE rw_c, rw CASCADE;
DROP TABLE rx_a, rx_b, rx CASCADE;
DROP TABLE rp CASCADE;

-- ------------------------------------------------- CONCURRENTLY is refused
-- The concurrent index paths build the replacement from the index's own
-- relation and never reach the spanning repopulation step, so there is nothing
-- for them to find: a spanning index's rows are in the leaves.  REINDEX
-- CONCURRENTLY went further and rewrote pg_index without the spanning marker,
-- degrading a GLOBAL index into a plain unique index on (key, tableoid) --
-- empty, indisvalid, and with its whole partseq map deleted.  Nothing reported
-- it, because once the marker is gone amcheck verifies the ordinary way,
-- against the root's own (empty) heap, and passes.
--
-- REINDEX INDEX names the index, so it errors.  The TABLE/SCHEMA/DATABASE
-- forms skip it with a warning instead, as stock does for an exclusion
-- constraint, so one spanning index cannot abort a whole sweep -- and the
-- table's other indexes must still be rebuilt.
CREATE TABLE cc (id int NOT NULL, k int NOT NULL);
CREATE TABLE cc_a () INHERITS (cc);
CREATE TABLE cc_b () INHERITS (cc);
INSERT INTO cc_a SELECT g, 1 FROM generate_series(1, 20) g;
INSERT INTO cc_b SELECT g, 2 FROM generate_series(21, 40) g;
CREATE UNIQUE INDEX CONCURRENTLY cc_gidx ON cc (id) GLOBAL;
CREATE UNIQUE INDEX cc_gidx ON cc (id) GLOBAL;
CREATE INDEX cc_k ON cc (k);
CREATE TEMP TABLE cc_before AS
    SELECT relname, relfilenode FROM pg_class
     WHERE relname IN ('cc_gidx', 'cc_k');
REINDEX INDEX CONCURRENTLY cc_gidx;
REINDEX TABLE CONCURRENTLY cc;
-- the marker, the partseq map and the entries all survive
SELECT pg_index_is_global('cc_gidx'::regclass) AS still_global,
       (SELECT count(*) FROM pg_index_partition
         WHERE indpartidxid = 'cc_gidx'::regclass) AS map_rows;
SELECT b.relname, b.relfilenode <> c.relfilenode AS rebuilt
  FROM cc_before b JOIN pg_class c USING (relname) ORDER BY b.relname;
INSERT INTO cc_b VALUES (1, 2);                  -- dup: enforcement intact
SELECT count(*) AS rows FROM cc;
DROP TABLE cc_a, cc_b, cc CASCADE;

-- ------------------------------------------- a rewriting ALTER TABLE is refused
-- A rewriting ALTER TABLE drops the index, re-creates it with the build
-- skipped, rewrites the heap, and lets the rewrite rebuild the index from the
-- relation it rewrote.  A spanning index's entries come from the leaves
-- instead, and no step after the rewrite repopulates one.  What that produced
-- was a failure in the per-leaf rebuild finish_heap_swap runs, which fires
-- while the re-created index still has no storage: `could not read blocks
-- 0..0` for a target type with the same storage layout, and an abort of the
-- backend in slot_deform_heap_tuple for one with a different layout, reading
-- pre-rewrite tuples against the new descriptor.  Refusing is deliberate --
-- teaching the rebuild to skip an unbuilt index makes the command succeed and
-- leaves the index empty and valid, which is worse.
CREATE TABLE cr (id int NOT NULL, k int, v text);
CREATE TABLE cr_a () INHERITS (cr);
CREATE TABLE cr_b () INHERITS (cr);
INSERT INTO cr_a SELECT g, 1, g::text FROM generate_series(1, 20) g;
INSERT INTO cr_b SELECT g, 2, g::text FROM generate_series(21, 40) g;
CREATE UNIQUE INDEX cr_g ON cr (id) GLOBAL;
ALTER TABLE cr ALTER COLUMN id TYPE bigint;      -- refused: spanning key
ALTER TABLE cr ALTER COLUMN id TYPE numeric;     -- refused (used to abort)
-- a binary-coercible change keeps the index's contents verbatim, so it is
-- supported and must still work
ALTER TABLE cr ALTER COLUMN v TYPE varchar(40);
-- and so must a change to a column the index does not cover
ALTER TABLE cr ALTER COLUMN k TYPE bigint;
SELECT pg_index_is_global('cr_g'::regclass) AS still_global,
       (SELECT count(*) FROM pg_index_partition
         WHERE indpartidxid = 'cr_g'::regclass) AS map_rows;
INSERT INTO cr_b VALUES (1, 2, 'd');             -- dup: enforcement intact
SELECT count(*) AS rows FROM cr;
-- the declarative root behaves the same way
CREATE TABLE cd (id int NOT NULL, k int, PRIMARY KEY (id) GLOBAL)
    PARTITION BY LIST (k);
CREATE TABLE cd0 PARTITION OF cd FOR VALUES IN (1);
INSERT INTO cd SELECT g, 1 FROM generate_series(1, 20) g;
ALTER TABLE cd ALTER COLUMN id TYPE bigint;      -- refused
SELECT count(*) AS rows FROM cd;
DROP TABLE cd CASCADE;
DROP TABLE cr_a, cr_b, cr CASCADE;
