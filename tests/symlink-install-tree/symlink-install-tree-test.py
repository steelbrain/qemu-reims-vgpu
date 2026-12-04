#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""symlink-install-tree-test.py SCRIPT: runs SCRIPT, scripts/symlink-install-tree.py,
over a fake MESONINTROSPECT's install list in a scratch build directory: with
os.symlink refused, as a Windows host without Developer Mode or an
administrator's rights refuses it (WinError 1314), and as the host makes links
where it does."""

import contextlib
import errno
import io
import json
import os
import runpy
import shlex
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

SCRIPT = None


def refusal(err):
    """os.symlink's stand-in on a host that refuses links, with errno ERR."""
    def symlink(*args, **kwargs):
        raise OSError(err, 'A required privilege is not held by the client')
    return symlink


class InstallTree:
    """A source tree with a file and a directory to install, an entry built
    later (missing at configure time), and a build directory."""

    def __init__(self, top):
        self.top = Path(top)
        src = self.top / 'src'
        (src / 'keymaps').mkdir(parents=True)
        (src / 'bios.bin').write_bytes(b'\x55\xaa firmware')
        (src / 'keymaps' / 'en-us').write_text('map: en-us\n')
        (src / 'keymaps' / 'de').write_text('map: de\n')
        self.build = self.top / 'build'
        self.build.mkdir()
        self.installed = {
            str(src / 'bios.bin'): '/prefix/share/qemu/bios.bin',
            str(src / 'keymaps'): '/prefix/share/qemu/keymaps',
            str(self.build / 'qemu-system-x86_64'): '/prefix/bin/qemu-system-x86_64',
        }
        listing = self.top / 'installed.json'
        listing.write_text(json.dumps(self.installed))
        fake = self.top / 'introspect.py'
        fake.write_text('import sys\n'
                        'assert sys.argv[1:] == ["--installed"], sys.argv\n'
                        f'sys.stdout.write(open({listing.as_posix()!r}).read())\n')
        self.introspect = shlex.join([Path(sys.executable).as_posix(),
                                      fake.as_posix()])

    def bundle(self, dest):
        return self.build / 'qemu-bundle' / Path(*Path(dest).parts[1:])

    def configure(self, symlink=None):
        """Runs SCRIPT as meson's configure step does, in the build
        directory, with os.symlink replaced by SYMLINK where given. Returns
        what it printed."""
        out = io.StringIO()
        cwd = os.getcwd()
        patch = (mock.patch('os.symlink', symlink) if symlink
                 else contextlib.nullcontext())
        try:
            os.chdir(self.build)
            with mock.patch.dict(os.environ,
                                 {'MESONINTROSPECT': self.introspect}), \
                    patch, contextlib.redirect_stdout(out):
                runpy.run_path(SCRIPT, run_name='__main__')
        finally:
            os.chdir(cwd)
        return out.getvalue()


def links_allowed():
    with tempfile.TemporaryDirectory() as d:
        try:
            os.symlink(d, os.path.join(d, 'link'))
        except OSError:
            return False
    return True


class SymlinkInstallTree(unittest.TestCase):

    def test_refused_links_become_copies_whatever_the_errno(self):
        for err in (errno.EINVAL, errno.EPERM, errno.EACCES):
            with self.subTest(errno=errno.errorcode[err]), \
                    tempfile.TemporaryDirectory() as top:
                t = InstallTree(top)
                said = t.configure(refusal(err))
                bios = t.bundle('/prefix/share/qemu/bios.bin')
                self.assertFalse(bios.is_symlink())
                self.assertEqual(bios.read_bytes(), b'\x55\xaa firmware')
                keymaps = t.bundle('/prefix/share/qemu/keymaps')
                self.assertEqual(sorted(p.name for p in keymaps.iterdir()),
                                 ['de', 'en-us'])
                self.assertEqual((keymaps / 'de').read_text(), 'map: de\n')
                # Built later: left out, not a failure.
                self.assertFalse(
                    t.bundle('/prefix/bin/qemu-system-x86_64').exists())
                self.assertIn('symbolic links refused', said)
                self.assertIn('copies of 2 entries, and leaves out 1', said)
                # Configured again over the copies.
                t.configure(refusal(err))
                self.assertEqual(bios.read_bytes(), b'\x55\xaa firmware')

    @unittest.skipUnless(links_allowed(), 'this host makes no symbolic links')
    def test_links_where_the_host_makes_them(self):
        with tempfile.TemporaryDirectory() as top:
            t = InstallTree(top)
            said = t.configure()
            for source, dest in t.installed.items():
                link = t.bundle(dest)
                self.assertTrue(link.is_symlink(), dest)
                self.assertEqual(os.readlink(link), source)
            self.assertNotIn('refused', said)
            # Configured again: the links exist, and are kept.
            self.assertEqual(t.configure(), '')


if __name__ == '__main__':
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    # Whole, as each run is in its own build directory.
    SCRIPT = os.path.abspath(sys.argv.pop(1))
    unittest.main()
