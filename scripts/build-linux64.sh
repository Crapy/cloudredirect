#!/usr/bin/env bash
# Build using Valve's glibc 2.31 SDK, rather than the host distribution's ABI.
set -euo pipefail
project_root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
sdk='registry.gitlab.steamos.cloud/steamrt/sniper/sdk@sha256:bb30053d3cd19d35c76ae69b2790dbaa1430448006f8240cb6d7e723f2d1940e'
command -v docker >/dev/null || { echo 'Docker with Linux containers is required.' >&2; exit 1; }
exec docker run --rm --platform linux/amd64 \
    --mount "type=bind,src=$project_root,dst=/work" --workdir /work \
    --env "CR_BUILD_JOBS=${CR_BUILD_JOBS:-4}" \
    "$sdk" bash scripts/build-linux64-container.sh "$@"
