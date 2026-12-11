#!/usr/bin/env bash
#
# release_gate.sh — the ProgreSQL release gate.
#
# Run from the top of a configured source tree, before tagging a release:
#
#   src/tools/progresql/release_gate.sh             # catalog check + all seven suites
#   src/tools/progresql/release_gate.sh catalog     # catalog check only
#   BASE=v18.3-0.2.10 src/tools/progresql/release_gate.sh catalog
#
# The catalog check fails when anything initdb bakes into a data directory has
# changed since the last release tag (BASE, default: the newest v18.* tag) while
# CATALOG_VERSION_NO has not.  Without a bump, a binary cannot tell data written
# by the older release from its own, and pg_upgrade cannot see the difference.
#
# The suites share tmp_install, so they run one at a time; never start a second
# gate or a rebuild while one is running.

set -euo pipefail

CATVERSION=src/include/catalog/catversion.h
CATALOG_PATHS=(
	src/include/catalog
	src/backend/catalog/system_views.sql
	src/backend/catalog/system_functions.sql
	src/backend/catalog/information_schema.sql
	src/backend/catalog/sql_features.txt
)

catversion_at()
{
	sed -n 's/^#define CATALOG_VERSION_NO[[:space:]]*\([0-9]*\).*/\1/p'
}

# The catalog files whose changes reach a data directory: anything but comments,
# blank lines and function prototypes, which initdb never sees.
catalog_changes()
{
	local base=$1 f

	for f in $(git diff --name-only "$base" -- "${CATALOG_PATHS[@]}" | grep -vx "$CATVERSION" | grep -v '_d\.h$'); do
		if git diff -U0 "$base" -- "$f" | grep -E '^[-+]' | grep -vE '^(\+\+\+|---) ' |
			grep -vE '^[-+][[:space:]]*($|/\*|\*|//|extern[[:space:]])' | grep -q .; then
			echo "$f"
		fi
	done
}

check_catalog()
{
	local base=${BASE:-$(git describe --tags --abbrev=0 --match 'v18.*' HEAD)}
	local changed was now

	changed=$(catalog_changes "$base")
	if [ -z "$changed" ]; then
		echo "catalog: unchanged since $base"
		return 0
	fi
	was=$(git show "$base:$CATVERSION" | catversion_at)
	now=$(catversion_at < "$CATVERSION")
	if [ -z "$now" ] || [ "$now" -le "${was:-0}" ]; then
		echo "catalog: FAIL — changed since $base, CATALOG_VERSION_NO still $now:" >&2
		echo "$changed" | sed 's/^/  /' >&2
		return 1
	fi
	echo "catalog: changed since $base, CATALOG_VERSION_NO $was -> $now"
}

run_suites()
{
	export PERL5LIB=${PERL5LIB:-$HOME/perl5/lib/perl5}

	make -C src/test/regress check \
		EXTRA_INSTALL="contrib/pageinspect contrib/amcheck contrib/pgstattuple"
	make -C src/test/isolation check
	make -C contrib/amcheck check
	make -C src/test/subscription check PROVE_TESTS='t/03[678]_spanning*.pl'
	make -C src/test/recovery check PROVE_TESTS='t/0[45][90]_spanning*.pl'
	make -C src/bin/pg_dump check PROVE_TESTS='t/00[67]_*.pl'
	make -C src/bin/pg_upgrade check PROVE_TESTS='t/007_*.pl'
}

case "${1:-all}" in
	catalog)
		check_catalog
		;;
	all)
		check_catalog
		run_suites
		echo "release gate: green"
		;;
	*)
		echo "usage: $0 [all|catalog]" >&2
		exit 2
		;;
esac
