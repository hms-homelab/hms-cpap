cmake_minimum_required(VERSION 3.16)
project(hms_cpap CXX)

# Read version from VERSION file
file(STRINGS "${CMAKE_SOURCE_DIR}/VERSION" HMS_CPAP_VERSION LIMIT_COUNT 1)
string(STRIP "${HMS_CPAP_VERSION}" HMS_CPAP_VERSION)
add_compile_definitions(HMS_CPAP_VERSION="${HMS_CPAP_VERSION}")
# The same version as four numbers, for a Windows VERSIONINFO's FILEVERSION
# (cmake/hms_cpap.rc.in, desktop/qt/resources/supervisor.rc.in).
string(REGEX MATCH "^([0-9]+)\\.([0-9]+)\\.([0-9]+)" _hms_v "${HMS_CPAP_VERSION}")
if(_hms_v)
    set(HMS_CPAP_VERSION_RC "${CMAKE_MATCH_1},${CMAKE_MATCH_2},${CMAKE_MATCH_3},0")
else()
    set(HMS_CPAP_VERSION_RC "0,0,0,0")
endif()

# C++20 on MSVC (needed for designated initializers in hms-shared/db),
# C++17 on Linux (system pqxx is built with C++17 — ABI mismatch if we use C++20).
# The default stays 17, but an explicit -DCMAKE_CXX_STANDARD=20 is honored so a
# local build can match a C++20-built libpqxx (e.g. Homebrew on macOS).
if(MSVC)
    set(CMAKE_CXX_STANDARD 20)
elseif(NOT DEFINED CMAKE_CXX_STANDARD)
    set(CMAKE_CXX_STANDARD 17)
endif()
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Platform-aware compiler flags
if(MSVC)
    add_compile_options(/W4 /O2 /utf-8)
    add_definitions(-D_CRT_SECURE_NO_WARNINGS -DNOMINMAX)
else()
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wall -Wextra -O2 -pthread")
endif()

# Find required packages
option(BUILD_WITH_WEB "Build with Drogon web UI server" ON)
option(BUILD_WITH_POSTGRESQL "Enable PostgreSQL support" ON)
option(BUILD_WITH_MYSQL "Enable MySQL/MariaDB support" OFF)

if(BUILD_WITH_WEB)
    find_package(Drogon CONFIG REQUIRED)
    add_definitions(-DBUILD_WITH_WEB)
endif()

# SQLite3 — always available (embedded default DB)
if(MSVC)
    find_package(unofficial-sqlite3 CONFIG REQUIRED)
else()
    find_library(SQLITE3_LIB sqlite3 REQUIRED)
endif()

# PostgreSQL — optional (power users)
if(BUILD_WITH_POSTGRESQL)
    add_definitions(-DWITH_POSTGRESQL)
endif()

# MySQL — optional
if(BUILD_WITH_MYSQL)
    set(_hms_mysql_found FALSE)

    # Route 1: pkg-config (Linux, macOS). Module name varies by vendor: Oracle
    # ships mysqlclient, Debian's libmariadb-dev ships mariadb, Homebrew's
    # mariadb-connector-c ships libmariadb.
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(MYSQLCLIENT mysqlclient)
        if(NOT MYSQLCLIENT_FOUND)
            pkg_check_modules(MYSQLCLIENT mariadb)
        endif()
        if(NOT MYSQLCLIENT_FOUND)
            pkg_check_modules(MYSQLCLIENT libmariadb)
        endif()
        if(MYSQLCLIENT_FOUND)
            set(_hms_mysql_found TRUE)
        endif()
    endif()

    # Route 2: vcpkg's exported config, which is how MSVC should find this.
    #
    # Preferred over a bare find_library because the port has transitive
    # dependencies (zstd, openssl) that a raw library path does not carry:
    # linking only mysqlclient.lib leaves ZSTD_* unresolved at link time, since
    # its my_compress.cc references them. An imported target brings its own
    # usage requirements, so the dependency chain stays vcpkg's problem.
    if(NOT _hms_mysql_found)
        find_package(unofficial-libmysql CONFIG QUIET)
        foreach(_t unofficial::libmysql::libmysql unofficial::libmysql::libmysql_static)
            if(TARGET ${_t})
                set(MYSQLCLIENT_LINK_LIBRARIES "${_t}")
                set(MYSQLCLIENT_INCLUDE_DIRS "")   # carried by the target
                set(_hms_mysql_found TRUE)
                message(STATUS "Found MySQL client via vcpkg target ${_t}")
                break()
            endif()
        endforeach()
    endif()

    # Route 3: direct search, for any install shipping neither a .pc file nor a
    # CMake config.
    #
    # Searches into HMS_MYSQL_* rather than straight into MYSQLCLIENT_*: a failed
    # pkg_check_modules still DEFINES MYSQLCLIENT_INCLUDE_DIRS as an empty cache
    # entry, and find_path treats an already-set variable as done and skips the
    # search entirely. The results are copied across once found so the link step
    # below sees one pair of variables whichever route won.
    if(NOT _hms_mysql_found)
        find_path(HMS_MYSQL_INCLUDE_DIR mysql.h PATH_SUFFIXES mysql mariadb)
        find_library(HMS_MYSQL_LIBRARY
                     NAMES libmysql mysqlclient libmariadb mariadbclient)
        if(HMS_MYSQL_INCLUDE_DIR AND HMS_MYSQL_LIBRARY)
            set(MYSQLCLIENT_INCLUDE_DIRS   "${HMS_MYSQL_INCLUDE_DIR}")
            set(MYSQLCLIENT_LINK_LIBRARIES "${HMS_MYSQL_LIBRARY}")
            # Oracle's client compresses with zstd. Found by name here because
            # this route has no dependency metadata to inherit; harmless when the
            # client turns out not to need it.
            find_package(zstd CONFIG QUIET)
            if(TARGET zstd::libzstd)
                list(APPEND MYSQLCLIENT_LINK_LIBRARIES zstd::libzstd)
            elseif(TARGET zstd::libzstd_static)
                list(APPEND MYSQLCLIENT_LINK_LIBRARIES zstd::libzstd_static)
            else()
                find_library(HMS_ZSTD_LIBRARY NAMES zstd zstd_static libzstd)
                if(HMS_ZSTD_LIBRARY)
                    list(APPEND MYSQLCLIENT_LINK_LIBRARIES "${HMS_ZSTD_LIBRARY}")
                endif()
            endif()
            set(_hms_mysql_found TRUE)
            message(STATUS "Found MySQL client: ${HMS_MYSQL_LIBRARY}")
        endif()
    endif()

    if(_hms_mysql_found)
        add_definitions(-DWITH_MYSQL)
    else()
        # Downgrading to OFF here used to leave BUILD_WITH_MYSQL=ON in the cache
        # while WITH_MYSQL went undefined, producing a binary that accepts
        # database.type="mysql" in config.json and then refuses to start. If the
        # backend was asked for explicitly, fail now instead.
        message(FATAL_ERROR
            "BUILD_WITH_MYSQL=ON but no MySQL/MariaDB client was found. Install one, "
            "or point the build at it. macOS: brew install mysql-client and "
            "PKG_CONFIG_PATH=/opt/homebrew/opt/mysql-client/lib/pkgconfig. "
            "Debian: apt install libmariadb-dev. MSVC: vcpkg install libmysql.")
    endif()
endif()

if(MSVC)
    find_package(jsoncpp CONFIG REQUIRED)
elseif(APPLE)
    # CONFIG mode so Homebrew's jsoncppConfig.cmake defines the jsoncpp_lib
    # IMPORTED target we link below. In plain module mode, Drogon's bundled
    # Findjsoncpp.cmake (on the module path after find_package(Drogon)) answers
    # first and, depending on the Drogon version, does not create jsoncpp_lib --
    # so CMake emits a bare -ljsoncpp_lib and the link fails on CI.
    # Newer Drogon formulas already load that config file themselves, and
    # loading it twice fails ("jsoncpp_lib ... already exists").
    if(NOT TARGET jsoncpp_lib)
        find_package(jsoncpp CONFIG REQUIRED)
    endif()
else()
    # Drogon 1.9.11 and later load jsoncpp's config file themselves, as the
    # newer Homebrew formulas above do, and Debian 12's jsoncpp config fails
    # when loaded twice ("JsonCpp::JsonCpp ... already exists").
    if(NOT TARGET jsoncpp_lib)
        find_package(jsoncpp REQUIRED)
    endif()
endif()
find_package(CURL REQUIRED)
find_package(OpenSSL REQUIRED)

# libharu for PDF generation (Linux/macOS only — not available via vcpkg for Windows)
if(NOT MSVC)
    find_library(HPDF_LIB hpdf)
    find_path(HPDF_INCLUDE_DIR hpdf.h)
    if(NOT HPDF_LIB OR NOT HPDF_INCLUDE_DIR)
        message(FATAL_ERROR "libhpdf not found — run: sudo apt install libhpdf-dev")
    endif()
    include_directories(${HPDF_INCLUDE_DIR})
endif()

# nlohmann_json: header-only, use host headers when cross-compiling (Linux)
if(CMAKE_CROSSCOMPILING AND NOT WIN32)
    add_library(nlohmann_json::nlohmann_json INTERFACE IMPORTED)
    set_target_properties(nlohmann_json::nlohmann_json PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "/usr/include"
    )
else()
    find_package(nlohmann_json CONFIG REQUIRED)
endif()

# Paho MQTT
if(MSVC)
    find_package(eclipse-paho-mqtt-c CONFIG REQUIRED)
    find_package(PahoMqttCpp CONFIG REQUIRED)
    # Static triplets (x64-windows-static-md) use -static suffixed targets
    if(VCPKG_TARGET_TRIPLET MATCHES "static")
        set(PAHO_C_TARGET   eclipse-paho-mqtt-c::paho-mqtt3as-static)
        set(PAHO_CPP_TARGET PahoMqttCpp::paho-mqttpp3-static)
    else()
        set(PAHO_C_TARGET   eclipse-paho-mqtt-c::paho-mqtt3as)
        set(PAHO_CPP_TARGET PahoMqttCpp::paho-mqttpp3)
    endif()
else()
    find_library(PAHO_MQTTPP3_LIB paho-mqttpp3)
    find_library(PAHO_MQTT3AS_LIB paho-mqtt3as)
    # A raw library path carries no include directory, and Paho may be in a
    # prefix the compiler does not search (build_and_deploy.sh's, on macOS).
    # BEFORE: Homebrew's own Paho C headers must not shadow the ones that
    # belong to the library linked.
    find_path(PAHO_MQTTPP_INCLUDE_DIR mqtt/async_client.h)
    if(NOT PAHO_MQTTPP_INCLUDE_DIR)
        message(FATAL_ERROR "mqtt/async_client.h (Paho MQTT C++) not found. "
            "Debian: sudo apt install libpaho-mqttpp-dev. "
            "macOS: ./build_and_deploy.sh builds it.")
    endif()
    include_directories(BEFORE ${PAHO_MQTTPP_INCLUDE_DIR})
endif()

if(BUILD_WITH_POSTGRESQL)
    if(MSVC)
        find_package(libpqxx CONFIG REQUIRED)
        find_package(PostgreSQL REQUIRED)
    else()
        find_library(PQXX_LIB pqxx)
        find_library(PQ_LIB pq)
        # libpq-fe.h lives in /usr/include/postgresql on Debian
        find_path(PQ_INCLUDE_DIR libpq-fe.h PATHS /usr/include/postgresql)
        if(PQ_INCLUDE_DIR)
            include_directories(${PQ_INCLUDE_DIR})
        endif()
    endif()
endif()

# ── External libraries (via FetchContent) ────────────────────────────────────
include(FetchContent)

# cpapdash-parser: shared CPAP parsing library (ResMed EDF + Lowenstein Prisma
# + Sefam S.Box + BMC / React Health Luna)
set(CPAPDASH_PARSER_WITH_LOWENSTEIN ON CACHE BOOL "Enable Lowenstein Prisma parser" FORCE)
set(CPAPDASH_PARSER_WITH_SEFAM ON CACHE BOOL "Enable Sefam S.Box parser" FORCE)
set(CPAPDASH_PARSER_WITH_BMC ON CACHE BOOL "Enable BMC / React Health Luna parser" FORCE)
# SDD-064: a DreamStation 2 read over Bluetooth is parsed by the Philips parser.
set(CPAPDASH_PARSER_WITH_PHILIPS ON CACHE BOOL "Enable Philips Respironics PRS1 parser" FORCE)
set(CPAPDASH_PARSER_LOCAL_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../hms-cpapdash-parser)
set(CPAPDASH_PARSER_LOCAL_DIR2 ${CMAKE_CURRENT_SOURCE_DIR}/../hms-cpapdash/hms-cpapdash-parser)
if(EXISTS ${CPAPDASH_PARSER_LOCAL_DIR}/CMakeLists.txt)
    FetchContent_Declare(cpapdash_parser
        SOURCE_DIR ${CPAPDASH_PARSER_LOCAL_DIR}
    )
elseif(EXISTS ${CPAPDASH_PARSER_LOCAL_DIR2}/CMakeLists.txt)
    FetchContent_Declare(cpapdash_parser
        SOURCE_DIR ${CPAPDASH_PARSER_LOCAL_DIR2}
    )
else()
    FetchContent_Declare(cpapdash_parser
        GIT_REPOSITORY https://github.com/hms-homelab/hms-cpapdash-parser.git
        # KEEP THIS IN STEP WITH THE PARSER. A local build never exercises
        # this line -- CMake prefers the sibling checkout above -- so a stale
        # pin is something ONLY CI can catch. That is exactly how the v4.9.9
        # release build failed: the pin was left on v2026.1.3 while the code
        # had moved on to a field that tag did not have.
        # v12.10.1 (fb95b76): a session's printed summary reads its start
        # back in the thread's frame (issue #200).
        # v12.10.0 (694976e): SDD-016 ResventParser, a Resvent iBreeze card
        # (always built, no option); with v12.9.0's readPdatSoFar behind its
        # own option, not turned on here.
        # v12.8.0 (dd966d1): SDD-015 PrismaCardWriter, a Bluetooth-only prisma
        # night written as the card tree OSCAR reads (pressure only, no
        # .pscloud; SleepHQ skips it); 1231 named
        # therapy end; more RespEventIDs kept in no index.
        # v12.7.0 (SDD-086 P1, P2): v12.6.0's AirSense 11 Summary fields 26/27,
        # so an STR built from Bluetooth carries Ti and IERatio; v12.7.0's
        # PrismaParser::parseSignalTail / parseEventTail for a growing prisma
        # run, and RespEventIDs 330/1230/1240/1241 kept as OTHER, in no index.
        # Earlier: v12.5.0 (an AirCurve day's bi-level / ASV pressures are its
        # active therapy's, TherapyProfile.h) and v12.4.1 (the settings
        # history naming an AirCurve 11's Mode).
        # v12.11.0: a record written as the no-data marker is a break, read
        # as the stretches around it (a Sleep Bridge file with a bad record).
        # v12.12.0 (df4f1ba): a ResMed night's Cheyne-Stokes stretches are read
        # from its CSL, CSR events with their duration, in no index.
        # v12.13.0 (18b4485): a last EDF record part filled is written, its
        # missing samples as the no-data marker, and read as no data (#212).
        # v12.14.0 (30871c8): a Luna G3 card in the newer layout (G3X: one
        # continuous stream cut into numbered data files) is read.
        # v12.15.0 (bdc2b9b): a Philips night keeps its machine statistics
        # without a waveform.
        # v12.16.0 (e3341bd): a Sefam S.Box night has its hypopneas and every
        # apnea, and an AHI (hms-cpap#247).
        # Pinned by sha, never by picking the newest tag: the parser left
        # year.month.patch at v12.0.0, so a version sort still puts v2026.11.1
        # above it.
        GIT_TAG        e3341bd0cd5fe961051c2f7980374182d1d13656
    )
endif()
FetchContent_MakeAvailable(cpapdash_parser)

# cpapdash-ds2-ble: a DreamStation 2's Bluetooth protocol (frames, commands,
# the record walk), no radio code (SDD-064). A sibling checkout wins, as for
# the parser; otherwise the pin below, which must move with the library.
set(CPAPDASH_DS2_BLE_LOCAL_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../cpapdash-ds2-ble)
if(EXISTS ${CPAPDASH_DS2_BLE_LOCAL_DIR}/CMakeLists.txt)
    FetchContent_Declare(cpapdash_ds2_ble
        SOURCE_DIR ${CPAPDASH_DS2_BLE_LOCAL_DIR}
    )
else()
    FetchContent_Declare(cpapdash_ds2_ble
        GIT_REPOSITORY https://github.com/hms-homelab/cpapdash-ds2-ble.git
        # v0.1.2: a bookmark is asked after an empty stream open, so the
        # events stream is served (#99). v0.1.1: the .ds2r SEALED item.
        GIT_TAG        v0.1.2
    )
endif()
set(CPAPDASH_DS2_BLE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(CPAPDASH_DS2_BLE_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(cpapdash_ds2_ble)

# miniz: ZIP library (for Lowenstein Prisma Line therapy.pdat extraction)
FetchContent_Declare(miniz
    GIT_REPOSITORY https://github.com/richgel999/miniz.git
    GIT_TAG        3.0.2
)
# miniz 3.0.2 asks for a CMake older than 3.5, which CMake 4 refuses; the
# policy floor lets it configure. Older CMake ignores the variable.
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
FetchContent_MakeAvailable(miniz)
unset(CMAKE_POLICY_VERSION_MINIMUM)

# hms-shared modules
FetchContent_Declare(hms_shared
    GIT_REPOSITORY https://github.com/hms-homelab/hms-shared.git
    # v1.9.0: the publish tap, the offline client and canPublish() (SDD-090).
    # v1.9.1: DbPool quotes its connection values and waits on a full pool;
    # MqttClient no longer deadlocks on connect with Paho C 1.3.13.
    # v1.9.2: MqttClient no longer drops a burst of publishes with MQTT error
    # -12 (Paho buffered 100 unsent publishes even while connected; the
    # connect burst of HA discovery and retained figures is more than that).
    GIT_TAG        v1.9.2
)
FetchContent_Populate(hms_shared)

# SDD-013: the local sleep model's runtime (llama.cpp, pinned), unless
# BUILD_WITH_LOCAL_MODEL=OFF.
include(cmake/LocalModel.cmake)
# SDD-013 D-701-1: its pin, compiled in, and the model itself for a package
# (-DBUNDLE_NARRATOR_MODEL=ON).
include(cmake/NarratorModel.cmake)

# LLM module (nlohmann_json + curl only)
add_library(hms_llm STATIC
    ${hms_shared_SOURCE_DIR}/llm/src/llm_client.cpp
)
target_include_directories(hms_llm PUBLIC
    ${hms_shared_SOURCE_DIR}/llm/include
)
target_link_libraries(hms_llm PUBLIC
    nlohmann_json::nlohmann_json
    CURL::libcurl
)

# MQTT module (spdlog + paho)
find_package(spdlog REQUIRED)
add_library(hms_mqtt STATIC
    ${hms_shared_SOURCE_DIR}/mqtt/src/mqtt_client.cpp
)
target_include_directories(hms_mqtt PUBLIC
    ${hms_shared_SOURCE_DIR}/mqtt/include
)
if(MSVC)
    # PAHO_MQTTPP_IMPORTS is only for dynamic (DLL) builds — skip for static triplets
    if(NOT VCPKG_TARGET_TRIPLET MATCHES "static")
        target_compile_definitions(hms_mqtt PUBLIC PAHO_MQTTPP_IMPORTS)
    endif()
    target_link_libraries(hms_mqtt PUBLIC
        spdlog::spdlog
        ${PAHO_CPP_TARGET}
        ${PAHO_C_TARGET}
    )
else()
    target_link_libraries(hms_mqtt PUBLIC
        spdlog::spdlog
        ${PAHO_MQTTPP3_LIB}
        ${PAHO_MQTT3AS_LIB}
    )
endif()

# DB module (DbPool connection pool) — only with PostgreSQL
if(BUILD_WITH_POSTGRESQL)
    add_library(hms_db STATIC
        ${hms_shared_SOURCE_DIR}/db/src/db_pool.cpp
    )
    target_include_directories(hms_db PUBLIC
        ${hms_shared_SOURCE_DIR}/db/include
    )
    if(MSVC)
        target_link_libraries(hms_db PUBLIC libpqxx::pqxx PostgreSQL::PostgreSQL)
    else()
        target_link_libraries(hms_db PUBLIC ${PQXX_LIB} ${PQ_LIB})
    endif()
    # db_pool.cpp logs through spdlog. Without spdlog's target it compiles
    # spdlog header-only, and its object then defines spdlog's functions a
    # second time beside spdlog.lib: MSVC refuses the link (LNK2005) once the
    # service references a symbol both define (SDD-084's MQTT watch sink).
    target_link_libraries(hms_db PUBLIC spdlog::spdlog)
endif()

# Source files — exclude platform-specific code and duplicates now in cpapdash-parser
file(GLOB_RECURSE SOURCES "src/*.cpp")
# EDFParser, CPAPModels and WiFiSwitchClient were excluded here for years while
# their files stayed in the tree. The parser and models come from the
# cpapdash-parser library (see include/parsers/CpapdashBridge.h) and the WiFi
# switching went with the dedicated ez Share interface; all three are deleted.
# CLI binaries have their own main() — exclude from main executable
list(FILTER SOURCES EXCLUDE REGEX ".*/cli/.*\\.cpp$")
# The Sleep Bridge component (prebuilt, LICENSE-sleepbridge): its adapter
# compiles only when BUILD_WITH_SLEEPBRIDGE fetched and verified it.
include(cmake/SleepBridge.cmake)
hms_sleepbridge_filter_sources(SOURCES)
# The STR layouts of the AirSense 11 models, compiled in (cmake/StrLayouts.cmake).
include(cmake/StrLayouts.cmake)
hms_str_layouts_generate(STR_LAYOUTS_SOURCE)
list(APPEND SOURCES ${STR_LAYOUTS_SOURCE})
if(MSVC)
    # PDF/report/gnuplot not available on Windows
    list(FILTER SOURCES EXCLUDE REGEX ".*/PdfRenderer\\.cpp$")
    list(FILTER SOURCES EXCLUDE REGEX ".*/GnuplotService\\.cpp$")
    list(FILTER SOURCES EXCLUDE REGEX ".*/ReportGeneratorService\\.cpp$")
    # The generators only: services/reports/figures/ is pure arithmetic that
    # QueryService links on every platform (SDD-082).
    list(FILTER SOURCES EXCLUDE REGEX ".*/services/reports/[^/]*\\.cpp$")
endif()

# Executable
add_executable(${PROJECT_NAME} ${SOURCES})

# Include directories
target_include_directories(${PROJECT_NAME} PRIVATE
    include
    # SDD-005: vendored mjansson/mdns (Unlicense / public domain). Single
    # self-contained header, used by DeviceDiscoveryService for the mDNS
    # socket layer and query encoding.
    third_party/mdns
)

if(WIN32)
    # mdns.h needs these for GetAdaptersAddresses and the Winsock calls.
    target_link_libraries(${PROJECT_NAME} ws2_32 iphlpapi)
    # #91: hms_cpap.exe's file version, from VERSION like everything else.
    configure_file(cmake/hms_cpap.rc.in "${CMAKE_CURRENT_BINARY_DIR}/hms_cpap.rc" @ONLY)
    target_sources(${PROJECT_NAME} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/hms_cpap.rc")
endif()

# Link libraries
if(MSVC)
    target_link_libraries(${PROJECT_NAME}
        cpapdash_parser
        cpapdash_ds2_ble
        miniz
        JsonCpp::JsonCpp
        ${PAHO_CPP_TARGET}
        ${PAHO_C_TARGET}
        CURL::libcurl
        unofficial::sqlite3::sqlite3
        OpenSSL::SSL
        OpenSSL::Crypto
        hms_llm
        hms_mqtt
    )
else()
    target_link_libraries(${PROJECT_NAME}
        cpapdash_parser
        cpapdash_ds2_ble
        miniz
        jsoncpp_lib
        ${PAHO_MQTTPP3_LIB}
        ${PAHO_MQTT3AS_LIB}
        CURL::libcurl
        ${SQLITE3_LIB}
        OpenSSL::SSL
        OpenSSL::Crypto
        hms_llm
        hms_mqtt
        spdlog::spdlog
    )
    if(NOT APPLE)
        target_link_libraries(${PROJECT_NAME} stdc++fs pthread)
    endif()
endif()

# PostgreSQL libraries (optional)
if(BUILD_WITH_POSTGRESQL)
    if(MSVC)
        target_link_libraries(${PROJECT_NAME} libpqxx::pqxx PostgreSQL::PostgreSQL hms_db)
    else()
        target_link_libraries(${PROJECT_NAME} ${PQXX_LIB} ${PQ_LIB} hms_db)
    endif()
endif()

# MySQL libraries (optional)
if(BUILD_WITH_MYSQL)
    # LINK_LIBRARIES carries absolute paths; LIBRARIES is bare -l names that need
    # LIBRARY_DIRS to resolve for keg-only installs (Homebrew mysql-client).
    if(MYSQLCLIENT_LINK_LIBRARIES)
        target_link_libraries(${PROJECT_NAME} ${MYSQLCLIENT_LINK_LIBRARIES})
    else()
        target_link_directories(${PROJECT_NAME} PRIVATE ${MYSQLCLIENT_LIBRARY_DIRS})
        target_link_libraries(${PROJECT_NAME} ${MYSQLCLIENT_LIBRARIES})
    endif()
    target_include_directories(${PROJECT_NAME} PRIVATE ${MYSQLCLIENT_INCLUDE_DIRS})
endif()

if(BUILD_WITH_WEB)
    target_link_libraries(${PROJECT_NAME} Drogon::Drogon)
endif()

hms_link_local_model(${PROJECT_NAME})

if(BUILD_WITH_SLEEPBRIDGE)
    target_link_libraries(${PROJECT_NAME} sleepbridge_component)
    install(FILES ${SLEEPBRIDGE_LICENSE_FILE} DESTINATION share/doc/hms-cpap)
endif()

# libharu PDF generation (Linux/macOS)
if(NOT MSVC)
    if(NOT APPLE)
        target_link_options(${PROJECT_NAME} PRIVATE -Wl,--no-as-needed)
    endif()
    target_link_libraries(${PROJECT_NAME} ${HPDF_LIB})
endif()

# Direct Bluetooth LE: the O2 Ring family and the AirSense 11, read by this
# computer itself. The two clients and both conversations are plain C++ in
# every build and in run_tests; this option adds the host's transport under
# them (include/clients/ble/BleTransport.h): BlueZ over D-Bus on Linux (needs
# libsdbus-c++), CoreBluetooth on macOS, WinRT on Windows. The last two come
# with the OS SDK, so they are on by default there.
# Keeping the computer awake while a night streams (utils/KeepAwake): the OS
# calls are made by this executable only; the test binary gets a hold that
# does nothing.
target_compile_definitions(${PROJECT_NAME} PRIVATE HMS_KEEP_AWAKE_OS=1)
if(APPLE)
    target_link_libraries(${PROJECT_NAME} "-framework IOKit" "-framework CoreFoundation")
endif()

if(APPLE OR WIN32)
    set(HMS_BLE_DEFAULT ON)
else()
    set(HMS_BLE_DEFAULT OFF)
endif()
option(BUILD_WITH_BLE "Build with direct Bluetooth LE (BlueZ, CoreBluetooth or WinRT)" ${HMS_BLE_DEFAULT})
if(BUILD_WITH_BLE)
    target_compile_definitions(${PROJECT_NAME} PUBLIC WITH_BLE=1)
    if(APPLE)
        enable_language(OBJCXX)
        target_sources(${PROJECT_NAME} PRIVATE src/clients/ble/CoreBluetoothTransport.mm)
        set_source_files_properties(src/clients/ble/CoreBluetoothTransport.mm PROPERTIES
            COMPILE_OPTIONS "-fobjc-arc")
        target_compile_definitions(${PROJECT_NAME} PRIVATE HMS_BLE_COREBLUETOOTH=1)
        target_link_libraries(${PROJECT_NAME} "-framework CoreBluetooth" "-framework Foundation")
        # macOS kills a process that opens CoreBluetooth without a Bluetooth
        # usage description, charged to the process responsible for it. Inside
        # HmsCpap.app that is the app, whose Info.plist carries one; a bare
        # hms_cpap (the zip, launchd) is its own, so it carries one too.
        configure_file(cmake/hms_cpap-Info.plist.in
                       "${CMAKE_CURRENT_BINARY_DIR}/hms_cpap-Info.plist" @ONLY)
        target_link_options(${PROJECT_NAME} PRIVATE
            "LINKER:-sectcreate,__TEXT,__info_plist,${CMAKE_CURRENT_BINARY_DIR}/hms_cpap-Info.plist")
        message(STATUS "BLE: Enabled (CoreBluetooth)")
    elseif(WIN32)
        # C++/WinRT ships with the Windows SDK (Include/<ver>/cppwinrt);
        # WindowsApp is its umbrella import library.
        target_compile_definitions(${PROJECT_NAME} PRIVATE HMS_BLE_WINRT=1)
        target_link_libraries(${PROJECT_NAME} WindowsApp)
        if(MSVC)
            set_source_files_properties(src/clients/ble/WinRtBleTransport.cpp PROPERTIES
                COMPILE_OPTIONS "/bigobj")
        endif()
        message(STATUS "BLE: Enabled (WinRT)")
    else()
        find_package(sdbus-c++ REQUIRED)
        target_link_libraries(${PROJECT_NAME} SDBusCpp::sdbus-c++)
        target_compile_definitions(${PROJECT_NAME} PRIVATE HMS_BLE_BLUEZ=1)
        message(STATUS "BLE: Enabled (BlueZ, sdbus-c++ ${sdbus-c++_VERSION})")
    endif()
endif()

# ── Sleep Stage Training CLI ─────────────────────────────────────────────────
# Only needs ML source files (RandomForest, DecisionTree, Scaler, Trainer, etc.)
file(GLOB_RECURSE TRAINER_LIB_SOURCES "src/ml/*.cpp")

add_executable(hms_cpap_train_sleep_stage
    src/cli/train_sleep_stage_main.cpp
    ${TRAINER_LIB_SOURCES}
)

target_include_directories(hms_cpap_train_sleep_stage PRIVATE include)

target_link_libraries(hms_cpap_train_sleep_stage
    cpapdash_parser
    nlohmann_json::nlohmann_json
    spdlog::spdlog
)
if(NOT MSVC AND NOT APPLE)
    target_link_libraries(hms_cpap_train_sleep_stage stdc++fs pthread)
endif()

# ── Narrator corpus tool (SDD-013) ───────────────────────────────────────────
# The runtime's fact block and grounding check for training/narrator/: the same
# sources the nightly job runs, no database. Not installed.
add_executable(hms_cpap_narrator_facts
    src/cli/narrator_facts_main.cpp
    src/model/NightJson.cpp
    src/model/NarrationService.cpp
    src/services/NightFacts.cpp
    src/services/AiGrounding.cpp
    src/services/LiveHub.cpp          # SDD-092: a stored summary tells the web UI
)
target_include_directories(hms_cpap_narrator_facts PRIVATE include)
target_link_libraries(hms_cpap_narrator_facts
    cpapdash_parser
    nlohmann_json::nlohmann_json
)
# IDatabase.h (through NarrationService.h) includes <json/json.h>, which is
# only on the include path through jsoncpp's target (Debian and Ubuntu keep
# it under /usr/include/jsoncpp).
if(MSVC)
    target_link_libraries(hms_cpap_narrator_facts JsonCpp::JsonCpp)
else()
    target_link_libraries(hms_cpap_narrator_facts jsoncpp_lib)
endif()

# Install target
if(WIN32)
    install(TARGETS ${PROJECT_NAME} hms_cpap_train_sleep_stage DESTINATION bin)
else()
    install(TARGETS ${PROJECT_NAME} hms_cpap_train_sleep_stage DESTINATION /usr/local/bin)
endif()

# Testing support
option(BUILD_TESTS "Build unit tests" ON)

if(BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# Print configuration
message(STATUS "HMS-CPAP Build Configuration:")
message(STATUS "  C++ Standard: ${CMAKE_CXX_STANDARD}")
message(STATUS "  Compiler: ${CMAKE_CXX_COMPILER}")
message(STATUS "  Platform: ${CMAKE_SYSTEM_NAME}")
message(STATUS "  EDF: raw parser (ResMed compatible)")
if(MSVC)
    message(STATUS "  Paho MQTT: vcpkg (static)")
    message(STATUS "  PostgreSQL: vcpkg")
else()
    message(STATUS "  Paho MQTT: ${PAHO_MQTTPP3_LIB}")
    message(STATUS "  PostgreSQL: ${PQXX_LIB}")
endif()
message(STATUS "  LLM: hms_llm (from hms-shared)")
message(STATUS "  DB Pool: hms_db (from hms-shared)")
message(STATUS "  Build Tests: ${BUILD_TESTS}")

# ── SDD-016: the Qt desktop supervisor ──────────────────────────────────────
#
# OFF by default, and it stays that way on every existing build path: Docker,
# the ARM cross-compile, build_and_deploy.sh and the Linux/macOS CI jobs never
# see Qt and are byte-for-byte unaffected.
#
# There is deliberately no QUIET-and-degrade fallback. A release build that
# silently produces no supervisor is how an installer ships without its main
# executable, so asking for it without Qt present is a loud configure error.
option(BUILD_SUPERVISOR "Build the Qt desktop supervisor (SDD-016)" OFF)
if(BUILD_SUPERVISOR)
    add_subdirectory(desktop/qt)
endif()
