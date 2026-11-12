#!/usr/bin/env python3
"""Exercise staging, architecture rejection and rollback without running Steam."""
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest

INSTALLER = Path(__file__).resolve().parents[1] / 'tools/install-linux64.sh'


def elf(marker, elf_class=2, machine=62, kind=3):
    data = bytearray(64)
    data[:7] = b'\x7fELF' + bytes([elf_class, 1, 1])
    struct.pack_into('<HHI', data, 16, kind, machine, 1)
    struct.pack_into('<H', data, 52, 64)
    return bytes(data) + marker


class InstallerTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='cloudredirect-installer-test-')
        self.root = Path(self.temp.name)
        self.artifacts = self.root / 'artifacts'
        self.data = self.root / '.local/share/CloudRedirect'
        self.artifacts.mkdir()
        self.data.mkdir(parents=True)
        self.env = dict(os.environ, HOME=str(self.root))
        self.so = self.artifacts / 'cloud_redirect.so'
        self.cli = self.artifacts / 'cloud_redirect_cli'
        self.so.write_bytes(elf(b'library-a'))
        self.cli.write_bytes(elf(b'cli-a', kind=2))

    def tearDown(self):
        self.temp.cleanup()

    def run_installer(self, *args, success=True):
        result = subprocess.run(['bash', str(INSTALLER), '--artifacts', str(self.artifacts), '--data-dir', str(self.data), *args], env=self.env, capture_output=True, text=True)
        self.assertEqual(result.returncode == 0, success, result.stdout + result.stderr)
        return result

    def test_rejects_wrong_arch_without_touching_previous_pair(self):
        (self.data / 'cloud_redirect.so').write_bytes(b'previous library')
        (self.data / 'cloud_redirect_cli').write_bytes(b'previous cli')
        for wrong in (elf(b'32-bit', elf_class=1), elf(b'arm', machine=183), b'not an ELF'):
            self.cli.write_bytes(wrong)
            self.run_installer(success=False)
            self.assertEqual((self.data / 'cloud_redirect.so').read_bytes(), b'previous library')
            self.assertEqual((self.data / 'cloud_redirect_cli').read_bytes(), b'previous cli')

    def test_install_update_and_rollback_keep_pair_and_legacy_backup(self):
        (self.data / 'cloud_redirect.so').write_bytes(b'legacy library')
        (self.data / 'cloud_redirect_cli').write_bytes(b'legacy cli')
        self.run_installer()
        first = (self.data / 'current').resolve()
        first_backup = next((self.data / 'deployment-backups').iterdir())
        self.assertEqual((first_backup / 'cloud_redirect.so').read_bytes(), b'legacy library')
        self.so.write_bytes(elf(b'library-b'))
        self.cli.write_bytes(elf(b'cli-b'))
        self.run_installer()
        backups = set((self.data / 'deployment-backups').iterdir())
        second_backup = next(iter(backups - {first_backup}))
        self.assertNotEqual((self.data / 'current').resolve(), first)
        self.assertEqual((self.data / 'cloud_redirect_cli').read_bytes(), elf(b'cli-b'))
        self.run_installer('--rollback', str(second_backup))
        self.assertEqual((self.data / 'current').resolve(), first)
        self.assertEqual((self.data / 'cloud_redirect.so').read_bytes(), elf(b'library-a'))
        self.run_installer('--rollback', str(first_backup))
        self.assertEqual((self.data / 'cloud_redirect.so').read_bytes(), b'legacy library')
        self.assertEqual((self.data / 'cloud_redirect_cli').read_bytes(), b'legacy cli')

    def test_lock_and_unknown_launcher_are_rejected(self):
        (self.data / 'deploy.lock').write_text('another deployment')
        self.run_installer(success=False)
        self.assertEqual((self.data / 'deploy.lock').read_text(), 'another deployment')
        (self.data / 'deploy.lock').unlink()
        launcher = self.root / 'steam.sh'
        launcher.write_text('#!/bin/bash\nexec steam "$@"\n')
        self.run_installer('--patch-headcrab', str(launcher), success=False)
        self.assertEqual(launcher.read_text(), '#!/bin/bash\nexec steam "$@"\n')

    def test_known_wrapper_retains_loader_environment_and_rolls_back(self):
        launcher = self.root / 'steam.sh'
        original = '''#!/bin/bash
INJECT_SLS="LD_AUDIT=$HOME/.local/share/SLSsteam/library-inject.so:$HOME/.local/share/SLSsteam/SLSsteam.so"
INJECT_CR="LD_PRELOAD=$HOME/.local/share/CloudRedirect/cloud_redirect.so"
export $INJECT_SLS
export $INJECT_CR
printf '%s\\n%s\\n' "$LD_AUDIT" "$LD_PRELOAD"
'''
        launcher.write_text(original)
        self.run_installer('--patch-headcrab', str(launcher))
        patched = launcher.read_text()
        self.assertIn('${LD_PRELOAD:+:$LD_PRELOAD}', patched)
        self.assertIn('${LD_AUDIT:+:$LD_AUDIT}', patched)
        # Check expansion without asking the dynamic loader to load fake files.
        env = dict(self.env)
        result = subprocess.run(['bash', '-c', 'LD_AUDIT=existing-audit; LD_PRELOAD=existing-preload; source "$1"', 'test', str(launcher)], env=env, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(':existing-audit\n', result.stdout)
        self.assertTrue(result.stdout.endswith(':existing-preload\n'))
        backup = next((self.data / 'deployment-backups').iterdir())
        self.run_installer('--rollback', str(backup))
        self.assertEqual(launcher.read_text(), original)

    def test_known_launch_captures_errors(self):
        launcher = self.root / 'steam.sh'
        client = self.root / 'client.sh'
        client.write_text('printf "startup-test-error\\n" >&2\n')
        launcher.write_text('''#!/bin/bash
INJECT_SLS="LD_AUDIT=$HOME/.local/share/SLSsteam/library-inject.so:$HOME/.local/share/SLSsteam/SLSsteam.so"
INJECT_CR="LD_PRELOAD=$HOME/.local/share/CloudRedirect/cloud_redirect.so"
export $INJECT_SLS
export $INJECT_CR
unset LD_AUDIT LD_PRELOAD
STEAM_CLIENT="$HOME/client.sh"
GameLauncher() {
source $STEAM_CLIENT "$@" &> /dev/null
}
GameLauncher
''')
        self.run_installer('--patch-headcrab', str(launcher))
        result = subprocess.run(['bash', str(launcher)], env=self.env, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        log = self.root / '.local/state/CloudRedirect/startup.log'
        self.assertIn('startup-test-error', log.read_text())
        self.assertEqual(log.stat().st_mode & 0o777, 0o600)


if __name__ == '__main__':
    unittest.main()
