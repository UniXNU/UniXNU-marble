"""Build and stage the AppleAuthStore compatibility services for marble."""
from pathlib import Path
import os
import plistlib
import re
import shutil
import subprocess
import sys

from target import BUILD, DEVICE, PAGE_SIZE, WORKSPACE, save


AUTH = DEVICE / 'drivers/AppleAuthStore'
STAGE = BUILD / 'apple-auth-store'
DEPS = WORKSPACE / '.cache/apple-auth-deps'
TARGET = 'arm64e-apple-ios27.0'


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

    enable_sapd = os.environ.get('MARBLE_ENABLE_SAPD', '0') == '1'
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
    result['jobs'] = jobs
    save(BUILD / 'apple-auth-store.json', result)
    return list(result['cdhashes'].values()), result
