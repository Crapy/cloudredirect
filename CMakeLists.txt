cmake_minimum_required(VERSION 3.20)
project(CloudRedirect LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# ── Read version from Version.props ─────────────────────────────────────
file(READ "${CMAKE_SOURCE_DIR}/Version.props" VERSION_PROPS_CONTENT)
string(REGEX MATCH "<ReleaseVersion>([^<]+)</ReleaseVersion>" _ "${VERSION_PROPS_CONTENT}")
set(CR_RELEASE_VERSION "${CMAKE_MATCH_1}")
if(NOT DEFINED CR_PRERELEASE)
    string(REGEX MATCH "<ReleasePrerelease>([^<]*)</ReleasePrerelease>" _ "${VERSION_PROPS_CONTENT}")
    set(CR_PRERELEASE "${CMAKE_MATCH_1}")
endif()

if(NOT CR_RELEASE_VERSION)
    set(CR_RELEASE_VERSION "0.0.0")
endif()
set(CR_RELEASE_VERSION "${CR_RELEASE_VERSION}${CR_PRERELEASE}")

# ── Generate version string with git SHA ────────────────────────────────
# Release builds may pass -DCR_GIT_SHA to pin the build id (e.g. when the build
# runs in a sandbox whose worktree shows spurious eol-only diffs).
if(NOT DEFINED CR_GIT_SHA)
    execute_process(
        COMMAND git rev-parse --short=7 HEAD
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        OUTPUT_VARIABLE GIT_SHA
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
        RESULT_VARIABLE GIT_RESULT
    )
    if(NOT GIT_RESULT EQUAL 0)
        set(GIT_SHA "unknown")
    endif()

    execute_process(
        COMMAND git status --porcelain
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        OUTPUT_VARIABLE GIT_STATUS
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    if(GIT_STATUS)
        set(GIT_SHA "${GIT_SHA}-dirty")
    endif()
else()
    set(GIT_SHA "${CR_GIT_SHA}")
endif()

set(CR_SO_VERSION "${CR_RELEASE_VERSION}+${GIT_SHA}")

# ── Common sources (platform-agnostic) ──────────────────────────────────

set(COMMON_SOURCES
    src/common/protobuf.cpp
    src/common/json.cpp
    src/common/coop_yield.cpp
    src/common/vdf.cpp
    src/common/remotecache_repair.cpp
    src/common/manifest_store.cpp
    src/common/app_state.cpp
    src/common/token_store.cpp
    src/common/batch_tracker.cpp
    src/common/cloud_staging.cpp
    src/common/pending_ops_journal.cpp
    src/common/rpc_handlers.cpp
    src/common/batch_merge.cpp
    src/common/cloud_work_queue.cpp
    src/common/cloud_storage.cpp
    src/common/local_storage.cpp
    src/common/local_metadata_store.cpp
    src/common/legacy_metadata_cleanup.cpp
    src/common/save_snapshots.cpp
    src/common/snapshot_ops.cpp
    src/common/cli.cpp
    src/common/cloud_provider_base.cpp
    src/common/sigv4.cpp
    src/common/sha256_hmac.cpp
    src/common/autocloud_scan.cpp
    src/common/steam_kv_injector.cpp
    src/common/parental_bypass.cpp
    src/common/metadata_sync.cpp
    src/common/stats_store.cpp
    src/common/stats_handlers.cpp
    src/common/miniz.c
    src/common/miniz_tdef.c
    src/common/miniz_tinfl.c
    src/common/miniz_zip.c
)

# ── Platform-specific sources ───────────────────────────────────────────

set(PROVIDER_SOURCES
    src/providers/google_drive.cpp
    src/providers/onedrive.cpp
    src/providers/pcloud.cpp
    src/providers/local_disk_provider.cpp
    src/providers/s3_provider.cpp
    src/providers/r2_provider.cpp
)

if(WIN32)
    set(PLATFORM_SOURCES
        src/platform/win/dllmain.cpp
        src/platform/win/cr_api.cpp
        src/platform/win/cloud_intercept.cpp
        src/platform/win/sig_scanner.cpp
        src/platform/win/sc_resolver.cpp
        src/platform/win/log.cpp
        src/platform/win/http_server.cpp
        src/platform/win/http_util.cpp
        src/platform/win/http_transport_win.cpp
        src/platform/win/token_store_win.cpp
        src/platform/win/platform_win.cpp
    )
else()
    set(PLATFORM_SOURCES
        src/platform/linux/init.cpp
        src/platform/linux/vtable_hook.cpp
        src/platform/linux/cloud_hooks.cpp
        src/platform/linux/cloud_intercept.cpp
        src/platform/linux/stats_hooks.cpp
        src/platform/linux/gamesplayed_hook.cpp
        src/platform/linux/live_playtime.cpp
        src/platform/linux/http_transport_linux.cpp
        src/platform/linux/token_store_linux.cpp
        src/platform/linux/log.cpp
        src/platform/linux/http_server.cpp
        src/platform/linux/http_util.cpp
        src/platform/linux/platform_linux.cpp
        src/platform/linux/file_util.cpp
        src/platform/linux/linux64_profile.cpp
        src/platform/linux/runtime_status.cpp
    )
endif()

# ── Build target ────────────────────────────────────────────────────────

add_library(cloud_redirect SHARED
    ${COMMON_SOURCES}
    ${PLATFORM_SOURCES}
    ${PROVIDER_SOURCES}
)

set_target_properties(cloud_redirect PROPERTIES PREFIX "")

target_include_directories(cloud_redirect PRIVATE
    src/common
    src/providers
)

target_compile_definitions(cloud_redirect PRIVATE
    MINIZ_NO_STDIO
    CR_VERSION_STRING="${CR_SO_VERSION}"
    CR_RELEASE_VERSION="${CR_RELEASE_VERSION}"
)

if(WIN32)
    target_include_directories(cloud_redirect PRIVATE src/platform/win)
    target_link_libraries(cloud_redirect PRIVATE
        Shlwapi Advapi32 ws2_32 winhttp Crypt32 Shell32 Ole32 Psapi
    )
    
    # CLI wrapper executable
    add_executable(cloud_redirect_cli
        src/platform/win/cli_main.cpp
    )
    target_link_libraries(cloud_redirect_cli PRIVATE Shell32 Ole32)
    # Ensure DLL is built before CLI
    add_dependencies(cloud_redirect_cli cloud_redirect)

    # Standalone Steam Cloud file manager for a single AppID (default 760).
    add_executable(cloud760_tool
        src/platform/win/cloud760_tool.cpp
    )
else()
    target_include_directories(cloud_redirect PRIVATE src/platform/linux)
    target_link_libraries(cloud_redirect PRIVATE dl pthread)
    if(LINUX_32BIT OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8 OR
       NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
        message(FATAL_ERROR "This Linux build supports x86_64 Steam only. Use a 64-bit toolchain and remove LINUX_32BIT=ON.")
    endif()
    # Steam's Linux64 transport retains the pre-C++11 string ABI.
    target_compile_definitions(cloud_redirect PRIVATE _GLIBCXX_USE_CXX11_ABI=0 _FILE_OFFSET_BITS=64)
    target_compile_options(cloud_redirect PRIVATE -fvisibility=hidden)
    set_target_properties(cloud_redirect PROPERTIES C_VISIBILITY_PRESET hidden CXX_VISIBILITY_PRESET hidden)
    include(cmake/Linux64Dependencies.cmake)
    target_link_libraries(cloud_redirect PRIVATE CloudRedirect::NativeHttp Frida::Gum)
    # Embedded dependencies must not bind to, or export symbols into, Steam.
    target_link_options(cloud_redirect PRIVATE -Wl,--exclude-libs,ALL -Wl,-z,defs
        "-Wl,--version-script=${CMAKE_SOURCE_DIR}/cmake/linux-exports.map")
    set_property(TARGET cloud_redirect APPEND PROPERTY LINK_DEPENDS
        "${CMAKE_SOURCE_DIR}/cmake/linux-exports.map")
    # Strip in release
    if(CMAKE_BUILD_TYPE STREQUAL "Release")
        target_link_options(cloud_redirect PRIVATE -s)
    endif()

    # CLI and library must have the same architecture.
    add_executable(cloud_redirect_cli
        src/platform/linux/cli_main.cpp
        src/platform/linux/diagnose.cpp
        src/platform/linux/runtime_status.cpp
        src/common/json.cpp
    )
    target_include_directories(cloud_redirect_cli PRIVATE src/common src/platform/linux)
    target_link_libraries(cloud_redirect_cli PRIVATE dl)
    add_dependencies(cloud_redirect_cli cloud_redirect)
    if(CMAKE_BUILD_TYPE STREQUAL "Release")
        target_link_options(cloud_redirect_cli PRIVATE -s)
    endif()
endif()

# ── Tests ───────────────────────────────────────────────────────────────

enable_testing()

if(EXISTS ${CMAKE_SOURCE_DIR}/tests/autocloud_native_tests.cpp)
    add_compile_definitions(CR_RELEASE_VERSION="${CR_RELEASE_VERSION}")
    if(WIN32)
        add_executable(autocloud_native_tests
            tests/autocloud_native_tests.cpp
            src/common/local_storage.cpp
            src/common/local_metadata_store.cpp
        src/common/autocloud_scan.cpp
        src/common/vdf.cpp
            src/platform/win/log.cpp
            src/platform/win/platform_win.cpp
        )
        target_include_directories(autocloud_native_tests PRIVATE src/common src/platform/win)
        target_compile_definitions(autocloud_native_tests PRIVATE CLOUDREDIRECT_TESTING)
        target_link_libraries(autocloud_native_tests PRIVATE Shlwapi Advapi32 Shell32 Ole32)
        add_test(NAME autocloud_native_tests COMMAND autocloud_native_tests)

        add_executable(legacy_metadata_cleanup_tests
            tests/legacy_metadata_cleanup_tests.cpp
            src/common/legacy_metadata_cleanup.cpp
            src/platform/win/log.cpp
            src/platform/win/platform_win.cpp
        )
        target_include_directories(legacy_metadata_cleanup_tests PRIVATE src/common src/platform/win)
        target_compile_definitions(legacy_metadata_cleanup_tests PRIVATE CLOUDREDIRECT_TESTING)
        target_link_libraries(legacy_metadata_cleanup_tests PRIVATE Shlwapi Advapi32 Shell32 Ole32)
        add_test(NAME legacy_metadata_cleanup_tests COMMAND legacy_metadata_cleanup_tests)
    endif()

    add_executable(remotecache_repair_tests
        tests/remotecache_repair_tests.cpp
        src/common/remotecache_repair.cpp
        src/common/vdf.cpp
    )
    target_include_directories(remotecache_repair_tests PRIVATE src/common)
    add_test(NAME remotecache_repair_tests COMMAND remotecache_repair_tests)

    if(EXISTS ${CMAKE_SOURCE_DIR}/tests/sigv4_tests.cpp)
        add_executable(sigv4_tests
            tests/sigv4_tests.cpp
            src/common/sigv4.cpp
            src/common/sha256_hmac.cpp
        )
        target_include_directories(sigv4_tests PRIVATE src/common)
        add_test(NAME sigv4_tests COMMAND sigv4_tests)
    endif()

    if(EXISTS ${CMAKE_SOURCE_DIR}/tests/r2_provider_tests.cpp)
        add_executable(r2_provider_tests
            tests/r2_provider_tests.cpp
            src/providers/s3_provider.cpp
            src/providers/r2_provider.cpp
            src/common/sigv4.cpp
            src/common/sha256_hmac.cpp
        )
        target_include_directories(r2_provider_tests PRIVATE src/common src/providers)
        if(WIN32)
            target_include_directories(r2_provider_tests PRIVATE src/platform/win)
            target_sources(r2_provider_tests PRIVATE src/platform/win/http_util.cpp)
        else()
            target_include_directories(r2_provider_tests PRIVATE src/platform/linux)
            target_sources(r2_provider_tests PRIVATE src/platform/linux/http_util.cpp)
        endif()
        add_test(NAME r2_provider_tests COMMAND r2_provider_tests)
    endif()

    add_executable(rpc_handlers_tests
        tests/rpc_handlers_tests.cpp
        src/common/protobuf.cpp
    )
    target_include_directories(rpc_handlers_tests PRIVATE src/common)
    add_test(NAME rpc_handlers_tests COMMAND rpc_handlers_tests)

    add_executable(batch_merge_tests
        tests/batch_merge_tests.cpp
        src/common/batch_merge.cpp
    )
    target_include_directories(batch_merge_tests PRIVATE src/common)
    add_test(NAME batch_merge_tests COMMAND batch_merge_tests)

    add_executable(cloud_staging_tests
        tests/cloud_staging_tests.cpp
        src/common/cloud_staging.cpp
    )
    target_include_directories(cloud_staging_tests PRIVATE src/common)
    if(WIN32)
        target_include_directories(cloud_staging_tests PRIVATE src/platform/win)
    else()
        target_include_directories(cloud_staging_tests PRIVATE src/platform/linux)
    endif()
    add_test(NAME cloud_staging_tests COMMAND cloud_staging_tests)

    add_executable(cloud_storage_staging_tests
        tests/cloud_storage_staging_tests.cpp
        src/common/cloud_work_queue.cpp
        src/common/cloud_storage.cpp
        src/common/local_storage.cpp
        src/common/local_metadata_store.cpp
        src/common/legacy_metadata_cleanup.cpp
        src/common/manifest_store.cpp
        src/common/app_state.cpp
        src/common/coop_yield.cpp
        src/common/token_store.cpp
        src/common/cloud_staging.cpp
        src/common/pending_ops_journal.cpp
        src/common/json.cpp
        src/common/cloud_provider_base.cpp
        src/common/sigv4.cpp
        src/common/sha256_hmac.cpp
        src/common/autocloud_scan.cpp
        src/common/vdf.cpp
        src/common/miniz.c
        src/common/miniz_tdef.c
        src/common/miniz_tinfl.c
        src/common/miniz_zip.c
        src/providers/google_drive.cpp
        src/providers/onedrive.cpp
        src/providers/pcloud.cpp
        src/providers/local_disk_provider.cpp
        src/providers/s3_provider.cpp
        src/providers/r2_provider.cpp
    )
    target_include_directories(cloud_storage_staging_tests PRIVATE src/common src/providers src/testutil)
    if(WIN32)
        target_include_directories(cloud_storage_staging_tests PRIVATE src/platform/win)
        target_sources(cloud_storage_staging_tests PRIVATE
            src/platform/win/log.cpp
            src/platform/win/platform_win.cpp
            src/platform/win/http_util.cpp
            src/platform/win/http_transport_win.cpp
            src/platform/win/token_store_win.cpp
        )
        target_link_libraries(cloud_storage_staging_tests PRIVATE Shlwapi Advapi32 ws2_32 winhttp Crypt32 Shell32 Ole32)
    else()
        target_include_directories(cloud_storage_staging_tests PRIVATE src/platform/linux)
        target_sources(cloud_storage_staging_tests PRIVATE
            src/platform/linux/log.cpp
            src/platform/linux/platform_linux.cpp
            src/platform/linux/http_util.cpp
            src/platform/linux/http_transport_linux.cpp
            src/platform/linux/token_store_linux.cpp
        )
        target_link_libraries(cloud_storage_staging_tests PRIVATE pthread dl)
        target_link_libraries(cloud_storage_staging_tests PRIVATE CloudRedirect::NativeHttp)
    endif()
    add_test(NAME cloud_storage_staging_tests COMMAND cloud_storage_staging_tests)

    add_executable(pending_ops_journal_tests
        tests/pending_ops_journal_tests.cpp
        src/common/pending_ops_journal.cpp
        src/common/json.cpp
    )
    target_include_directories(pending_ops_journal_tests PRIVATE src/common)
    if(WIN32)
        target_include_directories(pending_ops_journal_tests PRIVATE src/platform/win)
        target_sources(pending_ops_journal_tests PRIVATE src/platform/win/log.cpp src/platform/win/platform_win.cpp)
    else()
        target_include_directories(pending_ops_journal_tests PRIVATE src/platform/linux)
        target_sources(pending_ops_journal_tests PRIVATE src/platform/linux/log.cpp src/platform/linux/platform_linux.cpp)
    endif()
    add_test(NAME pending_ops_journal_tests COMMAND pending_ops_journal_tests)

    add_executable(json_tests
        tests/json_tests.cpp
        src/common/json.cpp
    )
    target_include_directories(json_tests PRIVATE src/common)
    add_test(NAME json_tests COMMAND json_tests)

    add_executable(protobuf_tests
        tests/protobuf_tests.cpp
        src/common/protobuf.cpp
    )
    target_include_directories(protobuf_tests PRIVATE src/common)
    add_test(NAME protobuf_tests COMMAND protobuf_tests)

    add_executable(vdf_tests
        tests/vdf_tests.cpp
        src/common/vdf.cpp
    )
    target_include_directories(vdf_tests PRIVATE src/common)
    add_test(NAME vdf_tests COMMAND vdf_tests)

    add_executable(stats_store_tests
        tests/stats_store_tests.cpp
        src/common/stats_store.cpp
        src/common/json.cpp
        src/common/metadata_sync.cpp
        src/common/vdf.cpp
    )
    target_include_directories(stats_store_tests PRIVATE src/common)
    if(WIN32)
        target_include_directories(stats_store_tests PRIVATE src/platform/win)
        target_sources(stats_store_tests PRIVATE
            src/platform/win/log.cpp
            src/platform/win/platform_win.cpp
        )
        target_link_libraries(stats_store_tests PRIVATE Shlwapi Advapi32 Crypt32 Shell32 Ole32)
    else()
        target_include_directories(stats_store_tests PRIVATE src/platform/linux)
        target_sources(stats_store_tests PRIVATE
            src/platform/linux/log.cpp
            src/platform/linux/platform_linux.cpp
            src/platform/linux/file_util.cpp
        )
        target_link_libraries(stats_store_tests PRIVATE pthread dl)
    endif()
    add_test(NAME stats_store_tests COMMAND stats_store_tests)
endif()

# Individually-guarded tests, so a partial tests/ tree still builds.
if(EXISTS ${CMAKE_SOURCE_DIR}/tests/batch_merge_tests.cpp
   AND NOT TARGET batch_merge_tests)
    add_executable(batch_merge_tests
        tests/batch_merge_tests.cpp
        src/common/batch_merge.cpp
    )
    target_include_directories(batch_merge_tests PRIVATE src/common)
    if(MSVC)
        target_compile_options(batch_merge_tests PRIVATE /UNDEBUG)
    endif()
    add_test(NAME batch_merge_tests COMMAND batch_merge_tests)
endif()

if(EXISTS ${CMAKE_SOURCE_DIR}/tests/pending_ops_journal_tests.cpp
   AND NOT TARGET pending_ops_journal_tests)
    add_executable(pending_ops_journal_tests
        tests/pending_ops_journal_tests.cpp
        src/common/pending_ops_journal.cpp
        src/common/json.cpp
    )
    target_include_directories(pending_ops_journal_tests PRIVATE src/common)
    # log.cpp needs this; the dormant block above sets it via add_compile_definitions,
    # which does not reach targets defined out here.
    target_compile_definitions(pending_ops_journal_tests PRIVATE
        CR_RELEASE_VERSION="${CR_RELEASE_VERSION}")
    if(WIN32)
        target_include_directories(pending_ops_journal_tests PRIVATE src/platform/win)
        target_sources(pending_ops_journal_tests PRIVATE src/platform/win/log.cpp src/platform/win/platform_win.cpp)
    else()
        target_include_directories(pending_ops_journal_tests PRIVATE src/platform/linux)
        target_sources(pending_ops_journal_tests PRIVATE src/platform/linux/log.cpp src/platform/linux/platform_linux.cpp)
    endif()
    add_test(NAME pending_ops_journal_tests COMMAND pending_ops_journal_tests)
endif()

# ── UI (Windows only) ───────────────────────────────────────────────────

if(TARGET Frida::Gum AND EXISTS "${CMAKE_SOURCE_DIR}/tests/linux64_stats_hooks_tests.cpp")
    add_executable(linux64_stats_hooks_tests
        tests/linux64_stats_hooks_tests.cpp
        src/platform/linux/gamesplayed_hook.cpp
        src/platform/linux/live_playtime.cpp
        src/common/protobuf.cpp)
    target_include_directories(linux64_stats_hooks_tests PRIVATE src/common src/platform/linux)
    target_compile_definitions(linux64_stats_hooks_tests PRIVATE _GLIBCXX_USE_CXX11_ABI=0)
    target_compile_options(linux64_stats_hooks_tests PRIVATE -UNDEBUG)
    target_link_libraries(linux64_stats_hooks_tests PRIVATE Frida::Gum)
    add_test(NAME linux64_stats_hooks_tests COMMAND linux64_stats_hooks_tests)
endif()

if(TARGET Frida::Gum AND EXISTS "${CMAKE_SOURCE_DIR}/tests/linux64_core_tests.cpp")
    add_executable(linux64_core_tests
        tests/linux64_core_tests.cpp
        src/platform/linux/linux64_profile.cpp
        src/platform/linux/vtable_hook.cpp)
    target_include_directories(linux64_core_tests PRIVATE src/common src/platform/linux)
    target_compile_definitions(linux64_core_tests PRIVATE _GLIBCXX_USE_CXX11_ABI=0)
    target_compile_options(linux64_core_tests PRIVATE -UNDEBUG)
    target_link_libraries(linux64_core_tests PRIVATE Frida::Gum)
    add_test(NAME linux64_core_tests COMMAND linux64_core_tests)
endif()

if(TARGET CloudRedirect::NativeHttp)
    add_executable(linux_tls_lifecycle_tests
        tests/linux_tls_lifecycle_tests.cpp
        src/platform/linux/http_transport_linux.cpp)
    target_include_directories(linux_tls_lifecycle_tests PRIVATE src/common src/platform/linux)
    target_compile_definitions(linux_tls_lifecycle_tests PRIVATE _GLIBCXX_USE_CXX11_ABI=0)
    target_compile_options(linux_tls_lifecycle_tests PRIVATE -UNDEBUG)
    target_link_libraries(linux_tls_lifecycle_tests PRIVATE CloudRedirect::NativeHttp)
    target_link_options(linux_tls_lifecycle_tests PRIVATE -Wl,--exclude-libs,ALL)
    add_test(NAME linux_tls_lifecycle_tests COMMAND linux_tls_lifecycle_tests)
    set_tests_properties(linux_tls_lifecycle_tests PROPERTIES TIMEOUT 30)
endif()

if(UNIX AND EXISTS "${CMAKE_SOURCE_DIR}/tests/linux_installer_tests.py")
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_test(NAME linux_installer_tests
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/linux_installer_tests.py")
    add_test(NAME linux_cli_smoke
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/linux_cli_smoke.py"
        "$<TARGET_FILE:cloud_redirect_cli>")
endif()

if(TARGET Frida::Gum AND EXISTS "${CMAKE_SOURCE_DIR}/tests/stats_account_switch_tests.cpp")
    add_executable(stats_account_switch_tests
        tests/stats_account_switch_tests.cpp
        src/common/stats_store.cpp
        src/common/stats_handlers.cpp
        src/common/protobuf.cpp
        src/common/json.cpp
        src/common/vdf.cpp
        src/common/metadata_sync.cpp
        src/platform/linux/platform_linux.cpp)
    target_include_directories(stats_account_switch_tests PRIVATE src/common src/platform/linux)
    target_compile_definitions(stats_account_switch_tests PRIVATE _GLIBCXX_USE_CXX11_ABI=0)
    target_compile_options(stats_account_switch_tests PRIVATE -UNDEBUG)
    target_link_libraries(stats_account_switch_tests PRIVATE pthread dl)
    add_test(NAME stats_account_switch_tests COMMAND stats_account_switch_tests)
endif()

# Same suite on Windows: it exercises shared stats code (account switches,
# seed stop, push requeue) and stubs the logger itself.
if(WIN32 AND EXISTS "${CMAKE_SOURCE_DIR}/tests/stats_account_switch_tests.cpp")
    add_executable(stats_account_switch_tests
        tests/stats_account_switch_tests.cpp
        src/common/stats_store.cpp
        src/common/stats_handlers.cpp
        src/common/protobuf.cpp
        src/common/json.cpp
        src/common/vdf.cpp
        src/common/metadata_sync.cpp
        src/platform/win/platform_win.cpp)
    target_include_directories(stats_account_switch_tests PRIVATE src/common src/platform/win)
    # The suite checks with assert(); keep it active in Release.
    target_compile_options(stats_account_switch_tests PRIVATE /UNDEBUG)
    target_link_libraries(stats_account_switch_tests PRIVATE Shlwapi Advapi32 Crypt32 Shell32 Ole32)
    add_test(NAME stats_account_switch_tests COMMAND stats_account_switch_tests)
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/tests/gdrive_provider_tests.cpp")
    add_executable(gdrive_provider_tests
        tests/gdrive_provider_tests.cpp
        src/common/cloud_provider_base.cpp
        src/providers/google_drive.cpp
        src/common/json.cpp)
    target_include_directories(gdrive_provider_tests PRIVATE src/common src/providers)
    if(WIN32)
        target_sources(gdrive_provider_tests PRIVATE src/platform/win/http_util.cpp)
        target_include_directories(gdrive_provider_tests PRIVATE src/platform/win)
        target_compile_options(gdrive_provider_tests PRIVATE /UNDEBUG)
        target_link_libraries(gdrive_provider_tests PRIVATE Shlwapi Advapi32 ws2_32 winhttp Crypt32 Shell32 Ole32)
    else()
        target_sources(gdrive_provider_tests PRIVATE src/platform/linux/http_util.cpp)
        target_include_directories(gdrive_provider_tests PRIVATE src/platform/linux)
        target_compile_definitions(gdrive_provider_tests PRIVATE _GLIBCXX_USE_CXX11_ABI=0)
        target_compile_options(gdrive_provider_tests PRIVATE -UNDEBUG)
        target_link_libraries(gdrive_provider_tests PRIVATE pthread)
    endif()
    add_test(NAME gdrive_provider_tests COMMAND gdrive_provider_tests)
    set_tests_properties(gdrive_provider_tests PROPERTIES TIMEOUT 60)
endif()

# pCloud provider against an in-memory fake of the pCloud JSON API.
if(EXISTS "${CMAKE_SOURCE_DIR}/tests/pcloud_provider_tests.cpp")
    add_executable(pcloud_provider_tests
        tests/pcloud_provider_tests.cpp
        src/common/cloud_provider_base.cpp
        src/providers/pcloud.cpp
        src/common/json.cpp)
    target_include_directories(pcloud_provider_tests PRIVATE src/common src/providers)
    if(WIN32)
        target_sources(pcloud_provider_tests PRIVATE src/platform/win/http_util.cpp)
        target_include_directories(pcloud_provider_tests PRIVATE src/platform/win)
        target_compile_options(pcloud_provider_tests PRIVATE /UNDEBUG)
        target_link_libraries(pcloud_provider_tests PRIVATE Shlwapi Advapi32 ws2_32 winhttp Crypt32 Shell32 Ole32)
    else()
        target_sources(pcloud_provider_tests PRIVATE src/platform/linux/http_util.cpp)
        target_include_directories(pcloud_provider_tests PRIVATE src/platform/linux)
        target_compile_definitions(pcloud_provider_tests PRIVATE _GLIBCXX_USE_CXX11_ABI=0)
        target_compile_options(pcloud_provider_tests PRIVATE -UNDEBUG)
        target_link_libraries(pcloud_provider_tests PRIVATE pthread)
    endif()
    add_test(NAME pcloud_provider_tests COMMAND pcloud_provider_tests)
    set_tests_properties(pcloud_provider_tests PROPERTIES TIMEOUT 60)
endif()

# Save snapshots against a real LocalDiskProvider "cloud" in a temp folder.
# Windows: the same suites over the WinHTTP/DPAPI platform layer.
if(WIN32 AND EXISTS "${CMAKE_SOURCE_DIR}/tests/save_snapshots_tests.cpp")
    set(_cr_win_snapshot_test_sources
        src/common/save_snapshots.cpp
        src/common/snapshot_ops.cpp
        src/common/cloud_work_queue.cpp
        src/common/cloud_storage.cpp
        src/common/local_storage.cpp
        src/common/local_metadata_store.cpp
        src/common/legacy_metadata_cleanup.cpp
        src/common/manifest_store.cpp
        src/common/app_state.cpp
        src/common/coop_yield.cpp
        src/common/token_store.cpp
        src/common/cloud_staging.cpp
        src/common/pending_ops_journal.cpp
        src/common/json.cpp
        src/common/cloud_provider_base.cpp
        src/common/sigv4.cpp
        src/common/sha256_hmac.cpp
        src/common/autocloud_scan.cpp
        src/common/vdf.cpp
        src/common/miniz.c
        src/common/miniz_tdef.c
        src/common/miniz_tinfl.c
        src/common/miniz_zip.c
        src/providers/google_drive.cpp
        src/providers/onedrive.cpp
        src/providers/pcloud.cpp
        src/providers/local_disk_provider.cpp
        src/providers/s3_provider.cpp
        src/providers/r2_provider.cpp
        src/platform/win/log.cpp
        src/platform/win/platform_win.cpp
        src/platform/win/http_util.cpp
        src/platform/win/http_transport_win.cpp
        src/platform/win/token_store_win.cpp)
    set(_cr_win_snapshot_tests save_snapshots_tests)
    # Same objects; repeated worker start/stop must never hang (lost wakeup).
    if(EXISTS "${CMAKE_SOURCE_DIR}/tests/cloud_work_queue_shutdown_tests.cpp")
        list(APPEND _cr_win_snapshot_tests cloud_work_queue_shutdown_tests)
    endif()
    foreach(_cr_test IN LISTS _cr_win_snapshot_tests)
        add_executable(${_cr_test} tests/${_cr_test}.cpp ${_cr_win_snapshot_test_sources})
        target_include_directories(${_cr_test} PRIVATE src/common src/providers src/platform/win)
        target_compile_definitions(${_cr_test} PRIVATE CLOUDREDIRECT_TESTING MINIZ_NO_STDIO
            CR_RELEASE_VERSION="${CR_RELEASE_VERSION}")
        target_compile_options(${_cr_test} PRIVATE /UNDEBUG)
        target_link_libraries(${_cr_test} PRIVATE
            Shlwapi Advapi32 ws2_32 winhttp Crypt32 Shell32 Ole32 Psapi)
        add_test(NAME ${_cr_test} COMMAND ${_cr_test})
        set_tests_properties(${_cr_test} PROPERTIES TIMEOUT 120)
    endforeach()

    # The Cloud RPC handlers over the same objects: failed uploads must arrive later, and
    # nothing that goes wrong on the way may cost a save.
    foreach(_cr_test failed_upload_recovery_tests random_stories_tests)
        if(NOT EXISTS "${CMAKE_SOURCE_DIR}/tests/${_cr_test}.cpp")
            continue()
        endif()
        add_executable(${_cr_test}
            tests/${_cr_test}.cpp ${_cr_win_snapshot_test_sources}
            src/common/rpc_handlers.cpp src/common/batch_tracker.cpp src/common/batch_merge.cpp
            src/common/remotecache_repair.cpp src/common/protobuf.cpp
            src/platform/win/http_server.cpp)
        target_include_directories(${_cr_test} PRIVATE src/common src/providers src/platform/win)
        target_compile_definitions(${_cr_test} PRIVATE CLOUDREDIRECT_TESTING MINIZ_NO_STDIO
            CR_RELEASE_VERSION="${CR_RELEASE_VERSION}")
        target_compile_options(${_cr_test} PRIVATE /UNDEBUG)
        target_link_libraries(${_cr_test} PRIVATE
            Shlwapi Advapi32 ws2_32 winhttp Crypt32 Shell32 Ole32 Psapi)
        add_test(NAME ${_cr_test} COMMAND ${_cr_test})
        # Thousands of small writes: takes minutes on a machine with a slow disk.
        set_tests_properties(${_cr_test} PROPERTIES TIMEOUT 600)
    endforeach()
endif()

if(UNIX AND TARGET CloudRedirect::NativeHttp AND
   EXISTS "${CMAKE_SOURCE_DIR}/tests/save_snapshots_tests.cpp")
    add_executable(save_snapshots_tests
        tests/save_snapshots_tests.cpp
        src/common/save_snapshots.cpp
        src/common/snapshot_ops.cpp
        src/common/cloud_work_queue.cpp
        src/common/cloud_storage.cpp
        src/common/local_storage.cpp
        src/common/local_metadata_store.cpp
        src/common/legacy_metadata_cleanup.cpp
        src/common/manifest_store.cpp
        src/common/app_state.cpp
        src/common/coop_yield.cpp
        src/common/token_store.cpp
        src/common/cloud_staging.cpp
        src/common/pending_ops_journal.cpp
        src/common/json.cpp
        src/common/cloud_provider_base.cpp
        src/common/sigv4.cpp
        src/common/sha256_hmac.cpp
        src/common/autocloud_scan.cpp
        src/common/vdf.cpp
        src/common/miniz.c
        src/common/miniz_tdef.c
        src/common/miniz_tinfl.c
        src/common/miniz_zip.c
        src/providers/google_drive.cpp
        src/providers/onedrive.cpp
        src/providers/pcloud.cpp
        src/providers/local_disk_provider.cpp
        src/providers/s3_provider.cpp
        src/providers/r2_provider.cpp
        src/platform/linux/log.cpp
        src/platform/linux/platform_linux.cpp
        src/platform/linux/http_util.cpp
        src/platform/linux/http_transport_linux.cpp
        src/platform/linux/token_store_linux.cpp)
    target_include_directories(save_snapshots_tests PRIVATE src/common src/providers src/platform/linux)
    target_compile_definitions(save_snapshots_tests PRIVATE CLOUDREDIRECT_TESTING MINIZ_NO_STDIO
        _GLIBCXX_USE_CXX11_ABI=0 _FILE_OFFSET_BITS=64 CR_RELEASE_VERSION="${CR_RELEASE_VERSION}")
    target_compile_options(save_snapshots_tests PRIVATE -UNDEBUG)
    target_link_libraries(save_snapshots_tests PRIVATE CloudRedirect::NativeHttp pthread dl)
    add_test(NAME save_snapshots_tests COMMAND save_snapshots_tests)
    set_tests_properties(save_snapshots_tests PROPERTIES TIMEOUT 120)

    # Same objects; repeated worker start/stop must never hang (lost wakeup).
    if(EXISTS "${CMAKE_SOURCE_DIR}/tests/cloud_work_queue_shutdown_tests.cpp")
        get_target_property(_cr_snapshot_test_sources save_snapshots_tests SOURCES)
        list(REMOVE_ITEM _cr_snapshot_test_sources tests/save_snapshots_tests.cpp)
        add_executable(cloud_work_queue_shutdown_tests
            tests/cloud_work_queue_shutdown_tests.cpp ${_cr_snapshot_test_sources})
        target_include_directories(cloud_work_queue_shutdown_tests PRIVATE
            src/common src/providers src/platform/linux)
        target_compile_definitions(cloud_work_queue_shutdown_tests PRIVATE CLOUDREDIRECT_TESTING
            MINIZ_NO_STDIO _GLIBCXX_USE_CXX11_ABI=0 _FILE_OFFSET_BITS=64
            CR_RELEASE_VERSION="${CR_RELEASE_VERSION}")
        target_compile_options(cloud_work_queue_shutdown_tests PRIVATE -UNDEBUG)
        target_link_libraries(cloud_work_queue_shutdown_tests PRIVATE
            CloudRedirect::NativeHttp pthread dl)
        add_test(NAME cloud_work_queue_shutdown_tests COMMAND cloud_work_queue_shutdown_tests)
        set_tests_properties(cloud_work_queue_shutdown_tests PROPERTIES TIMEOUT 120)
    endif()

    # The Cloud RPC handlers over the same objects: failed uploads must arrive later, and
    # nothing that goes wrong on the way may cost a save.
    get_target_property(_cr_recovery_test_sources save_snapshots_tests SOURCES)
    list(REMOVE_ITEM _cr_recovery_test_sources tests/save_snapshots_tests.cpp)
    foreach(_cr_test failed_upload_recovery_tests random_stories_tests)
        if(NOT EXISTS "${CMAKE_SOURCE_DIR}/tests/${_cr_test}.cpp")
            continue()
        endif()
        add_executable(${_cr_test}
            tests/${_cr_test}.cpp ${_cr_recovery_test_sources}
            src/common/rpc_handlers.cpp src/common/batch_tracker.cpp src/common/batch_merge.cpp
            src/common/remotecache_repair.cpp src/common/protobuf.cpp
            src/platform/linux/http_server.cpp)
        target_include_directories(${_cr_test} PRIVATE src/common src/providers src/platform/linux)
        target_compile_definitions(${_cr_test} PRIVATE CLOUDREDIRECT_TESTING MINIZ_NO_STDIO
            _GLIBCXX_USE_CXX11_ABI=0 _FILE_OFFSET_BITS=64 CR_RELEASE_VERSION="${CR_RELEASE_VERSION}")
        target_compile_options(${_cr_test} PRIVATE -UNDEBUG)
        target_link_libraries(${_cr_test} PRIVATE CloudRedirect::NativeHttp pthread dl)
        add_test(NAME ${_cr_test} COMMAND ${_cr_test})
        # Thousands of small writes: takes minutes on a machine with a slow disk.
        set_tests_properties(${_cr_test} PROPERTIES TIMEOUT 600)
    endforeach()
endif()

if(UNIX AND EXISTS "${CMAKE_SOURCE_DIR}/tests/linux64_account_context_tests.cpp")
    add_executable(linux64_account_context_tests
        tests/linux64_account_context_tests.cpp
        src/platform/linux/cloud_intercept.cpp)
    target_include_directories(linux64_account_context_tests PRIVATE src/common src/platform/linux)
    target_compile_definitions(linux64_account_context_tests PRIVATE _GLIBCXX_USE_CXX11_ABI=0)
    target_compile_options(linux64_account_context_tests PRIVATE -UNDEBUG -ffunction-sections -fdata-sections)
    target_link_options(linux64_account_context_tests PRIVATE -Wl,--gc-sections)
    target_link_libraries(linux64_account_context_tests PRIVATE pthread dl)
    add_test(NAME linux64_account_context_tests COMMAND linux64_account_context_tests)
endif()

if(UNIX)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    foreach(probe_test remote_storage_probe_context_tests stats_store_probe_context_tests)
        if(EXISTS "${CMAKE_SOURCE_DIR}/tests/${probe_test}.py")
            add_test(NAME ${probe_test}
                COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/${probe_test}.py")
            set_tests_properties(${probe_test} PROPERTIES ENVIRONMENT "CXX=${CMAKE_CXX_COMPILER}")
        endif()
    endforeach()
    # Explicit targets for optional live probes; never part of the native payload
    # or the default build. CTest exercises their guards using synthetic SDKs.
    add_executable(remote_storage_probe EXCLUDE_FROM_ALL tools/remote-storage-probe.cpp)
    add_executable(stats_store_probe EXCLUDE_FROM_ALL tools/stats-store-probe.cpp)
    set_target_properties(remote_storage_probe PROPERTIES OUTPUT_NAME remote-storage-probe)
    set_target_properties(stats_store_probe PROPERTIES OUTPUT_NAME stats-store-probe)
    target_link_libraries(remote_storage_probe PRIVATE dl pthread)
    target_link_libraries(stats_store_probe PRIVATE dl pthread)
endif()

if(WIN32)
    # The csproj expects the DLL/CLI at ../build/Release/; copy from the actual
    # build output dir so out-of-tree builds (build-win) work correctly.
    add_custom_target(ui ALL
        COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_SOURCE_DIR}/build/Release"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:cloud_redirect>"
            "${CMAKE_SOURCE_DIR}/build/Release/cloud_redirect.dll"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:cloud_redirect_cli>"
            "${CMAKE_SOURCE_DIR}/build/Release/cloud_redirect_cli.exe"
        COMMAND dotnet publish -c Release -r win-x64 --self-contained false -o bin/publish
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}/ui
        COMMENT "Publishing CloudRedirect UI"
        DEPENDS cloud_redirect cloud_redirect_cli
    )
endif()
