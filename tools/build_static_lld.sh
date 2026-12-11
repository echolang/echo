#!/usr/bin/env bash
#
# build static liblldELF.a + liblldCommon.a into <prefix>, for an echoc
# configured with -DECO_LLD=ON -DECO_LLD_DIR=<prefix>.
#
#   tools/build_static_lld.sh <prefix> <LLVM_DIR>
#
# echoc links LLVM statically, so lld has to be static too: a packaged
# liblldELF.dylib loads libLLVM.dylib, and two LLVMs in one process abort
# on the first command-line option they both register. the lld version is
# exactly the LLVM version LLVM_DIR names (lld is built against LLVM's
# C++ API). tools/lld/patches is applied first.

set -euo pipefail

if [ $# -ne 2 ]; then
    echo "usage: $0 <prefix> <LLVM_DIR>" >&2
    exit 2
fi

prefix="$1"
llvm_dir="$2"
here="$(cd "$(dirname "$0")" && pwd)"

if [ ! -f "${llvm_dir}/LLVMConfigVersion.cmake" ]; then
    echo "build_static_lld: ${llvm_dir} holds no LLVMConfigVersion.cmake" >&2
    exit 2
fi

version="$(sed -n 's/^set(PACKAGE_VERSION "\([0-9.]*\)")$/\1/p' "${llvm_dir}/LLVMConfigVersion.cmake")"

if [ -z "${version}" ]; then
    echo "build_static_lld: cannot read the LLVM version from ${llvm_dir}/LLVMConfigVersion.cmake" >&2
    exit 2
fi

mkdir -p "${prefix}"
prefix="$(cd "${prefix}" && pwd)"

if [ -f "${prefix}/lib/liblldELF.a" ] && [ "$(cat "${prefix}/lld-version" 2>/dev/null)" = "${version}" ]; then
    echo "build_static_lld: already have a static lld ${version} under ${prefix}"
    exit 0
fi

# lld, and the two trees its standalone build reads beside it
case "${version}" in
    20.1.4)
        LLD_SHA="8aef45513ca779fd83de1bc6dee0ee6c434f3e72f574a4628a5a507b288a635f"
        CMAKE_SHA="d6fe52e4fd709590284127cfef143f67ff1b917865f1b4731f6600c330bf9c27"
        UNWIND_SHA="6be6213cdb628af13b29c6c45a1eb8f2181fa1590cffce6e7f7ba7508cfccede"
        ;;
    20.1.8)
        LLD_SHA="8281462d62cae67dfe5fdbb4da0d82bc62e0a86d4d4f758b0b601d44f09fd987"
        CMAKE_SHA="3319203cfd1172bbac50f06fa68e318af84dcb5d65353310c0586354069d6634"
        UNWIND_SHA="0bced9d701e300f8fe6599523367e214c1f928ac559afceece58f47018e9c4a7"
        ;;
    *)
        echo "build_static_lld: no pinned hashes for LLVM ${version}; add them to this script" >&2
        exit 2
        ;;
esac

base="https://github.com/llvm/llvm-project/releases/download/llvmorg-${version}"
jobs="$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"
src="$(mktemp -d)"
trap 'rm -rf "${src}"' EXIT

file_sha256() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{ print $1 }'
    else
        shasum -a 256 "$1" | awk '{ print $1 }'
    fi
}

fetch() {
    local name="$1"
    local expect="$2"
    local dest="${src}/${name}.tar.xz"

    curl -fsSL "${base}/${name}-${version}.src.tar.xz" -o "${dest}"
    local got
    got="$(file_sha256 "${dest}")"

    if [ "${got}" != "${expect}" ]; then
        echo "build_static_lld: hash mismatch for ${name}-${version}" >&2
        echo "  expected ${expect}" >&2
        echo "  got      ${got}" >&2
        exit 1
    fi

    mkdir -p "${src}/${name}"
    tar -xJf "${dest}" -C "${src}/${name}" --strip-components=1
}

fetch lld "${LLD_SHA}"
fetch cmake "${CMAKE_SHA}"
fetch libunwind "${UNWIND_SHA}"

for p in "${here}"/lld/patches/*.patch; do
    patch -p1 -d "${src}/lld" < "${p}"
done

generator="Unix Makefiles"

if command -v ninja >/dev/null 2>&1; then
    generator="Ninja"
fi

cmake -S "${src}/lld" -B "${src}/build" -G "${generator}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER="${CC:-cc}" \
    -DCMAKE_CXX_COMPILER="${CXX:-c++}" \
    -DLLVM_DIR="${llvm_dir}" \
    -DLLVM_INCLUDE_TESTS=OFF \
    -DLLD_BUILD_TOOLS=OFF \
    -DBUILD_SHARED_LIBS=OFF \
    -DLLVM_LINK_LLVM_DYLIB=OFF
cmake --build "${src}/build" --target lldELF lldCommon -j"${jobs}"

mkdir -p "${prefix}/lib" "${prefix}/include"
cp "${src}/build/lib/liblldELF.a" "${src}/build/lib/liblldCommon.a" "${prefix}/lib/"
cp -R "${src}/lld/include/lld" "${prefix}/include/"
cp -R "${src}/build/include/lld" "${prefix}/include/"
printf '%s\n' "${version}" > "${prefix}/lld-version"

echo "build_static_lld: lld ${version} in ${prefix}"
