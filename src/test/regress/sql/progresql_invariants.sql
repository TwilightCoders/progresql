--
-- progresql_invariants: assert the spanning index's invariants after every
-- operation that mutates the tree.
--
-- The other progresql_* suites each pin a specific defect. This one exists
-- because of how those defects were found: four by auditing for a pattern,
-- three by measuring an invariant, none by anything failing loudly. A feature
-- whose failures are silent by construction cannot be covered by waiting for a
-- symptom -- there is no symptom -- so this walks the operation surface and
-- after each step asserts the four properties that must always hold.
--
-- Each step prints nothing when healthy: the assert returns only the invariants
-- that FAILED, so expected output is "(0 rows)" and a regression is a diff that
-- names the operation, the invariant and the measurement.
--
-- The four invariants, and why each is here:
--
--   marker set          -- an index that stopped spanning is invisible to every
--                          other check: they then verify it the ordinary way,
--                          against the root's own (empty) heap, and pass.
--                          REINDEX ... CONCURRENTLY used to do exactly that.
--   every leaf mapped   -- a storage-bearing table with no partseq holds rows
--                          the index cannot describe.
--   no entry shortfall  -- rows no entry covers. One-directional on purpose: a
--                          surplus is normal and bounded, because DETACH,
--                          TRUNCATE and a leaf rewrite retire entries with a
--                          non-durable LP_DEAD hint and re-map the leaf to a
--                          fresh partseq, leaving the old ones inert until a
--                          page is modified or vacuumed.
--   heapallindexed      -- the authoritative check, and the only one that sees a
--                          hollow index. Not optional: the structural check
--                          passes on an empty btree, which is what a hollow
--                          spanning index is.
--
CREATE EXTENSION pageinspect;
CREATE EXTENSION amcheck;

CREATE FUNCTION spanning_check(idx regclass)
RETURNS TABLE (invariant text, ok boolean, detail text) LANGUAGE plpgsql AS $fn$
DECLARE
    root      regclass;
    n_rows    bigint;
    n_live    bigint;
    n_leaves  bigint;
    n_mapped  bigint;
    amc       text := 'pass';
BEGIN
    SELECT indrelid::regclass INTO root FROM pg_index WHERE indexrelid = idx;

    RETURN QUERY SELECT 'marker set', pg_index_is_global(idx), NULL::text;

    WITH RECURSIVE tree AS (
        SELECT root::oid AS oid
        UNION ALL
        SELECT i.inhrelid FROM pg_inherits i JOIN tree t ON i.inhparent = t.oid
         WHERE NOT i.inhdetachpending
    )
    SELECT count(*) INTO n_leaves
      FROM tree JOIN pg_class c ON c.oid = tree.oid
     WHERE c.relkind = 'r';
    SELECT count(*) INTO n_mapped FROM pg_index_partition WHERE indpartidxid = idx;
    RETURN QUERY SELECT 'every leaf mapped', n_leaves = n_mapped,
                        format('%s storage-bearing, %s mapped', n_leaves, n_mapped);

    EXECUTE format('SELECT count(*) FROM %s', root) INTO n_rows;
    WITH blks AS (
        SELECT b AS blkno FROM generate_series(
            1, (pg_relation_size(idx) / current_setting('block_size')::bigint) - 1) AS b
    )
    SELECT count(*) INTO n_live
      FROM blks
      CROSS JOIN LATERAL bt_page_stats(idx::text, blks.blkno::int) st
      CROSS JOIN LATERAL bt_page_items(idx::text, blks.blkno::int) it
     WHERE st.type = 'l' AND NOT it.dead;
    RETURN QUERY SELECT 'no entry shortfall', n_live >= n_rows,
                        format('%s entries, %s rows', n_live, n_rows);

    BEGIN
        PERFORM bt_index_check(idx, heapallindexed => true);
    EXCEPTION WHEN others THEN
        amc := SQLERRM;
    END;
    RETURN QUERY SELECT 'heapallindexed', amc = 'pass', nullif(amc, 'pass');
END
$fn$;

-- Only the failures, so a healthy step is silent.
CREATE FUNCTION spanning_assert(step text, idx regclass)
RETURNS TABLE (step text, invariant text, detail text) LANGUAGE sql AS $$
    SELECT $1, c.invariant, c.detail FROM spanning_check($2) c WHERE NOT c.ok;
$$;

-- ------------------------------------------------------- inheritance tree
CREATE TABLE iv (id int NOT NULL, k int NOT NULL, v text);
CREATE TABLE iv_a () INHERITS (iv);
CREATE TABLE iv_b () INHERITS (iv);
CREATE TABLE iv_c () INHERITS (iv_a);          -- depth 2: enumeration is recursive
INSERT INTO iv   SELECT g, 0, 'r' FROM generate_series(1, 20) g;
INSERT INTO iv_a SELECT g, 1, 'a' FROM generate_series(21, 40) g;
INSERT INTO iv_b SELECT g, 2, 'b' FROM generate_series(41, 60) g;
INSERT INTO iv_c SELECT g, 3, 'c' FROM generate_series(61, 80) g;

CREATE UNIQUE INDEX iv_g ON iv (id) GLOBAL;
SELECT * FROM spanning_assert('CREATE INDEX on a populated tree', 'iv_g');

INSERT INTO iv_b SELECT g, 2, 'b' FROM generate_series(81, 100) g;
SELECT * FROM spanning_assert('INSERT into a leaf', 'iv_g');

-- cross-leaf enforcement still the point of the whole thing
INSERT INTO iv_b VALUES (1, 2, 'dup');
SELECT * FROM spanning_assert('rejected duplicate', 'iv_g');

UPDATE iv_a SET v = 'a2' WHERE id = 25;        -- non-key: HOT-eligible
SELECT * FROM spanning_assert('HOT update of a non-key column', 'iv_g');

UPDATE iv_a SET id = 1000 WHERE id = 26;       -- key update: must be cold
SELECT * FROM spanning_assert('key update', 'iv_g');

DELETE FROM iv_c WHERE id = 61;
SELECT * FROM spanning_assert('DELETE', 'iv_g');

REINDEX INDEX iv_g;
SELECT * FROM spanning_assert('REINDEX INDEX', 'iv_g');

REINDEX TABLE iv;
SELECT * FROM spanning_assert('REINDEX TABLE', 'iv_g');

-- a child joining with rows already in it
CREATE TABLE iv_x (id int NOT NULL, k int NOT NULL, v text);
INSERT INTO iv_x SELECT g, 9, 'x' FROM generate_series(201, 220) g;
ALTER TABLE iv_x INHERIT iv;
SELECT * FROM spanning_assert('INHERIT with pre-existing rows', 'iv_g');

ALTER TABLE iv_x NO INHERIT iv;
SELECT * FROM spanning_assert('NO INHERIT', 'iv_g');

VACUUM iv_b;
SELECT * FROM spanning_assert('VACUUM of a leaf', 'iv_g');

VACUUM FULL iv_b;
SELECT * FROM spanning_assert('VACUUM FULL of a leaf (rewrite)', 'iv_g');

CREATE INDEX iv_c_local ON iv_c (id);          -- CLUSTER needs a local index
CLUSTER iv_c USING iv_c_local;
SELECT * FROM spanning_assert('CLUSTER of a leaf', 'iv_g');

ALTER TABLE iv ADD COLUMN w int DEFAULT random();   -- rewrites root and children
SELECT * FROM spanning_assert('ADD COLUMN with a volatile default', 'iv_g');

TRUNCATE iv_c;
SELECT * FROM spanning_assert('TRUNCATE of a leaf', 'iv_g');

DROP TABLE iv_c;
SELECT * FROM spanning_assert('DROP of a leaf', 'iv_g');

-- enforcement survived every one of the above
INSERT INTO iv_b VALUES (41, 2, 'dup');
SELECT count(*) AS rows FROM iv;

-- ------------------------------------------------------- declarative tree
CREATE TABLE dvi (id int NOT NULL, k int NOT NULL, v text,
    PRIMARY KEY (id) GLOBAL) PARTITION BY LIST (k);
CREATE TABLE dvi0 PARTITION OF dvi FOR VALUES IN (0);
CREATE TABLE dvi1 PARTITION OF dvi FOR VALUES IN (1);
INSERT INTO dvi SELECT g, 0, 'a' FROM generate_series(1, 20) g;
INSERT INTO dvi SELECT g, 1, 'b' FROM generate_series(21, 40) g;
SELECT * FROM spanning_assert('declarative: populated', 'dvi_pkey');

INSERT INTO dvi VALUES (1, 1, 'dup');
SELECT * FROM spanning_assert('declarative: rejected duplicate', 'dvi_pkey');

REINDEX INDEX dvi_pkey;
SELECT * FROM spanning_assert('declarative: REINDEX', 'dvi_pkey');

CREATE TABLE dvi2 (id int NOT NULL, k int NOT NULL, v text);
INSERT INTO dvi2 SELECT g, 2, 'c' FROM generate_series(41, 60) g;
ALTER TABLE dvi ATTACH PARTITION dvi2 FOR VALUES IN (2);
SELECT * FROM spanning_assert('declarative: ATTACH with rows', 'dvi_pkey');

ALTER TABLE dvi DETACH PARTITION dvi2;
SELECT * FROM spanning_assert('declarative: DETACH', 'dvi_pkey');

VACUUM FULL dvi1;
SELECT * FROM spanning_assert('declarative: VACUUM FULL of a partition', 'dvi_pkey');

TRUNCATE dvi1;
SELECT * FROM spanning_assert('declarative: TRUNCATE of a partition', 'dvi_pkey');

INSERT INTO dvi VALUES (1, 1, 'dup');
SELECT count(*) AS rows FROM dvi;

DROP TABLE dvi2;
DROP TABLE dvi CASCADE;
DROP TABLE iv_x;
DROP TABLE iv_a, iv_b, iv CASCADE;
DROP FUNCTION spanning_assert(text, regclass);
DROP FUNCTION spanning_check(regclass);
DROP EXTENSION amcheck;
DROP EXTENSION pageinspect;
