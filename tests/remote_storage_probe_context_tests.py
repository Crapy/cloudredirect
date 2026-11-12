#!/usr/bin/env python3
"""Manual probe regression: reject a wrong app before requesting storage.

Run on Linux with a C++ compiler and the built standalone helper:
  python3 tests/remote_storage_probe_context_tests.py build-probe/remote-storage-probe
No Steam binary, account, or network is used.
"""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

supplied_probe = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else None
compiler = os.environ.get('CXX', 'g++')
name = 'cloudredirect-probe-' + 'a' * 32 + '.bin'
with tempfile.TemporaryDirectory(prefix='cloudredirect-probe-test-') as directory:
    root = Path(directory)
    probe = supplied_probe or root / 'remote-storage-probe'
    if supplied_probe is None:
        subprocess.run([compiler, '-std=c++17',
                        str(Path(__file__).resolve().parents[1] / 'tools/remote-storage-probe.cpp'),
                        '-ldl', '-pthread', '-o', str(probe)], check=True)
    source = root / 'fake_api.cpp'
    library = root / 'fake_api.so'
    source.write_text(r'''
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <unistd.h>
static uint32_t app(void*) { return std::strtoul(std::getenv("PROBE_FAKE_APP"), nullptr, 10); }
static void* methods[10];
static void** object = methods;
extern "C" bool SteamAPI_Init() { methods[9] = reinterpret_cast<void*>(&app); return true; }
extern "C" void SteamAPI_Shutdown() {}
extern "C" int SteamAPI_GetHSteamUser() { return 1; }
extern "C" void* SteamInternal_FindOrCreateUserInterface(int, const char* version) {
    if (!std::strcmp(version, "SteamUtils010")) return &object;
    _exit(90); // Requesting any storage interface is a test failure.
}
''')
    for modern in [False, True]:
        if modern:
            source.write_text(source.read_text().replace(
                'bool SteamAPI_Init() { methods[9] = reinterpret_cast<void*>(&app); return true; }',
                'int SteamAPI_InitFlat(char*) { methods[9] = reinterpret_cast<void*>(&app); return 0; }'))
        subprocess.run([compiler, '-shared', '-fPIC', str(source), '-o', str(library)], check=True)
        for effective, operation, expected in [('480', 'write', 1), ('480', 'delete', 1),
                                               ('2321470', 'check', 0)]:
            result = subprocess.run([str(probe), str(library), '2321470', operation, name],
                                    env=dict(os.environ, PROBE_FAKE_APP=effective),
                                    text=True, capture_output=True)
            assert result.returncode == expected, (result.returncode, result.stdout, result.stderr)
            assert 'effective_app=' + effective in result.stdout
    rejected = subprocess.run([str(probe), str(library), '2321470', 'write', 'actualsave.dat'],
                              text=True, capture_output=True)
    assert rejected.returncode == 2
print('Probe app-context and filename guards passed.')
