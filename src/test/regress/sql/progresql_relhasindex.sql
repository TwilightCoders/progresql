-- VACUUM keeps relhasindex on a table whose only indexes are spanning (GLOBAL).
--
-- VACUUM leaves spanning indexes to spanning_vacuum.c, so it drops them from its
-- own index list; relhasindex must still count them.  Cleared, it hides the
-- index from pg_dump (which reads indexes only for tables with relhasindex) and
-- from the planner, so a dump silently loses the GLOBAL key.

CREATE TABLE rhi (id int NOT NULL, PRIMARY KEY (id) GLOBAL);
CREATE TABLE rhi_a () INHERITS (rhi);
INSERT INTO rhi SELECT g FROM generate_series(1, 100) g;
INSERT INTO rhi_a VALUES (101);
DELETE FROM rhi WHERE id <= 10;

CREATE TABLE rhp (id int NOT NULL, k int NOT NULL) PARTITION BY LIST (k);
CREATE TABLE rhp_1 PARTITION OF rhp FOR VALUES IN (1);
CREATE UNIQUE INDEX rhp_id_g ON rhp (id) GLOBAL;
INSERT INTO rhp SELECT g, 1 FROM generate_series(1, 100) g;
DELETE FROM rhp WHERE id <= 10;

VACUUM rhi;
VACUUM rhi_a;
VACUUM rhp;
SELECT relname, relhasindex FROM pg_class
 WHERE relname IN ('rhi', 'rhi_a', 'rhp', 'rhp_1') ORDER BY relname;

ANALYZE rhi;
ANALYZE rhp;
SELECT relname, relhasindex FROM pg_class
 WHERE relname IN ('rhi', 'rhi_a', 'rhp', 'rhp_1') ORDER BY relname;

-- the index is still found through pg_class, as pg_dump looks for it
SELECT indexrelid::regclass FROM pg_index i JOIN pg_class c ON c.oid = i.indrelid
 WHERE c.relname = 'rhi' AND c.relhasindex;

-- a table an earlier VACUUM left with relhasindex cleared is repaired by REINDEX
UPDATE pg_class SET relhasindex = false WHERE relname = 'rhi';
REINDEX INDEX rhi_pkey;
SELECT relhasindex FROM pg_class WHERE relname = 'rhi';

DROP TABLE rhi CASCADE;
DROP TABLE rhp;
