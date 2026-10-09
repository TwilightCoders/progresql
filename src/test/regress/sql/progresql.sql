--
-- ProgreSQL: cross-partition (spanning) PRIMARY KEY / UNIQUE via GLOBAL
--
-- A PRIMARY KEY / UNIQUE declared GLOBAL on a partitioned root whose columns
-- don't match the partition key is implemented as a "spanning index": a real
-- btree on the root storing (key_cols..., partseq) entries that enforce
-- cross-partition uniqueness via indnuniqatts in pg_index.  GLOBAL is the sole
-- opt-in; ordinary partitioned tables behave exactly like stock PostgreSQL.
--

-- Section 1: Basic table creation with GLOBAL
CREATE TABLE progresql_data (
    id      bigint,
    kind    text,
    ts      timestamptz NOT NULL,
    PRIMARY KEY (id) GLOBAL,      -- not the partition key
    CHECK (ts IS NOT NULL)
) PARTITION BY RANGE (ts);

-- Section 2: Spanning index catalog state
-- indnuniqatts=1 (just id), indnkeyatts=2 (id + partseq discriminator col)
SELECT indnuniqatts, indnkeyatts, indnatts
FROM pg_index
WHERE indrelid = 'progresql_data'::regclass
  AND indisprimary;

-- Section 3: Add partitions
CREATE TABLE progresql_data_2024
    PARTITION OF progresql_data (ts NOT NULL)
    FOR VALUES FROM ('2024-01-01') TO ('2025-01-01');

CREATE TABLE progresql_data_2025
    PARTITION OF progresql_data (ts NOT NULL)
    FOR VALUES FROM ('2025-01-01') TO ('2026-01-01');

-- Section 4: Basic inserts across partitions
INSERT INTO progresql_data VALUES (1, 'alpha', '2024-06-15 00:00:00+00');
INSERT INTO progresql_data VALUES (2, 'beta',  '2025-03-10 00:00:00+00');
SELECT id, kind FROM progresql_data ORDER BY id;

-- Section 5: Same-partition PK duplicate is rejected
BEGIN;
INSERT INTO progresql_data VALUES (1, 'dup', '2024-09-01 00:00:00+00');
ROLLBACK;

-- Section 6: Cross-partition PK duplicate is rejected
-- id=1 is in 2024 partition; try inserting id=1 into 2025 partition
BEGIN;
INSERT INTO progresql_data VALUES (1, 'crossdup', '2025-06-01 00:00:00+00');
ROLLBACK;

-- Section 7: DELETE then reinsert same key succeeds
DELETE FROM progresql_data WHERE id = 1;
INSERT INTO progresql_data VALUES (1, 'reinsert', '2024-11-01 00:00:00+00');
SELECT id, kind FROM progresql_data WHERE id = 1;

-- Section 8: UPDATE key column (moves the spanning index entry)
UPDATE progresql_data SET id = 99 WHERE id = 2;
SELECT id, kind FROM progresql_data ORDER BY id;
-- Duplicate after update is rejected
BEGIN;
UPDATE progresql_data SET id = 99 WHERE id = 1;
ROLLBACK;

-- Section 9: Normal indexes still have indnuniqatts = 0
CREATE TABLE progresql_normal (a int PRIMARY KEY, b int);
SELECT indnuniqatts, indnkeyatts
FROM pg_index
WHERE indrelid = 'progresql_normal'::regclass AND indisprimary;
DROP TABLE progresql_normal;

-- Section 10: UNIQUE (not just PK) also gets a spanning index
ALTER TABLE progresql_data ADD CONSTRAINT progresql_data_kind_uniq UNIQUE (kind) GLOBAL;
SELECT indnuniqatts, indnkeyatts
FROM pg_index
WHERE indrelid = 'progresql_data'::regclass
  AND NOT indisprimary
  AND indisunique;

-- Reject cross-partition kind duplicate
BEGIN;
INSERT INTO progresql_data VALUES (50, 'reinsert', '2025-07-01 00:00:00+00');
ROLLBACK;

-- Section 11: TRUNCATE partition clears spanning index
-- After truncating 2024, id=1 should be gone
TRUNCATE progresql_data_2024;
SELECT count(*) FROM progresql_data WHERE id = 1;  -- should be 0
-- And id=1 should now be insertable (spanning index cleaned up)
INSERT INTO progresql_data VALUES (1, 'after_truncate', '2024-02-01 00:00:00+00');
SELECT id, kind FROM progresql_data WHERE id = 1;

-- Section 12: without GLOBAL, a partitioned UNIQUE/PK still enforces the
-- stock "must include the partition key" rule.
CREATE TABLE partonly (a int, b int) PARTITION BY RANGE (b);
CREATE UNIQUE INDEX ON partonly (a);  -- should fail: a not in partition key
DROP TABLE partonly;

-- Section 13: a partitioned table cannot also INHERITS a base table (stock
-- PostgreSQL behavior), so declaring both does not produce a spanning index;
-- the only way to get one is the explicit GLOBAL keyword.
CREATE TABLE inh_base (id bigint, ts timestamptz NOT NULL);
CREATE TABLE inh_part (PRIMARY KEY (id)) INHERITS (inh_base)
  PARTITION BY RANGE (ts);            -- ERROR: cannot create partitioned table
                                      --        as inheritance child
DROP TABLE inh_base;

-- Section 14: spanning indexes and multi-level partitioning.
-- A GLOBAL index built on a PRE-EXISTING multi-level tree is supported: the
-- build enumerates every storage-bearing leaf at any depth (find_all_inheritors)
-- and enforces uniqueness across them.  Only DYNAMIC sub-partitioning of an
-- already-spanning-indexed root is rejected (its new sub-leaves would have no
-- partseq and silently escape the index).
-- (a) cannot sub-partition a partition of a spanning-indexed root
CREATE TABLE ml1 (id bigint NOT NULL, region text NOT NULL, ts timestamptz NOT NULL,
    PRIMARY KEY (id) GLOBAL) PARTITION BY LIST (region);
CREATE TABLE ml1_us PARTITION OF ml1 FOR VALUES IN ('us')
    PARTITION BY RANGE (ts);            -- ERROR: cannot sub-partition
DROP TABLE ml1;
-- (b) a GLOBAL index built on a PRE-EXISTING multi-level tree IS supported:
-- the build spans every grandchild leaf and enforces uniqueness across them.
CREATE TABLE ml2 (id bigint NOT NULL, region text NOT NULL, ts timestamptz NOT NULL)
    PARTITION BY LIST (region);
CREATE TABLE ml2_us PARTITION OF ml2 FOR VALUES IN ('us') PARTITION BY RANGE (ts);
CREATE TABLE ml2_us_2024 PARTITION OF ml2_us
    FOR VALUES FROM ('2024-01-01') TO ('2025-01-01');
CREATE TABLE ml2_us_2025 PARTITION OF ml2_us
    FOR VALUES FROM ('2025-01-01') TO ('2026-01-01');
INSERT INTO ml2 VALUES (1, 'us', '2024-06-01');
CREATE UNIQUE INDEX ON ml2 (id) GLOBAL;   -- supported: spans grandchild leaves
INSERT INTO ml2 VALUES (1, 'us', '2025-06-01');  -- ERROR: dup id across sub-partitions
INSERT INTO ml2 VALUES (2, 'us', '2025-06-01');  -- ok
DROP TABLE ml2;

-- Section 15: INSERT ... ON CONFLICT is unsupported on a spanning index -- the
-- arbiter-inference path cannot see the root's spanning index from a leaf -- so
-- it FAILS CLOSED with a clear error, never silently bypassing cross-partition
-- uniqueness.  MERGE (which matches by scanning all partitions) works, and its
-- inserts still flow through the uniqueness-enforced path.
CREATE TABLE oc (id bigint NOT NULL, v text, ts timestamptz NOT NULL,
    PRIMARY KEY (id) GLOBAL) PARTITION BY RANGE (ts);
CREATE TABLE oc1 PARTITION OF oc FOR VALUES FROM ('2024-01-01') TO ('2025-01-01');
CREATE TABLE oc2 PARTITION OF oc FOR VALUES FROM ('2025-01-01') TO ('2026-01-01');
INSERT INTO oc VALUES (1, 'a', '2024-06-01');
INSERT INTO oc VALUES (1, 'b', '2025-06-01')
  ON CONFLICT (id) DO NOTHING;             -- ERROR: no matching arbiter
INSERT INTO oc VALUES (1, 'c', '2025-06-01')
  ON CONFLICT (id) DO UPDATE SET v = 'x';  -- ERROR: no matching arbiter
MERGE INTO oc t USING (SELECT 1 AS id) s ON t.id = s.id
  WHEN MATCHED THEN UPDATE SET v = 'm'
  WHEN NOT MATCHED THEN INSERT VALUES (1, 'm', '2025-06-01');
SELECT id, v FROM oc ORDER BY id;          -- id=1, v=m (matched + updated)
INSERT INTO oc VALUES (1, 'dup', '2025-08-01');  -- ERROR: duplicate key (id)=(1)
DROP TABLE oc;

-- Cleanup
DROP TABLE progresql_data;
