#!/usr/bin/env bash
# Runs every group in scripts/ingestion-paths.txt and fails when a way data
# comes in is broken or untested:
#   - any test in a group fails, or
#   - not one test in a group actually ran (all skipped, or nothing matched).
#
# Usage: scripts/ingestion-paths.sh [build-dir]        (default: build)
#
# The databases come from the environment, as for the rest of the suite:
#   SQLite always; MySQL/MariaDB with MYSQL_TEST_HOST/PORT/USER/PASSWORD/DB
#   (and a build with -DBUILD_WITH_MYSQL=ON); PostgreSQL with PGHOST/PGPORT/
#   PGUSER/PGPASSWORD/PGDATABASE and DB_HOST/DB_PORT/DB_USER/DB_PASSWORD/DB_NAME.
# REQUIRE_ENGINES="SQLite MySQL Postgres" also fails the run when an engine
# ran no database test at all (its server was missing or unreachable).
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${1:-$ROOT/build}"
BIN="$BUILD/tests/run_tests"
LIST="$ROOT/scripts/ingestion-paths.txt"
[ -x "$BIN" ] || { echo "no test binary at $BIN (build the run_tests target first)"; exit 2; }

LOGDIR="$(mktemp -d "${TMPDIR:-/tmp}/ingestion-paths.XXXXXX")"
SUMMARY="$LOGDIR/summary.md"
printf '| Way in | Ran | Skipped | Failed | Result |\n|---|---:|---:|---:|---|\n' > "$SUMMARY"
bad=0
ran_SQLite=0; ran_MySQL=0; ran_Postgres=0   # database tests run, per engine (bash 3.2: no maps)

while IFS='|' read -r name filter what; do
    name="$(echo "$name" | xargs)"; filter="$(echo "$filter" | xargs)"
    case "$name" in ''|'#'*) continue ;; esac
    log="$LOGDIR/$name.log"
    "$BIN" --gtest_filter="$filter" > "$log" 2>&1
    ran=$(grep -cE '^\[       OK \] ' "$log")
    skipped=$(grep -cE '^\[  SKIPPED \] [A-Za-z]' "$log")
    failed=$(grep -cE '^\[  FAILED  \] [A-Za-z].*\(' "$log")
    for e in SQLite MySQL Postgres; do
        n=$(grep -cE "^\[       OK \] .*/${e}[A-Za-z]* \(" "$log")
        eval "ran_$e=\$(( ran_$e + n ))"
    done
    extra=""
    if [ "$name" = "sleep-bridge" ]; then
        if (cd "$BUILD" && ctest -R ws_fragments --output-on-failure > "$LOGDIR/ws_fragments.log" 2>&1); then
            extra=" + ws_fragments"
        else
            failed=$((failed + 1)); extra=" + ws_fragments FAILED"
        fi
    fi
    if [ "$failed" -gt 0 ]; then result="FAILED$extra"; bad=1
    elif [ "$ran" -eq 0 ]; then result="NOTHING RAN$extra"; bad=1
    else result="ok$extra"; fi
    printf '%-18s ran=%-4s skipped=%-4s failed=%-3s %s\n' "$name" "$ran" "$skipped" "$failed" "$result"
    printf '| %s (`%s`) | %s | %s | %s | %s |\n' "$(echo "$what" | xargs)" "$name" "$ran" "$skipped" "$failed" "$result" >> "$SUMMARY"
    [ "$failed" -gt 0 ] && grep -E '^\[  FAILED  \] [A-Za-z].*\(' "$log" | sed 's/^/    /'
done < "$LIST"

echo "--- database tests run per engine"
for e in SQLite MySQL Postgres; do
    eval "n=\$ran_$e"
    printf '  %-8s %s\n' "$e" "$n"
    for want in ${REQUIRE_ENGINES:-}; do
        if [ "$want" = "$e" ] && [ "$n" -eq 0 ]; then
            echo "  $e ran no database test: is its server reachable?"; bad=1
        fi
    done
done
printf '\nDatabase tests run: SQLite %s, MySQL %s, PostgreSQL %s\n' \
    "$ran_SQLite" "$ran_MySQL" "$ran_Postgres" >> "$SUMMARY"

[ -n "${GITHUB_STEP_SUMMARY:-}" ] && { echo '### Ingestion paths'; cat "$SUMMARY"; } >> "$GITHUB_STEP_SUMMARY"
echo "logs: $LOGDIR"
exit $bad
