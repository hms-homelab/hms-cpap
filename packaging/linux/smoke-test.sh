#!/bin/bash
# The Linux x86_64 release tarball in a clean Debian 13, installed the way its
# README.txt says: its runtime packages and nothing else, unpacked to
# /opt/hms-cpap. Then, each step failing the job:
#   1. the tarball holds what the README promises
#   2. every library the binary needs resolves
#   3. --preflight runs to completion
#   4. a one-night --reparse ends without a signal (as the Pi build checks)
#   5. the service answers /health with this version and its web UI, serves
#      the UI at /, and answers /api/sessions
#
# Run as root in debian:trixie-slim:  smoke-test.sh <tarball> <version>
set -euo pipefail

TARBALL="${1:?usage: smoke-test.sh <tarball> <version>}"
WANT="${2:?usage: smoke-test.sh <tarball> <version>}"
D=/opt/hms-cpap
PORT=18893
export DEBIAN_FRONTEND=noninteractive

die() { echo "smoke-test: $*" >&2; exit 1; }
say() { echo "== $*"; }

say "1. unpack to $D"
tar -xzf "$TARBALL" -C /opt
for f in hms_cpap static/browser/index.html models/narrator-v1/model.gguf \
         hms-cpap.service runtime-packages.txt README.txt; do
    [ -e "$D/$f" ] || die "$f is not in the tarball"
done
grep -q '^ExecStart=/opt/hms-cpap/hms_cpap$' "$D/hms-cpap.service" \
    || die "the sample unit does not start /opt/hms-cpap/hms_cpap"

say "2. the runtime packages, and every library resolves"
apt-get update -qq
# shellcheck disable=SC2046
apt-get install -y -qq --no-install-recommends $(cat "$D/runtime-packages.txt") >/dev/null
# ldd must read it as a dynamic executable of this system and list its
# libraries; "not a dynamic executable" (the wrong architecture) is a failure,
# not an empty list.
ldd_out="$(ldd "$D/hms_cpap" 2>&1)" || die "ldd cannot read hms_cpap: $ldd_out"
echo "$ldd_out" | grep -q '=>' || die "ldd lists no libraries: $ldd_out"
missing="$(echo "$ldd_out" | grep 'not found' || true)"
[ -z "$missing" ] || die "libraries that do not resolve: $missing"
echo "$(echo "$ldd_out" | grep -c '=>') libraries, all found"

useradd -m cpapdash
H=/home/cpapdash
as_user() { runuser -u cpapdash -- env HOME="$H" "$@"; }

say "3. --preflight"
set +e
as_user "$D/hms_cpap" --preflight >/tmp/preflight.log 2>&1
rc=$?
set -e
echo "preflight exit code: $rc"
if [ "$rc" -ne 0 ] && [ "$rc" -ne 1 ]; then
    tail -20 /tmp/preflight.log
    die "--preflight did not run to completion"
fi

say "4. --reparse of a one-night card"
card="$H/reparse-card"
mkdir -p "$card/DATALOG/20260101"
for kind in BRP PLD SAD EVE CSL; do
    printf 'not an EDF' > "$card/DATALOG/20260101/20260101_230000_$kind.edf"
done
chown -R cpapdash: "$card"
set +e
as_user "$D/hms_cpap" --reparse "$card" 2026-01-01 >/tmp/reparse.log 2>&1
rc=$?
set -e
echo "reparse exit code: $rc"
if [ "$rc" -ge 128 ]; then
    tail -20 /tmp/reparse.log
    die "--reparse ended on signal $((rc - 128))"
fi

say "5. the service: its version, its web UI, its API"
mkdir -p "$H/.hms-cpap" "$H/card/DATALOG"
cat > "$H/.hms-cpap/config.json" <<JSON
{"device_id":"smoke","device_name":"Smoke test","source":"local","transport":"local",
 "format":"resmed","local_dir":"$H/card","setup_complete":true,"burst_interval":60,
 "web_port":$PORT,"database":{"type":"sqlite","sqlite_path":"$H/.hms-cpap/cpap.db"},
 "mqtt":{"enabled":false},"llm":{"enabled":false},"agent":{"enabled":false},
 "sleep_stage":{"enabled":false},"sleephq":{"enabled":false}}
JSON
chown -R cpapdash: "$H"
as_user "$D/hms_cpap" >/tmp/service.log 2>&1 &
pid=$!
health=""
for _ in $(seq 1 60); do
    health="$(curl -s -m 2 "http://127.0.0.1:$PORT/health" || true)"
    [ -n "$health" ] && break
    kill -0 "$pid" 2>/dev/null || break
    sleep 1
done
echo "health: $health"
if [ -z "$health" ]; then
    tail -40 /tmp/service.log
    die "/health did not answer"
fi
echo "$health" | grep -q "\"version\":\"$WANT\"" || die "/health does not say version $WANT"
echo "$health" | grep -q '"ui":true' || die "/health says the web UI beside the binary was not found"
curl -sf -m 5 "http://127.0.0.1:$PORT/" | grep -q '<app-root' || die "/ does not serve the web UI"
curl -sf -m 5 "http://127.0.0.1:$PORT/api/sessions?limit=5" | grep -q '^\[' \
    || die "/api/sessions did not answer a list"
kill "$pid"
wait "$pid" || true

say "the tarball installs and runs"
