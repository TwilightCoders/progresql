# ProgreSQL: filling a spanning (GLOBAL) index from existing rows must exclude
# writers on every LEAF, and must index every row a leaf holds, not only those
# visible to the building transaction's snapshot.
#
# A spanning index is defined on the root, but its rows live in the leaves.
# The build locked only the root, so a leaf stayed writable throughout, and it
# scanned the leaves under an MVCC snapshot.
#
# CREATE INDEX (ShareLock on the root, which a leaf writer does not conflict
# with): a row written to a leaf before the index committed was written by a
# backend that could not yet see the index, so it never got an entry.  The build
# now holds ShareLock on each leaf until commit, so the insert waits and then
# maintains the index.
#
# REINDEX in a REPEATABLE READ transaction: a row committed after that
# transaction took its snapshot was invisible to the rebuild and was dropped
# from the index.  The rebuild now scans as a stock index build does
# (SnapshotAny), so the row is kept.
#
# In both cases the proof is a duplicate of the concurrently inserted key into
# a different leaf, which the index must reject.

setup
{
  CREATE TABLE bl (id int NOT NULL, v int);
  CREATE TABLE bl_a () INHERITS (bl);
  CREATE TABLE bl_b () INHERITS (bl);
  INSERT INTO bl_a SELECT g, 0 FROM generate_series(1, 10) g;
}

teardown { DROP TABLE bl CASCADE; }

session s1
step s1begin  { BEGIN; }
step s1rr     { BEGIN ISOLATION LEVEL REPEATABLE READ; SELECT count(*) FROM bl_b; }
step s1add    { CREATE UNIQUE INDEX bl_uq ON bl (id) GLOBAL; }
step s1pk     { ALTER TABLE bl ADD PRIMARY KEY (id) GLOBAL; }
step s1reidx  { REINDEX INDEX bl_pkey; }
step s1commit { COMMIT; }

session s2
step s2ins    { INSERT INTO bl_a VALUES (42, 0); }
step s2dup    { INSERT INTO bl_b VALUES (42, 9); }
step s2count  { SELECT count(*) FROM bl WHERE id = 42; }

# the insert must wait for the new index, then be covered by it
permutation s1begin s1add s2ins s1commit s2dup s2count

# a row committed after the rebuilding transaction's snapshot stays covered
permutation s1pk s1rr s2ins s1reidx s1commit s2dup s2count
