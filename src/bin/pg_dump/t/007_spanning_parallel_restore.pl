# Copyright (c) 2021-2025, PostgreSQL Global Development Group

# ProgreSQL: a parallel pg_restore must not build a spanning (GLOBAL) index, or
# add a foreign key that references one, until every table the index covers
# has its data loaded.
#
# pg_restore makes a post-data entry wait for the TABLE DATA of the tables it
# depends on (repoint_table_dependencies), and an index depends on its own
# table.  A spanning index on an inheritance or partition root also holds the
# rows of every descendant, so without a dependency on each descendant a
# parallel restore could start building it while a child's rows were still
# loading: the build's ShareLock and the load deadlocked, or the index came up
# without those rows.  pg_dump now makes the index and its constraint depend on
# every descendant table, and pg_restore turns those into dependencies on
# their data; a foreign key that references the index inherits the wait.
#
# The ordering is checked directly, from the dependencies pg_restore reports it
# is transferring (-v -v), because whether a parallel restore actually
# collides depends on timing.  Parallel restores are then run and checked.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $tempdir = PostgreSQL::Test::Utils::tempdir;

my $src = PostgreSQL::Test::Cluster->new('src');
$src->init;
$src->start;

$src->safe_psql('postgres', <<'SQL');
-- An inheritance root holding rows of its own, with descendants two levels
-- deep, and a foreign key that references it.
CREATE TABLE root (id bigint NOT NULL, PRIMARY KEY (id) GLOBAL);
CREATE TABLE child () INHERITS (root);
CREATE TABLE grandchild () INHERITS (child);
CREATE TABLE streams (id bigint PRIMARY KEY,
    root_id bigint NOT NULL REFERENCES root (id));
INSERT INTO root SELECT g FROM generate_series(1, 5000) g;
INSERT INTO child VALUES (5001);
INSERT INTO grandchild VALUES (5002);
INSERT INTO streams SELECT g, g FROM generate_series(1, 500) g;
INSERT INTO streams VALUES (5001, 5001), (5002, 5002);

-- A declarative partitioned root with a standalone spanning UNIQUE index.
CREATE TABLE events (id bigint NOT NULL, ts timestamptz NOT NULL)
    PARTITION BY RANGE (ts);
CREATE TABLE events_2024 PARTITION OF events
    FOR VALUES FROM ('2024-01-01') TO ('2025-01-01');
CREATE TABLE events_2025 PARTITION OF events
    FOR VALUES FROM ('2025-01-01') TO ('2026-01-01');
CREATE UNIQUE INDEX events_id_g ON events (id) GLOBAL;
INSERT INTO events VALUES (1, '2024-06-01'), (2, '2025-06-01');

-- VACUUM must leave root's GLOBAL key visible to pg_dump (relhasindex).
VACUUM root;
SQL

my $dump = "$tempdir/spanning.dump";
$src->command_ok([ 'pg_dump', '-Fc', '--no-sync', '-f', $dump, 'postgres' ],
	'custom-format dump succeeds');

# dump IDs by TOC description and tag, from the archive's table of contents
my %id;
my ($list) = run_command([ 'pg_restore', '-l', $dump ]);
foreach my $line (split /\n/, $list)
{
	next if $line =~ /^;/;
	if ($line =~ /^(\d+); \d+ \d+ (TABLE DATA|CONSTRAINT|FK CONSTRAINT|INDEX) \S+ (\S+(?: \S+)?) \S+$/)
	{
		$id{"$2 $3"} = $1;
	}
}
ok(defined $id{"CONSTRAINT root root_pkey"}, 'spanning PRIMARY KEY is in the archive');
ok(defined $id{"FK CONSTRAINT streams streams_root_id_fkey"}, 'foreign key is in the archive');
ok(defined $id{"INDEX events_id_g"}, 'standalone spanning index is in the archive');

# Each "transferring dependency A -> B to C" line: entry A now waits for the
# TABLE DATA entry C.
my $dst = PostgreSQL::Test::Cluster->new('dst');
$dst->init;
$dst->start;
$dst->safe_psql('postgres', 'CREATE DATABASE probe');
my ($rc, $stdout, $stderr) = (0, '', '');
(undef, $stderr) = run_command(
	[ 'pg_restore', '-v', '-v', '-j', '2', '-d', $dst->connstr('probe'), $dump ]);
my %waits;
while ($stderr =~ /transferring dependency (\d+) -> \d+ to (\d+)/g)
{
	$waits{$1}{$2} = 1;
}

sub waits_for
{
	my ($entry, $table, $name) = @_;
	ok($waits{ $id{$entry} }{ $id{"TABLE DATA $table"} }, $name);
}

waits_for('CONSTRAINT root root_pkey', 'root',
	'spanning PRIMARY KEY waits for its own table\'s data');
waits_for('CONSTRAINT root root_pkey', 'child',
	'spanning PRIMARY KEY waits for a child table\'s data');
waits_for('CONSTRAINT root root_pkey', 'grandchild',
	'spanning PRIMARY KEY waits for a grandchild table\'s data');
waits_for('FK CONSTRAINT streams streams_root_id_fkey', 'child',
	'foreign key referencing the spanning root waits for a child table\'s data');
waits_for('FK CONSTRAINT streams streams_root_id_fkey', 'grandchild',
	'foreign key referencing the spanning root waits for a grandchild table\'s data');
waits_for('INDEX events_id_g', 'events_2024',
	'spanning index on a partitioned root waits for a partition\'s data');
waits_for('INDEX events_id_g', 'events_2025',
	'spanning index on a partitioned root waits for every partition\'s data');

# Parallel restores complete, and every leaf's rows are in the index: a key that
# lives only in a descendant is rejected when inserted into another leaf.
foreach my $run (1 .. 3)
{
	my $db = "restored$run";
	$dst->safe_psql('postgres', "CREATE DATABASE $db");
	$dst->command_ok(
		[ 'pg_restore', '--exit-on-error', '-j', '2', '-d', $dst->connstr($db), $dump ],
		"parallel restore $run succeeds");
	is( $dst->safe_psql($db,
			'SELECT count(*) FROM root UNION ALL SELECT count(*) FROM streams'),
		"5002\n502", "parallel restore $run: every row restored");
	($rc, $stdout, $stderr) = $dst->psql($db, 'INSERT INTO root VALUES (5002)');
	like($stderr, qr/duplicate key value/,
		"parallel restore $run: a grandchild's key is in the spanning index");
	($rc, $stdout, $stderr) = $dst->psql($db,
		q{INSERT INTO events VALUES (2, '2024-07-01')});
	like($stderr, qr/duplicate key value/,
		"parallel restore $run: a partition's key is in the spanning index");
}

done_testing();
