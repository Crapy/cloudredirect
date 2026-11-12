#!/usr/bin/env bash
# Install local artifacts only. No downloads, credentials, or Steam restarts.
set -euo pipefail
exec python3 - "$@" <<'PY'
import argparse
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import uuid


def fail(message):
    raise RuntimeError(message)


def elf64(path, shared):
    try:
        with path.open('rb') as stream:
            header = stream.read(64)
    except OSError:
        return False
    if len(header) != 64 or header[:7] != b'\x7fELF\x02\x01\x01':
        return False
    kind, machine, version = struct.unpack_from('<HHI', header, 16)
    return machine == 62 and version == 1 and struct.unpack_from('<H', header, 52)[0] == 64 and kind in ((3,) if shared else (2, 3))


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest() if hasattr(hashlib, 'file_digest') else hashlib.sha256(stream.read()).hexdigest()


def running_steam():
    # Read the host process table; refuse to act if it cannot be inspected.
    proc = Path('/proc')
    if not proc.is_dir():
        fail('The host /proc filesystem is required to verify that Steam is closed.')
    for entry in proc.iterdir():
        if not entry.name.isdigit():
            continue
        try:
            if (entry / 'comm').read_text().strip() == 'steam':
                return True
        except (FileNotFoundError, ProcessLookupError):
            continue
        except PermissionError:
            # Other users may have hidden process data. The current user's
            # Steam process must still be visible on the standard /proc mount.
            if entry.stat().st_uid == os.getuid():
                fail('Cannot inspect one of your processes; Steam shutdown is not verified.')
    return False


def atomic_text(path, value, mode=0o600):
    temporary = path.with_name('.' + path.name + '-' + uuid.uuid4().hex)
    try:
        with temporary.open('w', encoding='utf-8', newline='\n') as stream:
            stream.write(value)
            stream.flush()
            os.fsync(stream.fileno())
        temporary.chmod(mode)
        os.replace(temporary, path)
    finally:
        temporary.unlink(missing_ok=True)


def activate(data, target):
    temporary = data / ('.current-' + uuid.uuid4().hex)
    try:
        temporary.symlink_to(target)
        os.replace(temporary, data / 'current')
    finally:
        temporary.unlink(missing_ok=True)


def patch_headcrab(path):
    """Recognize the inspected Headcrab wrapper; never rewrite an unknown launcher."""
    text = path.read_text()
    if '# CloudRedirect private: preserve inherited loader environment' in text:
        return text
    cr = 'INJECT_CR="LD_PRELOAD=$HOME/.local/share/CloudRedirect/cloud_redirect.so"'
    sls = 'INJECT_SLS="LD_AUDIT=$HOME/.local/share/SLSsteam/library-inject.so:$HOME/.local/share/SLSsteam/SLSsteam.so"'
    if text.count(cr) != 1 or text.count(sls) != 1 or text.count('export $INJECT_CR') != 1 or text.count('export $INJECT_SLS') != 1:
        fail('Unrecognized Headcrab wrapper. Nothing was changed; keep the existing launch configuration and inspect it manually.')
    text = text.replace(cr, cr[:-1] + '${LD_PRELOAD:+:$LD_PRELOAD}"')
    text = text.replace(sls, sls[:-1] + '${LD_AUDIT:+:$LD_AUDIT}"')
    text = text.replace('export $INJECT_CR', 'export "$INJECT_CR"')
    text = text.replace('export $INJECT_SLS', 'export "$INJECT_SLS"')
    launch = 'source $STEAM_CLIENT "$@" &> /dev/null'
    if text.count(launch) == 1:
        text = text.replace(launch, '''local cr_log_dir="${XDG_STATE_HOME:-$HOME/.local/state}/CloudRedirect"
        (umask 077; mkdir -p -- "$cr_log_dir"; touch -- "$cr_log_dir/startup.log") || return 1
        chmod 700 -- "$cr_log_dir"
        chmod 600 -- "$cr_log_dir/startup.log"
        source "$STEAM_CLIENT" "$@" > /dev/null 2>> "$cr_log_dir/startup.log"''')
    lines = text.splitlines(keepends=True)
    lines.insert(1, '# CloudRedirect private: preserve inherited loader environment\n')
    return ''.join(lines)


def rollback(data, backup):
    backup = backup.resolve(strict=True)
    backup.relative_to((data / 'deployment-backups').resolve())
    record_path = backup / 'deployment.json'
    if not record_path.is_file():
        fail('This is not a command-line installer backup (deployment.json is missing).')
    record = json.loads(record_path.read_text())
    previous = record['previous_current']
    if previous:
        candidate = (data / previous).resolve(strict=True)
        candidate.relative_to((data / 'releases').resolve())
    # Validate every referenced backup before changing any installed files.
    for name in record['legacy']:
        if name not in ('cloud_redirect.so', 'cloud_redirect_cli') or not os.path.lexists(backup / name):
            fail('Rollback backup is incomplete.')
    launcher = record.get('launcher')
    if launcher and not (backup / 'steam.sh').is_file():
        fail('Launcher backup is missing.')
    if launcher:
        if str(Path(launcher).resolve()) != launcher:
            fail('Launcher backup path is no longer the original regular file.')
        atomic_text(Path(launcher), (backup / 'steam.sh').read_text(), record['launcher_mode'])
    if previous:
        activate(data, previous)
    else:
        (data / 'current').unlink(missing_ok=True)
    for name in record['created_aliases']:
        if name not in ('cloud_redirect.so', 'cloud_redirect_cli'):
            fail('Unexpected alias in rollback metadata.')
        (data / name).unlink(missing_ok=True)
    for name in record['legacy']:
        source = backup / name
        target = data / name
        target.unlink(missing_ok=True)
        if source.is_symlink():
            target.symlink_to(os.readlink(source))
        else:
            shutil.copy2(source, target)
    print('Restored the previous native installation. Save data and credentials were not changed.')


def install(args, data):
    artifacts = Path(args.artifacts).resolve(strict=True)
    names = ('cloud_redirect.so', 'cloud_redirect_cli')
    sources = [artifacts / name for name in names]
    if not elf64(sources[0], True) or not elf64(sources[1], False):
        fail('Both local artifacts must be Linux x86-64 ELF binaries; the library must be ET_DYN.')
    launcher = Path(args.patch_headcrab).resolve(strict=True) if args.patch_headcrab else None
    if launcher and data != (Path.home() / '.local/share/CloudRedirect').resolve():
        fail('The known Headcrab wrapper uses ~/.local/share/CloudRedirect; --data-dir must match it.')
    patched = patch_headcrab(launcher) if launcher else None
    hashes = [digest(source) for source in sources]
    release_name = '-'.join(value[:16] for value in hashes)
    releases = data / 'releases'
    releases.mkdir(exist_ok=True)
    release = releases / release_name
    if release.exists():
        if any(digest(release / name) != value for name, value in zip(names, hashes)):
            fail('Existing release failed checksum validation; installation unchanged.')
    else:
        stage = Path(tempfile.mkdtemp(prefix='.stage-', dir=releases))
        try:
            for name, source, value in zip(names, sources, hashes):
                shutil.copyfile(source, stage / name)
                (stage / name).chmod(0o755)
                if digest(stage / name) != value:
                    fail('Staged binary failed checksum validation.')
            os.replace(stage, release)
        finally:
            if stage.exists():
                shutil.rmtree(stage)
    current = data / 'current'
    if os.path.lexists(current) and not current.is_symlink():
        fail('The installation current path is not a symlink; refusing to replace it.')
    previous = os.readlink(current) if current.is_symlink() else ''
    backup = data / 'deployment-backups' / (time.strftime('%Y%m%d-%H%M%S', time.gmtime()) + '-' + uuid.uuid4().hex[:8])
    backup.mkdir(parents=True)
    record = {'previous_current': previous, 'legacy': [], 'created_aliases': [], 'launcher': None}
    if launcher:
        shutil.copy2(launcher, backup / 'steam.sh')
        record.update(launcher=str(launcher), launcher_mode=launcher.stat().st_mode & 0o777)
    atomic_text(backup / 'deployment.json', json.dumps(record, indent=2))
    try:
        for name in names:
            target = data / name
            if target.is_symlink() and os.readlink(target) == 'current/' + name:
                continue
            if os.path.lexists(target):
                os.replace(target, backup / name)
                record['legacy'].append(name)
            target.symlink_to('current/' + name)
            record['created_aliases'].append(name)
        atomic_text(backup / 'deployment.json', json.dumps(record, indent=2))
        if launcher:
            atomic_text(launcher, patched, record['launcher_mode'])
            subprocess.run(['bash', '-n', str(launcher)], check=True)
        # Recheck immediately before making either new artifact active.
        if running_steam():
            fail('Steam started during deployment; restoring the previous installation.')
        activate(data, 'releases/' + release_name)
    except Exception:
        if launcher:
            atomic_text(launcher, (backup / 'steam.sh').read_text(), record['launcher_mode'])
        for name in record['created_aliases']:
            (data / name).unlink(missing_ok=True)
        for name in record['legacy']:
            os.replace(backup / name, data / name)
        raise
    print('Installed Linux x86-64 library and CLI together at ' + str(data))
    print('Rollback: bash install-linux64.sh --data-dir ' + shlex.quote(str(data)) + ' --rollback ' + shlex.quote(str(backup)))
    print('Existing Steam loader paths remain valid. Restart Steam, then run:')
    print(shlex.quote(str(data / 'cloud_redirect_cli')) + ' --diagnose --json')


parser = argparse.ArgumentParser(description='Install a local CloudRedirect Linux x86-64 pair with rollback backups.')
parser.add_argument('--artifacts', default=os.getcwd(), help='directory containing cloud_redirect.so and cloud_redirect_cli (default: current directory)')
parser.add_argument('--data-dir', default=str(Path(os.environ.get('XDG_DATA_HOME', str(Path.home() / '.local/share'))) / 'CloudRedirect'))
parser.add_argument('--patch-headcrab', help='explicitly patch the recognized Headcrab steam.sh to preserve inherited LD_PRELOAD/LD_AUDIT')
parser.add_argument('--rollback', help='restore a deployment-backups directory created by this installer')
args = parser.parse_args()
lock = None
try:
    if sys.platform != 'linux':
        fail('Run this installer on the Linux host.')
    if os.path.exists('/.flatpak-info'):
        fail('Run this installer outside Flatpak, on the host.')
    if running_steam():
        fail('Close Steam before installing or rolling back CloudRedirect.')
    data = Path(args.data_dir).expanduser().absolute()
    data.mkdir(parents=True, exist_ok=True)
    data = data.resolve()
    lock = data / 'deploy.lock'
    try:
        descriptor = os.open(lock, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    except FileExistsError:
        lock = None
        fail('Another deployment is running, or a stale deploy.lock needs review.')
    with os.fdopen(descriptor, 'w') as stream:
        stream.write(str(os.getpid()) + '\npython3\n' + socket.gethostname() + '\n')
    if args.rollback:
        if args.patch_headcrab:
            fail('--rollback cannot be combined with --patch-headcrab.')
        rollback(data, Path(args.rollback))
    else:
        install(args, data)
except Exception as error:
    print('CloudRedirect: ' + str(error), file=sys.stderr)
    sys.exit(1)
finally:
    if lock:
        lock.unlink(missing_ok=True)
PY
