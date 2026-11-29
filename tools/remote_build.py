#!/usr/bin/env python3
"""Compile toa.exe on a Linux machine with LLVM and xwin (cmake/toolchain-clang-cl.cmake), from Windows.

  python tools/remote_build.py [--host <host>] [--jobs 6] [--pdb] [--no-generate | --remote-generate] [--full]
                               [--target <name>]

1. `build.bat generate`: the recompiler and vu1_recomp run here and update generated/ (with --remote-generate they
   run on the host instead: tools/generate.sh with native Linux builds of them in ~/toa/build-linux, writing the
   host's generated/; the local generated/ is then left as it is and not sent);
2. the sources that changed since the last run go to the host over ssh (tar.gz; the list of what the host has is
   build/remote/manifest.json, so a run sends only changed files and removes deleted ones);
3. the host configures and builds them (~/toa/port into ~/toa/build-clang, Ninja);
4. toa.exe and its DLLs come back to build/bin-clang/ (with --pdb also toa.pdb, for host-profile), which gets copies
   of build/bin/Release's resources/, shadercache/ and memcards/ when it has none (with
   --target toa_launcher also launcher/ui as launcher-ui/, the launcher's page). Run it with
   BOOT_TEST_EXE=build/bin-clang/toa.exe (boot-test) or directly.

One build at a time: a run holds build/remote/lock (a folder, made with mkdir, which is atomic; owner.json in it
names the process) and a second run waits for it, up to 30 minutes. Others who use the host by hand take the same
folder first.

The sources include generated/, the game's code: use your own machine as the host and never publish what it holds.
"""
import argparse
import contextlib
import datetime
import json
import os
import shutil
import subprocess
import sys
import tarfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SOURCES = ['CMakeLists.txt', 'cmake', 'runtime', 'thirdparty', 'src', 'launcher', 'generated',
           'tools/local/vu1-native-test']  # the local VU1 test tools (src/CMakeLists.txt), when present
# What tools/generate.sh needs on the host (sent in both modes; small): the scripts, the recompiler configurations,
# every file tools/disc.py extract wrote (generate.sh checks them all first; the IOP modules feed iop_recomp.py, the
# executables also tools/vu1_scan.py) and the captured VU1 microprograms, when there are any.
GENERATE_INPUTS = ['recomp', 'tools', 'disc/SYSTEM.CNF', 'disc/SLUS_213.86', 'disc/IOPRP300.IMG', 'disc/IRXARC.BIN',
                   'disc/CEI.IRX', 'disc/PFM.IRX', 'disc/SDM.IRX', 'disc/OV_PDVD_BTL_US.OVL', 'disc/OV_PDVD_SKIT_US.OVL',
                   'disc/OV_PDVD_FIELD_US.OVL', 'disc/OV_PDVD_SFD_US.OVL', 'build/vu1-capture']
SKIP_DIRS = {'.git', '__pycache__', 'state'}
STATE = os.path.join(ROOT, 'build', 'remote')
MANIFEST = os.path.join(STATE, 'manifest.json')
LOCK = os.path.join(STATE, 'lock')
LOCK_WAIT = 30 * 60  # seconds
REMOTE = '~/toa'  # sources in ~/toa/port, build in ~/toa/build-clang
OUTPUTS = ['toa.exe', 'pcsx2gs.dll', 'SDL3.dll']
LOCAL_BIN = os.path.join(ROOT, 'build', 'bin-clang')
RUNTIME_DIRS = ['resources', 'shadercache', 'memcards']


def scan(entries):
    """Every file under the entries: relative path (forward slashes) -> [size, mtime in ns]."""
    files = {}
    for entry in entries:
        path = os.path.join(ROOT, entry)
        if not os.path.exists(path):
            continue
        if os.path.isfile(path):
            stat = os.stat(path)
            files[entry] = [stat.st_size, stat.st_mtime_ns]
            continue
        for directory, subdirs, names in os.walk(path):
            subdirs[:] = [d for d in subdirs if d not in SKIP_DIRS]
            for name in names:
                if name.endswith('.pyc'):
                    continue
                full = os.path.join(directory, name)
                stat = os.stat(full)
                files[os.path.relpath(full, ROOT).replace(os.sep, '/')] = [stat.st_size, stat.st_mtime_ns]
    return files


def ssh(host, command, **kwargs):
    return subprocess.Popen(['ssh', '-o', 'BatchMode=yes', host, command], **kwargs)


def upload(host, files, previous):
    changed = sorted(path for path, info in files.items() if previous.get(path) != info)
    removed = sorted(path for path in previous if path not in files)
    print('sync: %d changed, %d removed, %d unchanged' % (len(changed), len(removed), len(files) - len(changed)))
    if changed:
        # -m: the files take the time they arrive, so Ninja rebuilds what depends on them.
        proc = ssh(host, 'mkdir -p %s/port && tar xzmf - -C %s/port' % (REMOTE, REMOTE), stdin=subprocess.PIPE)
        with tarfile.open(fileobj=proc.stdin, mode='w|gz', compresslevel=6) as archive:
            for path in changed:
                archive.add(os.path.join(ROOT, path), arcname=path, recursive=False)
        proc.stdin.close()
        if proc.wait(timeout=3600) != 0:
            raise SystemExit('error: sending the sources failed')
    if removed:
        proc = ssh(host, 'cd %s/port && xargs -0 rm -f --' % REMOTE, stdin=subprocess.PIPE)
        proc.communicate(b'\0'.join(path.encode() for path in removed), timeout=600)
        if proc.returncode != 0:
            raise SystemExit('error: removing deleted sources on the host failed')


def save_manifest(files):
    os.makedirs(STATE, exist_ok=True)
    temporary = MANIFEST + '.tmp'
    with open(temporary, 'w') as out:
        json.dump(files, out)
    os.replace(temporary, MANIFEST)


def build(host, jobs, targets):
    log = os.path.join(STATE, 'build-%s.log' % datetime.datetime.now().strftime('%Y%m%d-%H%M%S'))
    command = ('cd %s/port && cmake -S . -B %s/build-clang -G Ninja -DCMAKE_BUILD_TYPE=Release '
               '-DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-clang-cl.cmake > /dev/null && '
               'cmake --build %s/build-clang --target %s -j %d' % (REMOTE, REMOTE, REMOTE, ' '.join(targets), jobs))
    print('build on %s (log: %s)' % (host, log))
    with open(log, 'wb') as out:
        proc = ssh(host, command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        steps = 0
        for line in proc.stdout:
            out.write(line)
            text = line.decode(errors='replace').rstrip()
            if text.startswith('['):  # Ninja's "[n/total] ..." progress: every 250th step
                steps += 1
                if steps % 250 == 0:
                    print(text.split(' ', 1)[0], flush=True)
            elif 'error' in text.lower() or text.startswith('FAILED'):
                print(text[:300], flush=True)
        code = proc.wait(timeout=4 * 3600)
    if code != 0:
        raise SystemExit('error: the build failed on %s (see %s)' % (host, log))


def generate_remote(host, jobs):
    """tools/generate.sh on the host, with ps2_recomp and vu1_recomp built natively (gcc) in ~/toa/build-linux."""
    command = ('cd %s/port && cmake -S . -B %s/build-linux -G Ninja -DCMAKE_BUILD_TYPE=Release > /dev/null && '
               'cmake --build %s/build-linux --target ps2_recomp vu1_recomp -j %d > /dev/null && '
               'TOOLS=%s/build-linux/bin sh tools/generate.sh' % (REMOTE, REMOTE, REMOTE, jobs, REMOTE))
    print('recompile on %s' % host, flush=True)
    proc = ssh(host, command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    for line in proc.stdout:
        print(line.decode(errors='replace').rstrip()[:300], flush=True)
    if proc.wait(timeout=3600) != 0:
        raise SystemExit('error: recompiling on %s failed (logs: %s/port/build/recomp*.log)' % (host, REMOTE))


def fetch(host, pdb, targets):
    names = OUTPUTS + ['%s.exe' % t for t in targets if t != 'toa']
    names += ['%s.pdb' % t for t in targets] if pdb else []
    os.makedirs(LOCAL_BIN, exist_ok=True)
    proc = ssh(host, 'tar czf - -C %s/build-clang/bin %s' % (REMOTE, ' '.join(names)), stdout=subprocess.PIPE)
    with tarfile.open(fileobj=proc.stdout, mode='r|gz') as archive:
        for member in archive:
            # A file in use (toa.exe while someone plays) is kept; the new one waits next to it as <name>.new.
            target = os.path.join(LOCAL_BIN, os.path.basename(member.name))
            data = archive.extractfile(member)
            if data is None:
                continue
            content = data.read()
            try:
                with open(target, 'wb') as out:
                    out.write(content)
            except PermissionError:
                with open(target + '.new', 'wb') as out:
                    out.write(content)
                print('note: %s is in use; the new one is %s.new' % (target, target))
    if proc.wait(timeout=3600) != 0:
        raise SystemExit('error: fetching %s failed' % ', '.join(names))
    if 'toa_launcher' in targets:
        # The launcher's page is plain files: copied from here rather than fetched.
        ui = os.path.join(LOCAL_BIN, 'launcher-ui')
        shutil.rmtree(ui, ignore_errors=True)
        shutil.copytree(os.path.join(ROOT, 'launcher', 'ui'), ui, dirs_exist_ok=True)
    release = os.path.join(ROOT, 'build', 'bin', 'Release')
    for name in RUNTIME_DIRS:
        source, target = os.path.join(release, name), os.path.join(LOCAL_BIN, name)
        if os.path.isdir(source) and not os.path.exists(target):
            shutil.copytree(source, target)
    print('done: %s' % os.path.join(LOCAL_BIN, 'toa.exe'))


def process_alive(pid):
    """Whether a local process still runs. Windows asks OpenProcess: os.kill(pid, 0) would end the process there."""
    if os.name != 'nt':
        try:
            os.kill(pid, 0)
        except OSError:
            return False
        return True
    import ctypes
    from ctypes import wintypes
    kernel32 = ctypes.WinDLL('kernel32', use_last_error=True)
    kernel32.OpenProcess.restype = wintypes.HANDLE
    kernel32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    kernel32.GetExitCodeProcess.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
    kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
    handle = kernel32.OpenProcess(0x1000, False, pid)  # PROCESS_QUERY_LIMITED_INFORMATION
    if not handle:
        return ctypes.get_last_error() == 5  # access denied: it exists
    code = wintypes.DWORD()
    alive = kernel32.GetExitCodeProcess(handle, ctypes.byref(code)) and code.value == 259  # STILL_ACTIVE
    kernel32.CloseHandle(handle)
    return bool(alive)


@contextlib.contextmanager
def build_lock():
    """Holds build/remote/lock for the whole run; waits up to LOCK_WAIT while another run (or a session using the
    host by hand) holds it. Always removed at the end, also after an error or Ctrl+C."""
    os.makedirs(STATE, exist_ok=True)
    owner = os.path.join(LOCK, 'owner.json')
    deadline = time.time() + LOCK_WAIT
    told = False
    while True:
        try:
            os.mkdir(LOCK)
            break
        except FileExistsError:
            pass
        if not told:
            holder = ''
            try:
                with open(owner) as f:
                    info = json.load(f)
                holder = ' by process %s since %s (%s)' % (info.get('pid'), info.get('started'), info.get('command'))
                if isinstance(info.get('pid'), int) and not process_alive(info['pid']):
                    holder += '; that process has ended: remove build/remote/lock if no build runs'
            except (OSError, ValueError):
                pass
            print('waiting for build/remote/lock (held%s)' % holder, flush=True)
            told = True
        if time.time() > deadline:
            raise SystemExit('error: build/remote/lock is still held after %d minutes; remove the folder if no build runs'
                             % (LOCK_WAIT // 60))
        time.sleep(10)
    try:
        with open(owner, 'w') as f:
            json.dump({'pid': os.getpid(), 'started': datetime.datetime.now().isoformat(timespec='seconds'),
                       'command': ' '.join(sys.argv[1:])}, f)
        yield
    finally:
        shutil.rmtree(LOCK, ignore_errors=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--host', default=os.environ.get('TOA_BUILD_HOST', 'build-host'),
                        help='ssh host (default: $TOA_BUILD_HOST, else build-host)')
    parser.add_argument('--jobs', type=int, default=6, help='parallel compilers on the host (default: 6)')
    parser.add_argument('--pdb', action='store_true', help='also fetch toa.pdb')
    parser.add_argument('--no-generate', action='store_true', help='skip build.bat generate')
    parser.add_argument('--remote-generate', action='store_true',
                        help='recompile on the host (tools/generate.sh) instead of build.bat generate here')
    parser.add_argument('--force-send', action='store_true', help='send although the work moved to the host')
    parser.add_argument('--full', action='store_true', help='send every source again (the host lost its copy)')
    parser.add_argument('--target', action='append', default=[], help='another target to build and fetch (e.g. vu1_replay)')
    args = parser.parse_args()
    # Once the work lives on the build host it holds the newer work: sending this copy would overwrite it.
    if os.path.exists(os.path.join(STATE, 'moved-to-host')) and not args.force_send:
        raise SystemExit('error: the work lives on the build host; build there, '
                         'or pass --force-send to send this copy anyway')
    with build_lock():
        return run(args)


def run(args):
    if not args.no_generate and not args.remote_generate:
        if subprocess.run(['cmd', '/c', os.path.join(ROOT, 'build.bat'), 'generate'], cwd=ROOT).returncode != 0:
            return 1
    previous = {}
    if os.path.isfile(MANIFEST) and not args.full:
        with open(MANIFEST) as f:
            previous = json.load(f)
    if args.remote_generate:
        # The host writes its own generated/: neither send the local one nor remove the host's.
        files = scan([e for e in SOURCES if e != 'generated'] + GENERATE_INPUTS)
        files.update((path, info) for path, info in previous.items() if path.startswith('generated/'))
    else:
        files = scan(SOURCES + GENERATE_INPUTS)
    upload(args.host, files, previous)
    save_manifest(files)
    if args.remote_generate:
        generate_remote(args.host, args.jobs)
    targets = ['toa'] + args.target
    build(args.host, args.jobs, targets)
    fetch(args.host, args.pdb, targets)
    return 0


if __name__ == '__main__':
    sys.exit(main())
