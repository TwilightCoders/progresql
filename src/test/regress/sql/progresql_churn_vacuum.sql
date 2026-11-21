-- Eager spanning-index VACUUM reclaims dead entries under sustained churn.
--
-- A spanning leaf has no local index for the spanning key, so its dead spanning
-- entries are retired by progresql_vacuum_spanning_indexes during the leaf's own
-- VACUUM.  The eager path (spanning_defer_vacuum = off, the default) reclaims
-- them in the same VACUUM, before the heap slots are reaped.  The deferred
-- drain (spanning_defer_vacuum = on) fails to retire them under sustained churn,
-- so duplicate entries for a single live row accumulate -- phantom unique
-- violations and index corruption.  This pins the correct (default) behavior:
-- after heavy delete+recreate churn of one id, a VACUUM leaves exactly one live
-- index entry for it, not an accumulated duplicate chain.
--
-- (bt_page_items requires pageinspect; a duplicate chain is otherwise invisible
-- to a heap GROUP BY oracle -- the corruption is index-only.)

CREATE EXTENSION pageinspect;

-- Confirm the default is the eager (correct) path.
SHOW spanning_defer_vacuum;

CREATE TABLE cv (id bigint NOT NULL, ts timestamptz NOT NULL, v text,
    PRIMARY KEY (id) GLOBAL) PARTITION BY RANGE (ts);
CREATE TABLE cv0 PARTITION OF cv FOR VALUES FROM ('2024-01-01') TO ('2027-01-01');
-- keep the drain queue / heap state deterministic for the test
ALTER TABLE cv0 SET (autovacuum_enabled = false);
INSERT INTO cv VALUES (1, '2025-06-01', 'seed');

-- Churn one id 40 times (delete+recreate), no VACUUM: 40 dead versions pile up.
DO $$ BEGIN
    FOR i IN 1..40 LOOP
        DELETE FROM cv WHERE id = 1;
        INSERT INTO cv VALUES (1, '2025-06-01', 'v' || i);
    END LOOP;
END $$;

-- Eager VACUUM must retire every dead spanning entry, leaving one live entry.
VACUUM cv0;

-- The spanning index has exactly one leaf entry for the one live row -- not a
-- 41-entry duplicate chain.  (Block 1 is the root/leaf of this single-page index.)
SELECT count(*) AS live_index_entries FROM bt_page_items('cv_pkey', 1);

-- The churned row still UPDATEs -- a stale duplicate aliasing a reused slot would
-- make this a phantom "duplicate key" violation.
UPDATE cv SET v = 'final' WHERE id = 1;
SELECT v FROM cv WHERE id = 1;

-- Cross-partition uniqueness still enforced (the index was not damaged).
CREATE TABLE cv1 PARTITION OF cv FOR VALUES FROM ('2027-01-01') TO ('2028-01-01');
INSERT INTO cv VALUES (1, '2027-06-01', 'dup');   -- ERROR: cross-partition dup

DROP TABLE cv;
DROP EXTENSION pageinspect;

-- ---------------------------------------- parallel VACUUM of a GLOBAL index's owner
-- An inheritance root that holds rows owns its GLOBAL index.  The leader leaves
-- that index out of its array; each parallel worker opens the table's indexes
-- itself and must leave it out too, or the shared per-index slots line up with
-- the wrong indexes: a worker then vacuums a local index the leader is also
-- vacuuming, reads past the slot array, or deletes the GLOBAL index's entries
-- by heap TID alone.  The GLOBAL index sorts between the local ones here.
SET max_parallel_maintenance_workers = 4;
SET min_parallel_index_scan_size = 0;
CREATE TABLE pv_base (id int, a int, b int, c int, d int);
CREATE TABLE pv () INHERITS (pv_base) WITH (autovacuum_enabled = false);
CREATE TABLE pv_kid () INHERITS (pv) WITH (autovacuum_enabled = false);
CREATE INDEX pv_a ON pv (a);
CREATE INDEX pv_b ON pv (b);
CREATE UNIQUE INDEX pv_g ON pv (id) GLOBAL;
CREATE INDEX pv_c ON pv (c);
CREATE INDEX pv_d ON pv (d);
INSERT INTO pv SELECT g, g, g, g, g FROM generate_series(1, 30000) g;
INSERT INTO pv_kid SELECT g, g, g, g, g FROM generate_series(30001, 60000) g;
-- different dead slots in the two tables, so a TID-only delete hits live kid rows
DELETE FROM ONLY pv WHERE id % 3 = 0;
DELETE FROM pv_kid WHERE id % 3 = 2;
VACUUM (PARALLEL 4) ONLY pv;
-- refill the reaped slots with keys no old entry carries
INSERT INTO pv SELECT g, -g, -g, -g, -g FROM generate_series(100001, 110000) g;
SET enable_seqscan = off;
SET enable_bitmapscan = off;
SELECT count(*) AS via_a FROM ONLY pv WHERE a > 0;
SELECT count(*) AS via_b FROM ONLY pv WHERE b > 0;
SELECT count(*) AS via_c FROM ONLY pv WHERE c > 0;
SELECT count(*) AS via_d FROM ONLY pv WHERE d > 0;
RESET enable_seqscan;
RESET enable_bitmapscan;
INSERT INTO pv_kid VALUES (1, 0, 0, 0, 0);   -- ERROR: duplicate of a live pv row
-- kid row 30003 sits at the heap TID of pv's dead row 3: its GLOBAL entry
-- must have survived
INSERT INTO pv VALUES (30003, 0, 0, 0, 0);   -- ERROR: duplicate of a live kid row
RESET max_parallel_maintenance_workers;
RESET min_parallel_index_scan_size;
DROP TABLE pv_base CASCADE;
