#!/usr/bin/env bash
set -euo pipefail
project_root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
cd -- "$project_root"
package="$project_root/dist/cloudredirect-linux-x86_64"
mkdir -p "$package/licenses" "$package/docs"
for binary in cloud_redirect.so cloud_redirect_cli; do
    readelf -h "build-linux64/$binary" | grep -q 'Class:.*ELF64'
    readelf -h "build-linux64/$binary" | grep -q 'Machine:.*Advanced Micro Devices X86-64'
    highest_glibc=$(readelf --version-info "build-linux64/$binary" | \
        grep -o 'GLIBC_[0-9.]*' | sort -Vu | tail -1)
    if [[ $(printf '%s\n%s\n' GLIBC_2.31 "$highest_glibc" | sort -V | tail -1) != GLIBC_2.31 ]]; then
        echo "$binary requires $highest_glibc; the supported maximum is GLIBC_2.31" >&2
        exit 1
    fi
    install -m755 "build-linux64/$binary" "$package/$binary"
done
install -m755 tools/install-linux64.sh "$package/install-linux64.sh"
install -m644 LICENSE README.md THIRD_PARTY_NOTICES.md "$package/"
install -m644 docs/linux64-bindings.md docs/deck-verification.md "$package/docs/"
cp third_party/frida/* "$package/licenses/"
cp third_party/gcc/* "$package/licenses/"
cp deps/install64/licenses/* "$package/licenses/"
(
    cd "$package"
    sha256sum cloud_redirect.so cloud_redirect_cli install-linux64.sh > SHA256SUMS
)
epoch=${SOURCE_DATE_EPOCH:-$(git log -1 --format=%ct 2>/dev/null || printf '0')}
tar --sort=name --mtime="@$epoch" --owner=0 --group=0 --numeric-owner \
    -C dist -cf - cloudredirect-linux-x86_64 | gzip -n > dist/cloudredirect-linux-x86_64.tar.gz
sha256sum dist/cloudredirect-linux-x86_64.tar.gz
