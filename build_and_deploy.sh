#!/bin/bash
# HMS-CPAP Build & Deploy
# Installs what the build needs, builds frontend (Angular) + backend (C++),
# runs tests, optionally deploys.
#
# Usage:
#   ./build_and_deploy.sh                   # Install what is missing, build + test
#   ./build_and_deploy.sh --deploy          # The same, then deploy to systemd
#   ./build_and_deploy.sh --skip-fe         # Backend only (no Node.js needed)
#   ./build_and_deploy.sh --validate-deps   # Only check the requirements (alias --check)
#
# The default run never stops for something missing or too old: it installs it
# (apt on Debian / Ubuntu, Homebrew on macOS) and carries on. It stops only on a
# conflict it must not resolve on its own, and then says what and what to do.
#
# Written for bash 3.2 too (macOS /bin/bash): no associative arrays.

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

# Drogon before 1.9.11 left a fragmented WebSocket message's later frames in
# the buffer, so a Sleep Bridge's hello went unanswered (fixed upstream in
# 1.9.11; third_party/drogon/ carries the fix for the Dockerfile's 1.9.0).
# apt's libdrogon-dev is 1.8.7 (Ubuntu 24.04) or absent (Debian 12), so it is
# never used: a Drogon 1.9.11 or later already installed is used as it is
# (Homebrew's, or an earlier run's), and otherwise upstream $DROGON_TAG is built
# from source, static, into its own prefix, so it never touches the system's
# or Homebrew's files, and the build is pointed at it. Paho MQTT C++ goes
# there too on macOS, where Homebrew has no formula for it.
DEPS_PREFIX="$HOME/.local/opt/hms-cpap-deps"
DROGON_TAG=v1.9.14
DROGON_MIN=1.9.11
PAHO_CPP_TAG=v1.5.2

# ── Requirements ─────────────────────────────────────────────────────────────
# The minimum to build and run hms-cpap from source with this script, read from
# CMakeLists.txt, cmake/*.cmake, tests/CMakeLists.txt and frontend/package.json.
# The README's "Linux (build from source)" table is this list; keep them in step.
#
# Tools (checked by check_tools below):
#   cmake 3.16+      configures the build (cmake_minimum_required 3.16)
#   C++ compiler     C++17, with <filesystem> (CMAKE_CXX_STANDARD 17)
#   C compiler       llama.cpp's ggml is C (the local model, on by default)
#   make             the script builds with make (CMake's default generator)
#   git              FetchContent downloads the parser, cpapdash-ds2-ble,
#                    miniz, hms-shared and llama.cpp; Drogon is cloned with it
#   Node.js          20.19+, 22.12+ or 24+ (Angular 21's engines); web UI only
#   npm 8+           installs the web UI's packages; web UI only
#   gnuplot          optional, at run time: the charts in PDF reports
#
# Libraries, one per line:
#   id;need;platform;headers;libs;pkg-config;cmake names;apt;brew;what it is for
# need:     required | tests | optional:<cmake flag>
# platform: all | linux | mac
# headers:  alternatives, any one found is enough (an absolute path is a file)
# libs:     library names without lib/.so, alternatives; empty = header only
# cmake names: what a failed configure or link calls it (for the log scan)
# apt, brew: the package; @drogon and @paho are built from source by this script
REQUIREMENTS="
drogon;required;all;;;;Drogon,Trantor;@drogon;@drogon;web server and web UI (1.9.11+, built here if absent)
jsoncpp;required;all;json/json.h,jsoncpp/json/json.h;jsoncpp;jsoncpp;jsoncpp,Jsoncpp,json/json.h;libjsoncpp-dev;jsoncpp;JSON for the API and config, and Drogon
curl;required;all;curl/curl.h;curl;libcurl;CURL,curl/curl.h;libcurl4-openssl-dev;curl;HTTP client (cloud, LLM, ez Share)
openssl;required;all;openssl/ssl.h;ssl;openssl;OpenSSL,openssl/ssl.h;libssl-dev;openssl@3;TLS and hashing, and Drogon
sqlite3;required;all;sqlite3.h;sqlite3;sqlite3;SQLite3,SQLITE3_LIB,sqlite3.h;libsqlite3-dev;sqlite;the default database
libpq;required;all;libpq-fe.h,postgresql/libpq-fe.h;pq;libpq;PostgreSQL,pg,PQ_LIB,libpq-fe.h;libpq-dev;libpq;PostgreSQL client (BUILD_WITH_POSTGRESQL, on)
libpqxx;required;all;pqxx/pqxx;pqxx;libpqxx;libpqxx,PQXX_LIB,pqxx/pqxx;libpqxx-dev;libpqxx;PostgreSQL C++ API (BUILD_WITH_POSTGRESQL, on)
libharu;required;all;hpdf.h;hpdf;;HPDF_LIB,libhpdf,hpdf,hpdf.h;libhpdf-dev;libharu;PDF reports
nlohmann-json;required;all;nlohmann/json.hpp;;nlohmann_json;nlohmann_json,nlohmann/json.hpp;nlohmann-json3-dev;nlohmann-json;JSON (LLM, MQTT, models)
spdlog;required;all;spdlog/spdlog.h;spdlog;spdlog;spdlog,spdlog/spdlog.h;libspdlog-dev;spdlog;logging
paho-mqtt-c;required;all;MQTTAsync.h;paho-mqtt3as;;PAHO_MQTT3AS_LIB,paho-mqtt3as,MQTTAsync.h,eclipse-paho-mqtt-c;libpaho-mqtt-dev;libpaho-mqtt;MQTT (Home Assistant), C library
paho-mqtt-cpp;required;all;mqtt/async_client.h;paho-mqttpp3;;PAHO_MQTTPP3_LIB,paho-mqttpp3,mqtt/async_client.h,PahoMqttCpp;libpaho-mqttpp-dev;@paho;MQTT (Home Assistant), C++ library
googletest;tests;all;gtest/gtest.h;gtest;gtest;GTest,gtest,gtest/gtest.h;libgtest-dev;googletest;the unit tests (BUILD_TESTS, on)
googlemock;tests;all;gmock/gmock.h;gmock;gmock;GMock,gmock,gmock/gmock.h;libgmock-dev;googletest;the unit tests (BUILD_TESTS, on)
uuid;required;linux;uuid/uuid.h;uuid;uuid;UUID,uuid,uuid/uuid.h;uuid-dev;;Drogon (macOS has it in the SDK)
zlib;required;all;zlib.h;z;zlib;ZLIB,z,zlib.h;zlib1g-dev;zlib;Drogon (compression)
brotli;required;all;brotli/decode.h;brotlidec;libbrotlidec;Brotli,brotlidec,brotli/decode.h;libbrotli-dev;brotli;Drogon (compression)
ca-certificates;required;linux;/etc/ssl/certs/ca-certificates.crt;;;;ca-certificates;;HTTPS downloads of the FetchContent sources
tzdata;required;linux;/usr/share/zoneinfo/Australia/Sydney;;;zoneinfo;tzdata;;the machine's time zone (MachineZone) and its tests
mysql-client;optional:-DBUILD_WITH_MYSQL=ON;all;mysql.h,mysql/mysql.h,mariadb/mysql.h;mysqlclient,mariadb;mysqlclient;MySQL,mysqlclient,mariadb,mysql.h;libmariadb-dev;mysql-client;MySQL / MariaDB database support
sdbus-c++;optional:-DBUILD_WITH_BLE=ON;linux;sdbus-c++/sdbus-c++.h;sdbus-c++;sdbus-c++;sdbus-c++,SDBusCpp,sdbus-c++/sdbus-c++.h;libsdbus-c++-dev;;direct Bluetooth LE (BlueZ over D-Bus)
"

# ── Small helpers ────────────────────────────────────────────────────────────

case "$(uname -s)" in
    Darwin) PLATFORM=mac ;;
    *)      PLATFORM=linux ;;
esac

# True when version $1 >= version $2 (dotted numbers; anything after the
# numbers, like "-1build7", is ignored).
version_ge() {
    local a="$1" b="$2" x y
    while [ -n "$a" ] || [ -n "$b" ]; do
        x="${a%%.*}"; y="${b%%.*}"
        x="${x%%[!0-9]*}"; y="${y%%[!0-9]*}"
        x="${x:-0}"; y="${y:-0}"
        [ "$x" -gt "$y" ] && return 0
        [ "$x" -lt "$y" ] && return 1
        case "$a" in *.*) a="${a#*.}" ;; *) a="" ;; esac
        case "$b" in *.*) b="${b#*.}" ;; *) b="" ;; esac
    done
    return 0
}

# The first dotted version number in a command's output; empty, never a
# failure, when there is none (set -e and pipefail would stop the script).
first_version() {
    { grep -oE '[0-9]+\.[0-9]+(\.[0-9]+)?' || true; } | head -1
}

# Angular 21 (the web UI) runs on Node.js ^20.19, ^22.12 or 24 and later.
# Ubuntu 24.04's own nodejs package is 18.19: too old (issue #161).
node_supported() {
    local v="$1" major minor
    major="${v%%.*}"
    minor="${v#*.}"; minor="${minor%%.*}"
    case "$major$minor" in *[!0-9]*|"") return 1 ;; esac
    [ "$major" -ge 24 ] && return 0
    [ "$major" -eq 22 ] && [ "$minor" -ge 12 ] && return 0
    [ "$major" -eq 20 ] && [ "$minor" -ge 19 ] && return 0
    return 1
}

ncpu() {
    nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 2
}

brew_prefix() {
    local p
    p="$(brew --prefix 2>/dev/null || true)"
    [ -z "$p" ] && [ -d /opt/homebrew ] && p=/opt/homebrew
    echo "$p"
}

# Where headers and libraries are looked for.
INC_DIRS=""
LIB_DIRS=""
setup_search_dirs() {
    local d brew sdk
    INC_DIRS="$DEPS_PREFIX/include"
    LIB_DIRS="$DEPS_PREFIX/lib"
    if [ "$PLATFORM" = mac ]; then
        brew="$(brew_prefix)"
        sdk="$(xcrun --show-sdk-path 2>/dev/null || true)"
        for d in "$brew" "$brew"/opt/* /usr/local "$sdk/usr"; do
            [ -n "$d" ] && [ -d "$d/include" ] && INC_DIRS="$INC_DIRS $d/include"
            [ -n "$d" ] && [ -d "$d/lib" ] && LIB_DIRS="$LIB_DIRS $d/lib"
        done
    else
        for d in /usr/include /usr/local/include /usr/include/*-linux-gnu*; do
            [ -d "$d" ] && INC_DIRS="$INC_DIRS $d"
        done
        for d in /usr/lib /usr/lib64 /usr/local/lib /usr/local/lib64 \
                 /usr/lib/*-linux-gnu* /lib/*-linux-gnu* /lib64; do
            [ -d "$d" ] && LIB_DIRS="$LIB_DIRS $d"
        done
    fi
}

# True when one of the comma-separated headers exists.
have_header() {
    local h d
    for h in $(echo "$1" | tr ',' ' '); do
        case "$h" in
            /*) [ -e "$h" ] && return 0 ;;
            *)  for d in $INC_DIRS; do [ -e "$d/$h" ] && return 0; done ;;
        esac
    done
    return 1
}

# True when one of the comma-separated libraries exists (or none is asked).
have_lib() {
    local l d ext
    [ -z "$1" ] && return 0
    for l in $(echo "$1" | tr ',' ' '); do
        for d in $LIB_DIRS; do
            for ext in so a dylib tbd; do
                [ -e "$d/lib$l.$ext" ] && return 0
            done
        done
    done
    return 1
}

# The C++ standard hms-cpap is built with, and so Drogon too (its API differs
# between 17 and 20, and a mix does not link): 20 against a libpqxx 8 or later
# (Homebrew's, built for C++20; CMakeLists.txt honors -DCMAKE_CXX_STANDARD=20),
# otherwise CMakeLists.txt's 17.
cxx_standard() {
    local d
    [ -z "$INC_DIRS" ] && setup_search_dirs
    for d in $INC_DIRS; do
        if [ -f "$d/pqxx/version.hxx" ]; then
            case "$(grep -E '#define PQXX_VERSION_MAJOR' "$d/pqxx/version.hxx" 2>/dev/null)" in
                *" "[89]|*" "[1-9][0-9]) echo 20; return 0 ;;
            esac
            break
        fi
    done
    echo 17
}

# ── Our Drogon ───────────────────────────────────────────────────────────────

# What the marker file in $DEPS_PREFIX says when this script built the Drogon
# there: the tag and the C++ standard, so a change of either rebuilds it.
drogon_marker_expected() {
    echo "drogon $DROGON_TAG c++$(cxx_standard)"
}

# The directory under prefix $1 holding DrogonConfig.cmake, or nothing.
drogon_config_dir_in() {
    local f
    for f in "$1"/lib/cmake/Drogon/DrogonConfig.cmake \
             "$1"/lib64/cmake/Drogon/DrogonConfig.cmake \
             "$1"/lib/*/cmake/Drogon/DrogonConfig.cmake; do
        [ -f "$f" ] && { dirname "$f"; return 0; }
    done
    return 0
}

# The Drogon version installed under prefix $1, from drogon/version.h.
drogon_version_in() {
    local v
    v="$(grep -E '#define DROGON_VERSION ' "$1/include/drogon/version.h" 2>/dev/null)" || true
    v="${v#*\"}"; echo "${v%\"*}"
}

# The Drogon to build against, as "config dir|version", or nothing: this
# script's own build in $DEPS_PREFIX (when its marker matches), else any
# installed Drogon $DROGON_MIN or later (Homebrew's, /usr/local's). apt's
# 1.8.7 in /usr is older, so it never qualifies.
drogon_find() {
    local p dir v marker brew
    # macOS: Homebrew's own first when it qualifies, since its linked headers
    # are on the build's include path whichever Drogon is linked.
    if [ "$PLATFORM" = mac ]; then
        brew="$(brew_prefix)"
        dir="$(drogon_config_dir_in "$brew")"
        v="$(drogon_version_in "$brew")"
        if [ -n "$dir" ] && [ -n "$v" ] && version_ge "$v" "$DROGON_MIN"; then
            echo "$dir|$v"
            return 0
        fi
    fi
    dir="$(drogon_config_dir_in "$DEPS_PREFIX")"
    if [ -n "$dir" ] && [ -f "$DEPS_PREFIX/hms-cpap-drogon.txt" ]; then
        marker="$(cat "$DEPS_PREFIX/hms-cpap-drogon.txt")"
        if [ "$marker" = "$(drogon_marker_expected)" ]; then
            echo "$dir|$(drogon_version_in "$DEPS_PREFIX")"
            return 0
        fi
    fi
    if [ "$PLATFORM" = mac ]; then p="$(brew_prefix)"; else p="/usr/local /usr"; fi
    for p in $p; do
        dir="$(drogon_config_dir_in "$p")"
        v="$(drogon_version_in "$p")"
        if [ -n "$dir" ] && [ -n "$v" ] && version_ge "$v" "$DROGON_MIN"; then
            echo "$dir|$v"
            return 0
        fi
    done
    return 0
}

# The config directory of the Drogon to build against, or nothing.
drogon_config_dir() {
    local f
    f="$(drogon_find)"
    echo "${f%%|*}"
}

# True when a Drogon to build against is installed.
drogon_ok() {
    [ -n "$(drogon_find)" ]
}

# ── Preflight ────────────────────────────────────────────────────────────────
# Everything is checked before anything is built, so what is missing is known
# up front, all at once, and not as a failed step ten minutes in.

PRE_PROBLEMS=""      # one line per problem, for the summary
PRE_PACKAGES=""      # apt or brew packages (and @builds) that would fix them
PRE_NODE=false       # Node.js missing or outside the supported range
PRE_OPTIONAL=""      # optional things not found
VERBOSE_CHECK=false  # --validate-deps prints every row, a build only problems

add_package() {
    local p="$1"
    [ -z "$p" ] && return 0
    case " $PRE_PACKAGES " in *" $p "*) ;; *) PRE_PACKAGES="$PRE_PACKAGES $p" ;; esac
}

# report STATUS NAME VERSION NEED PURPOSE PACKAGE
report() {
    if [ "$VERBOSE_CHECK" = true ]; then
        printf '  %-8s %-15s %-9s %-9s %-47s %s\n' "$1" "$2" "$3" "$4" "$5" "$6"
    fi
}

problem() {
    # NAME STATUS WHY PACKAGE
    PRE_PROBLEMS="$PRE_PROBLEMS
  $(printf '%-16s %-8s %s' "$1" "$2" "$3")"
    add_package "$4"
}

node_problem() {
    PRE_PROBLEMS="$PRE_PROBLEMS
  $(printf '%-16s %-8s %s' "$1" "$2" "$3")"
    PRE_NODE=true
}

pkg_for() {
    # The package for this platform: APT BREW
    if [ "$PLATFORM" = mac ]; then echo "$2"; else echo "$1"; fi
}

# How a package is shown in the table.
pkg_label() {
    case "$1" in
        @drogon) echo "built: Drogon $DROGON_TAG" ;;
        @paho)   echo "built: paho.mqtt.cpp $PAHO_CPP_TAG" ;;
        xcode-cli) echo "xcode-select --install" ;;
        *)       echo "$1" ;;
    esac
}

check_tools() {
    local v cxx cc probe_dir pkg c

    # cmake
    pkg="$(pkg_for cmake cmake)"
    if command -v cmake >/dev/null 2>&1; then
        v="$(cmake --version 2>/dev/null | first_version)" || true
        if version_ge "$v" 3.16; then
            report ok cmake "$v" required "configures the build (3.16+)" "$pkg"
        else
            report "TOO OLD" cmake "$v" required "configures the build (3.16+)" "$pkg"
            problem cmake "TOO OLD" "$v installed, the build needs CMake 3.16 or later" "$pkg"
        fi
    else
        report MISSING cmake "" required "configures the build (3.16+)" "$pkg"
        problem cmake MISSING "configures the build (needs 3.16 or later)" "$pkg"
    fi

    # C++ compiler, and that it does C++17 with <filesystem>
    pkg="$(pkg_for build-essential xcode-cli)"
    cxx=""
    for c in "${CXX:-}" c++ g++ clang++; do
        [ -n "$c" ] && command -v "$c" >/dev/null 2>&1 && { cxx="$c"; break; }
    done
    if [ -z "$cxx" ]; then
        report MISSING "C++ compiler" "" required "compiles hms-cpap (C++17)" "$(pkg_label "$pkg")"
        problem "C++ compiler" MISSING "compiles hms-cpap (needs C++17)" "$pkg"
    else
        v="$("$cxx" --version 2>/dev/null | head -1 | first_version)" || true
        probe_dir="$(mktemp -d 2>/dev/null || echo /tmp/hms-cpap-probe.$$)"
        mkdir -p "$probe_dir"
        printf '%s\n' '#include <filesystem>' '#include <optional>' \
            '#include <string_view>' '#include <variant>' \
            'int main() { std::filesystem::path p("."); std::optional<int> o; std::string_view s; return (int)s.size(); }' \
            > "$probe_dir/probe.cpp"
        if "$cxx" -std=c++17 -c "$probe_dir/probe.cpp" -o "$probe_dir/probe.o" >/dev/null 2>&1; then
            report ok "C++ compiler" "$v" required "compiles hms-cpap (C++17)" "$cxx"
        else
            report "TOO OLD" "C++ compiler" "$v" required "compiles hms-cpap (C++17)" "$(pkg_label "$pkg")"
            problem "C++ compiler" "TOO OLD" "$cxx $v cannot compile C++17 with <filesystem>" "$pkg"
        fi
        rm -rf "$probe_dir"
    fi

    # C compiler (llama.cpp's ggml, BUILD_WITH_LOCAL_MODEL, on)
    cc=""
    for c in "${CC:-}" cc gcc clang; do
        [ -n "$c" ] && command -v "$c" >/dev/null 2>&1 && { cc="$c"; break; }
    done
    if [ -n "$cc" ]; then
        v="$("$cc" --version 2>/dev/null | head -1 | first_version)" || true
        report ok "C compiler" "$v" required "llama.cpp's ggml (local model)" "$cc"
    else
        report MISSING "C compiler" "" required "llama.cpp's ggml (local model)" "$(pkg_label "$pkg")"
        problem "C compiler" MISSING "llama.cpp's ggml, the local sleep model's runtime" "$pkg"
    fi

    # make
    if command -v make >/dev/null 2>&1; then
        v="$(make --version 2>/dev/null | first_version)" || true
        report ok make "$v" required "runs the build" "$(pkg_label "$pkg")"
    else
        report MISSING make "" required "runs the build" "$(pkg_label "$pkg")"
        problem make MISSING "runs the build" "$pkg"
    fi

    # git
    pkg="$(pkg_for git git)"
    if command -v git >/dev/null 2>&1; then
        v="$(git --version 2>/dev/null | first_version)" || true
        report ok git "$v" required "downloads the FetchContent sources" "$pkg"
    else
        report MISSING git "" required "downloads the FetchContent sources" "$pkg"
        problem git MISSING "CMake downloads the parser, hms-shared, miniz and llama.cpp with it" "$pkg"
    fi

    # Node.js and npm (the web UI)
    if [ "$SKIP_FE" = true ]; then
        report skipped node "" "web UI" "builds the web UI (--skip-fe)" ""
        report skipped npm "" "web UI" "installs its packages (--skip-fe)" ""
    else
        pkg="$(pkg_for "Node.js 22 (NodeSource)" node@22)"
        if command -v node >/dev/null 2>&1; then
            v="$(node --version 2>/dev/null)" || true; v="${v#v}"
            if node_supported "$v"; then
                report ok node "$v" "web UI" "builds it (20.19+, 22.12+, 24+)" "$pkg"
            else
                report "TOO OLD" node "$v" "web UI" "builds it (20.19+, 22.12+, 24+)" "$pkg"
                node_problem node "TOO OLD" "$v installed; the web UI (Angular 21) needs 20.19+, 22.12+ or 24+"
            fi
        else
            report MISSING node "" "web UI" "builds it (20.19+, 22.12+, 24+)" "$pkg"
            node_problem node MISSING "builds the web UI (needs 20.19+, 22.12+ or 24+)"
        fi
        if command -v npm >/dev/null 2>&1; then
            v="$(npm --version 2>/dev/null | first_version)" || true
            if version_ge "$v" 8; then
                report ok npm "$v" "web UI" "installs its packages (8+)" "comes with Node.js"
            else
                report "TOO OLD" npm "$v" "web UI" "installs its packages (8+)" "comes with Node.js"
                node_problem npm "TOO OLD" "$v installed, needs 8 or later (comes with Node.js 22)"
            fi
        else
            report MISSING npm "" "web UI" "installs its packages (8+)" "comes with Node.js"
            node_problem npm MISSING "installs the web UI's packages (comes with Node.js)"
        fi
    fi
}

check_libraries() {
    local id need plat headers libs pc keys apt brew purpose pkg v label found
    while IFS=';' read -r id need plat headers libs pc keys apt brew purpose; do
        [ -z "$id" ] && continue
        [ "$plat" != all ] && [ "$plat" != "$PLATFORM" ] && continue
        pkg="$(pkg_for "$apt" "$brew")"
        case "$need" in
            optional:*) label="optional" ;;
            *)          label="$need" ;;
        esac
        found=false
        v=""
        if [ "$id" = drogon ]; then
            v="$(drogon_find)"; v="${v#*|}"
            [ -n "$v" ] && found=true
        elif have_header "$headers" && have_lib "$libs"; then
            found=true
            if [ -n "$pc" ] && command -v pkg-config >/dev/null 2>&1; then
                v="$(pkg-config --modversion "$pc" 2>/dev/null || true)"
            fi
        fi
        if [ "$found" = true ]; then
            report ok "$id" "$v" "$label" "$purpose" "$(pkg_label "$pkg")"
        else
            case "$need" in
                optional:*)
                    report "-" "$id" "" "$label" "$purpose" "$(pkg_label "$pkg")"
                    PRE_OPTIONAL="$PRE_OPTIONAL
  $(printf '%-16s %s, only with %s (%s)' "$id" "$purpose" "${need#optional:}" "$(pkg_label "$pkg")")"
                    ;;
                *)
                    report MISSING "$id" "" "$label" "$purpose" "$(pkg_label "$pkg")"
                    problem "$id" MISSING "$purpose" "$pkg"
                    ;;
            esac
        fi
    done <<EOF
$REQUIREMENTS
EOF

    # gnuplot: optional, at run time.
    if command -v gnuplot >/dev/null 2>&1; then
        v="$(gnuplot --version 2>/dev/null | first_version)" || true
        report ok gnuplot "$v" "run time" "the charts in PDF reports" "gnuplot"
    else
        report "-" gnuplot "" "run time" "the charts in PDF reports" "gnuplot"
        PRE_OPTIONAL="$PRE_OPTIONAL
  $(printf '%-16s %s' gnuplot "the charts in PDF reports, at run time (gnuplot)")"
    fi
}

# Forgets an earlier check's results, so the check can run again after an
# install.
reset_preflight() {
    PRE_PROBLEMS=""
    PRE_PACKAGES=""
    PRE_NODE=false
    PRE_OPTIONAL=""
    hash -r 2>/dev/null || true
}

# Runs every check. Returns 1 when something required is missing or too old.
preflight() {
    reset_preflight
    setup_search_dirs
    if [ "$VERBOSE_CHECK" = true ]; then
        echo ""
        if [ "$PLATFORM" = mac ]; then
            echo "Requirements (macOS; package names are Homebrew's):"
        else
            echo "Requirements (Linux; package names are Debian / Ubuntu apt's):"
        fi
        printf '  %-8s %-15s %-9s %-9s %-47s %s\n' STATUS NAME VERSION NEEDED "FOR" PACKAGE
    fi
    check_tools
    check_libraries

    if [ -n "$PRE_OPTIONAL" ] && [ "$VERBOSE_CHECK" = true ]; then
        echo ""
        echo "Optional, not found (the default build does not need them):$PRE_OPTIONAL"
    fi

    if [ -z "$PRE_PROBLEMS" ]; then
        echo ""
        echo "Requirements: everything needed is installed."
        return 0
    fi
    return 1
}

# A conflict the script must not resolve on its own, or nothing. On macOS,
# a Homebrew drogon older than $DROGON_MIN linked into <brew>/include shadows
# the one built here: the build puts <brew>/include (libharu's directory) on
# the include path ahead of an imported target's, so Homebrew's Drogon headers
# would be compiled against the other Drogon's library and the link fails.
# (A Homebrew drogon $DROGON_MIN or later is simply used.)
drogon_conflict() {
    local brew dir
    if [ "$PLATFORM" = mac ]; then
        brew="$(brew_prefix)"
        dir="$(drogon_config_dir)"
        if [ -n "$brew" ] && [ -f "$brew/include/drogon/drogon.h" ]; then
            case "$dir" in
                "$brew"/*) ;;
                *) echo "Homebrew's drogon $(drogon_version_in "$brew") (older than $DROGON_MIN, which fixes fragmented WebSocket messages) is linked into $brew/include, and those headers come first in the build, ahead of the Drogon built in $DEPS_PREFIX; the two do not link together." ;;
            esac
        fi
    fi
    return 0
}
DROGON_CONFLICT_FIX="brew upgrade drogon (to $DROGON_MIN or later, which is then used as it is), or brew unlink drogon (it stays installed; brew link drogon puts it back), then run again."

# Splits the apt packages into APT_IN_ARCHIVE and APT_NOT_IN_ARCHIVE; the
# packages this script builds (@drogon) are neither. Without apt's lists there
# is nothing to ask, and all of them count as in the archive.
APT_IN_ARCHIVE=""
APT_NOT_IN_ARCHIVE=""
apt_split() {
    local p lists=false
    APT_IN_ARCHIVE=""
    APT_NOT_IN_ARCHIVE=""
    if command -v apt-cache >/dev/null 2>&1 && ls /var/lib/apt/lists/*Packages* >/dev/null 2>&1; then
        lists=true
    fi
    for p in $PRE_PACKAGES; do
        case "$p" in @*) continue ;; esac
        if [ "$lists" = false ]; then
            APT_IN_ARCHIVE="$APT_IN_ARCHIVE $p"
            continue
        fi
        # Read whole, not piped to grep -q: under pipefail an early grep exit
        # fails apt-cache with SIGPIPE.
        case "$(apt-cache policy "$p" 2>/dev/null)" in
            *"Candidate: "[0-9]*) APT_IN_ARCHIVE="$APT_IN_ARCHIVE $p" ;;
            *)                    APT_NOT_IN_ARCHIVE="$APT_NOT_IN_ARCHIVE $p" ;;
        esac
    done
}

# Prints what is missing or too old, and what the default run would do.
print_problems() {
    local brew_list="" p
    echo ""
    echo "Missing or too old:"
    echo "$PRE_PROBLEMS" | sed '/^$/d'
    echo ""
    echo "Run $0 (without --validate-deps) to install them and build. It would:"
    if [ "$PLATFORM" = mac ]; then
        for p in $PRE_PACKAGES; do
            case "$p" in xcode-cli|@*) ;; *) brew_list="$brew_list $p" ;; esac
        done
        case " $PRE_PACKAGES " in *" xcode-cli "*) echo "  xcode-select --install   # the compilers and make" ;; esac
        [ -n "$brew_list" ] && echo "  brew install$brew_list"
        [ "$PRE_NODE" = true ] && echo "  brew install node@22"
    elif command -v apt-get >/dev/null 2>&1; then
        apt_split
        if [ -n "$APT_IN_ARCHIVE" ] || [ -n "$APT_NOT_IN_ARCHIVE" ]; then
            echo "  sudo apt-get update"
            echo "  sudo apt-get install -y$APT_IN_ARCHIVE$APT_NOT_IN_ARCHIVE"
        fi
        [ -n "$APT_NOT_IN_ARCHIVE" ] && echo "  (not in this release's packages, so it would stop:$APT_NOT_IN_ARCHIVE)"
        [ "$PRE_NODE" = true ] && echo "  Node.js 22 from NodeSource (https://deb.nodesource.com/setup_22.x), not the distribution's nodejs"
    else
        echo "  nothing: it installs with apt (Debian, Ubuntu) or Homebrew (macOS) only."
        echo "  The package names above are Debian / Ubuntu's:$PRE_PACKAGES"
    fi
    case " $PRE_PACKAGES " in *" @drogon "*)
        echo "  build Drogon $DROGON_TAG from source into $DEPS_PREFIX" ;;
    esac
    case " $PRE_PACKAGES " in *" @paho "*)
        echo "  build paho.mqtt.cpp $PAHO_CPP_TAG into $DEPS_PREFIX" ;;
    esac
    [ "$PRE_NODE" = true ] && echo "  (or build the backend only, without Node.js: $0 --skip-fe)"
    return 0
}

# ── Installing what is missing ───────────────────────────────────────────────
# The default run installs what the check found missing, showing each command
# before it runs it (sudo asks for the password as usual), then checks again.
# It stops only on a conflict it must not resolve on its own.

SUDO=""
INSTALL_LOG=""

run_cmd() {
    echo "+ $*"
    "$@"
}

# Runs a package manager command, its output shown and kept for stop().
run_logged() {
    echo "+ $*"
    "$@" 2>&1 | tee "$INSTALL_LOG"
}

# Stops on a conflict: what conflicts, and what to do. $1 the reason, $2 what
# to do; the package manager's own words follow when there are any.
stop_conflict() {
    echo ""
    echo "STOP: $1"
    if [ -n "$INSTALL_LOG" ] && [ -s "$INSTALL_LOG" ]; then
        local lines
        lines="$(grep -E '^E:|Conflicts|Breaks|held|not going to be installed|Depends:|Error:|conflict|Cannot install|unmet' "$INSTALL_LOG" || true)"
        if [ -n "$lines" ]; then
            echo "The package manager said:"
            # shellcheck disable=SC2001  # indents every line, not one
            echo "$lines" | sed 's/^/  /'
        fi
    fi
    echo "What to do: $2"
    echo "Nothing was built. Then run $0 again."
    exit 1
}

apt_install() {
    # shellcheck disable=SC2086  # the package list is meant to split
    run_logged $SUDO env DEBIAN_FRONTEND=noninteractive apt-get install -y "$@" \
        || stop_conflict "apt-get could not install:$(printf ' %s' "$@")" \
            "resolve what apt reports above (held packages: apt-mark showhold, then sudo apt-mark unhold <package>; broken or conflicting ones: sudo apt-get -f install, or remove the package that conflicts)."
}

install_missing_apt() {
    local tmp
    if [ "$(id -u)" -ne 0 ]; then
        if ! command -v sudo >/dev/null 2>&1; then
            stop_conflict "not root and no sudo, so nothing can be installed." \
                "run this as root, or install sudo, or install the packages above by hand."
        fi
        SUDO=sudo
    fi

    run_logged $SUDO env DEBIAN_FRONTEND=noninteractive apt-get update \
        || stop_conflict "apt-get update failed." "fix the apt sources it reports above."
    # Node.js from NodeSource needs curl to fetch its setup script.
    if [ "$PRE_NODE" = true ] && ! command -v curl >/dev/null 2>&1; then
        add_package curl
        add_package ca-certificates
    fi
    apt_split
    if [ -n "$APT_NOT_IN_ARCHIVE" ]; then
        stop_conflict "not in this release's packages:$APT_NOT_IN_ARCHIVE" \
            "install them another way (a newer release, or from source), or enable the archive that has them."
    fi
    if [ -n "$APT_IN_ARCHIVE" ]; then
        # shellcheck disable=SC2086
        apt_install $APT_IN_ARCHIVE
    fi

    # Node.js 22 from NodeSource, never the distribution's nodejs (Ubuntu
    # 24.04's is 18, too old for the web UI).
    if [ "$PRE_NODE" = true ]; then
        echo ""
        echo "Installing Node.js 22 from NodeSource."
        tmp="$(mktemp -d)"
        run_logged curl -fsSL https://deb.nodesource.com/setup_22.x -o "$tmp/nodesource_setup.sh" \
            || stop_conflict "could not download NodeSource's setup script." "check the network, or install Node.js 22 from nodejs.org or nvm."
        run_logged $SUDO env DEBIAN_FRONTEND=noninteractive bash "$tmp/nodesource_setup.sh" \
            || stop_conflict "NodeSource's setup script failed." "fix what it reports above, or install Node.js 22 from nodejs.org or nvm."
        apt_install nodejs
        rm -rf "$tmp"
    fi
}

install_missing_brew() {
    local formulas="" p prefix
    if ! command -v brew >/dev/null 2>&1; then
        stop_conflict "Homebrew is not installed, so nothing can be installed." \
            "install Homebrew (https://brew.sh)."
    fi
    case " $PRE_PACKAGES " in *" xcode-cli "*)
        # Opens Apple's installer window and returns at once.
        run_cmd xcode-select --install || true
        stop_conflict "the compilers are not installed; Apple's installer has been opened." \
            "finish the Command Line Tools install in the window that opened."
        ;;
    esac
    for p in $PRE_PACKAGES; do
        case "$p" in @*) ;; *) formulas="$formulas $p" ;; esac
    done
    if [ -n "$formulas" ]; then
        # shellcheck disable=SC2086  # the formula list is meant to split
        run_logged brew install $formulas \
            || stop_conflict "brew could not install:$formulas" \
                "resolve what Homebrew reports above (brew doctor; for a linked conflict, brew unlink <formula>)."
    fi
    if [ "$PRE_NODE" = true ]; then
        run_logged brew install node@22 \
            || stop_conflict "brew could not install node@22." "resolve what Homebrew reports above."
        # node@22 is keg-only: on PATH for this run, and said how to keep it.
        prefix="$(brew --prefix node@22)"
        PATH="$prefix/bin:$PATH"
        export PATH
        echo "  node@22 is in $prefix/bin; add it to PATH in your shell profile to keep it."
    fi
}

# CMAKE_PREFIX_PATH for the source builds and the main build: our prefix
# first, then (macOS) Homebrew and its keg-only formulas.
cmake_prefix_path() {
    local p="$DEPS_PREFIX" brew k
    if [ "$PLATFORM" = mac ]; then
        brew="$(brew_prefix)"
        # The kegs before the Homebrew root, so openssl@3 wins over a linked
        # OpenSSL 4 (Trantor in Drogon v1.9.0 does not compile against 4).
        for k in openssl@3 libpq jsoncpp sqlite; do
            [ -d "$brew/opt/$k" ] && p="$p;$brew/opt/$k"
        done
        [ -n "$brew" ] && p="$p;$brew"
    fi
    echo "$p"
}

# -DOPENSSL_ROOT_DIR for macOS's openssl@3 keg; nothing elsewhere.
openssl_root_arg() {
    local brew
    if [ "$PLATFORM" = mac ]; then
        brew="$(brew_prefix)"
        [ -d "$brew/opt/openssl@3" ] && echo "-DOPENSSL_ROOT_DIR=$brew/opt/openssl@3"
    fi
    return 0
}

# Upstream Drogon $DROGON_TAG (it has the fragmented-message fix, so no patch)
# with the Dockerfile's options, into $DEPS_PREFIX. Its dependencies come from
# the package manager.
build_drogon() {
    local tmp log
    echo ""
    echo "Building Drogon $DROGON_TAG from source into $DEPS_PREFIX."
    tmp="$(mktemp -d)"
    log="$tmp/drogon-build.log"
    # A chain of &&, not set -e: errexit is off inside a subshell tested by ||.
    (
        cd "$tmp" &&
        run_cmd git -c advice.detachedHead=false clone -q --depth 1 --branch "$DROGON_TAG" \
            --recurse-submodules --shallow-submodules https://github.com/drogonframework/drogon.git &&
        # Drogon and its Trantor build with -Werror, and newer compilers warn
        # where a release was clean (Apple clang 21 on 1.9.0: Trantor's unused
        # fut.get() result). A warning flag given on the command line cannot undo it,
        # since their own -Wall comes later, so -Werror is taken out of this
        # throwaway checkout. Nothing else in it changes.
        echo "+ (drop -Werror from drogon/CMakeLists.txt and drogon/trantor/CMakeLists.txt)" &&
        for f in drogon/CMakeLists.txt drogon/trantor/CMakeLists.txt; do
            sed 's/ -Werror)/)/' "$f" > "$f.tmp" && mv "$f.tmp" "$f" || exit 1
        done &&
        echo "+ cmake -S drogon -B drogon/build -DCMAKE_INSTALL_PREFIX=$DEPS_PREFIX -DBUILD_SHARED_LIBS=OFF -DBUILD_CTL=OFF -DBUILD_EXAMPLES=OFF -DBUILD_ORM=OFF -DBUILD_YAML_CONFIG=OFF -DBUILD_TESTING=OFF" &&
        cmake -S drogon -B drogon/build \
            -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$DEPS_PREFIX" \
            -DCMAKE_PREFIX_PATH="$(cmake_prefix_path)" -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
            -DCMAKE_CXX_STANDARD="$(cxx_standard)" ${OSSL_ARG:+"$OSSL_ARG"} \
            -DBUILD_SHARED_LIBS=OFF -DBUILD_CTL=OFF -DBUILD_EXAMPLES=OFF -DBUILD_ORM=OFF \
            -DBUILD_YAML_CONFIG=OFF -DBUILD_TESTING=OFF > "$log" 2>&1 &&
        echo "+ cmake --build drogon/build -j$(ncpu)" &&
        cmake --build drogon/build -j"$(ncpu)" >> "$log" 2>&1 &&
        echo "+ cmake --install drogon/build" &&
        cmake --install drogon/build >> "$log" 2>&1
    ) || {
        cp "$log" "$DEPS_PREFIX.drogon-build.log" 2>/dev/null || true
        echo "---- last 30 lines of the Drogon build ----"
        tail -30 "$log" 2>/dev/null || true
        stop_conflict "the Drogon source build failed (log: $DEPS_PREFIX.drogon-build.log)." \
            "fix what its log reports above; its own dependencies (jsoncpp, OpenSSL, zlib, Brotli, uuid) come from the package manager."
    }
    drogon_marker_expected > "$DEPS_PREFIX/hms-cpap-drogon.txt"
    rm -rf "$tmp"
}

# paho.mqtt.cpp with its bundled C library, as CI builds it on macOS (Homebrew
# has no formula for it), into $DEPS_PREFIX.
build_paho_cpp() {
    local tmp log
    echo ""
    echo "Building paho.mqtt.cpp $PAHO_CPP_TAG into $DEPS_PREFIX (no Homebrew formula)."
    tmp="$(mktemp -d)"
    log="$tmp/paho-build.log"
    (
        cd "$tmp" &&
        run_cmd git -c advice.detachedHead=false clone -q --depth 1 --branch "$PAHO_CPP_TAG" --recurse-submodules --shallow-submodules \
            https://github.com/eclipse/paho.mqtt.cpp.git &&
        echo "+ cmake -S paho.mqtt.cpp -B paho.mqtt.cpp/build -DCMAKE_INSTALL_PREFIX=$DEPS_PREFIX -DPAHO_WITH_MQTT_C=ON -DPAHO_WITH_SSL=ON" &&
        cmake -S paho.mqtt.cpp -B paho.mqtt.cpp/build \
            -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$DEPS_PREFIX" \
            -DCMAKE_PREFIX_PATH="$(cmake_prefix_path)" -DPAHO_WITH_MQTT_C=ON -DPAHO_WITH_SSL=ON \
            ${OSSL_ARG:+"$OSSL_ARG"} \
            -DPAHO_BUILD_SHARED=ON -DPAHO_BUILD_STATIC=OFF -DPAHO_ENABLE_TESTING=OFF > "$log" 2>&1 &&
        echo "+ cmake --build paho.mqtt.cpp/build -j$(ncpu)" &&
        cmake --build paho.mqtt.cpp/build -j"$(ncpu)" >> "$log" 2>&1 &&
        echo "+ cmake --install paho.mqtt.cpp/build" &&
        cmake --install paho.mqtt.cpp/build >> "$log" 2>&1
    ) || {
        echo "---- last 30 lines of the paho.mqtt.cpp build ----"
        tail -30 "$log" 2>/dev/null || true
        stop_conflict "the paho.mqtt.cpp source build failed." "fix what its log reports above."
    }
    rm -rf "$tmp"
}

# Installs what preflight found missing; stops (exit 1) only on a conflict.
install_missing() {
    echo ""
    echo "Missing or too old:"
    echo "$PRE_PROBLEMS" | sed '/^$/d'
    echo ""
    echo "Installing them (each command is shown before it runs):"
    INSTALL_LOG="$(mktemp)"
    if [ "$PLATFORM" = mac ]; then
        install_missing_brew
    elif command -v apt-get >/dev/null 2>&1; then
        install_missing_apt
    else
        stop_conflict "no apt-get here: this script installs with apt (Debian, Ubuntu) or Homebrew (macOS) only." \
            "install the requirements listed above with your distribution's package manager (the names above are Debian / Ubuntu's)."
    fi
    # The source builds, once their dependencies are in.
    case " $PRE_PACKAGES " in *" @drogon "*) mkdir -p "$DEPS_PREFIX"; build_drogon ;; esac
    case " $PRE_PACKAGES " in *" @paho "*) mkdir -p "$DEPS_PREFIX"; build_paho_cpp ;; esac
    rm -f "$INSTALL_LOG"
    INSTALL_LOG=""
}

# ── Explaining a failed step ─────────────────────────────────────────────────
# A step that fails because something is missing says so in its own words
# (CMake, the compiler, the linker, npm). Those are translated into the
# requirement and its package; anything else keeps the log tail alone.

# The requirement whose cmake names match $1 (case-insensitive): prints
# "id;apt;brew" or nothing.
lookup_requirement() {
    local token id need plat headers libs pc keys apt brew purpose k
    token="$(echo "$1" | tr '[:upper:]' '[:lower:]')"
    while IFS=';' read -r id need plat headers libs pc keys apt brew purpose; do
        [ -z "$id" ] && continue
        [ "$plat" != all ] && [ "$plat" != "$PLATFORM" ] && continue
        for k in $(echo "$keys" | tr ',' ' '); do
            if [ "$(echo "$k" | tr '[:upper:]' '[:lower:]')" = "$token" ]; then
                echo "$id;$apt;$brew"
                return 0
            fi
        done
    done <<EOF
$REQUIREMENTS
EOF
    return 1
}

explain_failure() {
    local log="$1" tokens t hit id apt brew pkg said=""
    [ -f "$log" ] || return 0

    # Names a failed configure, compile or link gives to what it did not find.
    tokens="$(
        {
            grep -oE 'Could NOT find [A-Za-z0-9_+.-]+' "$log" | awk '{print $4}'
            grep -oE "No package '[^']+' found" "$log" | sed -E "s/No package '([^']+)' found/\1/"
            grep -oE 'Could not find a package configuration file provided by "[^"]+"' "$log" \
                | sed -E 's/.*provided by "([^"]+)"/\1/'
            grep -oE 'Could not find [A-Z0-9_]+ using the following names' "$log" | awk '{print $4}'
            grep -oE 'fatal error: [^:]+: No such file or directory' "$log" \
                | sed -E 's/fatal error: ([^:]+):.*/\1/'
            grep -oE "fatal error: '[^']+' file not found" "$log" \
                | sed -E "s/fatal error: '([^']+)'.*/\1/"
            grep -oE 'cannot find -l[A-Za-z0-9_+.-]+' "$log" | sed 's/cannot find -l//'
            grep -oE 'library not found for -l[A-Za-z0-9_+.-]+' "$log" | sed 's/.*for -l//'
            # "set to NOTFOUND" lists the variables one per line, indented.
            sed -n '/set to NOTFOUND/,/^--/p' "$log" | grep -oE '^ *[A-Z0-9_]+_LIB' | tr -d ' '
            grep -oE 'libhpdf not found' "$log" | sed 's/.*/hpdf/'
            grep -oE 'no MySQL/MariaDB client was found' "$log" | sed 's/.*/mysql.h/'
        } 2>/dev/null | awk 'NF && !seen[$0]++'
    )" || true

    for t in $tokens; do
        hit="$(lookup_requirement "$t" || true)"
        if [ -n "$hit" ]; then
            id="${hit%%;*}"; hit="${hit#*;}"
            apt="${hit%%;*}"; brew="${hit#*;}"
            pkg="$(pkg_for "$apt" "$brew")"
            case " $said " in *" $id "*) continue ;; esac
            said="$said $id"
            case "$pkg" in
                @*) echo "Missing dependency: $id (this script builds it: run $0 without --validate-deps)" ;;
                *)  if [ "$PLATFORM" = mac ]; then
                        echo "Missing dependency: $id (install: brew install $pkg)"
                    else
                        echo "Missing dependency: $id (install: sudo apt-get install $pkg)"
                    fi ;;
            esac
        else
            case "$t" in
                *.h|*.hpp|*/*) echo "Missing dependency: the header $t (its library's development package is not installed)" ;;
                *)             echo "Missing dependency: $t (not in this script's list; its development package is not installed)" ;;
            esac
        fi
    done

    # npm: the Node.js version, or a native module's build tools.
    local node_v
    node_v="$(node --version 2>/dev/null)" || true
    if grep -qE 'EBADENGINE|npm ERR! engine|Unsupported engine|requires a minimum Node.js version' "$log" 2>/dev/null \
            && ! node_supported "${node_v#v}"; then
        echo "Missing dependency: a supported Node.js (20.19+, 22.12+ or 24+; this is $(node --version 2>/dev/null || echo none))"
    fi
    if grep -q 'gyp ERR!' "$log" 2>/dev/null; then
        echo "Missing dependency: node-gyp's build tools for a native npm module (python3, make, a C++ compiler; apt: python3 build-essential)"
    fi
}

# Prints what a failed step was missing, then the end of its log, and stops.
fail_with_log() {
    local explained
    echo ""
    echo "ERROR: $1"
    explained="$(explain_failure "$2")" || true
    if [ -n "$explained" ]; then
        echo "$explained"
        echo "(Check everything at once: $0 --validate-deps)"
    fi
    # CMake reports its first error long before the end of its log.
    if grep -q '^CMake Error' "$2" 2>/dev/null; then
        echo "---- first CMake error in $2 ----"
        { grep -A10 -m1 '^CMake Error' "$2" || true; } | head -11
    fi
    echo "---- last 40 lines of $2 ----"
    tail -40 "$2" || true
    echo "---- full log: $2 ----"
    exit 1
}

usage() {
    echo "Usage: $0 [--deploy] [--skip-fe] [--validate-deps]"
    echo "  (none)           Install what is missing (apt or Homebrew; Drogon $DROGON_TAG is"
    echo "                   built from source unless $DROGON_MIN+ is installed), then build"
    echo "                   and run the tests"
    echo "  --deploy         Then install binary and restart hms-cpap systemd service"
    echo "  --skip-fe        Skip Angular frontend build (backend only, no Node.js needed)"
    echo "  --validate-deps  Only check the requirements and list them; install and build"
    echo "                   nothing. Exit 0 when complete, 1 when something is missing"
    echo "  --check          The same as --validate-deps"
    echo "  --help           This text"
}

DEPLOY=false
SKIP_FE=false
CHECK_ONLY=false
OSSL_ARG="$(openssl_root_arg)"

for arg in "$@"; do
    case "$arg" in
        --deploy)  DEPLOY=true ;;
        --skip-fe) SKIP_FE=true ;;
        --validate-deps|--check) CHECK_ONLY=true ;;
        --help|-h) usage; exit 0 ;;
        *)         echo "Unknown option: $arg"; usage; exit 2 ;;
    esac
done

echo "HMS-CPAP Build"
echo "=============="

# ── Prerequisites ────────────────────────────────────────────────────────────
if [ "$CHECK_ONLY" = true ]; then
    VERBOSE_CHECK=true
    status=0
    preflight || { print_problems; status=1; }
    conflict="$(drogon_conflict)"
    if [ -n "$conflict" ]; then
        echo ""
        echo "CONFLICT: $conflict"
        echo "What to do: $DROGON_CONFLICT_FIX"
        status=1
    fi
    exit "$status"
fi

if ! preflight; then
    install_missing
    echo ""
    echo "Checking again..."
    if ! preflight; then
        echo ""
        echo "STOP: still missing or too old after installing:"
        echo "$PRE_PROBLEMS" | sed '/^$/d'
        echo "What to do: this release's package is older than the build needs, or an install"
        echo "above did not take. Install a newer version of each one listed (from its project,"
        echo "or a newer release's packages), then run $0 again. Nothing was built."
        exit 1
    fi
fi
conflict="$(drogon_conflict)"
[ -n "$conflict" ] && stop_conflict "$conflict" "$DROGON_CONFLICT_FIX"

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

# The chosen Drogon, named outright: a cache from an earlier configure may
# still point at another one (apt's 1.8.7).
CMAKE_ARGS="-DCMAKE_BUILD_TYPE=Release -DBUILD_TESTS=ON -DBUILD_WITH_WEB=ON"
DROGON_FOUND="$(drogon_find)"
DROGON_DIR="${DROGON_FOUND%%|*}"
TRANTOR_ARG=""
[ -d "$(dirname "$DROGON_DIR")/Trantor" ] && TRANTOR_ARG="-DTrantor_DIR=$(dirname "$DROGON_DIR")/Trantor"
echo "  Drogon ${DROGON_FOUND#*|}: $DROGON_DIR"
# shellcheck disable=SC2086  # CMAKE_ARGS is meant to split
cmake $CMAKE_ARGS -DCMAKE_CXX_STANDARD="$(cxx_standard)" \
    -DCMAKE_PREFIX_PATH="$(cmake_prefix_path)" ${OSSL_ARG:+"$OSSL_ARG"} \
    -DDrogon_DIR="$DROGON_DIR" ${TRANTOR_ARG:+"$TRANTOR_ARG"} \
    .. > "$LOG_DIR/cmake.log" 2>&1 \
    || fail_with_log "cmake failed" "$LOG_DIR/cmake.log"
tail -3 "$LOG_DIR/cmake.log"
make -j"$(ncpu)" > "$LOG_DIR/make.log" 2>&1 \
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
