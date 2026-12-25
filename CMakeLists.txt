cmake_minimum_required(VERSION 3.13)

set(PIPENSX_CATALOG_SNAPSHOT
    "${CMAKE_CURRENT_SOURCE_DIR}/resources/catalog/switch_games.json"
    CACHE FILEPATH "Bundled pipensx-catalog snapshot for offline first launch")
set(PIPENSX_METADATA_INDEX
    "${CMAKE_CURRENT_SOURCE_DIR}/resources/catalog/game_metadata_index.json"
    CACHE FILEPATH "Bundled game metadata index snapshot for offline first launch")
option(PIPENSX_BUNDLE_CATALOG
    "Bundle catalog snapshot and metadata for offline first launch"
    OFF)

set(BOREALIS_LIBRARY ${CMAKE_CURRENT_SOURCE_DIR}/vendor/borealis/library)
set(PLATFORM_SWITCH ON CACHE BOOL "" FORCE)
set(USE_DEKO3D ON CACHE BOOL "" FORCE)
set(USE_GLFW OFF CACHE BOOL "" FORCE)
set(USE_SDL2 OFF CACHE BOOL "" FORCE)
set(USE_SYSTEM_FMT OFF CACHE BOOL "" FORCE)
set(USE_SYSTEM_TINYXML2 OFF CACHE BOOL "" FORCE)
set(USE_SYSTEM_TWEENY OFF CACHE BOOL "" FORCE)
set(BRLS_UNITY_BUILD OFF CACHE BOOL "" FORCE)

include(${BOREALIS_LIBRARY}/cmake/commonOption.cmake)
include(${BOREALIS_LIBRARY}/cmake/toolchain.cmake)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(PIPENSX_VERSION_ARGUMENT)
if (DEFINED PIPENSX_VERSION AND NOT PIPENSX_VERSION STREQUAL "")
    list(APPEND PIPENSX_VERSION_ARGUMENT --version "${PIPENSX_VERSION}")
endif ()
execute_process(COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/version.py
    ${PIPENSX_VERSION_ARGUMENT}
    OUTPUT_VARIABLE PIPENSX_DEFAULT_VERSION OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE PIPENSX_VERSION_RESULT)
if (NOT PIPENSX_VERSION_RESULT EQUAL 0)
    message(FATAL_ERROR "Cannot resolve pipensx version")
endif ()
set(PIPENSX_VERSION "${PIPENSX_DEFAULT_VERSION}" CACHE STRING "pipensx release version" FORCE)
execute_process(COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/version.py
    --version "${PIPENSX_VERSION}" --numeric
    OUTPUT_VARIABLE PIPENSX_NUMERIC_VERSION OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE PIPENSX_VERSION_RESULT)
if (NOT PIPENSX_VERSION_RESULT EQUAL 0)
    message(FATAL_ERROR "Invalid pipensx version")
endif ()
project(pipensx VERSION ${PIPENSX_NUMERIC_VERSION} LANGUAGES C CXX ASM)

# devkitA64 defaults Release to "-g -O2": the debug info balloons the ELF to
# ~90 MB and slows every compile and link, while elf2nro strips it from the
# NRO anyway. Keep Release lean. LTO is optional to avoid OOM on memory-constrained CI.
option(PIPENSX_ENABLE_LTO "Enable Link-Time Optimization" OFF)
option(PIPENSX_ENABLE_TEST_API
    "Enable /api/test/* E2E control endpoints (dev/test builds only)"
    OFF)
if (PLATFORM_SWITCH)
    # vendor/borealis/library/cmake/toolchain.cmake sets normal-scope
    # CMAKE_C_FLAGS / CMAKE_CXX_FLAGS before Switch.cmake runs, shadowing the
    # devkitA64 cache flags populated by NintendoSwitch.cmake during project().
    # Merge the cache flags back into directory scope so all targets and LTO
    # link receive -march=armv8-a+crc+crypto, -mtune=cortex-a57, -mtp=soft, etc.
    set(CMAKE_C_FLAGS "$CACHE{CMAKE_C_FLAGS} ${CMAKE_C_FLAGS}")
    set(CMAKE_CXX_FLAGS "$CACHE{CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS}")
    set(CMAKE_C_FLAGS_RELEASE "-O2 -DNDEBUG")
    set(CMAKE_CXX_FLAGS_RELEASE "-O2 -DNDEBUG")
    if (PIPENSX_ENABLE_LTO)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
    endif ()
endif ()

set(APP_TITLE "pipensx")
set(APP_AUTHOR "pipensx")
set(APP_ICON ${CMAKE_CURRENT_SOURCE_DIR}/resources/icon.jpg)
set(ROMFS_DIR ${CMAKE_BINARY_DIR}/romfs)

add_subdirectory(vendor/borealis/library)
target_include_directories(borealis PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/vendor/glm
)

file(GLOB ZSTD_COMMON_SOURCES CONFIGURE_DEPENDS
    vendor/zstd/lib/common/*.c
)
file(GLOB ZSTD_DECOMPRESS_SOURCES CONFIGURE_DEPENDS
    vendor/zstd/lib/decompress/*.c
)
add_library(pipensx_zstd STATIC
    ${ZSTD_COMMON_SOURCES}
    ${ZSTD_DECOMPRESS_SOURCES}
)
target_include_directories(pipensx_zstd PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/vendor/zstd/lib
)
# ZSTD_DISABLE_ASM: the source glob only picks up *.c, so the x86-64 BMI2
# asm loops (huf_decompress_amd64.S) are never assembled; without this the
# PC test build fails to link. No effect on the aarch64 Switch build.
target_compile_definitions(pipensx_zstd PRIVATE ZSTD_MULTITHREAD=0 ZSTD_DISABLE_ASM)

# Public-domain 7z ANSI-C decoder (LZMA SDK) for port archive extraction.
file(GLOB LZMA_7Z_SOURCES CONFIGURE_DEPENDS
    vendor/lzma/7zAlloc.c
    vendor/lzma/7zArcIn.c
    vendor/lzma/7zBuf.c
    vendor/lzma/7zBuf2.c
    vendor/lzma/7zCrc.c
    vendor/lzma/7zCrcOpt.c
    vendor/lzma/7zDec.c
    vendor/lzma/7zFile.c
    vendor/lzma/7zStream.c
    vendor/lzma/Bcj2.c
    vendor/lzma/Bra.c
    vendor/lzma/Bra86.c
    vendor/lzma/BraIA64.c
    vendor/lzma/CpuArch.c
    vendor/lzma/Delta.c
    vendor/lzma/LzmaDec.c
    vendor/lzma/Lzma2Dec.c
    vendor/lzma/Ppmd7.c
    vendor/lzma/Ppmd7Dec.c
)
add_library(pipensx_lzma STATIC ${LZMA_7Z_SOURCES})
target_include_directories(pipensx_lzma PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/vendor/lzma
)
target_compile_definitions(pipensx_lzma PRIVATE Z7_EXTRACT_ONLY Z7_PPMD_SUPPORT)

# Vendored libutp (BitTorrent reference Î¼TP/BEP-29). C++ with an extern "C"
# API (utp.h), linked into the C core for the TCP→μTP dial fallback. Same
# vendoring posture as pipensx_zstd and vendor/dht. POSIX selects the BSD
# sockets + inet_ntop paths (correct for both Linux and libnx/aarch64);
# -fno-exceptions/-fno-rtti/-fpermissive/-Wno-sign-compare mirror upstream.
add_library(pipensx_utp STATIC
    vendor/libutp/utp_internal.cpp
    vendor/libutp/utp_utils.cpp
    vendor/libutp/utp_hash.cpp
    vendor/libutp/utp_callbacks.cpp
    vendor/libutp/utp_api.cpp
    vendor/libutp/utp_packedsockaddr.cpp
)
target_include_directories(pipensx_utp PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/vendor/libutp
)
# NDEBUG: libutp guards internal invariants with assert(); a homebrew torrent
# client must never abort on one. Combined with the registered UTP_GET_UDP_MTU
# callback (torrent.c) this also sidesteps the mtu_reset ceiling assert.
target_compile_definitions(pipensx_utp PRIVATE POSIX NDEBUG)
target_compile_options(pipensx_utp PRIVATE
    -fpermissive -fno-exceptions -fno-rtti -Wno-sign-compare
)

# Platform-neutral sources (also compiled by Makefile.pc).
set(CORE_SOURCES
    src/core/sha1.c
    src/core/sha256.c
    src/core/ed25519.c
    src/core/mse.c
    src/core/bencode.c
    src/core/metainfo.c
    src/core/util.c
    src/core/net.c
    src/core/peer.c
    src/core/piece.c
    src/core/seed_cache.c
    src/core/tracker.c
    src/core/dht.c
    src/core/peer_handoff.c
    src/core/torrent.c
    src/platform/storage.c
    vendor/dht/dht.c
)

set(APP_SERVICE_SOURCES
    src/app/update_transaction.c
    src/app/nro_relocation.c
    src/app/app_settings.cpp
    src/app/autorun_service.cpp
    src/app/favorites_service.cpp
    src/app/identity_service.cpp
    src/app/user_collections_service.cpp
    src/app/update_service.cpp
    src/app/catalog_batch_installer.cpp
    src/app/catalog_refresh.cpp
    src/app/catalog_service.cpp
    src/app/switch_clock_sync.cpp
    src/app/retro_catalog.cpp
    src/app/retro_emulator.cpp
    src/app/retro_forwarder.cpp
    src/app/retro_rom.cpp
    src/app/homebrew_catalog.cpp
    src/app/catalog_presentation.cpp
    src/app/catalog_descriptions.cpp
    src/app/install_benchmark.cpp
    src/app/snapshot_zstd.cpp
    src/app/download_manager.cpp
    src/app/task_files.cpp
    src/app/switch_deploy.cpp
    src/app/port_archive.cpp
    src/app/install_pacer.cpp
    src/app/web_seed_source.cpp
    src/app/request_gate.cpp
    src/app/stream_budget_arbiter.cpp
    src/app/stream_ram_budget.cpp
    src/app/game_metadata_service.cpp
    src/app/game_update_install.cpp
    src/app/game_update_service.cpp
    src/app/installed_title_service.cpp
    src/app/archive_service.cpp
    src/app/nacp_language.cpp
    src/app/storage_manager.cpp
    src/app/install_space.cpp
    src/app/magnet_resolver.cpp
    src/app/torrent_metainfo_fetch.cpp
    src/app/http_server.cpp
    src/app/add_release.cpp
    src/app/web_add_queue.cpp
    src/app/web_server.cpp
    src/app/companion_settings.cpp
    src/app/bug_report.cpp
    src/app/torbox_client.cpp
    src/app/torbox_pairing_server.cpp
    src/app/torbox_provider.cpp
    src/app/pending_debrid.cpp
    src/app/torrserver_provider.cpp
    src/app/native_install_service.cpp
    src/app/eshop_override_service.cpp
    src/app/sysmodule_manager.cpp
    src/app/realdebrid_client.cpp
    src/app/realdebrid_provider.cpp
    src/app/alldebrid_client.cpp
    src/app/alldebrid_provider.cpp
    src/app/debridlink_client.cpp
    src/app/debridlink_provider.cpp
    src/app/premiumize_client.cpp
    src/app/premiumize_provider.cpp
    src/app/ultranx_client.cpp
    src/app/ultranx_provider.cpp
    src/app/debrid_transfer.cpp
    src/app/remote_archive.cpp
    src/install/install_journal.cpp
    src/install/nca_verifier.cpp
    src/install/system_cleanup.cpp
    src/install/package_stream.cpp
)

set(UI_SOURCES
    src/ui/retro/retro_view.cpp
    src/ui/retro/retro_download_view.cpp
    src/ui/homebrew/homebrew_view.cpp
    src/ui/sysmodules/sysmodules_view.cpp
    src/ui/catalog/batch_install.cpp
    src/ui/catalog/catalog_view.cpp
    src/ui/detail/torrent_selection.cpp
    src/ui/downloads/downloads_view.cpp
    src/ui/downloads/file_picker.cpp
    src/ui/settings/about_view.cpp
    src/ui/settings/bug_report_view.cpp
)

program_target(pipensx_updater
    "src/update_helper.c;src/app/update_transaction.c;src/core/sha256.c")
set_target_properties(pipensx_updater PROPERTIES
    C_STANDARD 11
)
target_include_directories(pipensx_updater PRIVATE src)
target_compile_definitions(pipensx_updater PRIVATE __SWITCH__)
target_compile_options(pipensx_updater PRIVATE
    -Wall
    -Wextra
    -ffunction-sections
    -fdata-sections
)

program_target(autorun_forwarder
    "vendor/autorun-forwarder/hbl/source/main.c")
target_sources(autorun_forwarder PRIVATE vendor/autorun-forwarder/hbl/source/trampoline.s)
set_target_properties(autorun_forwarder PROPERTIES C_STANDARD 11)
target_compile_definitions(autorun_forwarder PRIVATE VERSION="3.0.0")
target_link_options(autorun_forwarder PRIVATE -Wl,-wrap,exit)

program_target(pipensx_eshop_loader
    "src/eshop_loader/main.c")
target_sources(pipensx_eshop_loader PRIVATE src/eshop_loader/trampoline.s)
set_target_properties(pipensx_eshop_loader PROPERTIES C_STANDARD 11)
target_compile_definitions(pipensx_eshop_loader PRIVATE
    __SWITCH__
    VERSION="${PIPENSX_VERSION}"
)
target_compile_options(pipensx_eshop_loader PRIVATE
    -Wall
    -Wextra
    -ffunction-sections
    -fdata-sections
)
target_link_options(pipensx_eshop_loader PRIVATE -Wl,-wrap,exit)

# Sysmodule probe (docs/plans/SYSMODULE_PLAN.md, ESHOP_APPLET_PLAN.md §5.4):
# a daemon that answers the background-download and half-awake hypotheses on
# hardware. It links neither borealis nor the torrent engine, so it needs its
# own libnx init - see src/probe/probe_main.c __appInit.
program_target(pipensx_probe
    "src/probe/probe_main.c;src/probe/probe_report.c")
set_target_properties(pipensx_probe PROPERTIES
    C_STANDARD 11
)
target_include_directories(pipensx_probe PRIVATE src)
target_compile_definitions(pipensx_probe PRIVATE __SWITCH__)
target_compile_options(pipensx_probe PRIVATE
    -Wall
    -Wextra
    -ffunction-sections
    -fdata-sections
)

# The daemon (docs/plans/SYSMODULE_PHASES.md phase 2): the engine's future
# home. Skeleton for now - libnx init lifted from the probe plus the app's own
# HttpServer as the control plane, no engine and no borealis. Kept at C++17
# like Makefile.pc so the shared sources stay in the stricter dialect.
set(PIPENSX_DAEMON_HEAP_MB 32 CACHE STRING
    "Heap ceiling the daemon sysmodule asks the kernel for, in MiB")
program_target(pipensx_daemon
    "src/daemon/daemon_main.cpp;src/app/http_server.cpp;src/core/net.c;src/core/util.c")
set_target_properties(pipensx_daemon PROPERTIES
    C_STANDARD 11
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
)
target_include_directories(pipensx_daemon PRIVATE src)
target_compile_definitions(pipensx_daemon PRIVATE
    __SWITCH__
    PIPENSX_VERSION="${PIPENSX_VERSION}"
    PIPENSX_DAEMON_HEAP_MB=${PIPENSX_DAEMON_HEAP_MB}
)
target_compile_options(pipensx_daemon PRIVATE
    -Wall
    -Wextra
    -ffunction-sections
    -fdata-sections
)

# Native background install sysmodule (TorrServer -> 127.0.0.1:443 -> nim).
# Built directly alongside pipensx and bundled into romfs:/native-install/ so
# users can install or update it from Settings without manual SD copying.
set(NATIVE_SYSMODULE_GEN_DIR "${CMAKE_BINARY_DIR}/native-sysmodule-gen")
add_custom_command(
    OUTPUT "${NATIVE_SYSMODULE_GEN_DIR}/mirror_crt_bin.h"
    COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/scripts/bin2c.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/native_sysmodule/data/mirror_crt.der"
        "${NATIVE_SYSMODULE_GEN_DIR}/mirror_crt_bin.h"
        mirror_crt_bin
    DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/bin2c.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/native_sysmodule/data/mirror_crt.der"
    VERBATIM
)
add_custom_command(
    OUTPUT "${NATIVE_SYSMODULE_GEN_DIR}/mirror_key_bin.h"
    COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/scripts/bin2c.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/native_sysmodule/data/mirror_key.der"
        "${NATIVE_SYSMODULE_GEN_DIR}/mirror_key_bin.h"
        mirror_key_bin
    DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/bin2c.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/native_sysmodule/data/mirror_key.der"
    VERBATIM
)
add_custom_command(
    OUTPUT "${NATIVE_SYSMODULE_GEN_DIR}/zstd_paged_block.c"
    COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/scripts/gen_zstd_paged_block.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/zstd/lib/decompress/zstd_decompress_block.c"
        "${NATIVE_SYSMODULE_GEN_DIR}/zstd_paged_block.c"
    DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/gen_zstd_paged_block.py"
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/zstd/lib/decompress/zstd_decompress_block.c"
    VERBATIM
)
set(NATIVE_SYSMODULE_ZSTD_SOURCES
    vendor/zstd/lib/common/entropy_common.c
    vendor/zstd/lib/common/error_private.c
    vendor/zstd/lib/common/fse_decompress.c
    vendor/zstd/lib/common/xxhash.c
    vendor/zstd/lib/common/zstd_common.c
    vendor/zstd/lib/decompress/huf_decompress.c
    vendor/zstd/lib/decompress/zstd_ddict.c
    vendor/zstd/lib/decompress/zstd_decompress.c
    "${NATIVE_SYSMODULE_GEN_DIR}/zstd_paged_block.c"
)
set_source_files_properties(${NATIVE_SYSMODULE_ZSTD_SOURCES} PROPERTIES
    COMPILE_OPTIONS "-Wno-unused-parameter;-Wno-sign-compare;-Wno-implicit-fallthrough"
)
program_target(pipensx_native_sysmodule
    "src/native_sysmodule/main.c;src/native_sysmodule/config.c;src/native_sysmodule/log.c;src/native_sysmodule/gcm_arm64.c;src/native_sysmodule/torrserver_client.c;src/native_sysmodule/paged_zstd.c;src/native_sysmodule/pkg_stream.c;src/native_sysmodule/nim_server.c;${NATIVE_SYSMODULE_ZSTD_SOURCES};${NATIVE_SYSMODULE_GEN_DIR}/mirror_crt_bin.h;${NATIVE_SYSMODULE_GEN_DIR}/mirror_key_bin.h")
set_target_properties(pipensx_native_sysmodule PROPERTIES
    C_STANDARD 11
)
target_include_directories(pipensx_native_sysmodule PRIVATE
    src/native_sysmodule
    "${NATIVE_SYSMODULE_GEN_DIR}"
    vendor/zstd/lib
    vendor/zstd/lib/common
    vendor/zstd/lib/decompress
)
target_compile_definitions(pipensx_native_sysmodule PRIVATE
    __SWITCH__
    PIPENSX_VERSION="${PIPENSX_VERSION}"
    ZSTD_DISABLE_ASM
    ZSTD_FORCE_DECOMPRESS_SEQUENCES_SHORT
    ZSTD_PAGED_HISTORY
    XXH_NAMESPACE=ZSTD_
)
target_compile_options(pipensx_native_sysmodule PRIVATE
    -Wall
    -Wextra
    -ffunction-sections
    -fdata-sections
)
target_link_options(pipensx_native_sysmodule PRIVATE
    -Wl,--wrap=mbedtls_gcm_setkey
    -Wl,--wrap=mbedtls_gcm_crypt_and_tag
    -Wl,--wrap=mbedtls_gcm_free
)
target_link_libraries(pipensx_native_sysmodule PRIVATE
    mbedtls
    mbedx509
    mbedcrypto
    z
)

# H8 client: a throwaway NRO launched from hbmenu while the probe runs.
program_target(pipensx_probe_client "tools/probe_client.c")
set_target_properties(pipensx_probe_client PROPERTIES
    C_STANDARD 11
)
target_compile_definitions(pipensx_probe_client PRIVATE __SWITCH__)
target_compile_options(pipensx_probe_client PRIVATE -Wall -Wextra)

set(APP_SOURCES
    ${CORE_SOURCES}
    src/platform/switch_crashlog.c
    src/platform/switch_backlight.cpp
    src/platform/switch_performance.cpp
    ${APP_SERVICE_SOURCES}
    src/install/install_backend_switch.cpp
    vendor/autorun-forwarder/builder.c
    src/main_switch.cpp
    ${UI_SOURCES}
    vendor/qrcodegen/qrcodegen.cpp
    vendor/libnx-ext/libnx-ipcext/source/es.c
    vendor/libnx-ext/libnx-ipcext/source/ns-ext.c
    src/platform/switch_runtime.c
)

program_target(pipensx "${APP_SOURCES}")
set_target_properties(pipensx PROPERTIES
    C_STANDARD 11
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
)
target_include_directories(pipensx PRIVATE
    src
    src/core
    src/platform
    vendor
    vendor/borealis/library/include
    vendor/zstd/lib
    vendor/libutp
    vendor/libnx-ext/libnx-ext/include
    vendor/libnx-ext/libnx-ipcext/include
)
target_compile_definitions(pipensx PRIVATE
    __SWITCH__
    USE_MBEDTLS
    PIPENSX_VERSION="${PIPENSX_VERSION}"
)
if (PIPENSX_ENABLE_TEST_API)
    target_compile_definitions(pipensx PRIVATE PIPENSX_ENABLE_TEST_API)
endif ()
target_compile_options(pipensx PRIVATE
    -Wall
    -Wextra
    -Wno-unused-parameter
    -ffunction-sections
    -fdata-sections
)
target_link_libraries(pipensx PRIVATE
    borealis
    archive
    bz2
    lzma
    lz4
    expat
    pipensx_zstd
    pipensx_lzma
    pipensx_utp
    curl
    mbedtls
    mbedx509
    mbedcrypto
    z
    miniupnpc
)

# Probe packaging: ELF -> NSO -> exefs.nsp next to an NPDM, laid out the way
# Atmosphere expects under /atmosphere/contents/<title id>/.
#
# No flags/boot2.flag on purpose: the probe is launched at runtime (ovl-sysmodules
# or pm:shell), so a hung probe can never keep the console from booting. See
# src/probe/README.md.
find_program(NX_ELF2NSO_EXE NAMES elf2nso
    HINTS "$ENV{DEVKITPRO}/tools/bin" "/opt/devkitpro/tools/bin")
find_program(NX_NPDMTOOL_EXE NAMES npdmtool
    HINTS "$ENV{DEVKITPRO}/tools/bin" "/opt/devkitpro/tools/bin")
find_program(NX_BUILD_PFS0_EXE NAMES build_pfs0
    HINTS "$ENV{DEVKITPRO}/tools/bin" "/opt/devkitpro/tools/bin")

set(PROBE_TITLE_ID 00FF0000504E5358)
set(PROBE_EXEFS_DIR ${CMAKE_BINARY_DIR}/probe-exefs)
set(PROBE_OUT_DIR
    ${CMAKE_BINARY_DIR}/probe/atmosphere/contents/${PROBE_TITLE_ID})

add_custom_target(pipensx_probe_nsp ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory "${PROBE_EXEFS_DIR}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${PROBE_OUT_DIR}"
    COMMAND ${NX_ELF2NSO_EXE} pipensx_probe.elf "${PROBE_EXEFS_DIR}/main"
    COMMAND ${NX_NPDMTOOL_EXE}
        "${CMAKE_CURRENT_SOURCE_DIR}/src/probe/probe.json"
        "${PROBE_EXEFS_DIR}/main.npdm"
    COMMAND ${NX_BUILD_PFS0_EXE} "${PROBE_EXEFS_DIR}" "${PROBE_OUT_DIR}/exefs.nsp"
    COMMAND ${CMAKE_COMMAND} -E copy
        "${CMAKE_CURRENT_SOURCE_DIR}/src/probe/toolbox.json"
        "${PROBE_OUT_DIR}/toolbox.json"
    DEPENDS pipensx_probe "${CMAKE_CURRENT_SOURCE_DIR}/src/probe/probe.json"
    BYPRODUCTS "${PROBE_OUT_DIR}/exefs.nsp" "${PROBE_EXEFS_DIR}/main"
        "${PROBE_EXEFS_DIR}/main.npdm"
    VERBATIM
)

add_custom_target(pipensx_probe_client_nro ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/probe/switch"
    COMMAND ${NX_NACPTOOL_EXE}
        --create "pipensx-probe-client" "${APP_AUTHOR}" "${PROJECT_VERSION}"
        pipensx_probe_client.nacp
    COMMAND ${NX_ELF2NRO_EXE}
        pipensx_probe_client.elf
        "${CMAKE_BINARY_DIR}/probe/switch/pipensx-probe-client.nro"
        --icon=${APP_ICON}
        --nacp=pipensx_probe_client.nacp
    DEPENDS pipensx_probe_client
    BYPRODUCTS "${CMAKE_BINARY_DIR}/probe/switch/pipensx-probe-client.nro"
        pipensx_probe_client.nacp
    VERBATIM
)

# Daemon packaging, same layout as the probe's. Deliberately not an ALL target:
# `make switch` builds the app, `make daemon` builds this. No flags/boot2.flag
# either - until the daemon has survived everything else, a hang has to be
# curable by switching it off in ovlSysmodules.
set(DAEMON_TITLE_ID 00FF0000504E5344)
set(DAEMON_EXEFS_DIR ${CMAKE_BINARY_DIR}/daemon-exefs)
set(DAEMON_OUT_DIR
    ${CMAKE_BINARY_DIR}/daemon/atmosphere/contents/${DAEMON_TITLE_ID})

add_custom_target(pipensx_daemon_nsp
    COMMAND ${CMAKE_COMMAND} -E make_directory "${DAEMON_EXEFS_DIR}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${DAEMON_OUT_DIR}"
    COMMAND ${NX_ELF2NSO_EXE} pipensx_daemon.elf "${DAEMON_EXEFS_DIR}/main"
    COMMAND ${NX_NPDMTOOL_EXE}
        "${CMAKE_CURRENT_SOURCE_DIR}/src/daemon/daemon.json"
        "${DAEMON_EXEFS_DIR}/main.npdm"
    COMMAND ${NX_BUILD_PFS0_EXE} "${DAEMON_EXEFS_DIR}" "${DAEMON_OUT_DIR}/exefs.nsp"
    COMMAND ${CMAKE_COMMAND} -E copy
        "${CMAKE_CURRENT_SOURCE_DIR}/src/daemon/toolbox.json"
        "${DAEMON_OUT_DIR}/toolbox.json"
    DEPENDS pipensx_daemon "${CMAKE_CURRENT_SOURCE_DIR}/src/daemon/daemon.json"
    BYPRODUCTS "${DAEMON_OUT_DIR}/exefs.nsp" "${DAEMON_EXEFS_DIR}/main"
        "${DAEMON_EXEFS_DIR}/main.npdm"
    VERBATIM
)

file(MAKE_DIRECTORY ${ROMFS_DIR})
# The helper is chain-loaded by hbloader via envSetNextLoad. hbloader (notably
# in application-override mode, which pipensx forces) can reject an NRO that
# lacks a NACP/asset section and abort with a User Break while loading it, so
# the helper is built as a complete homebrew NRO with a NACP and icon, exactly
# like the main app.
add_custom_target(sync_update_helper ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory "${ROMFS_DIR}"
    COMMAND ${NX_NACPTOOL_EXE}
        --create "pipensx-updater" "${APP_AUTHOR}" "${PROJECT_VERSION}"
        pipensx_updater.nacp
    COMMAND ${NX_ELF2NRO_EXE}
        pipensx_updater.elf "${ROMFS_DIR}/pipensx-updater.nro"
        --icon=${APP_ICON}
        --nacp=pipensx_updater.nacp
    DEPENDS pipensx_updater
    BYPRODUCTS "${ROMFS_DIR}/pipensx-updater.nro" pipensx_updater.nacp
    VERBATIM
)
add_custom_target(sync_autorun_forwarder ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory "${ROMFS_DIR}"
    COMMAND ${NX_ELF2NSO_EXE} $<TARGET_FILE:autorun_forwarder> "${ROMFS_DIR}/autorun-loader.nso"
    COMMAND ${NX_NPDMTOOL_EXE}
        "${CMAKE_CURRENT_SOURCE_DIR}/vendor/autorun-forwarder/hbl/hbl.json"
        "${ROMFS_DIR}/autorun-loader.npdm"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${APP_ICON}" "${ROMFS_DIR}/autorun-icon.jpg"
    DEPENDS autorun_forwarder vendor/autorun-forwarder/hbl/hbl.json
    BYPRODUCTS "${ROMFS_DIR}/autorun-loader.nso" "${ROMFS_DIR}/autorun-loader.npdm"
        "${ROMFS_DIR}/autorun-icon.jpg"
    VERBATIM
)

set(ESHOP_LOADER_1042_DIR ${CMAKE_BINARY_DIR}/eshop-loader-1042)
set(ESHOP_LOADER_100B_DIR ${CMAKE_BINARY_DIR}/eshop-loader-100b)
add_custom_target(sync_eshop_loader ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory "${ESHOP_LOADER_1042_DIR}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${ESHOP_LOADER_100B_DIR}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${ROMFS_DIR}/eshop-override"
    COMMAND ${NX_ELF2NSO_EXE} $<TARGET_FILE:pipensx_eshop_loader> "${ESHOP_LOADER_1042_DIR}/main"
    COMMAND ${NX_NPDMTOOL_EXE}
        "${CMAKE_CURRENT_SOURCE_DIR}/src/eshop_loader/eshop_1042.json"
        "${ESHOP_LOADER_1042_DIR}/main.npdm"
    COMMAND ${NX_BUILD_PFS0_EXE} "${ESHOP_LOADER_1042_DIR}"
        "${ROMFS_DIR}/eshop-override/exefs-1042.nsp"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${ESHOP_LOADER_1042_DIR}/main" "${ESHOP_LOADER_100B_DIR}/main"
    COMMAND ${NX_NPDMTOOL_EXE}
        "${CMAKE_CURRENT_SOURCE_DIR}/src/eshop_loader/eshop_100b.json"
        "${ESHOP_LOADER_100B_DIR}/main.npdm"
    COMMAND ${NX_BUILD_PFS0_EXE} "${ESHOP_LOADER_100B_DIR}"
        "${ROMFS_DIR}/eshop-override/exefs-100b.nsp"
    DEPENDS
        pipensx_eshop_loader
        "${CMAKE_CURRENT_SOURCE_DIR}/src/eshop_loader/eshop_1042.json"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/eshop_loader/eshop_100b.json"
    BYPRODUCTS
        "${ROMFS_DIR}/eshop-override/exefs-1042.nsp"
        "${ROMFS_DIR}/eshop-override/exefs-100b.nsp"
        "${ESHOP_LOADER_1042_DIR}/main"
        "${ESHOP_LOADER_1042_DIR}/main.npdm"
        "${ESHOP_LOADER_100B_DIR}/main"
        "${ESHOP_LOADER_100B_DIR}/main.npdm"
    VERBATIM
)

set(NATIVE_SYSMODULE_TITLE_ID 4200000000004155)
set(NATIVE_SYSMODULE_EXEFS_DIR ${CMAKE_BINARY_DIR}/native-sysmodule-exefs)
add_custom_target(sync_native_sysmodule ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory "${NATIVE_SYSMODULE_EXEFS_DIR}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${ROMFS_DIR}/native-install"
    COMMAND ${NX_ELF2NSO_EXE} pipensx_native_sysmodule.elf "${NATIVE_SYSMODULE_EXEFS_DIR}/main"
    COMMAND ${NX_NPDMTOOL_EXE}
        "${CMAKE_CURRENT_SOURCE_DIR}/src/native_sysmodule/sysmodule.json"
        "${NATIVE_SYSMODULE_EXEFS_DIR}/main.npdm"
    COMMAND ${NX_BUILD_PFS0_EXE} "${NATIVE_SYSMODULE_EXEFS_DIR}"
        "${ROMFS_DIR}/native-install/exefs.nsp"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/src/native_sysmodule/toolbox.json"
        "${ROMFS_DIR}/native-install/toolbox.json"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/resources/native-install"
        "${ROMFS_DIR}/native-install"
    DEPENDS
        pipensx_native_sysmodule
        "${CMAKE_CURRENT_SOURCE_DIR}/src/native_sysmodule/sysmodule.json"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/native_sysmodule/toolbox.json"
    BYPRODUCTS
        "${ROMFS_DIR}/native-install/exefs.nsp"
        "${ROMFS_DIR}/native-install/toolbox.json"
        "${NATIVE_SYSMODULE_EXEFS_DIR}/main"
        "${NATIVE_SYSMODULE_EXEFS_DIR}/main.npdm"
    VERBATIM
)

file(COPY
    ${CMAKE_CURRENT_SOURCE_DIR}/vendor/borealis/resources/img/sys
    DESTINATION ${ROMFS_DIR}/img
)
file(COPY
    ${CMAKE_CURRENT_SOURCE_DIR}/vendor/borealis/resources/material
    DESTINATION ${ROMFS_DIR}
)
file(COPY
    ${CMAKE_CURRENT_SOURCE_DIR}/vendor/borealis/resources/i18n/en-US
    DESTINATION ${ROMFS_DIR}/i18n
)
# pipensx's own strings, plus a ru/hints.json overriding the borealis button
# hints (the vendored ru locale nests them under the wrong JSON pointer for
# this fork). A target rather than file(COPY) so editing a translation is
# picked up by a plain rebuild instead of needing a fresh configure.
add_custom_target(sync_i18n ALL
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/resources/i18n" "${ROMFS_DIR}/i18n"
    VERBATIM
)
# Web companion SPA, served from romfs:/web by src/app/web_server.cpp.
add_custom_target(sync_web ALL
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/resources/web" "${ROMFS_DIR}/web"
    VERBATIM
)
# Onboarding 2.0 showcase screenshots, loaded from romfs:/onboarding/.
add_custom_target(sync_onboarding ALL
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/resources/onboarding" "${ROMFS_DIR}/onboarding"
    VERBATIM
)
file(COPY
    ${CMAKE_CURRENT_SOURCE_DIR}/resources/icon.png
    DESTINATION ${ROMFS_DIR}
)
# TorBox (and other GTS/Cloudflare) HTTPS: switch-curl/libnx imports these
# roots via CURLOPT_CAINFO. See src/app/curl_https.hpp curlApplyTrustedSsl.
file(COPY
    ${CMAKE_CURRENT_SOURCE_DIR}/resources/ssl
    DESTINATION ${ROMFS_DIR}
)
# When PIPENSX_BUNDLE_CATALOG is enabled, ship both the pipensx-catalog
# snapshot and the metadata index snapshots for offline first launch.
# By default (OFF), the application starts with an empty catalog and
# downloads the latest release catalog and metadata on first start.
file(REMOVE_RECURSE ${ROMFS_DIR}/catalog)
set(PIPENSX_NRO_DEPENDS pipensx)
list(APPEND PIPENSX_NRO_DEPENDS sync_update_helper)
list(APPEND PIPENSX_NRO_DEPENDS sync_autorun_forwarder)
list(APPEND PIPENSX_NRO_DEPENDS sync_eshop_loader)
list(APPEND PIPENSX_NRO_DEPENDS sync_native_sysmodule)
list(APPEND PIPENSX_NRO_DEPENDS sync_i18n)
list(APPEND PIPENSX_NRO_DEPENDS sync_web)
list(APPEND PIPENSX_NRO_DEPENDS sync_onboarding)

if (PIPENSX_BUNDLE_CATALOG)
    get_filename_component(PIPENSX_CATALOG_SNAPSHOT_ABS
        "${PIPENSX_CATALOG_SNAPSHOT}" ABSOLUTE)
    if (NOT EXISTS "${PIPENSX_CATALOG_SNAPSHOT_ABS}")
        message(FATAL_ERROR
            "PIPENSX_CATALOG_SNAPSHOT does not exist: ${PIPENSX_CATALOG_SNAPSHOT_ABS}")
    endif ()
    # The two JSON snapshots are ~19 MB — over 80% of the NRO uncompressed — and
    # JSON compresses ~5x, so they ship as zstd frames that the load path
    # decompresses (src/app/snapshot_zstd.cpp). Host zstd is required for the
    # Switch build; scripts/build_switch.sh checks for it too.
    find_program(ZSTD_EXE zstd)
    if (NOT ZSTD_EXE)
        message(FATAL_ERROR
            "zstd not found on the host — required to compress the bundled "
            "catalog snapshots into romfs")
    endif ()
    add_custom_command(
        OUTPUT "${ROMFS_DIR}/catalog/switch_games.json.zst"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${ROMFS_DIR}/catalog"
        COMMAND ${CMAKE_COMMAND} -E rm -f "${ROMFS_DIR}/catalog/switch_games.json"
        COMMAND ${ZSTD_EXE} -15 -q -f
            -o "${ROMFS_DIR}/catalog/switch_games.json.zst"
            "${PIPENSX_CATALOG_SNAPSHOT_ABS}"
        DEPENDS "${PIPENSX_CATALOG_SNAPSHOT_ABS}"
        VERBATIM
    )
    add_custom_target(sync_catalog_snapshot ALL
        DEPENDS "${ROMFS_DIR}/catalog/switch_games.json.zst"
    )
    list(APPEND PIPENSX_NRO_DEPENDS sync_catalog_snapshot)
    file(GLOB PIPENSX_DESCRIPTION_PACKS CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/resources/catalog/descriptions/*.pdx")
    if (PIPENSX_DESCRIPTION_PACKS)
        add_custom_target(sync_catalog_descriptions ALL
            COMMAND ${CMAKE_COMMAND} -E make_directory "${ROMFS_DIR}/catalog/descriptions"
            COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${CMAKE_SOURCE_DIR}/resources/catalog/descriptions"
                "${ROMFS_DIR}/catalog/descriptions"
            DEPENDS ${PIPENSX_DESCRIPTION_PACKS}
            VERBATIM)
        list(APPEND PIPENSX_NRO_DEPENDS sync_catalog_descriptions)
    endif ()
    if (PIPENSX_METADATA_INDEX)
        get_filename_component(PIPENSX_METADATA_INDEX_ABS
            "${PIPENSX_METADATA_INDEX}" ABSOLUTE)
        if (NOT EXISTS "${PIPENSX_METADATA_INDEX_ABS}")
            message(FATAL_ERROR
                "PIPENSX_METADATA_INDEX does not exist: ${PIPENSX_METADATA_INDEX_ABS}")
        endif ()
        add_custom_command(
            OUTPUT "${ROMFS_DIR}/catalog/game_metadata_index.json.zst"
            COMMAND ${CMAKE_COMMAND} -E make_directory "${ROMFS_DIR}/catalog"
            COMMAND ${CMAKE_COMMAND} -E rm -f
                "${ROMFS_DIR}/catalog/game_metadata_index.json"
            COMMAND ${ZSTD_EXE} -15 -q -f
                -o "${ROMFS_DIR}/catalog/game_metadata_index.json.zst"
                "${PIPENSX_METADATA_INDEX_ABS}"
            DEPENDS "${PIPENSX_METADATA_INDEX_ABS}"
            VERBATIM
        )
        add_custom_target(sync_metadata_index ALL
            DEPENDS "${ROMFS_DIR}/catalog/game_metadata_index.json.zst"
        )
        list(APPEND PIPENSX_NRO_DEPENDS sync_metadata_index)
    endif ()
endif ()
gen_dksh(${ROMFS_DIR}/shaders)

add_custom_target(pipensx.nro ALL
    DEPENDS ${PIPENSX_NRO_DEPENDS}
    COMMAND ${NX_NACPTOOL_EXE}
        --create "${APP_TITLE}" "${APP_AUTHOR}" "${PROJECT_VERSION}"
        pipensx.nacp
    COMMAND ${NX_ELF2NRO_EXE}
        pipensx.elf pipensx.nro
        --icon=${APP_ICON}
        --nacp=pipensx.nacp
        --romfsdir=${ROMFS_DIR}
    BYPRODUCTS pipensx.nacp pipensx.nro
    VERBATIM
)
