"""Exercise the AppleAuthStore runtime staging contract without building binaries."""
import plistlib
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import marble_apple_auth as auth


def write(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)


class AppleAuthStoreTests(unittest.TestCase):
    def run_install(self, stage, result):
        files = {}
        cache = {'LaunchDaemons': {}}
        with patch.object(auth, 'STAGE', stage), \
                patch.object(auth, 'BUILD', stage.parent / 'build'), \
                patch.object(auth, 'build', return_value=result):
            hashes, info = auth.install_apple_auth_store(files, cache)
        return files, cache, hashes, info

    def test_install_adds_binaries_jobs_and_trust_hashes(self):
        with tempfile.TemporaryDirectory() as tmp:
            stage = Path(tmp) / 'stage'
            write(stage / 'compat/lib/libunixnu_apple_auth_store.dylib', b'dylib')
            write(stage / 'bin/unixnu-anisetted', b'anisetted')
            write(stage / 'bin/unixnu-nacd', b'nacd')
            write(stage / 'bin/unixnu-fp-engines/libCoreFP.so', b'engine')
            for name in ('org.unixnu.anisetted', 'org.unixnu.nacd'):
                job = dict(Label=name, ProgramArguments=['/usr/libexec/' + name.split('.')[-1]])
                write(stage / f'daemons/{name}.plist', plistlib.dumps(job))
            result = dict(
                commit='abc', binaries=['unixnu-anisetted', 'unixnu-nacd'],
                cdhashes={'libunixnu_apple_auth_store.dylib': '1' * 40,
                          'unixnu-anisetted': '2' * 40, 'unixnu-nacd': '3' * 40},
                sapd=False, nacd=True,
            )
            files, cache, hashes, info = self.run_install(stage, result)
            self.assertEqual(hashes, ['1' * 40, '2' * 40, '3' * 40])
            self.assertEqual(info['commit'], 'abc')
            self.assertEqual(files['apple-auth/lib/libunixnu_apple_auth_store.dylib'], (0o755, b'dylib'))
            self.assertEqual(files['apple-auth/bin/unixnu-nacd'], (0o755, b'nacd'))
            self.assertEqual(
                files['apple-auth/bin/unixnu-fp-engines/libCoreFP.so'], (0o644, b'engine'))
            self.assertEqual(
                set(cache['LaunchDaemons']),
                {'/System/Library/LaunchDaemons/org.unixnu.anisetted.plist',
                 '/System/Library/LaunchDaemons/org.unixnu.nacd.plist'},
            )
            self.assertEqual(
                info['jobs'],
                ['/System/Library/LaunchDaemons/org.unixnu.anisetted.plist',
                 '/System/Library/LaunchDaemons/org.unixnu.nacd.plist'])
            self.assertTrue((stage.parent / 'build/apple-auth-store.json').is_file())

    def test_rejects_job_outside_owner_prefix_or_libexec(self):
        for label, program in (('com.apple.akd', '/usr/libexec/unixnu-anisetted'),
                               ('org.unixnu.test', '/private/var/ngpu/test')):
            with self.subTest(label=label), tempfile.TemporaryDirectory() as tmp:
                stage = Path(tmp) / 'stage'
                write(stage / 'compat/lib/libunixnu_apple_auth_store.dylib', b'dylib')
                job = dict(Label=label, ProgramArguments=[program])
                write(stage / 'daemons/test.plist', plistlib.dumps(job))
                result = dict(
                    commit='abc', binaries=[],
                    cdhashes={'libunixnu_apple_auth_store.dylib': '1' * 40}, sapd=False, nacd=False)
                with self.assertRaisesRegex(ValueError, 'Unexpected AppleAuthStore launchd job'):
                    self.run_install(stage, result)


if __name__ == '__main__':
    unittest.main()
