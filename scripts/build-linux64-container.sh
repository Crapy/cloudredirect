#!/usr/bin/env bash
set -euo pipefail
project_root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
cd -- "$project_root"
cache="$project_root/deps"
prefix="$cache/install64"
jobs=${CR_BUILD_JOBS:-4}
mkdir -p "$cache" "$prefix"
mkdir -p build-linux64

fetch() {
    local name=$1 sha=$2 url=$3
    if [[ ! -f "$cache/$name" ]]; then
        curl --fail --location --retry 3 --output "$cache/$name.part" "$url"
        mv -- "$cache/$name.part" "$cache/$name"
    fi
    printf '%s  %s\n' "$sha" "$cache/$name" | sha256sum --check --status
}

fetch frida-gum-devkit-17.26.2-linux-x86_64.tar.xz \
    2727debdda52502dea1de1f80ebf17d2747cd39a580be7b69c404ca9aa1d1ffd \
    https://github.com/frida/frida/releases/download/17.26.2/frida-gum-devkit-17.26.2-linux-x86_64.tar.xz
fetch curl-8.23.0.tar.xz \
    8dadd7d2536a314f982ad05a651b713f426bf7d02cc2c76cffb9796f2218e6c5 \
    https://github.com/curl/curl/releases/download/curl-8_23_0/curl-8.23.0.tar.xz
fetch openssl-3.5.9.tar.gz \
    603f5602e2eef00d77fbd429d34dcd5822bb301757a1bc9cdb24c670f1eb859a \
    https://github.com/openssl/openssl/releases/download/openssl-3.5.9/openssl-3.5.9.tar.gz

gum="$cache/frida-gum-17.26.2-linux-x86_64"
mkdir -p "$gum"
tar -xJf "$cache/frida-gum-devkit-17.26.2-linux-x86_64.tar.xz" -C "$gum"

# Build in the container's native filesystem (especially important on WSL/NTFS).
dependency_stamp='openssl-3.5.9-curl-8.23.0-sniper-bb30053d-v1'
if [[ ! -f "$prefix/$dependency_stamp" ]]; then
    dependency_build=$(mktemp -d /tmp/cloudredirect-deps.XXXXXXXX)
    tar -xzf "$cache/openssl-3.5.9.tar.gz" -C "$dependency_build"
    echo 'Building pinned OpenSSL (details: build-linux64/openssl-build.log)'
    (
        cd "$dependency_build/openssl-3.5.9"
        ./Configure linux-x86_64 -fPIC no-shared no-tests no-module no-dso no-legacy \
            --prefix="$prefix" --libdir=lib --openssldir=/etc/ssl
        make -j"$jobs" build_sw
        make install_sw
        mkdir -p "$prefix/licenses"
        cp LICENSE.txt "$prefix/licenses/OpenSSL-LICENSE.txt"
    ) >build-linux64/openssl-build.log 2>&1 || { tail -80 build-linux64/openssl-build.log; exit 1; }
    tar -xJf "$cache/curl-8.23.0.tar.xz" -C "$dependency_build"
    echo 'Building pinned curl (details: build-linux64/curl-build.log)'
    (
        cd "$dependency_build/curl-8.23.0"
        PKG_CONFIG_PATH="$prefix/lib/pkgconfig" CFLAGS='-O2 -fPIC' \
            ./configure --prefix="$prefix" --libdir="$prefix/lib" \
            --disable-shared --enable-static --with-openssl="$prefix" \
            --disable-threaded-resolver --disable-ldap --disable-ldaps \
            --disable-docs --disable-manual --disable-debug \
            --without-zlib --without-brotli --without-zstd --without-libpsl \
            --without-libidn2 --without-libssh2 \
            --without-nghttp2 --without-nghttp3 --without-ngtcp2
        make -j"$jobs"
        make install
        cp COPYING "$prefix/licenses/curl-COPYING.txt"
    ) >build-linux64/curl-build.log 2>&1 || { tail -80 build-linux64/curl-build.log; exit 1; }
    touch "$prefix/$dependency_stamp"
fi

cmake -S . -B build-linux64 -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER=gcc-14 -DCMAKE_CXX_COMPILER=g++-14 \
    -DLINUX_32BIT=OFF -DCR_NATIVE_DEPS_PREFIX="$prefix" -DCR_FRIDA_GUM_ROOT="$gum" "$@"
cmake --build build-linux64 --parallel "$jobs"
ctest --test-dir build-linux64 --output-on-failure
bash scripts/package-linux64.sh
