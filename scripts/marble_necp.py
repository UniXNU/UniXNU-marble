"""Rebuild patched XNU units and replace their original LTO inputs."""
import json
import shutil
import subprocess
from pathlib import Path
from target import DEVICE, XNU_16K_DIR, BUILD
from kernel_toolchain import relocate


def _compile_patched(out, src, patch, record, name):
    source = out / name
    shutil.copyfile(src, source)
    subprocess.run(['patch', '-s', '-F0', str(source), str(patch)], check=True)
    obj = out / (Path(name).stem + '.o')
    cmd = json.loads(record.read_text().strip().rstrip(','))
    args = [relocate(arg) for arg in cmd['arguments']]
    args[args.index(relocate(cmd['file']))] = str(source)
    args[args.index('-o') + 1] = str(obj)
    subprocess.run(args + ['-iquote', str(src.parent)], cwd=relocate(cmd['directory']), check=True)
    return obj


def network_core(archive):
    obj = archive.parent.parent
    auth = DEVICE / 'drivers/AppleAuthStore'
    units = (
        ('bsd/net/necp.c', DEVICE / 'patches/network/necp-signing-id.patch'),
        ('osfmk/kern/sched_clutch.c', DEVICE / 'patches/xnu-11417/marble-edge-stickiness.patch'),
        ('osfmk/vm/vm_apple_protect.c', auth / 'kernel-pager/patches/vm-apple-protect-decrypt-err.patch'),
        ('bsd/kern/bsd_init.c', DEVICE / 'patches/fairplay/bsd-init-pager.patch'),
        ('bsd/kern/kern_proc.c', auth / 'patches/xnu/csops-entitlements-teamid.patch'),
        ('bsd/vfs/kpi_vfs.c', DEVICE / 'patches/xnu-12377/fuxi-dataprotect-create.patch'),
    )
    records = [(XNU_16K_DIR / 'source' / src, patch,
                obj / Path(src).parts[0] / 'RELEASE' / (Path(src).stem + '.o.json'))
               for src, patch in units]
    filelist = obj / 'ltolink.filelist'
    exports = obj / 'justlto_all.exp'
    out = BUILD / 'network-core'
    out.mkdir(exist_ok=True)
    core = out / archive.name
    inputs = [filelist, exports, archive, Path(__file__)]
    inputs.extend(path for unit in records for path in unit)
    if core.exists() and all(f.stat().st_mtime_ns < core.stat().st_mtime_ns for f in inputs):
        return core
    files = [relocate(line) for line in filelist.read_text().splitlines()]
    for src, patch, record in records:
        original = str(record.with_suffix(''))
        if files.count(original) != 1:
            raise ValueError(f'Expected one XNU link input for {original}')
        compiled = _compile_patched(out, src, patch, record, src.name)
        files[files.index(original)] = str(compiled)
    (out / 'objects').write_text('\n'.join(files) + '\n')
    lto = out / 'justlto_new.o'
    subprocess.run(['xcrun', 'clang++', '-arch', 'arm64e', '-miphoneos-version-min=27.2',
                    '-nostdlib', '-r', 'nonlto.o', '-Wl,-filelist,' + str(out / 'objects'),
                    '-Wl,-mllvm,-inline-threshold=100', '-Wl,-exported_symbols_list,' + str(exports),
                    '-Wl,-object_path_lto,' + str(lto), '-o', str(out / 'linked.o')], cwd=obj, check=True)
    tmp = out / 'core.tmp.a'
    shutil.copyfile(archive, tmp)
    subprocess.run(['xcrun', 'ar', 'rs', str(tmp), str(lto)], check=True)
    tmp.replace(core)
    return core
