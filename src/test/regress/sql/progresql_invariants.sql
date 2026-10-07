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
--                          page is modified or vacuumed.  The row count honours
--                          a partial index's predicate: those rows are
--                          legitimately absent from the index.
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
    pred      text;
    n_rows    bigint;
    n_live    bigint;
    n_leaves  bigint;
    n_mapped  bigint;
    amc       text := 'pass';
BEGIN
    SELECT indrelid::regclass, pg_get_expr(indpred, indrelid)
      INTO root, pred
      FROM pg_index WHERE indexrelid = idx;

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

    -- A partial index only covers the rows its predicate accepts, so compare
    -- against those.  Counting every row instead reports a shortfall of exactly
    -- the excluded rows -- on a healthy index.
    EXECUTE format('SELECT count(*) FROM %s WHERE %s', root,
                   coalesce(pred, 'true')) INTO n_rows;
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

-- ------------------------------------------------------- index shapes
-- The backfill reads each leaf through spanning_remap_keyatts_to_leaf, which
-- translates the index's root-relative key attnums (and a partial index's
-- predicate) onto that leaf by name. Everything above exercises one shape -- a
-- single-column key. These run the shape-sensitive operations against the other
-- three, because that remap is where a shape can go wrong: a composite key has
-- more attnums to translate, a partial index has a predicate to translate as
-- well, and an INCLUDE payload puts non-key attributes after the discriminator.
CREATE TABLE sh (id int NOT NULL, t text NOT NULL, pay text, dead timestamptz);
CREATE TABLE sh_a () INHERITS (sh);
CREATE TABLE sh_c () INHERITS (sh_a);
CREATE TABLE sh_x (pay text, dead timestamptz, id int NOT NULL, t text NOT NULL);

-- composite key
CREATE UNIQUE INDEX sh_g ON sh (id, t) GLOBAL;
INSERT INTO sh_a SELECT g, 'a', 'p', NULL FROM generate_series(1, 20) g;
INSERT INTO sh_c SELECT g, 'c', 'p', NULL FROM generate_series(21, 40) g;
SELECT * FROM spanning_assert('composite: populated', 'sh_g');
REINDEX INDEX sh_g;
SELECT * FROM spanning_assert('composite: REINDEX', 'sh_g');
VACUUM FULL sh_a;
SELECT * FROM spanning_assert('composite: VACUUM FULL of a mid-level', 'sh_g');
INSERT INTO sh_c VALUES (1, 'a', 'p', NULL);     -- dup on the whole key
INSERT INTO sh_c VALUES (1, 'z', 'p', NULL);     -- not a dup: t differs
SELECT * FROM spanning_assert('composite: after a rejected duplicate', 'sh_g');
DROP INDEX sh_g;

-- partial: the predicate is translated per leaf too, and the rows it excludes
-- are legitimately absent from the index
TRUNCATE sh_a;
TRUNCATE sh_c;
INSERT INTO sh_a SELECT g, 'a', 'p', NULL   FROM generate_series(1, 20) g;
INSERT INTO sh_c SELECT g, 'c', 'p', NULL   FROM generate_series(21, 40) g;
INSERT INTO sh_c SELECT g, 'c', 'p', now()  FROM generate_series(41, 60) g;
CREATE UNIQUE INDEX sh_g ON sh (id) WHERE dead IS NULL GLOBAL;
SELECT * FROM spanning_assert('partial: populated', 'sh_g');
REINDEX INDEX sh_g;
SELECT * FROM spanning_assert('partial: REINDEX', 'sh_g');
VACUUM FULL sh_c;
SELECT * FROM spanning_assert('partial: VACUUM FULL of a leaf', 'sh_g');
INSERT INTO sh_c VALUES (1, 'c', 'p', NULL);     -- dup: predicate accepts it
INSERT INTO sh_c VALUES (1, 'c', 'p', now());    -- allowed: predicate excludes it
SELECT * FROM spanning_assert('partial: a predicate-excluded duplicate', 'sh_g');
-- a leaf whose columns are in a different order joins, so the remap is real
INSERT INTO sh_x (id, t, pay, dead) SELECT g, 'x', 'p', NULL FROM generate_series(101, 120) g;
ALTER TABLE sh_x INHERIT sh;
SELECT * FROM spanning_assert('partial: INHERIT a divergent column order', 'sh_g');
INSERT INTO sh_c VALUES (101, 'c', 'p', NULL);   -- dup against the joined leaf
SELECT * FROM spanning_assert('partial: after that duplicate', 'sh_g');
ALTER TABLE sh_x NO INHERIT sh;
SELECT * FROM spanning_assert('partial: NO INHERIT', 'sh_g');
DROP INDEX sh_g;

-- INCLUDE payload: non-key attributes sit after the discriminator.
-- Reset the rows first: the sections above deliberately added extra rows
-- sharing id 1, which a unique index on (id) alone would rightly reject.
TRUNCATE sh_a;
TRUNCATE sh_c;
INSERT INTO sh_a SELECT g, 'a', 'p', NULL FROM generate_series(1, 20) g;
INSERT INTO sh_c SELECT g, 'c', 'p', NULL FROM generate_series(21, 40) g;
CREATE UNIQUE INDEX sh_g ON sh (id) INCLUDE (pay) GLOBAL;
SELECT * FROM spanning_assert('include: populated', 'sh_g');
REINDEX INDEX sh_g;
SELECT * FROM spanning_assert('include: REINDEX', 'sh_g');
ALTER TABLE sh ADD COLUMN w int DEFAULT random();
SELECT * FROM spanning_assert('include: ADD COLUMN rewrite', 'sh_g');
INSERT INTO sh_c VALUES (1, 'c', 'other', NULL);  -- dup: payload is not part of the key
SELECT * FROM spanning_assert('include: after a rejected duplicate', 'sh_g');

DROP TABLE sh_x;
DROP TABLE sh_c, sh_a, sh CASCADE;
DROP TABLE dvi2;
DROP TABLE dvi CASCADE;
DROP TABLE iv_x;
DROP TABLE iv_a, iv_b, iv CASCADE;
DROP FUNCTION spanning_assert(text, regclass);
DROP FUNCTION spanning_check(regclass);
DROP EXTENSION amcheck;
DROP EXTENSION pageinspect;
