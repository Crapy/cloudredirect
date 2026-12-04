#!/usr/bin/env python3
"""Check the actual ELF exports and diagnostic route using an isolated HOME."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from contextlib import contextmanager

STEAM_FIXTURE = r'''
import ctypes, json, mmap, os, sys
ctypes.CDLL(None).prctl(15, b"steam", 0, 0, 0)
files = [open(path, "rb") for path in sys.argv[1:]]
maps = [mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) for f in files]
start = open("/proc/self/stat").read().rsplit(")", 1)[1].split()[19]
mapping = next(line.split() for line in open("/proc/self/maps") if sys.argv[1] in line)
major, minor = (int(part, 16) for part in mapping[3].split(":"))
print(json.dumps({"pid": os.getpid(), "start_time": start,
                  "library_identity": f"{major}:{minor}:{mapping[4]}"}), flush=True)
sys.stdin.readline()
'''


def elf_fixture(path):
    data = bytearray(4096)
    data[:7] = b"\x7fELF\x02\x01\x01"
    data[18] = 62
    path.write_bytes(data)


@contextmanager
def steam_fixture(library, steamclient, env):
    process = subprocess.Popen([sys.executable, "-c", STEAM_FIXTURE,
                                str(library), str(steamclient)], env=env,
                               text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE)
    try:
        metadata = json.loads(process.stdout.readline())
        yield metadata
    finally:
        process.communicate("exit\n", timeout=10)


def cli_json(cli, env, *args):
    result = subprocess.run([cli, *args], env=env, text=True,
                            capture_output=True, timeout=60)
    lines = [line for line in result.stdout.splitlines() if line.strip()]
    assert lines, (args, result.returncode, result.stderr)
    return result.returncode, json.loads(lines[-1])


def diagnose(cli, env):
    result = subprocess.run([cli, "--diagnose", "--json"], env=env,
                            text=True, capture_output=True, timeout=20)
    assert result.returncode == 0, result.stderr
    return json.loads(result.stdout)

cli = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory(prefix="cloudredirect-cli-test-") as home:
    env = dict(os.environ, HOME=home, XDG_CONFIG_HOME=home + "/config",
               XDG_DATA_HOME=home + "/data")
    status = diagnose(cli, env)
    assert status["schema_version"] == 1 and status["installed"] is False, status
    assert status["ready"] is False, status
    # Normal commands dlopen the library and dlsym CloudRedirect_CliMain. An
    # unresolved export must not be mistaken for the expected usage error.
    usage = subprocess.run([cli], env=env, text=True, capture_output=True, timeout=20)
    assert usage.returncode == 1, usage
    assert "Usage:" in usage.stderr and "Commands:" in usage.stderr, usage.stderr
    assert "Cannot find" not in usage.stderr and "Cannot load" not in usage.stderr, usage.stderr

    data = Path(env["XDG_DATA_HOME"]) / "CloudRedirect"
    config = Path(env["XDG_CONFIG_HOME"]) / "CloudRedirect"
    data.mkdir(parents=True, exist_ok=True)
    config.mkdir(parents=True, exist_ok=True)
    library = data / "cloud_redirect.so"
    steamclient = Path(home) / "steamclient.so"
    elf_fixture(library)
    elf_fixture(data / "cloud_redirect_cli")
    elf_fixture(steamclient)
    status_file = config / "runtime-status.json"

    def report(metadata):
        record = dict(metadata, state="ready", message="fixture ready",
                      hooks={"cloud": True, "stats": True, "playtime": True},
                      library_version="fixture")
        status_file.write_text(json.dumps(record))
        return record

    with steam_fixture(library, steamclient, env) as metadata:
        record = report(metadata)
        current = diagnose(cli, env)
        assert current["loaded"] and current["ready"], current

        record["library_identity"] = "1:2:9007199254740993"
        status_file.write_text(json.dumps(record))
        stale = diagnose(cli, env)
        assert stale["loaded"] and not stale["ready"], stale

        record = report(metadata)
        record["start_time"] = "stale"
        status_file.write_text(json.dumps(record))
        stale = diagnose(cli, env)
        assert stale["loaded"] and not stale["ready"], stale

        report(metadata)
        replacement = data / "new.so"
        elf_fixture(replacement)
        os.replace(replacement, library)
        replaced = diagnose(cli, env)
        assert replaced["installed"] and not replaced["loaded"] and not replaced["ready"], replaced

    # An unrelated ELF with the same basename must not authenticate readiness,
    # even if its status otherwise has the correct PID, start time and identity.
    other = Path(home) / "other" / "cloud_redirect.so"
    other.parent.mkdir()
    elf_fixture(other)
    with steam_fixture(other, steamclient, env) as metadata:
        report(metadata)
        wrong = diagnose(cli, env)
        assert not wrong["loaded"] and not wrong["ready"], wrong

    # A legitimate mapped hardlink is still the installed inode, even when
    # its basename differs and the deployment entry is a symlink.
    real_library = data / "versioned-payload.so"
    os.link(library, real_library)
    library.unlink()
    library.symlink_to(real_library.name)
    with steam_fixture(real_library, steamclient, env) as metadata:
        report(metadata)
        alias = diagnose(cli, env)
        assert alias["loaded"] and alias["ready"], alias

    # Save snapshots in local-only mode: take one, change the save, restore it.
    cloud_root = str(config) + "/"
    save_dir = config / "storage" / "123" / "456"
    save_dir.mkdir(parents=True)
    save = save_dir / "slot1.sav"
    save.write_bytes(b"first save")
    code, made = cli_json(cli, env, "snapshot-create", "local", "123", "456", cloud_root, "smoke")
    assert code == 0 and made["success"] and made["id"], made
    code, listed = cli_json(cli, env, "snapshot-list", "123", "456", cloud_root)
    assert code == 0 and len(listed["snapshots"]) == 1, listed
    first = listed["snapshots"][0]
    assert first["id"] == made["id"] and first["kind"] == "manual", first
    assert first["label"] == "smoke" and first["file_count"] == 1, first
    assert first["files"][0]["name"] == "slot1.sav" and first["files"][0]["size"] == 10, first
    code, apps = cli_json(cli, env, "snapshot-apps", "123", cloud_root)
    assert code == 0 and [a["app_id"] for a in apps["apps"]] == [456], apps

    save.write_bytes(b"second save, longer")
    code, preview = cli_json(cli, env, "snapshot-restore", "local", "123", "456",
                             made["id"], cloud_root, "--dry-run")
    assert code == 0 and preview["dry_run"] and preview["changed"] == 1, preview
    assert preview["local_only"] and not preview["steam_running"], preview
    assert save.read_bytes() == b"second save, longer"

    with steam_fixture(real_library, steamclient, env):
        code, refused = cli_json(cli, env, "snapshot-restore", "local", "123", "456",
                                 made["id"], cloud_root)
        assert code == 1 and refused["error_code"] == "steam_running", refused
    assert save.read_bytes() == b"second save, longer"

    code, restored = cli_json(cli, env, "snapshot-restore", "local", "123", "456",
                              made["id"], cloud_root)
    assert code == 0 and restored["success"] and restored["new_cn"] == 1, restored
    assert len(restored["pre_restore_ids"]) == 1, restored
    assert save.read_bytes() == b"first save"
    assert (save_dir / "cn.cloudredirect").read_text().strip() == "1"

    code, listed = cli_json(cli, env, "snapshot-list", "123", "456", cloud_root)
    kinds = sorted(s["kind"] for s in listed["snapshots"])
    assert kinds == ["auto", "manual", "pre-restore"], listed
    code, deleted = cli_json(cli, env, "snapshot-delete", "123", "456", made["id"], cloud_root)
    assert code == 0 and deleted["success"], deleted
    code, listed = cli_json(cli, env, "snapshot-list", "123", "456", cloud_root)
    assert len(listed["snapshots"]) == 2, listed
    code, missing = cli_json(cli, env, "snapshot-restore", "local", "123", "456",
                             made["id"], cloud_root)
    assert code == 1 and missing["error_code"] == "snapshot_not_found", missing
print("Linux CLI export, diagnostic and snapshot smoke checks passed")
