#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-${ROOT}/build-switch}"
CMAKE_BIN="${CMAKE_BIN:-cmake}"
PIPENSX_METADATA_INDEX="${PIPENSX_METADATA_INDEX:-${ROOT}/resources/catalog/game_metadata_index.json}"
PIPENSX_VERSION="$(python3 "${ROOT}/scripts/version.py")"
PIPENSX_BUNDLE_CATALOG="${PIPENSX_BUNDLE_CATALOG:-OFF}"

if [[ -z "${DEVKITPRO:-}" ]]; then
    echo "DEVKITPRO is not set." >&2
    exit 1
fi

REQUIRED_TOOLS=("${CMAKE_BIN}" "${DEVKITPRO}/tools/bin/uam" \
    "${DEVKITPRO}/tools/bin/nacptool" "${DEVKITPRO}/tools/bin/elf2nro")
if [[ "${PIPENSX_BUNDLE_CATALOG}" == "ON" || "${PIPENSX_BUNDLE_CATALOG}" == "1" || "${PIPENSX_BUNDLE_CATALOG}" == "TRUE" ]]; then
    REQUIRED_TOOLS+=(zstd)
fi

for tool in "${REQUIRED_TOOLS[@]}"; do
    if [[ "${tool}" == */* ]]; then
        [[ -x "${tool}" ]] || { echo "Missing tool: ${tool}" >&2; exit 1; }
    else
        command -v "${tool}" >/dev/null ||
            { echo "Missing tool: ${tool}" >&2; exit 1; }
    fi
done

for library in curl mbedtls mbedx509 mbedcrypto z miniupnpc archive bz2 lzma lz4 expat; do
    [[ -f "${DEVKITPRO}/portlibs/switch/lib/lib${library}.a" ]] ||
        { echo "Missing Switch library: lib${library}.a" >&2; exit 1; }
done
[[ -f "${DEVKITPRO}/libnx/lib/libdeko3d.a" ]] ||
    { echo "Missing deko3d from libnx." >&2; exit 1; }
[[ -f "${ROOT}/vendor/glm/glm/vec2.hpp" ]] ||
    { echo "Missing GLM submodule. Run: git submodule update --init --recursive" >&2; exit 1; }
[[ -f "${ROOT}/vendor/borealis/library/CMakeLists.txt" ]] ||
    { echo "Missing Borealis submodule. Run: git submodule update --init --recursive" >&2; exit 1; }

PIPENSX_ENABLE_LTO="${PIPENSX_ENABLE_LTO:-ON}"
PIPENSX_ENABLE_TEST_API="${PIPENSX_ENABLE_TEST_API:-OFF}"

"${CMAKE_BIN}" -S "${ROOT}" -B "${BUILD_DIR}" \
    -DPLATFORM_SWITCH=ON \
    -DUSE_DEKO3D=ON \
    "-DPIPENSX_VERSION=${PIPENSX_VERSION}" \
    "-DPIPENSX_METADATA_INDEX=${PIPENSX_METADATA_INDEX}" \
    "-DPIPENSX_BUNDLE_CATALOG=${PIPENSX_BUNDLE_CATALOG}" \
    "-DPIPENSX_ENABLE_LTO=${PIPENSX_ENABLE_LTO}" \
    "-DPIPENSX_ENABLE_TEST_API=${PIPENSX_ENABLE_TEST_API}" \
    -DCMAKE_BUILD_TYPE=Release

JOBS="${BUILD_JOBS:-${CMAKE_BUILD_PARALLEL_LEVEL:-$(nproc)}}"
if [[ "${JOBS}" == "0" ]]; then
    JOBS="$(nproc)"
fi
"${CMAKE_BIN}" --build "${BUILD_DIR}" --target pipensx.nro -j "${JOBS}"

echo "Built: ${BUILD_DIR}/pipensx.nro"
