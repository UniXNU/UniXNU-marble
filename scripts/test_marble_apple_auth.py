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
    def make_inputs(self, root):
        inputs = root / 'inputs'
        daemons = inputs / 'system/os/System/Library/LaunchDaemons'
        policy = {'Version4': {'Daemon': {'Override': {
            'Global': {'ActiveSoftMemoryLimit': 6, 'InactiveHardMemoryLimit': 6},
            'com.apple.akd': {'ActiveSoftMemoryLimit': 20},
        }}}}
        write(daemons / 'com.apple.jetsamproperties.D83.plist', plistlib.dumps(policy))
        write(daemons / 'com.apple.akd.plist', plistlib.dumps({'Label': 'com.apple.akd'}))
        return inputs

    def run_install(self, stage, result):
        files = {}
        cache = {'LaunchDaemons': {}}
        inputs = self.make_inputs(stage.parent)
        with patch.object(auth, 'STAGE', stage), \
                patch.object(auth, 'BUILD', stage.parent / 'build'), \
                patch.object(auth, 'INPUTS', inputs), \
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
                job = dict(Label=name, ProgramArguments=['/usr/libexec/' + name.split('.')[-1]],
                           JetsamProperties={'ActiveSoftMemoryLimit': 192,
                                             'InactiveHardMemoryLimit': 128,
                                             'JetsamMemoryLimit': 192})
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
            for label in ('org.unixnu.anisetted', 'org.unixnu.nacd'):
                key = '/System/Library/LaunchDaemons/' + label + '.plist'
                self.assertNotIn('JetsamProperties', cache['LaunchDaemons'][key])
                packaged = plistlib.loads(files['daemons/' + label + '.plist'][1])
                self.assertNotIn('JetsamProperties', packaged)
            policy_file = 'com.apple.jetsamproperties.D83.plist'
            self.assertIn('apple-auth/launchdaemons/com.apple.akd.plist', files)
            policy = plistlib.loads(
                files['apple-auth/launchdaemons/' + policy_file][1])
            override = policy['Version4']['Daemon']['Override']
            self.assertEqual(override['Global'],
                             {'ActiveSoftMemoryLimit': 6, 'InactiveHardMemoryLimit': 6})
            self.assertEqual(override['com.apple.akd'], {'ActiveSoftMemoryLimit': 20})
            for label in ('org.unixnu.anisetted', 'org.unixnu.nacd'):
                self.assertEqual(override[label], {
                    'ActiveSoftMemoryLimit': 1024, 'InactiveHardMemoryLimit': 1024})
            self.assertEqual(info['jetsam_policy'], {
                'file': policy_file,
                'labels': ['org.unixnu.anisetted', 'org.unixnu.nacd'],
                'limit_mb': 1024,
            })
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

    def test_sapd_job_joins_jetsam_policy(self):
        with tempfile.TemporaryDirectory() as tmp:
            stage = Path(tmp) / 'stage'
            write(stage / 'compat/lib/libunixnu_apple_auth_store.dylib', b'dylib')
            names = ('unixnu-anisetted', 'unixnu-nacd', 'unixnu-sapd')
            for name in names:
                write(stage / 'bin' / name, name.encode())
            for name in names:
                label = 'org.unixnu.' + name.split('-', 1)[1]
                job = dict(Label=label,
                           ProgramArguments=['/usr/libexec/' + name],
                           JetsamProperties={'JetsamMemoryLimit': 192})
                write(stage / f'daemons/{label}.plist', plistlib.dumps(job))
            result = dict(commit='abc', binaries=list(names),
                          cdhashes={'libunixnu_apple_auth_store.dylib': '1' * 40},
                          sapd=True, nacd=True)
            files, cache, hashes, info = self.run_install(stage, result)
            self.assertTrue(info['sapd'])
            self.assertIn('/System/Library/LaunchDaemons/org.unixnu.sapd.plist',
                          cache['LaunchDaemons'])
            labels = ['org.unixnu.anisetted', 'org.unixnu.nacd', 'org.unixnu.sapd']
            self.assertEqual(info['jetsam_policy']['labels'], labels)
            policy = plistlib.loads(
                files['apple-auth/launchdaemons/com.apple.jetsamproperties.D83.plist'][1])
            override = policy['Version4']['Daemon']['Override']
            for label in labels:
                self.assertEqual(override[label], {
                    'ActiveSoftMemoryLimit': 1024, 'InactiveHardMemoryLimit': 1024})


if __name__ == '__main__':
    unittest.main()
