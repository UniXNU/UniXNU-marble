"""Build and stage the AppleAuthStore compatibility services for marble."""
from pathlib import Path
import os
import plistlib
import re
import shutil
import subprocess
import sys

from target import BUILD, DEVICE, INPUTS, KERNEL, PAGE_SIZE, WORKSPACE, save


AUTH = DEVICE / 'drivers/AppleAuthStore'
STAGE = BUILD / 'apple-auth-store'
DEPS = WORKSPACE / '.cache/apple-auth-deps'
TARGET = 'arm64e-apple-ios27.0'
AUTH_JETSAM_LIMIT = 1024


def _run(*args):
    env = dict(os.environ, PYTHONDONTWRITEBYTECODE='1')
    subprocess.run([str(arg) for arg in args], check=True, env=env)


def _signed_cdhash(path):
    _run('codesign', '--verify', '--strict', path)
    detail = subprocess.run(
        ['codesign', '--display', '--verbose=4', path],
        check=True, capture_output=True, text=True,
    ).stderr
    if f'Page size={PAGE_SIZE}' not in detail:
        raise ValueError(f'Unexpected code-signature page size: {path}')
    match = re.search(r'^CDHash=([0-9a-f]{40})$', detail, re.M)
    if not match:
        raise ValueError(f'Missing code-signature hash: {path}')
    return match.group(1)


def build():
    if not (AUTH / 'scripts/build-compat.py').is_file():
        raise FileNotFoundError(f'Missing AppleAuthStore submodule: {AUTH}')
    if STAGE.exists():
        shutil.rmtree(STAGE)
    compat = STAGE / 'compat'
    bin_dir = STAGE / 'bin'
    daemons = STAGE / 'daemons'
    bin_dir.mkdir(parents=True)
    daemons.mkdir(parents=True)

    _run(sys.executable, AUTH / 'scripts/build-compat.py', '--output', compat,
         '--target', TARGET, '--pagesize', PAGE_SIZE)
    _run(sys.executable, AUTH / 'scripts/build-anisetted.py', '--cache-dir', DEPS,
         '--output', bin_dir / 'unixnu-anisetted', '--target', TARGET,
         '--pagesize', PAGE_SIZE, '--sign')
    shutil.copy2(AUTH / 'anisetted/org.unixnu.anisetted.plist', daemons)

    binaries = [bin_dir / 'unixnu-anisetted']

    enable_sapd = os.environ.get('MARBLE_ENABLE_SAPD', '1') == '1'
    if enable_sapd:
        _run(sys.executable, AUTH / 'sapd/scripts/build-sapd.py',
             '--cache-dir', DEPS / 'unicorn-ios',
             '--output', bin_dir / 'unixnu-sapd', '--pagesize', PAGE_SIZE, '--sign')
        engines = bin_dir / 'unixnu-fp-engines'
        _run(sys.executable, AUTH / 'sapd/scripts/fetch-fp-engines.py',
             '--cache-dir', DEPS / 'fp-engines', '--output', engines)
        _run(sys.executable, AUTH / 'sapd/scripts/fetch-aoskit.py',
             '--cache-dir', DEPS / 'aoskit', '--output', engines)
        shutil.copy2(AUTH / 'sapd/org.unixnu.sapd.plist', daemons)
        binaries.append(bin_dir / 'unixnu-sapd')

    enable_nacd = os.environ.get('MARBLE_ENABLE_NACD', '1') == '1'
    if enable_nacd and (AUTH / 'nacd/scripts/build-nacd.py').is_file():
        _run(sys.executable, AUTH / 'nacd/scripts/build-nacd.py',
             '--cache-dir', DEPS / 'nacd',
             '--unicorn-cache-dir', DEPS / 'unicorn-ios',
             '--output', bin_dir / 'unixnu-nacd', '--pagesize', PAGE_SIZE, '--sign')
        shutil.copy2(AUTH / 'nacd/org.unixnu.nacd.plist', daemons)
        binaries.append(bin_dir / 'unixnu-nacd')

    library = compat / 'lib/libunixnu_apple_auth_store.dylib'
    cdhashes = {'libunixnu_apple_auth_store.dylib': _signed_cdhash(library)}
    for path in binaries:
        cdhashes[path.name] = _signed_cdhash(path)
    result = {
        'commit': subprocess.check_output(
            ['git', '-C', str(AUTH), 'rev-parse', 'HEAD'], text=True).strip(),
        'binaries': [path.name for path in binaries],
        'cdhashes': cdhashes,
        'sapd': enable_sapd,
        'nacd': any(path.name == 'unixnu-nacd' for path in binaries),
    }
    save(STAGE / 'report.json', result)
    return result


def install_apple_auth_store(files, cache):
    """Add the signed runtime files, authenticated hashes, and launchd jobs."""
    result = build()

    def add(path, name, mode):
        if name in files:
            raise ValueError(f'AppleAuthStore file collides with addon entry: {name}')
        files[name] = (mode, path.read_bytes())

    add(STAGE / 'compat/lib/libunixnu_apple_auth_store.dylib',
        'apple-auth/lib/libunixnu_apple_auth_store.dylib', 0o755)
    for name in result['binaries']:
        add(STAGE / 'bin' / name, 'apple-auth/bin/' + name, 0o755)
    engines = STAGE / 'bin/unixnu-fp-engines'
    if engines.is_dir():
        for path in sorted(engines.iterdir()):
            if path.is_file():
                add(path, 'apple-auth/bin/unixnu-fp-engines/' + path.name, 0o644)
    jobs = []
    for path in sorted((STAGE / 'daemons').glob('*.plist')):
        job = plistlib.loads(path.read_bytes())
        # Current launchd ignores JetsamMemoryLimit. The device policy below
        # supplies the effective limits for these labels.
        job.pop('JetsamProperties', None)
        path.write_bytes(plistlib.dumps(job))
        label = job['Label']
        executable = Path(job['ProgramArguments'][0])
        if not label.startswith('org.unixnu.') or executable.parent != Path('/usr/libexec'):
            raise ValueError(f'Unexpected AppleAuthStore launchd job: {path}')
        key = '/System/Library/LaunchDaemons/' + path.name
        if key in cache['LaunchDaemons']:
            raise ValueError(f'Duplicate launchd job: {key}')
        cache['LaunchDaemons'][key] = job
        jobs.append(key)
        add(path, 'daemons/' + path.name, 0o644)

    policy_name = ('com.apple.jetsamproperties.'
                   f"{KERNEL['ui_identity']['target_type']}.plist")
    system_daemons = INPUTS / 'system/os/System/Library/LaunchDaemons'
    if not (system_daemons / policy_name).is_file():
        raise FileNotFoundError(f'Missing device jetsam policy: {system_daemons / policy_name}')
    overlay = STAGE / 'launchdaemons'
    overlay.mkdir()
    for path in sorted(system_daemons.iterdir()):
        if path.is_file():
            shutil.copy2(path, overlay / path.name)
    policy = plistlib.loads((overlay / policy_name).read_bytes())
    override = policy['Version4']['Daemon']['Override']
    labels = [plistlib.loads((STAGE / 'daemons' / Path(key).name).read_bytes())['Label']
              for key in jobs]
    for label in labels:
        override.setdefault(label, {}).update(
            ActiveSoftMemoryLimit=AUTH_JETSAM_LIMIT,
            InactiveHardMemoryLimit=AUTH_JETSAM_LIMIT)
    (overlay / policy_name).write_bytes(plistlib.dumps(policy, fmt=plistlib.FMT_BINARY))
    for path in sorted(overlay.iterdir()):
        add(path, 'apple-auth/launchdaemons/' + path.name, 0o644)

    result['jobs'] = jobs
    result['jetsam_policy'] = dict(file=policy_name, labels=labels,
                                   limit_mb=AUTH_JETSAM_LIMIT)
    save(BUILD / 'apple-auth-store.json', result)
    return list(result['cdhashes'].values()), result
