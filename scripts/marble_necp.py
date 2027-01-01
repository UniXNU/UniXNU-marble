"""Rebuild the XNU core with signing-ID NECP, edge stickiness, and FairPlay pager patches."""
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
    necp_src = XNU_16K_DIR / 'source/bsd/net/necp.c'
    necp_patch = DEVICE / 'patches/network/necp-signing-id.patch'
    necp_rec = obj / 'bsd/RELEASE/necp.o.json'
    clutch_src = XNU_16K_DIR / 'source/osfmk/kern/sched_clutch.c'
    clutch_patch = DEVICE / 'patches/xnu-11417/marble-edge-stickiness.patch'
    clutch_rec = obj / 'osfmk/RELEASE/sched_clutch.o.json'
    vm_src = XNU_16K_DIR / 'source/osfmk/vm/vm_apple_protect.c'
    vm_patch = DEVICE / 'drivers/AppleAuthStore/kernel-pager/patches/vm-apple-protect-decrypt-err.patch'
    vm_rec = obj / 'osfmk/RELEASE/vm_apple_protect.o.json'
    init_src = XNU_16K_DIR / 'source/bsd/kern/bsd_init.c'
    init_patch = DEVICE / 'patches/fairplay/bsd-init-pager.patch'
    init_rec = obj / 'bsd/RELEASE/bsd_init.o.json'
    filelist = obj / 'ltolink.filelist'
    exports = obj / 'justlto_all.exp'
    out = BUILD / 'network-core'
    out.mkdir(exist_ok=True)
    core = out / archive.name
    inputs = [necp_src, necp_patch, necp_rec, clutch_src, clutch_patch, clutch_rec,
              vm_src, vm_patch, vm_rec, init_src, init_patch, init_rec,
              filelist, exports, archive, __file__]
    if core.exists() and all(Path(f).stat().st_mtime_ns < core.stat().st_mtime_ns for f in inputs):
        return core
    necp_obj = _compile_patched(out, necp_src, necp_patch, necp_rec, 'necp.c')
    clutch_obj = _compile_patched(out, clutch_src, clutch_patch, clutch_rec, 'sched_clutch.c')
    vm_obj = _compile_patched(out, vm_src, vm_patch, vm_rec, 'vm_apple_protect.c')
    init_obj = _compile_patched(out, init_src, init_patch, init_rec, 'bsd_init.c')
    files = [relocate(line) for line in filelist.read_text().splitlines()]
    for record, compiled in ((necp_rec, necp_obj), (clutch_rec, clutch_obj),
                             (vm_rec, vm_obj), (init_rec, init_obj)):
        files[files.index(str(record.with_suffix('')))] = str(compiled)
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
