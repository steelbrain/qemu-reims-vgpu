#!/usr/bin/env python3

from pathlib import PurePath
import errno
import json
import os
import shlex
import shutil
import subprocess
import sys

def destdir_join(d1: str, d2: str) -> str:
    if not d1:
        return d2
    # c:\destdir + c:\prefix must produce c:\destdir\prefix
    return str(PurePath(d1, *PurePath(d2).parts[1:]))

# Where the host refuses a symbolic link (Windows without Developer Mode or
# an administrator's rights: WinError 1314), the bundle gets a copy of each
# file or directory the configure step finds instead. What is built later
# (the executables, built firmware and generated files) has no copy, which
# only a run from the build tree misses; `ninja install` installs it all.
def copy_instead(source: str, bundle_dest: str) -> bool:
    if os.path.isdir(source):
        shutil.copytree(source, bundle_dest, dirs_exist_ok=True)
    elif os.path.exists(source):
        shutil.copy2(source, bundle_dest)
    else:
        return False
    return True

introspect = os.environ.get('MESONINTROSPECT')
out = subprocess.run([*shlex.split(introspect), '--installed'],
                     stdout=subprocess.PIPE, check=True).stdout
refused = None
copied = 0
left_out = 0
for source, dest in json.loads(out).items():
    bundle_dest = destdir_join('qemu-bundle', dest)
    path = os.path.dirname(bundle_dest)
    try:
        os.makedirs(path, exist_ok=True)
    except BaseException as e:
        print(f'error making directory {path}', file=sys.stderr)
        raise e
    try:
        os.symlink(source, bundle_dest)
    except BaseException as e:
        if isinstance(e, OSError) and e.errno == errno.EEXIST:
            continue
        if not isinstance(e, OSError):
            print(f'error making symbolic link {dest}', file=sys.stderr)
            raise e
        refused = refused or e
        try:
            if copy_instead(source, bundle_dest):
                copied += 1
            else:
                left_out += 1
        except BaseException as e2:
            print(f'error making symbolic link {dest} ({e}), or a copy',
                  file=sys.stderr)
            raise e2
if refused:
    print(f'symbolic links refused ({refused}): qemu-bundle holds copies of '
          f'{copied} entries, and leaves out {left_out} not built yet')
