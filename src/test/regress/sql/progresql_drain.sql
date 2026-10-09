-- Deferred, coalesced spanning-index drain.
--
-- Exercises spanning_defer_vacuum + pg_drain_spanning_index(): a leaf VACUUM
-- enqueues its dead spanning entries (leaving heap slots LP_DEAD) instead of
-- scanning the whole spanning index, and a single coalesced drain later retires
-- every queued partition's entries and reaps the now-safe slots.  Asserts the
-- deferral is correct: cross-partition uniqueness holds before and after the
-- drain, the reuse trap is closed, and a truly-deleted key can be reinserted
-- once its stale entry is drained.
--
-- autovacuum is disabled on the partitions so the drain queue state is
-- deterministic (nothing drains or re-enqueues behind the test's back).

SET spanning_defer_vacuum = on;

CREATE TABLE dr (id bigint NOT NULL, ts timestamptz NOT NULL,
    PRIMARY KEY (id) GLOBAL) PARTITION BY RANGE (ts);
CREATE TABLE dr_a PARTITION OF dr FOR VALUES FROM ('2024-01-01') TO ('2025-01-01')
  WITH (autovacuum_enabled = false);
CREATE TABLE dr_b PARTITION OF dr FOR VALUES FROM ('2025-01-01') TO ('2026-01-01')
  WITH (autovacuum_enabled = false);

-- One live row in each partition; both land at heap TID (0,1) (partition-local
-- address spaces), the classic cross-partition TID collision.
INSERT INTO dr VALUES (10, '2024-06-01');   -- dr_a (0,1)
INSERT INTO dr VALUES (20, '2025-06-01');   -- dr_b (0,1)

-- Delete id=10 in dr_a and VACUUM: under defer this ENQUEUES rather than
-- scanning the spanning index, and holds the dead slot LP_DEAD.
DELETE FROM dr WHERE id = 10;
VACUUM dr_a;
SELECT sdq_partseq, sdq_ndead FROM pg_spanning_drainq ORDER BY sdq_partseq;

-- Insert a new key into dr_a: it must NOT reuse the held LP_DEAD slot (the
-- stale id=10 entry still points there until the drain runs).
INSERT INTO dr VALUES (30, '2024-07-01');

-- Cross-partition uniqueness on the still-live id=20 (dr_b, TID (0,1)) must hold
-- even though dr_a's drain has not run -- the partseq gate keeps the sibling's
-- live entry untouched.
INSERT INTO dr VALUES (20, '2024-08-01');   -- ERROR: duplicate key (id)=(20)

-- Coalesced drain: retire dr_a's stale id=10 entry and reap its slot.
SELECT pg_drain_spanning_index('dr_pkey'::regclass) AS retired;
SELECT count(*) AS drainq_rows FROM pg_spanning_drainq;

-- id=10 was truly deleted and now drained -> reinsert succeeds.
INSERT INTO dr VALUES (10, '2024-09-01');
-- live keys still reject duplicates.
INSERT INTO dr VALUES (20, '2024-10-01');   -- ERROR: duplicate key (id)=(20)
INSERT INTO dr VALUES (30, '2024-11-01');   -- ERROR: duplicate key (id)=(30)
INSERT INTO dr VALUES (10, '2024-12-01');   -- ERROR: duplicate key (id)=(10)

SELECT id, count(*) FROM dr GROUP BY id ORDER BY id;

-- Idempotent: a re-drain with nothing pending retires 0.
SELECT pg_drain_spanning_index('dr_pkey'::regclass) AS retired_again;

DROP TABLE dr CASCADE;

-- Multi-partition coalescing: dead entries in several partitions are retired in
-- a SINGLE index scan.
CREATE TABLE mc (id bigint NOT NULL, k int NOT NULL,
    PRIMARY KEY (id) GLOBAL) PARTITION BY LIST (k);
CREATE TABLE mc0 PARTITION OF mc FOR VALUES IN (0) WITH (autovacuum_enabled = false);
CREATE TABLE mc1 PARTITION OF mc FOR VALUES IN (1) WITH (autovacuum_enabled = false);
CREATE TABLE mc2 PARTITION OF mc FOR VALUES IN (2) WITH (autovacuum_enabled = false);

INSERT INTO mc SELECT g, g % 3 FROM generate_series(1, 90) g;
-- delete the first half: ids 1..45 cycle k=1,2,0,... so all 3 partitions get
-- dead rows (deleting by id%3 would hit only one partition).
DELETE FROM mc WHERE id <= 45;
VACUUM mc0;
VACUUM mc1;
VACUUM mc2;
SELECT count(*) AS dirty_partitions, sum(sdq_ndead) AS total_ndead
  FROM pg_spanning_drainq;

SELECT pg_drain_spanning_index('mc_pkey'::regclass) AS retired;
SELECT count(*) AS drainq_rows FROM pg_spanning_drainq;

-- Deleted ids reinsert (their k routes them back to the same partition);
-- a still-live id rejects a duplicate; no duplicates anywhere.
INSERT INTO mc VALUES (3, 0), (6, 0), (9, 0);   -- were deleted -> success
INSERT INTO mc VALUES (90, 0);                   -- live -> ERROR duplicate (90)
SELECT count(*) AS rows, count(*) FILTER (WHERE cnt > 1) AS dups
  FROM (SELECT id, count(*) cnt FROM mc GROUP BY id) s;

DROP TABLE mc CASCADE;

-- Negative: draining a non-spanning index is an error.
CREATE TABLE drq_plain (x int PRIMARY KEY);
SELECT pg_drain_spanning_index('drq_plain_pkey'::regclass);
DROP TABLE drq_plain;

-- A spanning leaf WITH a local index is deferred too under spanning_defer_vacuum.
-- The leaf VACUUM enqueues without scanning ANY index (local or spanning); the
-- coalesced drain later removes the LOCAL index entries for the dead slots too
-- (spanning_drain_vacuum_local_indexes) BEFORE reaping, so a reaped-then-reused
-- slot can never collide with a surviving local-index entry (the reuse trap in
-- the local-index direction).  Behavioural assertions here (enqueue happens, the
-- drain retires + reaps + clears the queue, the local index keeps EXACTLY the
-- live rows, no app-level dups); the structural amcheck of the local index under
-- churn is the --local-index spanning soak's job.
CREATE TABLE li (id bigint NOT NULL, v int NOT NULL,
    PRIMARY KEY (id) GLOBAL) PARTITION BY LIST ((id % 1));
CREATE TABLE li0 PARTITION OF li FOR VALUES IN (0) WITH (autovacuum_enabled = false);
CREATE INDEX li0_v ON li0 (v);
INSERT INTO li SELECT g, g FROM generate_series(1, 500) g;
DELETE FROM li WHERE id <= 250;
VACUUM li0;                                  -- local-index leaf -> deferred
-- Enqueued: the spanning PK has a pending drain row for li0.
SELECT count(*) > 0 AS enqueued FROM pg_spanning_drainq
  WHERE sdq_idxid = 'li_pkey'::regclass;     -- expect t
-- Coalesced drain: retire spanning AND local-index entries for the dead slots,
-- then reap.  retired counts the spanning entries removed.
SELECT pg_drain_spanning_index('li_pkey'::regclass) > 0 AS retired;  -- expect t
SELECT count(*) AS drainq_after FROM pg_spanning_drainq;             -- expect 0
-- Reinsert the deleted ids: they reuse the now-freed slots.
INSERT INTO li SELECT g, g FROM generate_series(1, 250) g;
-- The local index must hold EXACTLY the live rows: an index scan and a seqscan
-- over the full range return identical counts (500).  A drain that wrongly
-- removed live local entries would make the index scan undercount.
SET enable_seqscan = off;
SELECT count(*) AS li_index_rows FROM li0 WHERE v BETWEEN 1 AND 500;
RESET enable_seqscan;
SET enable_indexscan = off; SET enable_bitmapscan = off;
SELECT count(*) AS li_seq_rows FROM li0 WHERE v BETWEEN 1 AND 500;
RESET enable_indexscan; RESET enable_bitmapscan;
-- No duplicate ids on the spanning key after the reuse.
SELECT count(*) AS dup_ids FROM (SELECT id FROM li GROUP BY id HAVING count(*) > 1) d;
DROP TABLE li CASCADE;

-- Dup-key churn against a spanning index must not crash: the heap-probing
-- pre-split deletion passes are skipped for spanning indexes (their heapRel is
-- the AM-less partitioned root).  Reaching the end without a crash is the test.
CREATE TABLE ch (id bigint NOT NULL, pad text,
    PRIMARY KEY (id) GLOBAL) PARTITION BY RANGE (id);
CREATE TABLE ch0 PARTITION OF ch FOR VALUES FROM (0) TO (100000)
  WITH (autovacuum_enabled = false);
DO $$
BEGIN
  FOR i IN 1..8 LOOP
    INSERT INTO ch SELECT g, repeat('x', 40) FROM generate_series(1, 1000) g;
    DELETE FROM ch WHERE id BETWEEN 1 AND 1000;
  END LOOP;
END $$;
SELECT count(*) AS ch_survived FROM ch;
DROP TABLE ch CASCADE;

-- DETACH/DROP of a partition reaps that partition's pending drain-queue rows,
-- so the obligation does not outlive its membership.  partseq no-reuse keeps an
-- orphaned row benign (it would resolve to no partition and be skipped), but a
-- leaked row would persist until the whole index is dropped; reaping it here is
-- the hygienic close.
CREATE TABLE dq (id bigint NOT NULL, ts timestamptz NOT NULL,
    PRIMARY KEY (id) GLOBAL) PARTITION BY RANGE (ts);
CREATE TABLE dq_a PARTITION OF dq FOR VALUES FROM ('2024-01-01') TO ('2025-01-01')
  WITH (autovacuum_enabled = false);
CREATE TABLE dq_b PARTITION OF dq FOR VALUES FROM ('2025-01-01') TO ('2026-01-01')
  WITH (autovacuum_enabled = false);
INSERT INTO dq VALUES (1, '2024-06-01'), (2, '2025-06-01');

-- Enqueue a pending-drain row for each partition (delete + deferred VACUUM).
DELETE FROM dq WHERE id IN (1, 2);
VACUUM dq_a;
VACUUM dq_b;
SELECT count(*) AS drainq_before FROM pg_spanning_drainq
  WHERE sdq_idxid = 'dq_pkey'::regclass;   -- expect 2

-- DETACH dq_a: its drain-queue row is reaped along with its membership.
ALTER TABLE dq DETACH PARTITION dq_a;
SELECT count(*) AS drainq_after_detach FROM pg_spanning_drainq
  WHERE sdq_idxid = 'dq_pkey'::regclass;   -- expect 1 (only dq_b's remains)

-- DROP dq_b (still attached): its row is reaped too.
DROP TABLE dq_b;
SELECT count(*) AS drainq_after_drop FROM pg_spanning_drainq
  WHERE sdq_idxid = 'dq_pkey'::regclass;   -- expect 0

DROP TABLE dq CASCADE;
DROP TABLE dq_a;   -- the detached partition, now standalone

-- Multi-spanning-index root-coordinated drain.  With more than one spanning
-- index on a table the heap is SHARED, so a partition's dead slot may be reaped
-- only after EVERY spanning index has retired its entry for it.  A per-index
-- drain that reaped after clearing only its own entries would orphan the
-- sibling index's entries -- a reuse trap that duplicates entries in the other
-- index (amcheck "item order invariant violated").  The drain is therefore
-- root-coordinated: draining ONE spanning index drains ALL of them against one
-- per-partition LP_DEAD set and clears the whole root's queue.  The structural
-- corruption itself is caught by the amcheck-based spanning soak; here we assert
-- the load-bearing behavioural difference deterministically (no amcheck needed).
CREATE TABLE mi (id bigint NOT NULL, tag text NOT NULL, k int NOT NULL,
    PRIMARY KEY (id) GLOBAL, UNIQUE (tag) GLOBAL) PARTITION BY LIST (k);
CREATE TABLE mi0 PARTITION OF mi FOR VALUES IN (0) WITH (autovacuum_enabled = false);
CREATE TABLE mi1 PARTITION OF mi FOR VALUES IN (1) WITH (autovacuum_enabled = false);
INSERT INTO mi SELECT g, 't' || g, g % 2 FROM generate_series(1, 40) g;
DELETE FROM mi WHERE id <= 20;
VACUUM mi0;
VACUUM mi1;
-- Both spanning indexes (mi_pkey, mi_tag_key) enqueued both dirty partitions.
SELECT sdq_idxid::regclass::text AS idx, count(*) AS rows
  FROM pg_spanning_drainq GROUP BY 1 ORDER BY 1;
-- Drain via ONE index: root-coordination must drain the SIBLING too, clearing
-- the ENTIRE queue, not leave mi_tag_key's rows behind.
SELECT pg_drain_spanning_index('mi_pkey'::regclass) > 0 AS retired_some;
SELECT count(*) AS drainq_rows_after FROM pg_spanning_drainq;   -- expect 0
-- No app-level duplicates on either spanning key; deleted keys reinsert; live
-- keys still reject duplicates on BOTH id and tag.
INSERT INTO mi VALUES (3, 't3', 1);             -- id=3 was deleted -> success
INSERT INTO mi VALUES (40, 't-x', 0);           -- ERROR: duplicate key (id)=(40)
INSERT INTO mi VALUES (99, 't40', 1);           -- ERROR: duplicate key (tag)=(t40)
SELECT (SELECT count(*) FROM (SELECT id FROM mi GROUP BY id HAVING count(*) > 1) a) AS dup_ids,
       (SELECT count(*) FROM (SELECT tag FROM mi GROUP BY tag HAVING count(*) > 1) b) AS dup_tags;
DROP TABLE mi CASCADE;

RESET spanning_defer_vacuum;
