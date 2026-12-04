-- The pre-commit retirement queue across savepoints.
--
-- Dropping or detaching a GLOBAL leaf queues its spanning entries for LP_DEAD
-- marking at pre-commit (spanning_queue_retire).  A rolled-back savepoint
-- discards what it queued; a released one hands its entries to its parent.  The
-- queue must survive every savepoint rollback in between: rebuilding it during
-- AbortSubTransaction put it in TransactionAbortContext, which is reset when the
-- subtransaction is cleaned up, so the next savepoint rollback (or ROLLBACK)
-- walked freed memory and crashed the backend.
--
-- (bt_page_items requires pageinspect: retirement is an index-page hint, and an
-- unretired entry of a departed leaf is otherwise invisible -- its partseq no
-- longer resolves, so _bt_check_unique skips it.)

CREATE EXTENSION pageinspect;

CREATE TABLE rsx (id int NOT NULL, v int CHECK (v >= 0), PRIMARY KEY (id) GLOBAL);
CREATE TABLE rsx_a () INHERITS (rsx);
CREATE TABLE rsx_b () INHERITS (rsx);
CREATE TABLE rsx_c () INHERITS (rsx);
INSERT INTO rsx_a VALUES (1, 0);
INSERT INTO rsx_b VALUES (2, 0);
INSERT INTO rsx_c VALUES (3, 0);

-- 1. A leaf dropped at the top level stays queued through two rolled-back
-- savepoints, and is retired at commit.
BEGIN;
DROP TABLE rsx_b;
SAVEPOINT s1;
INSERT INTO rsx_a VALUES (10, -1);  -- expect ERROR (check)
ROLLBACK TO SAVEPOINT s1;
SAVEPOINT s2;
INSERT INTO rsx_a VALUES (11, -1);  -- expect ERROR (check)
ROLLBACK TO SAVEPOINT s2;
COMMIT;
SELECT count(*) FILTER (WHERE dead) AS retired FROM bt_page_items('rsx_pkey', 1);  -- 1

-- 2. A leaf dropped inside a released savepoint is still retired after a later
-- sibling savepoint rolls back.
BEGIN;
SAVEPOINT s1;
DROP TABLE rsx_c;
RELEASE SAVEPOINT s1;
SAVEPOINT s2;
INSERT INTO rsx_a VALUES (12, -1);  -- expect ERROR (check)
ROLLBACK TO SAVEPOINT s2;
COMMIT;
SELECT count(*) FILTER (WHERE dead) AS retired FROM bt_page_items('rsx_pkey', 1);  -- 2

-- 3. A drop inside a savepoint, followed by rolled-back savepoints and then a
-- ROLLBACK of the whole transaction: nothing is retired, and the leaf keeps
-- enforcing its key.
BEGIN;
SAVEPOINT outer_sp;
DROP TABLE rsx_a;
SAVEPOINT s1;
INSERT INTO rsx VALUES (13, -1);  -- expect ERROR (check)
ROLLBACK TO SAVEPOINT s1;
SAVEPOINT s2;
INSERT INTO rsx VALUES (14, -1);  -- expect ERROR (check)
ROLLBACK TO SAVEPOINT s2;
ROLLBACK;
SELECT count(*) FILTER (WHERE dead) AS retired FROM bt_page_items('rsx_pkey', 1);  -- 2
INSERT INTO rsx VALUES (1, 0);  -- expect ERROR (duplicate of rsx_a's key)

DROP TABLE rsx CASCADE;
DROP EXTENSION pageinspect;
