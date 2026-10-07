CREATE TABLE bttest_a(id int8);
CREATE TABLE bttest_b(id int8);
CREATE TABLE bttest_multi(id int8, data int8);
CREATE TABLE delete_test_table (a bigint, b bigint, c bigint, d bigint);

-- Stabilize tests
ALTER TABLE bttest_a SET (autovacuum_enabled = false);
ALTER TABLE bttest_b SET (autovacuum_enabled = false);
ALTER TABLE bttest_multi SET (autovacuum_enabled = false);
ALTER TABLE delete_test_table SET (autovacuum_enabled = false);

INSERT INTO bttest_a SELECT * FROM generate_series(1, 100000);
INSERT INTO bttest_b SELECT * FROM generate_series(100000, 1, -1);
INSERT INTO bttest_multi SELECT i, i%2  FROM generate_series(1, 100000) as i;

CREATE INDEX bttest_a_idx ON bttest_a USING btree (id) WITH (deduplicate_items = ON);
CREATE INDEX bttest_b_idx ON bttest_b USING btree (id);
CREATE UNIQUE INDEX bttest_multi_idx ON bttest_multi
USING btree (id) INCLUDE (data);

CREATE ROLE regress_bttest_role;

-- verify permissions are checked (error due to function not callable)
SET ROLE regress_bttest_role;
SELECT bt_index_check('bttest_a_idx'::regclass);
SELECT bt_index_parent_check('bttest_a_idx'::regclass);
RESET ROLE;

-- we, intentionally, don't check relation permissions - it's useful
-- to run this cluster-wide with a restricted account, and as tested
-- above explicit permission has to be granted for that.
GRANT EXECUTE ON FUNCTION bt_index_check(regclass) TO regress_bttest_role;
GRANT EXECUTE ON FUNCTION bt_index_parent_check(regclass) TO regress_bttest_role;
GRANT EXECUTE ON FUNCTION bt_index_check(regclass, boolean) TO regress_bttest_role;
GRANT EXECUTE ON FUNCTION bt_index_parent_check(regclass, boolean) TO regress_bttest_role;
SET ROLE regress_bttest_role;
SELECT bt_index_check('bttest_a_idx');
SELECT bt_index_parent_check('bttest_a_idx');
RESET ROLE;

-- verify plain tables are rejected (error)
SELECT bt_index_check('bttest_a');
SELECT bt_index_parent_check('bttest_a');

-- verify non-existing indexes are rejected (error)
SELECT bt_index_check(17);
SELECT bt_index_parent_check(17);

-- verify wrong index types are rejected (error)
BEGIN;
CREATE INDEX bttest_a_brin_idx ON bttest_a USING brin(id);
SELECT bt_index_parent_check('bttest_a_brin_idx');
ROLLBACK;

-- normal check outside of xact
SELECT bt_index_check('bttest_a_idx');
-- more expansive tests
SELECT bt_index_check('bttest_a_idx', true);
SELECT bt_index_parent_check('bttest_b_idx', true);

BEGIN;
SELECT bt_index_check('bttest_a_idx');
SELECT bt_index_parent_check('bttest_b_idx');
-- make sure we don't have any leftover locks
SELECT * FROM pg_locks
WHERE relation = ANY(ARRAY['bttest_a', 'bttest_a_idx', 'bttest_b', 'bttest_b_idx']::regclass[])
    AND pid = pg_backend_pid();
COMMIT;

-- Deduplication
TRUNCATE bttest_a;
INSERT INTO bttest_a SELECT 42 FROM generate_series(1, 2000);
SELECT bt_index_check('bttest_a_idx', true);

-- normal check outside of xact for index with included columns
SELECT bt_index_check('bttest_multi_idx');
-- more expansive tests for index with included columns
SELECT bt_index_parent_check('bttest_multi_idx', true, true);

-- repeat expansive tests for index built using insertions
TRUNCATE bttest_multi;
INSERT INTO bttest_multi SELECT i, i%2  FROM generate_series(1, 100000) as i;
SELECT bt_index_parent_check('bttest_multi_idx', true, true);

--
-- Test for multilevel page deletion/downlink present checks, and rootdescend
-- checks
--
INSERT INTO delete_test_table SELECT i, 1, 2, 3 FROM generate_series(1,80000) i;
ALTER TABLE delete_test_table ADD PRIMARY KEY (a,b,c,d);
-- Delete most entries, and vacuum, deleting internal pages and creating "fast
-- root"
DELETE FROM delete_test_table WHERE a < 79990;
VACUUM delete_test_table;
SELECT bt_index_parent_check('delete_test_table_pkey', true);

--
-- BUG #15597: must not assume consistent input toasting state when forming
-- tuple.  Bloom filter must fingerprint normalized index tuple representation.
--
CREATE TABLE toast_bug(buggy text);
ALTER TABLE toast_bug ALTER COLUMN buggy SET STORAGE extended;
CREATE INDEX toasty ON toast_bug(buggy);

-- pg_attribute entry for toasty.buggy (the index) will have plain storage:
UPDATE pg_attribute SET attstorage = 'p'
WHERE attrelid = 'toasty'::regclass AND attname = 'buggy';

-- Whereas pg_attribute entry for toast_bug.buggy (the table) still has extended storage:
SELECT attstorage FROM pg_attribute
WHERE attrelid = 'toast_bug'::regclass AND attname = 'buggy';

-- Insert compressible heap tuple (comfortably exceeds TOAST_TUPLE_THRESHOLD):
INSERT INTO toast_bug SELECT repeat('a', 2200);
-- Should not get false positive report of corruption:
SELECT bt_index_check('toasty', true);

--
-- Check that index expressions and predicates are run as the table's owner
--
TRUNCATE bttest_a;
INSERT INTO bttest_a SELECT * FROM generate_series(1, 1000);
ALTER TABLE bttest_a OWNER TO regress_bttest_role;
-- A dummy index function checking current_user
CREATE FUNCTION ifun(int8) RETURNS int8 AS $$
BEGIN
	ASSERT current_user = 'regress_bttest_role',
		format('ifun(%s) called by %s', $1, current_user);
	RETURN $1;
END;
$$ LANGUAGE plpgsql IMMUTABLE;

CREATE INDEX bttest_a_expr_idx ON bttest_a ((ifun(id) + ifun(0)))
	WHERE ifun(id + 10) > ifun(10);

SELECT bt_index_check('bttest_a_expr_idx', true);

-- UNIQUE constraint check
SELECT bt_index_check('bttest_a_idx', heapallindexed => true, checkunique => true);
SELECT bt_index_check('bttest_b_idx', heapallindexed => false, checkunique => true);
SELECT bt_index_parent_check('bttest_a_idx', heapallindexed => true, rootdescend => true, checkunique => true);
SELECT bt_index_parent_check('bttest_b_idx', heapallindexed => true, rootdescend => false, checkunique => true);

-- Check that null values in an unique index are not treated as equal
CREATE TABLE bttest_unique_nulls (a serial, b int, c int UNIQUE);
INSERT INTO bttest_unique_nulls VALUES (generate_series(1, 10000), 2, default);
SELECT bt_index_check('bttest_unique_nulls_c_key', heapallindexed => true, checkunique => true);
CREATE INDEX on bttest_unique_nulls (b,c);
SELECT bt_index_check('bttest_unique_nulls_b_c_idx', heapallindexed => true, checkunique => true);

-- Check support of both 1B and 4B header sizes of short varlena datum
CREATE TABLE varlena_bug (v text);
ALTER TABLE varlena_bug ALTER column v SET storage plain;
INSERT INTO varlena_bug VALUES ('x');
COPY varlena_bug from stdin;
x
\.
CREATE INDEX varlena_bug_idx on varlena_bug(v);
SELECT bt_index_check('varlena_bug_idx', true);

-- Also check that we compress varlena values, which were previously stored
-- uncompressed in index.
INSERT INTO varlena_bug VALUES (repeat('Test', 250));
ALTER TABLE varlena_bug ALTER COLUMN v SET STORAGE extended;
SELECT bt_index_check('varlena_bug_idx', true);

-- ProgreSQL: heapallindexed verification of a spanning (GLOBAL) index.
--
-- A spanning index's table is the root, which for a declarative parent has no
-- storage at all -- so the fingerprint pass cannot scan it and instead walks the
-- tree's LEAVES, stamping each leaf's partseq into the key it probes.  This used
-- to be refused outright, which meant the only check available on this index
-- class was structural; an EMPTY spanning index is structurally valid, so
-- bt_index_check certified a hollow index as clean and a real coverage deficit
-- went unnoticed for weeks on a production node.
--
-- These cases assert the fingerprint pass agrees with a healthy index. That is
-- the load-bearing direction: if the partseq stamp or the per-leaf attnum remap
-- were wrong, EVERY tuple would fail to match and these would error.
CREATE TABLE amspan (id bigint NOT NULL, ts timestamptz NOT NULL,
    PRIMARY KEY (id) GLOBAL) PARTITION BY RANGE (ts);
CREATE TABLE amspan_2024 PARTITION OF amspan FOR VALUES FROM ('2024-01-01') TO ('2025-01-01');
CREATE TABLE amspan_2025 PARTITION OF amspan FOR VALUES FROM ('2025-01-01') TO ('2026-01-01');
INSERT INTO amspan SELECT g, '2024-06-01'::timestamptz FROM generate_series(1, 200) g;
INSERT INTO amspan SELECT 1000 + g, '2025-06-01'::timestamptz FROM generate_series(1, 200) g;
SELECT bt_index_check('amspan_pkey', heapallindexed => false);       -- structural
SELECT bt_index_check('amspan_pkey', heapallindexed => true);        -- now supported
SELECT bt_index_parent_check('amspan_pkey', heapallindexed => true); -- and here
DROP TABLE amspan;

-- An INHERITANCE root has storage of ITS OWN, so it is part of the leaf set
-- rather than something skipped -- and a child may order its columns
-- differently from the root, which is why the key attnums are remapped per leaf.
-- A partial predicate is remapped the same way, so rows the index legitimately
-- does not cover are skipped rather than reported missing.
CREATE TABLE amspani (id bigint NOT NULL, dead timestamptz, extra text);
CREATE TABLE amspani_a (body text) INHERITS (amspani);
CREATE TABLE amspani_b (pad int, extra text, dead timestamptz, id bigint NOT NULL);
ALTER TABLE amspani_b INHERIT amspani;
CREATE UNIQUE INDEX amspani_g ON amspani (id) INCLUDE (extra) WHERE dead IS NULL GLOBAL;
INSERT INTO amspani (id, dead, extra)             SELECT g, NULL, 'e' FROM generate_series(1, 150) g;
INSERT INTO amspani_a (id, dead, extra, body)     SELECT 1000 + g, NULL, 'e', 'b' FROM generate_series(1, 150) g;
INSERT INTO amspani_b (pad, extra, dead, id)      SELECT 1, 'e', NULL, 2000 + g FROM generate_series(1, 150) g;
-- rows the predicate excludes: present in the heap, absent from the index, and
-- correctly NOT reported as missing
INSERT INTO amspani_b (pad, extra, dead, id)      SELECT 1, 'e', now(), 3000 + g FROM generate_series(1, 150) g;
SELECT bt_index_check('amspani_g', heapallindexed => true);
SELECT bt_index_parent_check('amspani_g', heapallindexed => true);
DROP TABLE amspani_a, amspani_b, amspani CASCADE;

-- A leaf with no pg_index_partition row holds rows the index cannot cover, so
-- cross-partition uniqueness is not enforced for them.  Whether to report that
-- was decided on reltuples -- a planner estimate, 0 for a leaf analysed while
-- empty however many rows it holds now, and -1 before the first ANALYZE.  The
-- report was therefore skipped in exactly the case it exists for.  Decide it on
-- the leaf's storage instead.
CREATE TABLE amspanz (id int NOT NULL, v int);
CREATE TABLE amspanz_a () INHERITS (amspanz);
CREATE UNIQUE INDEX amspanz_g ON amspanz (id) GLOBAL;
ANALYZE amspanz_a;                              -- reltuples := 0, while empty
INSERT INTO amspanz_a SELECT g, 0 FROM generate_series(1, 500) g;
SELECT reltuples FROM pg_class WHERE relname = 'amspanz_a';
SET allow_system_table_mods = on;
DELETE FROM pg_index_partition
 WHERE indpartidxid = 'amspanz_g'::regclass
   AND indpartrelid = 'amspanz_a'::regclass;
RESET allow_system_table_mods;
SELECT bt_index_check('amspanz_g', heapallindexed => true);

-- but an unregistered leaf that has never held a row is not a problem
CREATE TABLE amspany (id int NOT NULL, v int);
CREATE TABLE amspany_a () INHERITS (amspany);
CREATE UNIQUE INDEX amspany_g ON amspany (id) GLOBAL;
SET allow_system_table_mods = on;
DELETE FROM pg_index_partition
 WHERE indpartidxid = 'amspany_g'::regclass
   AND indpartrelid = 'amspany_a'::regclass;
RESET allow_system_table_mods;
SELECT bt_index_check('amspany_g', heapallindexed => true);
DROP TABLE amspanz_a, amspanz, amspany_a, amspany CASCADE;

-- cleanup
DROP TABLE bttest_a;
DROP TABLE bttest_b;
DROP TABLE bttest_multi;
DROP TABLE delete_test_table;
DROP TABLE toast_bug;
DROP FUNCTION ifun(int8);
DROP TABLE bttest_unique_nulls;
DROP OWNED BY regress_bttest_role; -- permissions
DROP ROLE regress_bttest_role;
DROP TABLE varlena_bug;
