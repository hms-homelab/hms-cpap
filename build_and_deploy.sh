#!/bin/bash
# HMS-CPAP Build & Deploy
# Builds frontend (Angular) + backend (C++), runs tests, optionally deploys.
#
# Usage:
#   ./build_and_deploy.sh              # Build + test only
#   ./build_and_deploy.sh --deploy     # Build + test + deploy to systemd
#   ./build_and_deploy.sh --skip-fe    # Skip frontend build (backend only)

set -e
# A step piped into tail fails the script when the step fails, not only when
# tail does.
set -o pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
BUILD_DIR="$SCRIPT_DIR/build"
FE_DIR="$SCRIPT_DIR/frontend"
FE_DIST="$FE_DIR/dist/frontend/browser"
# Each step's full output; on a failure its last lines are printed.
LOG_DIR="$BUILD_DIR/logs"

# Prints the end of a step's log and stops.
fail_with_log() {
    echo ""
    echo "ERROR: $1"
    echo "---- last 40 lines of $2 ----"
    tail -40 "$2" || true
    echo "---- full log: $2 ----"
    exit 1
}

# Angular 21 (the web UI) runs on Node.js ^20.19, ^22.12 or 24 and later.
# Ubuntu 24.04's own nodejs package is 18.19: too old (issue #161).
node_supported() {
    local v major minor
    v="$(node --version 2>/dev/null)" || return 1
    v="${v#v}"
    major="${v%%.*}"
    minor="${v#*.}"; minor="${minor%%.*}"
    case "$major$minor" in *[!0-9]*|"") return 1 ;; esac
    [ "$major" -ge 24 ] && return 0
    [ "$major" -eq 22 ] && [ "$minor" -ge 12 ] && return 0
    [ "$major" -eq 20 ] && [ "$minor" -ge 19 ] && return 0
    return 1
}

DEPLOY=false
SKIP_FE=false

for arg in "$@"; do
    case "$arg" in
        --deploy)  DEPLOY=true ;;
        --skip-fe) SKIP_FE=true ;;
        --help|-h)
            echo "Usage: $0 [--deploy] [--skip-fe]"
            echo "  --deploy   Install binary and restart hms-cpap systemd service"
            echo "  --skip-fe  Skip Angular frontend build (backend only)"
            exit 0
            ;;
    esac
done

echo "HMS-CPAP Build"
echo "=============="

# ── Prerequisites ────────────────────────────────────────────────────────────
# Checked before anything is built, so a missing tool is said up front and not
# as a failed step ten minutes in. The packages are in the README.
missing=""
for tool in cmake make git; do
    command -v "$tool" &>/dev/null || missing="$missing $tool"
done
command -v c++ &>/dev/null || command -v g++ &>/dev/null || command -v clang++ &>/dev/null || missing="$missing c++"
if [ "$SKIP_FE" = false ]; then
    command -v node &>/dev/null || missing="$missing node"
    command -v npm &>/dev/null || missing="$missing npm"
fi
if [ -n "$missing" ]; then
    echo "ERROR: not installed:$missing"
    echo "  See the README, \"Linux (build from source)\", for the packages."
    [ "$SKIP_FE" = false ] && echo "  (--skip-fe builds the backend without Node.js.)"
    exit 1
fi
if [ "$SKIP_FE" = false ] && ! node_supported; then
    echo "ERROR: Node.js $(node --version) is too old for the web UI."
    echo "  It needs Node.js 20.19+, 22.12+ or 24+; Ubuntu 24.04's own nodejs package is 18."
    echo "  Install Node.js 22 LTS from nodejs.org (or NodeSource, or nvm), open a new"
    echo "  terminal so 'node --version' shows it, and run this again. See the README."
    echo "  (--skip-fe builds the backend without the web UI.)"
    exit 1
fi

mkdir -p "$LOG_DIR"

# ── Frontend ─────────────────────────────────────────────────────────────────
if [ "$SKIP_FE" = false ]; then
    echo ""
    echo "[1/4] Building frontend (Node.js $(node --version))..."

    cd "$FE_DIR"

    # Installed when missing, or when package-lock.json changed since (a pull),
    # or when an earlier install stopped halfway.
    if [ ! -f node_modules/.package-lock.json ] || [ package-lock.json -nt node_modules/.package-lock.json ]; then
        echo "  Installing dependencies (npm ci)..."
        npm ci --no-audit --no-fund > "$LOG_DIR/npm-ci.log" 2>&1 \
            || fail_with_log "npm ci failed: the web UI's dependencies did not install" "$LOG_DIR/npm-ci.log"
    fi

    # SDD-080: `npm run build`, NOT `npx ng build`.
    #
    # The translation dictionaries under src/app/i18n/<lang>.json are assembled
    # by scripts/build-i18n.mjs from the committed fragments and are gitignored.
    # That generator runs from package.json's `prebuild` hook, and npx bypasses
    # npm lifecycle hooks entirely. Calling ng directly here would build against
    # whatever stale dictionaries happened to be on disk, or fail outright on a
    # clean checkout where they do not exist at all.
    #
    # The sibling frontend in hms-cpapdash-api has the same rule for the same
    # reason. Keep them in step.
    npm run build -- --configuration production > "$LOG_DIR/frontend.log" 2>&1 \
        || fail_with_log "Frontend build failed" "$LOG_DIR/frontend.log"
    tail -3 "$LOG_DIR/frontend.log"

    if [ ! -f "$FE_DIST/index.html" ]; then
        fail_with_log "Frontend build failed (no index.html in $FE_DIST)" "$LOG_DIR/frontend.log"
    fi

    echo "  Frontend built -> $FE_DIST"
else
    echo ""
    echo "[1/4] Skipping frontend (--skip-fe)"
fi

# ── Backend ──────────────────────────────────────────────────────────────────
echo ""
echo "[2/4] Building backend..."

mkdir -p "$BUILD_DIR"
cd "$BUILD_DIR"

cmake -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTS=ON -DBUILD_WITH_WEB=ON .. > "$LOG_DIR/cmake.log" 2>&1 \
    || fail_with_log "cmake failed (a missing package? see the README)" "$LOG_DIR/cmake.log"
tail -3 "$LOG_DIR/cmake.log"
make -j"$(nproc 2>/dev/null || sysctl -n hw.ncpu)" > "$LOG_DIR/make.log" 2>&1 \
    || fail_with_log "Backend build failed" "$LOG_DIR/make.log"
tail -5 "$LOG_DIR/make.log"

if [ ! -f "$BUILD_DIR/hms_cpap" ]; then
    fail_with_log "Backend build failed (no hms_cpap binary)" "$LOG_DIR/make.log"
fi

echo "  Backend built -> $BUILD_DIR/hms_cpap"

# ── Tests ────────────────────────────────────────────────────────────────────
echo ""
echo "[3/4] Running tests..."

# The suites that need a live MQTT broker are left out, as in CI.
if ! "$BUILD_DIR/tests/run_tests" --gtest_brief=1 \
        --gtest_filter='-MqttClientTest.*:STRMqttIntegrationTest.*:SummaryRegenerationE2ETest.*' \
        > "$LOG_DIR/tests.log" 2>&1; then
    fail_with_log "Tests failed. Not deploying." "$LOG_DIR/tests.log"
fi
tail -3 "$LOG_DIR/tests.log"

# ── Deploy ───────────────────────────────────────────────────────────────────
if [ "$DEPLOY" = true ]; then
    echo ""
    echo "[4/4] Deploying..."

    if ! systemctl is-active --quiet hms-cpap 2>/dev/null; then
        echo "  hms-cpap service not running, installing binary only."
        sudo cp "$BUILD_DIR/hms_cpap" /usr/local/bin/
        echo "  Installed to /usr/local/bin/hms_cpap"
    else
        sudo systemctl stop hms-cpap
        sudo cp "$BUILD_DIR/hms_cpap" /usr/local/bin/
        sudo systemctl start hms-cpap
        echo "  Deployed and restarted hms-cpap service."
    fi
else
    echo ""
    echo "[4/4] Skipping deploy (use --deploy to install)"
fi

echo ""
echo "Done."
