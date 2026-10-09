-- A partition created after a dropped partition's OID may be recycled must not
-- alias that partition's spanning-index entries, which would produce a false
-- cross-partition conflict (or silently miss a real one).  The discriminator
-- is partseq, an index-local number that is never reused, so a recycled
-- pg_class OID cannot alias a spanning entry.  This test asserts NO false
-- conflict.

CREATE TABLE oir (id bigint NOT NULL, ts timestamptz NOT NULL,
    PRIMARY KEY (id) GLOBAL) PARTITION BY RANGE (ts);
CREATE TABLE oir_2024 PARTITION OF oir FOR VALUES FROM ('2024-01-01') TO ('2025-01-01');
CREATE TABLE oir_2025 PARTITION OF oir FOR VALUES FROM ('2025-01-01') TO ('2026-01-01');

INSERT INTO oir VALUES (1, '2025-06-01');   -- lands in oir_2025

-- Remove oir_2025; its spanning entries must be fully cleaned up.
ALTER TABLE oir DETACH PARTITION oir_2025;
DROP TABLE oir_2025;

-- Create a fresh partition over the same range; it is given a new partseq.
CREATE TABLE oir_2025 PARTITION OF oir FOR VALUES FROM ('2025-01-01') TO ('2026-01-01');

-- Re-inserting id=1 (which the dropped partition held) must succeed: there is
-- no live row with id=1 anywhere in the tree.  A stale entry aliasing the new
-- partition would wrongly reject this.
INSERT INTO oir VALUES (1, '2025-07-01');

SELECT count(*) AS rows_with_id_1 FROM oir WHERE id = 1;

DROP TABLE oir CASCADE;
