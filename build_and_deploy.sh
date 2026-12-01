#!/bin/bash
# HMS-CPAP Build & Deploy
# Builds frontend (Angular) + backend (C++), runs tests, optionally deploys.
#
# Usage:
#   ./build_and_deploy.sh              # Build + test only
#   ./build_and_deploy.sh --deploy     # Build + test + deploy to systemd
#   ./build_and_deploy.sh --skip-fe    # Skip frontend build (backend only)
#   ./build_and_deploy.sh --check      # Check the requirements, build nothing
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
#                    miniz, hms-shared and llama.cpp at configure time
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
REQUIREMENTS="
drogon;required;all;drogon/drogon.h;drogon;;Drogon,Trantor;libdrogon-dev;drogon;web server and web UI (BUILD_WITH_WEB, on)
jsoncpp;required;all;json/json.h,jsoncpp/json/json.h;jsoncpp;jsoncpp;jsoncpp,Jsoncpp,json/json.h;libjsoncpp-dev;jsoncpp;JSON for the API and config
curl;required;all;curl/curl.h;curl;libcurl;CURL,curl/curl.h;libcurl4-openssl-dev;curl;HTTP client (cloud, LLM, ez Share)
openssl;required;all;openssl/ssl.h;ssl;openssl;OpenSSL,openssl/ssl.h;libssl-dev;openssl@3;TLS and hashing
sqlite3;required;all;sqlite3.h;sqlite3;sqlite3;SQLite3,SQLITE3_LIB,sqlite3.h;libsqlite3-dev;sqlite;the default database
libpq;required;all;libpq-fe.h,postgresql/libpq-fe.h;pq;libpq;PostgreSQL,pg,PQ_LIB,libpq-fe.h;libpq-dev;libpq;PostgreSQL client (BUILD_WITH_POSTGRESQL, on)
libpqxx;required;all;pqxx/pqxx;pqxx;libpqxx;libpqxx,PQXX_LIB,pqxx/pqxx;libpqxx-dev;libpqxx;PostgreSQL C++ API (BUILD_WITH_POSTGRESQL, on)
libharu;required;all;hpdf.h;hpdf;;HPDF_LIB,libhpdf,hpdf,hpdf.h;libhpdf-dev;libharu;PDF reports
nlohmann-json;required;all;nlohmann/json.hpp;;nlohmann_json;nlohmann_json,nlohmann/json.hpp;nlohmann-json3-dev;nlohmann-json;JSON (LLM, MQTT, models)
spdlog;required;all;spdlog/spdlog.h;spdlog;spdlog;spdlog,spdlog/spdlog.h;libspdlog-dev;spdlog;logging
paho-mqtt-c;required;all;MQTTAsync.h;paho-mqtt3as;;PAHO_MQTT3AS_LIB,paho-mqtt3as,MQTTAsync.h,eclipse-paho-mqtt-c;libpaho-mqtt-dev;libpaho-mqtt;MQTT (Home Assistant), C library
paho-mqtt-cpp;required;all;mqtt/async_client.h;paho-mqttpp3;;PAHO_MQTTPP3_LIB,paho-mqttpp3,mqtt/async_client.h,PahoMqttCpp;libpaho-mqttpp-dev;-;MQTT (Home Assistant), C++ library
googletest;tests;all;gtest/gtest.h;gtest;gtest;GTest,gtest,gtest/gtest.h;libgtest-dev;googletest;the unit tests (BUILD_TESTS, on)
googlemock;tests;all;gmock/gmock.h;gmock;gmock;GMock,gmock,gmock/gmock.h;libgmock-dev;googletest;the unit tests (BUILD_TESTS, on)
uuid;required;linux;uuid/uuid.h;uuid;uuid;UUID,uuid,uuid/uuid.h;uuid-dev;;asked for by the distro's Drogon package
zlib;required;linux;zlib.h;z;zlib;ZLIB,z,zlib.h;zlib1g-dev;;asked for by the distro's Drogon package
brotli;required;linux;brotli/decode.h;brotlidec;libbrotlidec;Brotli,brotlidec,brotli/decode.h;libbrotli-dev;;asked for by the distro's Drogon package
hiredis;required;linux;hiredis/hiredis.h;hiredis;hiredis;Hiredis,hiredis,hiredis/hiredis.h;libhiredis-dev;;asked for by the distro's Drogon package
yaml-cpp;required;linux;yaml-cpp/yaml.h;yaml-cpp;yaml-cpp;yaml-cpp,yaml-cpp/yaml.h;libyaml-cpp-dev;;asked for by the distro's Drogon package
mariadb;required;linux;mysql.h,mariadb/mysql.h,mysql/mysql.h;mariadb,mysqlclient;libmariadb;MySQL,mariadb,mysqlclient,mysql.h;libmariadb-dev;;asked for by the distro's Drogon package
ca-certificates;required;linux;/etc/ssl/certs/ca-certificates.crt;;;;ca-certificates;;HTTPS downloads of the FetchContent sources
tzdata;required;linux;/usr/share/zoneinfo/Australia/Sydney;;;zoneinfo;tzdata;;the machine's time zone (MachineZone) and its tests
mysql-client;optional:-DBUILD_WITH_MYSQL=ON;mac;mysql.h,mysql/mysql.h,mariadb/mysql.h;mysqlclient,mariadb;mysqlclient;MySQL,mysqlclient,mysql.h;libmariadb-dev;mysql-client;MySQL / MariaDB database support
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

# Where headers and libraries are looked for.
INC_DIRS=""
LIB_DIRS=""
setup_search_dirs() {
    local d brew sdk
    if [ "$PLATFORM" = mac ]; then
        brew="$(brew --prefix 2>/dev/null || true)"
        [ -z "$brew" ] && [ -d /opt/homebrew ] && brew=/opt/homebrew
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

# ── Preflight ────────────────────────────────────────────────────────────────
# Everything is checked before anything is built, so a missing dependency is
# said up front, all at once, and not as a failed step ten minutes in.

PRE_PROBLEMS=""      # one line per problem, for the summary
PRE_PACKAGES=""      # apt (or brew) packages that would fix them
PRE_NODE=false       # Node.js missing or outside the supported range
PRE_OPTIONAL=""      # optional things not found
VERBOSE_CHECK=false  # --check prints every row, a build only the problems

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

pkg_for() {
    # The package hint for this platform: APT BREW
    if [ "$PLATFORM" = mac ]; then echo "$2"; else echo "$1"; fi
}

check_tools() {
    local v cxx cc probe_dir pkg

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
        report MISSING "C++ compiler" "" required "compiles hms-cpap (C++17)" "$pkg"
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
            report "TOO OLD" "C++ compiler" "$v" required "compiles hms-cpap (C++17)" "$pkg"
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
        report MISSING "C compiler" "" required "llama.cpp's ggml (local model)" "$pkg"
        problem "C compiler" MISSING "llama.cpp's ggml, the local sleep model's runtime" "$pkg"
    fi

    # make
    if command -v make >/dev/null 2>&1; then
        v="$(make --version 2>/dev/null | first_version)" || true
        report ok make "$v" required "runs the build" "$pkg"
    else
        report MISSING make "" required "runs the build" "$pkg"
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
                PRE_PROBLEMS="$PRE_PROBLEMS
  $(printf '%-16s %-8s %s' node "TOO OLD" "$v installed; the web UI (Angular 21) needs 20.19+, 22.12+ or 24+")"
                PRE_NODE=true
            fi
        else
            report MISSING node "" "web UI" "builds it (20.19+, 22.12+, 24+)" "$pkg"
            PRE_PROBLEMS="$PRE_PROBLEMS
  $(printf '%-16s %-8s %s' node MISSING "builds the web UI (needs 20.19+, 22.12+ or 24+)")"
            PRE_NODE=true
        fi
        if command -v npm >/dev/null 2>&1; then
            v="$(npm --version 2>/dev/null | first_version)" || true
            if version_ge "$v" 8; then
                report ok npm "$v" "web UI" "installs its packages (8+)" "comes with Node.js"
            else
                report "TOO OLD" npm "$v" "web UI" "installs its packages (8+)" "comes with Node.js"
                PRE_PROBLEMS="$PRE_PROBLEMS
  $(printf '%-16s %-8s %s' npm "TOO OLD" "$v installed, needs 8 or later (comes with Node.js 22)")"
                PRE_NODE=true
            fi
        else
            report MISSING npm "" "web UI" "installs its packages (8+)" "comes with Node.js"
            PRE_PROBLEMS="$PRE_PROBLEMS
  $(printf '%-16s %-8s %s' npm MISSING "installs the web UI's packages (comes with Node.js)")"
            PRE_NODE=true
        fi
    fi
}

check_libraries() {
    local id need plat headers libs pc keys apt brew purpose pkg v label
    while IFS=';' read -r id need plat headers libs pc keys apt brew purpose; do
        [ -z "$id" ] && continue
        [ "$plat" != all ] && [ "$plat" != "$PLATFORM" ] && continue
        pkg="$(pkg_for "$apt" "$brew")"
        case "$need" in
            optional:*) label="optional" ;;
            *)          label="$need" ;;
        esac
        if have_header "$headers" && have_lib "$libs"; then
            v=""
            if [ -n "$pc" ] && command -v pkg-config >/dev/null 2>&1; then
                v="$(pkg-config --modversion "$pc" 2>/dev/null || true)"
            fi
            report ok "$id" "$v" "$label" "$purpose" "$pkg"
        else
            case "$need" in
                optional:*)
                    report "-" "$id" "" "$label" "$purpose" "$pkg"
                    PRE_OPTIONAL="$PRE_OPTIONAL
  $(printf '%-16s %s, only with %s (%s)' "$id" "$purpose" "${need#optional:}" "$pkg")"
                    ;;
                *)
                    report MISSING "$id" "" "$label" "$purpose" "$pkg"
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

# Runs every check and prints one summary. Returns 1 when something required
# is missing or too old.
preflight() {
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

    echo ""
    echo "ERROR: missing or too old, so nothing was built:"
    echo "$PRE_PROBLEMS" | sed '/^$/d'
    if [ -n "$PRE_PACKAGES" ]; then
        echo ""
        if [ "$PLATFORM" = mac ]; then
            local brew_list="" p
            for p in $PRE_PACKAGES; do
                case "$p" in xcode-cli|-) ;; *) brew_list="$brew_list $p" ;; esac
            done
            echo "Install them (Homebrew):"
            [ -n "$brew_list" ] && echo "  brew install$brew_list"
            case " $PRE_PACKAGES " in *" xcode-cli "*) echo "  xcode-select --install   # the compilers and make" ;; esac
            case " $PRE_PACKAGES " in *" - "*) echo "  paho-mqtt-cpp has no formula: build paho.mqtt.cpp from source into $(brew --prefix 2>/dev/null || echo /opt/homebrew)" ;; esac
        elif command -v apt-get >/dev/null 2>&1 || [ -f /etc/debian_version ]; then
            # Packages this release does not have (Debian 12 has no
            # libdrogon-dev), told apart when apt's lists are there to ask.
            local in_archive="$PRE_PACKAGES" not_in_archive="" p
            if command -v apt-cache >/dev/null 2>&1 && ls /var/lib/apt/lists/*Packages* >/dev/null 2>&1; then
                in_archive=""
                for p in $PRE_PACKAGES; do
                    # Read whole, not piped to grep -q: under pipefail an early
                    # grep exit fails apt-cache with SIGPIPE.
                    case "$(apt-cache policy "$p" 2>/dev/null)" in
                        *"Candidate: "[0-9]*) in_archive="$in_archive $p" ;;
                        *)                    not_in_archive="$not_in_archive $p" ;;
                    esac
                done
            fi
            if [ -n "$in_archive" ]; then
                echo "Install them with:"
                echo "  sudo apt-get update"
                echo "  sudo apt-get install -y$in_archive"
            fi
            if [ -n "$not_in_archive" ]; then
                echo ""
                echo "Not in this release's packages:$not_in_archive"
                case " $not_in_archive " in *" libdrogon-dev "*)
                    echo "  Build Drogon from source and install it (as the Dockerfile does):"
                    echo "  git clone --depth 1 --branch v1.9.0 --recurse-submodules https://github.com/drogonframework/drogon.git"
                    echo "  cmake -S drogon -B drogon/build -DCMAKE_BUILD_TYPE=Release -DBUILD_CTL=OFF -DBUILD_EXAMPLES=OFF -DBUILD_ORM=OFF -DBUILD_TESTING=OFF"
                    echo "  cmake --build drogon/build -j\"\$(nproc)\" && sudo cmake --install drogon/build"
                    ;;
                esac
            fi
        else
            echo "The package names are Debian / Ubuntu's; install the same libraries"
            echo "(the development packages) with your distribution's package manager:"
            echo " $PRE_PACKAGES"
        fi
    fi
    if [ "$PRE_NODE" = true ]; then
        echo ""
        if [ "$PLATFORM" = mac ]; then
            echo "Node.js for the web UI: brew install node@22 (or nodejs.org, or nvm)."
        else
            echo "Node.js for the web UI: not the distribution's nodejs package (Ubuntu 24.04's"
            echo "is 18, too old). Take Node.js 22 from NodeSource (or nodejs.org, or nvm):"
            command -v curl >/dev/null 2>&1 || echo "  sudo apt-get install -y curl"
            echo "  curl -fsSL https://deb.nodesource.com/setup_22.x | sudo -E bash -"
            echo "  sudo apt-get install -y nodejs"
        fi
        echo "Then open a new terminal so 'node --version' shows it."
        echo "Or build the backend only, without Node.js: $0 --skip-fe"
    fi
    echo ""
    echo "Details: $0 --check   (the full list of what is needed, and why)"
    return 1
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
            if [ "$PLATFORM" = mac ] && [ "$pkg" = "-" ]; then
                echo "Missing dependency: $id (no Homebrew formula: build it from source)"
            elif [ "$PLATFORM" = mac ]; then
                echo "Missing dependency: $id (install: brew install $pkg)"
            else
                echo "Missing dependency: $id (install: sudo apt-get install $pkg)"
            fi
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
        echo "(Check everything at once: $0 --check)"
    fi
    echo "---- last 40 lines of $2 ----"
    tail -40 "$2" || true
    echo "---- full log: $2 ----"
    exit 1
}

usage() {
    echo "Usage: $0 [--deploy] [--skip-fe] [--check]"
    echo "  --deploy   Install binary and restart hms-cpap systemd service"
    echo "  --skip-fe  Skip Angular frontend build (backend only, no Node.js needed)"
    echo "  --check    Check the requirements and list them, build nothing"
    echo "  --help     This text"
}

DEPLOY=false
SKIP_FE=false
CHECK_ONLY=false

for arg in "$@"; do
    case "$arg" in
        --deploy)  DEPLOY=true ;;
        --skip-fe) SKIP_FE=true ;;
        --check)   CHECK_ONLY=true ;;
        --help|-h) usage; exit 0 ;;
        *)         echo "Unknown option: $arg"; usage; exit 2 ;;
    esac
done

echo "HMS-CPAP Build"
echo "=============="

# ── Prerequisites ────────────────────────────────────────────────────────────
if [ "$CHECK_ONLY" = true ]; then
    VERBOSE_CHECK=true
    preflight || exit 1
    exit 0
fi
preflight || exit 1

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
    || fail_with_log "cmake failed" "$LOG_DIR/cmake.log"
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
