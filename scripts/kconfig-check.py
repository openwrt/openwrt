#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# Copyright (C) 2026 Julius Bairaktaris <julius@bairaktaris.de>
"""
Check the kernel config fragments of OpenWrt targets against the kernel's own
kconfig, for every target and subtarget in one run.

usage: scripts/kconfig-check.py [--target T[/S]]... [--kernel default|testing|all|X.Y]
                                [--all] [--json] [-j N] [--dl-dir DIR] [--work-dir DIR]
                                [--staging-dir DIR] [--keep] [--fix]
       scripts/kconfig-check.py --selftest

For each target/subtarget and kernel version, the kernel config is assembled the
way Kernel/Configure/Default in include/kernel-defaults.mk does it: scripts/kconfig.pl
over LINUX_KCONFIG_LIST, the KALLSYMS lines, the KCONFIG overrides of the kernel
packages as scripts/package-metadata.pl writes them for a .config that selects no
package, and the initramfs edit. The values the build system uses (KERNEL_PATCHVER,
KERNEL_TESTING_PATCHVER, LINUX_KARCH, the patch and files directories) are read from
the target's own Makefile through make.

The kernel source is the release tarball from the download directory with the
generic files and patches applied once per kernel version, and each target's files
and patches applied on a hard-linked copy (scripts/patch-kernel.sh, as a build
without QUILT does). Then the kernel's conf is run with ARCH=LINUX_KARCH:

  MISSING     a visible symbol without a value that conf --oldconfig asks for
              (conf --listnewconfig also lists the only visible entry of a choice,
              which is taken without asking). The kernel build runs syncconfig,
              which asks the same, and stops there (FAIL_ON_UNCONFIGURED, kconfig
              hack patch 205) unless stdin and stdout are a terminal.
  DEAD        the symbol is unknown to this kernel's kconfig for that ARCH
              (KCONFIG_WARN_UNKNOWN_SYMBOLS); the detail says whether any Kconfig
              file of the tree defines it.
  KMOD-MISSING a symbol conf asks for only when every kernel module package the
              subtarget offers is selected (CONFIG_ALL_KMODS, as the buildbots
              build): their KCONFIG values enable symbols whose new children no
              config answers. The OpenWrt .config for this is made by
              scripts/config/conf --defconfig after make prepare-tmpinfo, as make
              defconfig does, so package dependencies apply. A symbol that has no
              value because kconfig drops a package's value as invalid is marked.
  KMOD-TYPE   a KCONFIG value of a package selected there that the symbol's type
              does not take (m for a bool); kconfig drops it with "symbol value
              ... invalid". The detail names the lines of the package that set it.

With --all, also:

  INEFFECTIVE the value requested by the line is the one in effect, but
              olddefconfig sets another (unmet dependency, no prompt, select).
  REDUNDANT   a target or subtarget line repeats the value it overrides.
  DUPLICATE   a symbol set twice in one fragment.

A line shared by several subtargets (generic and target config) is reported as
DEAD or INEFFECTIVE only if that holds in every subtarget using it; with --target,
fragments whose subtargets were not all checked are not judged for these two, and
the generic config-X.Y is judged only when every target uses kernel X.Y.

--fix writes "# CONFIG_X is not set" for every KMOD-MISSING symbol, at its place in
the order scripts/kconfig.pl writes: into the generic config-X.Y when no target or
subtarget config of that kernel answers the symbol, every subtarget using that file
was checked and none reports it as MISSING; else into the config of each target that
misses it, or of the subtarget when another subtarget of that target answers it in
its own config. It leaves a symbol whose package value kconfig drops as invalid: a
"not set" line would not survive the package's value. A driver that only the kernel
module packages make visible is off unless a package asks for it in its KCONFIG.
MISSING is not fixed: its value is a choice per target. --selftest runs the tests of
the KMOD checks and of --fix on small generated trees.

Not covered: values set through CONFIG_KERNEL_* of the OpenWrt .config (symbols
with a KERNEL_ option in config/Config-kernel.in are skipped), symbols that one
package's KCONFIG makes visible but those of all kernel module packages together
hide (depends on !X), packages outside package/ and the installed feeds,
env/kernel-config, and the initramfs settings. Kconfig results that depend on the
compiler (cc-option, as-instr, CC_IS_*) need the target toolchain: an OpenWrt
toolchain found under --staging-dir is used, otherwise the host compiler, and
MISSING, KMOD-MISSING and INEFFECTIVE findings on symbols whose definition tests the
toolchain are then marked; a marked finding does not set the exit status, and
--fix does not write it.

Exit status: 0 none of MISSING, KMOD-MISSING, KMOD-TYPE; 1 one of them found; 2 error,
130 interrupted.
"""

import argparse
import glob
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor

USAGE = ('scripts/kconfig-check.py [--target T[/S]]... [--kernel default|testing|all|X.Y]\n'
         '       [--all] [--json] [-j N] [--dl-dir DIR] [--work-dir DIR] [--staging-dir DIR] [--keep]\n'
         '       [--fix] | --selftest')
TOPDIR = os.path.dirname(os.path.dirname(os.path.realpath(__file__)))

SET_RE = re.compile(r'^CONFIG_(.+?)=(.+)')
UNSET_RE = re.compile(r'^# CONFIG_(.+?) is not set')
DEF_RE = re.compile(r'^\s*(?:menu)?config\s+([A-Za-z0-9_]+)\s*$')
BLOCK_END_RE = re.compile(r'^\s*(?:(?:menu)?config|choice|endchoice|menu|endmenu|if|endif|'
                          r'source|rsource|osource|orsource|comment|mainmenu)\b')
TOOLCHAIN_RE = re.compile(r'\$\(|\b(?:CC|AS|LD|GCC|CLANG|RUSTC|TOOLCHAIN|PAHOLE)_[A-Z0-9_]+\b')
UNKNOWN_RE = re.compile(r'warning: unknown symbol: (\S+)')
INVALID_RE = re.compile(r"warning: symbol value '[^'\n]*' invalid for (\w+)")
TYPE_RE = re.compile(r'^\s*(?:def_)?(bool|tristate|int|hex|string)\b')
# the values conf_set_sym_val takes per type: the first character of a bool or tristate, a
# quoted string, sym_string_valid for int and hex; "is not set" reads as n
VALID = {'bool': r'[yn].*', 'tristate': r'[ymn].*', 'int': r'-?(?:0|[1-9][0-9]*)',
         'hex': r'(?:0[xX])?[0-9a-fA-F]+', 'string': r'"(?:[^"\\]|\\.)*".*'}
# what conf --oldconfig asks for: "prompt (SYM) [N/m/y/?] (NEW) ", and the new entries of a
# choice it asks for ("choice[1-N?]: "); a choice with one visible entry is not asked
ASK_RE = re.compile(r'\((\w+)\) \[[^\]\n]*\] \(NEW\)')
CHOICE_NEW_RE = re.compile(r'^\s*>?\s*\d+\. .*\((\w+)\) \(NEW\)$')


def asked(out):
    syms, block = set(ASK_RE.findall(out)), []
    for line in out.splitlines():
        m = CHOICE_NEW_RE.match(line)
        if m:
            block.append(m.group(1))
        elif line.strip().startswith('choice['):
            if line.strip().startswith('choice[1-'):
                syms.update(block)
            block = []
    return syms

DUMP_VARS = (
    ('VERSION', '$(LINUX_VERSION)'), ('SOURCE', '$(LINUX_SOURCE)'),
    ('KARCH', '$(LINUX_KARCH)'), ('ARCH', '$(ARCH)'),
    # not $(ARCH_PACKAGES): rules.mk takes that from the .config of the tree, which may be
    # configured for another target
    ('ARCHPKG', '$(ARCH)$(if $(CPU_TYPE),_$(CPU_TYPE))$(if $(CPU_SUBTYPE),+$(CPU_SUBTYPE))'),
    ('PATCHVER', '$(KERNEL_PATCHVER)'), ('TESTING', '$(KERNEL_TESTING_PATCHVER)'),
    ('SUBTARGETS', '$(SUBTARGETS)'), ('KCONFIG', '$(LINUX_KCONFIG_LIST)'),
    ('BACKPORT', '$(GENERIC_BACKPORT_DIR)'), ('PENDING', '$(GENERIC_PATCH_DIR)'),
    ('HACK', '$(GENERIC_HACK_DIR)'), ('PATCH', '$(PATCH_DIR)'), ('FILES', '$(kernel_files)'),
)


WORK_TMP = None
STOP = threading.Event()


def log(msg):
    print(msg, file=sys.stderr, flush=True)


def clean_env(extra=None):
    env = dict(os.environ)
    for k in ('MAKEFLAGS', 'MFLAGS', 'MAKELEVEL', 'GNUMAKEFLAGS', 'KCONFIG_CONFIG', 'ARCH',
              'CROSS_COMPILE', 'O', 'KBUILD_OUTPUT'):
        env.pop(k, None)
    env['LC_ALL'] = 'C'
    # the host tools include/prereq-build.mk found (GNU make, cp, tar, patch), as the build uses
    host_bin = os.path.join(TOPDIR, 'staging_dir', 'host', 'bin')
    if os.path.isdir(host_bin):
        env['PATH'] = host_bin + os.pathsep + env.get('PATH', '')
    if WORK_TMP:
        # compiler temporaries go to the work dir, not to a possibly small /tmp
        env['TMPDIR'] = WORK_TMP
    if extra:
        env.update(extra)
    return env


def run(cmd, cwd=None, env=None, logf=None):
    p = subprocess.run(cmd, cwd=cwd, env=env or clean_env(), stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, universal_newlines=True, errors='replace')
    if logf:
        with open(logf, 'a') as f:
            f.write('$ %s\n%s' % (' '.join(cmd), p.stdout))
    return p


def make_dump(target, tmpdir, subtarget=None, testing=False, dump=False):
    # $(info) prints the values without a shell, so no quoting is involved
    recipe = 'kcc-dump: ; @:' + ''.join(' $(info %s=%s)' % (k, v) for k, v in DUMP_VARS)
    cmd = ['make', '-s', '--no-print-directory', '-C',
           os.path.join(TOPDIR, 'target', 'linux', target), '--eval=' + recipe, 'kcc-dump',
           'TOPDIR=' + TOPDIR, 'TARGET_BUILD=1', 'TMP_DIR=' + tmpdir,
           # include/host.mk provides these in a configured tree; uml depends on them
           'HOST_OS=' + os.uname().sysname, 'HOST_ARCH=' + os.uname().machine]
    if dump:
        cmd.append('DUMP=1')
    if subtarget:
        cmd.append('SUBTARGET=' + subtarget)
    if testing:
        cmd.append('CONFIG_TESTING_KERNEL=y')
    p = subprocess.run(cmd, env=clean_env(), stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                       universal_newlines=True, errors='replace')
    out = {}
    for line in p.stdout.splitlines():
        k, sep, v = line.partition('=')
        if sep and k in dict(DUMP_VARS):
            out[k] = v.strip()
    if p.returncode or 'VERSION' not in out:
        raise RuntimeError('make -C target/linux/%s%s failed:\n%s' % (
            target, '/' + subtarget if subtarget else '', p.stderr.strip()[-2000:]))
    out['FILES'] = re.findall(r'"([^"]+)"', out.get('FILES', ''))
    out['KCONFIG'] = [f for f in out.get('KCONFIG', '').split()
                      if not f.startswith(os.path.join(TOPDIR, 'env') + os.sep)]
    return out


def parse_fragment(path):
    """[(lineno, sym, value)] with the line patterns of scripts/kconfig.pl."""
    out = []
    with open(path, errors='replace') as f:
        for n, line in enumerate(f, 1):
            line = line.rstrip('\n')
            m = SET_RE.match(line)
            if m:
                out.append((n, m.group(1), m.group(2)))
                continue
            m = UNSET_RE.match(line)
            if m:
                out.append((n, m.group(1), 'n'))
    return out


def parse_config(path):
    vals = {}
    for _, sym, val in parse_fragment(path):
        vals[sym] = val
    return vals


def same_value(a, b):
    if a == b:
        return True
    try:
        return int(a, 0) == int(b, 0)
    except (TypeError, ValueError):
        return False


def kconfig_index(src):
    """Symbols defined by any Kconfig file of src, those whose definition tests the toolchain,
    and the type of each."""
    defined, tool, types = {}, set(), {}
    for root, dirs, files in os.walk(src):
        dirs[:] = sorted(d for d in dirs if not d.startswith('.'))
        # kconfig's own test cases, which the kernel's Kconfig never sources
        tests = os.path.relpath(root, src).startswith(os.path.join('scripts', 'kconfig', 'tests'))
        for fn in sorted(files):
            if not fn.startswith('Kconfig'):
                continue
            path = os.path.join(root, fn)
            try:
                lines = open(path, errors='replace').read().split('\n')
            except OSError:
                continue
            cur, helpind = None, -1
            for line in lines:
                if helpind != -1:
                    if not line.strip():
                        continue
                    ind = len(line.expandtabs(8)) - len(line.expandtabs(8).lstrip())
                    if helpind is None:
                        helpind = ind
                    if ind >= helpind and ind > 0:
                        continue
                    helpind = -1
                if re.match(r'\s*(?:---)?help(?:---)?\s*$', line):
                    helpind, cur = None, None
                    continue
                m = DEF_RE.match(line)
                if m:
                    cur = m.group(1)
                    defined.setdefault(cur, os.path.relpath(path, src))
                    continue
                if BLOCK_END_RE.match(line):
                    cur = None
                    continue
                if cur and TOOLCHAIN_RE.search(line):
                    tool.add(cur)
                m = TYPE_RE.match(line) if cur and not tests else None
                if m:
                    # arch/<a>/ is read only for ARCH=a, where a symbol may have another type
                    rel = os.path.relpath(path, src).split(os.sep)
                    arch = rel[1] if rel[0] == 'arch' and len(rel) > 2 else None
                    types.setdefault(cur, {}).setdefault(arch, m.group(1))
    return defined, tool, types


def find_toolchain(staging, archpkg, arch):
    if not staging or not archpkg:
        return None
    # the prefix is handed to a make that runs in the prepared kernel tree
    staging = os.path.abspath(staging)
    # the target's own toolchain, else one for the same ARCH: kconfig only probes the
    # compiler's target architecture and version, not CPU tuning
    # TOOLCHAIN_DIR_NAME (rules.mk): toolchain-<arch>_<cpu>[+<subtype>][_<mips64 abi>]_gcc-<ver>_<libc>
    dirs = sorted(glob.glob(os.path.join(staging, 'toolchain-%s_gcc-*' % archpkg)))
    dirs += sorted(glob.glob(os.path.join(staging, 'toolchain-%s_*_gcc-*' % archpkg)))
    dirs += sorted(glob.glob(os.path.join(staging, 'toolchain-%s_*' % arch)))
    for d in dirs:
        # the libc-suffixed name is the one TARGET_CROSS names (e.g. aarch64-openwrt-linux-musl-)
        cands = sorted(glob.glob(os.path.join(d, 'bin', '*-openwrt-linux*-gcc')), key=len, reverse=True)
        for gcc in cands:
            if os.access(gcc, os.X_OK):
                return gcc[:-3]
    return None


class Prep:
    """Prepared kernel sources: one per kernel version, one hard-linked copy per target."""

    def __init__(self, work, dl_dirs):
        self.work, self.dl_dirs = work, dl_dirs
        self.lock = threading.Lock()
        self.locks = {}
        self.done = {}

    def _lock(self, key):
        with self.lock:
            return self.locks.setdefault(key, threading.Lock())

    @staticmethod
    def copy_files(dirs, dst):
        for d in dirs:
            if os.path.isdir(d):
                # --remove-destination: never write through a hard link into the base tree
                p = run(['cp', '-a', '--remove-destination', d.rstrip('/') + '/.', dst + '/'])
                if p.returncode:
                    raise RuntimeError('cp %s: %s' % (d, p.stdout.strip()))

    @staticmethod
    def patch_dir(src, pdir, logf):
        if not os.path.isdir(pdir) or not os.listdir(pdir):
            return
        series = os.path.join(pdir, 'series')
        script = os.path.join(TOPDIR, 'scripts', 'patch-kernel.sh')
        names = [None]
        if os.path.isfile(series) and os.path.getsize(series):
            names = [n for n in (re.sub(r'#.*', '', l).strip() for l in open(series))
                     if re.search(r'[a-zA-Z0-9]', n)]
        for name in names:
            p = run(['sh', script, src, pdir] + ([name] if name else []),
                    env=clean_env({'PATCH': 'patch'}), logf=logf)
            if p.returncode:
                raise RuntimeError('patch failed in %s, see %s:\n%s' % (
                    pdir, logf, '\n'.join(p.stdout.splitlines()[-8:])))

    @staticmethod
    def touched(pdirs):
        files = set()
        for d in pdirs:
            for p in glob.glob(os.path.join(d, '*')):
                try:
                    for line in open(p, errors='replace'):
                        if line.startswith('+++ '):
                            files.add(line[4:].split('\t')[0].strip().split('/', 1)[-1])
                except OSError:
                    pass
        return files

    def base(self, info):
        gen_files = [f for f in info['FILES'] if '/target/linux/generic/' in f + '/']
        pdirs = (info['BACKPORT'], info['PENDING'], info['HACK'])
        key = ('base', info['VERSION'], tuple(gen_files), pdirs)
        with self._lock(key):
            if key in self.done:
                return self.done[key]
            tar = next((os.path.join(d, info['SOURCE']) for d in self.dl_dirs
                        if os.path.isfile(os.path.join(d, info['SOURCE']))), None)
            if not tar:
                raise RuntimeError('%s not found in %s (make target/linux/download)' % (
                    info['SOURCE'], ' '.join(self.dl_dirs)))
            top = os.path.join(self.work, 'linux-%s-base' % info['VERSION'])
            shutil.rmtree(top, ignore_errors=True)
            os.makedirs(top)
            log('kconfig-check: unpacking %s and applying the generic patches' % info['SOURCE'])
            p = run(['tar', '-C', top, '-xf', tar])
            if p.returncode:
                raise RuntimeError('tar %s: %s' % (tar, p.stdout))
            src = os.path.join(top, os.listdir(top)[0])
            logf = os.path.join(self.work, 'patch-%s-generic.log' % info['VERSION'])
            self.copy_files(gen_files, src)
            for d in pdirs:
                self.patch_dir(src, d, logf)
            self.done[key] = (src, self.touched(pdirs))
            return self.done[key]

    def target(self, name, info):
        tgt_files = [f for f in info['FILES'] if '/target/linux/generic/' not in f + '/']
        key = ('target', info['VERSION'], tuple(info['FILES']), info['BACKPORT'],
               info['PENDING'], info['HACK'], info['PATCH'])
        with self._lock(key):
            if key in self.done:
                return self.done[key]
            base, touched = self.base(info)
            dst = os.path.join(self.work, 'linux-%s-%s' % (info['VERSION'], name))
            shutil.rmtree(dst, ignore_errors=True)
            logf = os.path.join(self.work, 'patch-%s-%s.log' % (info['VERSION'], name))
            overlap = False
            for d in tgt_files:
                for root, _, files in os.walk(d):
                    for fn in files:
                        if os.path.relpath(os.path.join(root, fn), d) in touched:
                            overlap = True
            if overlap:
                # the build copies target files before the generic patches: redo all of it
                log('kconfig-check: %s: files overlap generic patches, full preparation' % name)
                os.makedirs(dst)
                tar = next(os.path.join(d, info['SOURCE']) for d in self.dl_dirs
                           if os.path.isfile(os.path.join(d, info['SOURCE'])))
                p = run(['tar', '-C', dst, '-xf', tar, '--strip-components=1'])
                if p.returncode:
                    raise RuntimeError('tar %s: %s' % (tar, p.stdout))
                self.copy_files(info['FILES'], dst)
                for d in (info['BACKPORT'], info['PENDING'], info['HACK']):
                    self.patch_dir(dst, d, logf)
            else:
                p = run(['cp', '-al', base, dst])
                if p.returncode:
                    raise RuntimeError('cp -al: %s' % p.stdout)
                self.copy_files(tgt_files, dst)
            self.patch_dir(dst, info['PATCH'], logf)
            self.done[key] = (dst, kconfig_index(dst), threading.Lock())
            return self.done[key]


def package_overrides(work, kvers, tmpdir):
    """{kver: file}: .config.override as package-metadata.pl writes it when no package is selected."""
    top = os.path.join(TOPDIR, 'package')
    dirs = set()
    for root, _, files in os.walk(top, followlinks=True):
        for fn in files:
            if fn != 'Makefile' and not fn.endswith('.mk'):
                continue
            try:
                text = open(os.path.join(root, fn), errors='replace').read()
            except OSError:
                continue
            if re.search(r'^\s*KCONFIG\s*[:+?]?=', text, re.M):
                d = root
                while d != top and not os.path.isfile(os.path.join(d, 'Makefile')):
                    d = os.path.dirname(d)
                if d != top:
                    dirs.add(d)
    pkginfo = os.path.join(work, 'packageinfo')
    with open(pkginfo, 'w') as f:
        for d in sorted(dirs):
            p = subprocess.run(['make', '-s', '--no-print-directory', '-r', '-C', d, 'DUMP=1',
                                'TOPDIR=' + TOPDIR, 'TMP_DIR=' + tmpdir], env=clean_env(),
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                               universal_newlines=True, errors='replace')
            if p.returncode:
                raise RuntimeError('make -C %s DUMP=1 failed:\n%s' % (d, p.stderr.strip()[-2000:]))
            f.write(p.stdout + '\n')
    out = {}
    for kver in kvers:
        out[kver] = os.path.join(work, 'override-%s' % kver)
        with open(out[kver], 'w') as f:
            p = subprocess.run(['perl', os.path.join(TOPDIR, 'scripts', 'package-metadata.pl'),
                                'kconfig', pkginfo, os.devnull, kver], env=clean_env(),
                               stdout=f, stderr=subprocess.PIPE, universal_newlines=True)
        if p.returncode:
            raise RuntimeError('package-metadata.pl kconfig: %s' % p.stderr)
    return out


def assemble(info, override, out):
    """The kernel .config as Kernel/Configure/Default writes it (without CONFIG_KERNEL_*)."""
    files = info['KCONFIG']
    script = os.path.join(TOPDIR, 'scripts', 'kconfig.pl')
    p = subprocess.run(['perl', script] + ['+'] * (len(files) - 1) + files, env=clean_env(),
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True)
    if p.returncode:
        raise RuntimeError('kconfig.pl: %s' % p.stderr)
    target = p.stdout + '# CONFIG_KALLSYMS_ALL is not set\nCONFIG_KALLSYMS_UNCOMPRESSED=y\n'
    with open(out + '.target', 'w') as f:
        f.write(target)
    p = subprocess.run(['perl', script, 'm+', '+', out + '.target', '/dev/null', override],
                       env=clean_env(), stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                       universal_newlines=True)
    if p.returncode:
        raise RuntimeError('kconfig.pl: %s' % p.stderr)
    lines = [l for l in p.stdout.splitlines() if 'INITRAMFS' not in l]
    lines += ['CONFIG_INITRAMFS_SOURCE=""', '# CONFIG_INITRAMFS_FORCE is not set',
              '# CONFIG_INITRAMFS_PRESERVE_MTIME is not set']
    with open(out, 'w') as f:
        f.write('\n'.join(lines) + '\n')


def confstr(s):
    # scripts/metadata.pm: the Config.in name of a target or subtarget
    return re.sub(r'[/.-]', '_', s)


def read_packageinfo(path):
    """{package: (Source-Makefile, [Kernel-Config items])} from tmp/.packageinfo."""
    out, pkg, mk = {}, None, None
    with open(path, errors='replace') as f:
        for line in f:
            if line.startswith('Source-Makefile:'):
                mk = line.split(':', 1)[1].strip()
            elif line.startswith('Package:'):
                pkg = line.split(':', 1)[1].strip()
            elif line.startswith('Kernel-Config:') and pkg:
                out[pkg] = (mk, line.split(':', 1)[1].split())
    return out


def kmod_overrides(work, jobs):
    """{(target, sub, kver): (override file, selected packages)} for an OpenWrt .config with
    CONFIG_ALL_KMODS, made by scripts/config/conf --defconfig as make defconfig does."""
    p = run(['make', '-s', '-C', TOPDIR, 'scripts/config/conf', 'prepare-tmpinfo'])
    if p.returncode:
        raise RuntimeError('make prepare-tmpinfo failed:\n%s' % p.stdout.strip()[-2000:])
    pkginfo = os.path.join(TOPDIR, 'tmp', '.packageinfo')
    d = os.path.join(work, 'openwrt')
    os.makedirs(d, exist_ok=True)
    out = {}
    for target, sub, kver, info in jobs:
        name = target + ('/' + sub if sub else '')
        cfg = os.path.join(d, '%s-%s.config' % (kver, confstr(name)))
        seed = ['CONFIG_TARGET_%s=y' % confstr(target), 'CONFIG_TARGET_%s=y' % confstr(name),
                'CONFIG_ALL_KMODS=y'] + (['CONFIG_TESTING_KERNEL=y'] if info['TESTINGRUN'] else [])
        with open(cfg + '.seed', 'w') as f:
            f.write('\n'.join(seed) + '\n')
        p = run([os.path.join(TOPDIR, 'scripts', 'config', 'conf'), '--defconfig=' + cfg + '.seed',
                 '-w', cfg, 'Config.in'], cwd=TOPDIR)
        vals = parse_config(cfg) if os.path.isfile(cfg) else {}
        if p.returncode or vals.get('TARGET_' + confstr(name)) != 'y' or (
                info['TESTINGRUN'] and vals.get('TESTING_KERNEL') != 'y'):
            raise RuntimeError('%s: no ALL_KMODS .config for kernel %s:\n%s' % (
                name, kver, p.stdout.strip()[-2000:]))
        with open(cfg + '.override', 'w') as f:
            p = subprocess.run(['perl', os.path.join(TOPDIR, 'scripts', 'package-metadata.pl'),
                                'kconfig', pkginfo, cfg, kver], env=clean_env(),
                               stdout=f, stderr=subprocess.PIPE, universal_newlines=True)
        if p.returncode:
            raise RuntimeError('package-metadata.pl kconfig: %s' % p.stderr)
        out[(target, sub, kver)] = (cfg + '.override', {
            k[len('PACKAGE_'):] for k, v in vals.items() if k.startswith('PACKAGE_') and v in ('y', 'm')})
    return out, read_packageinfo(pkginfo)


def kconf(src, objdir, karch, cross, cfg, goal):
    env = clean_env({'KCONFIG_WARN_UNKNOWN_SYMBOLS': '1'})
    if cross:
        env['STAGING_DIR'] = os.path.dirname(os.path.dirname(os.path.dirname(cross)))
    cmd = ['make', '-s', '-C', src, 'O=' + objdir, 'ARCH=' + karch, 'KCONFIG_CONFIG=' + cfg, goal]
    if cross:
        cmd.insert(-1, 'CROSS_COMPILE=' + cross)
    return run(cmd, env=env)


def arch_types(types, karch):
    """{symbol: type} as the kconfig of ARCH=karch reads it."""
    return {s: t.get(karch, t.get(None)) for s, t in types.items() if t.get(karch, t.get(None))}


def missing_in(src, objdir, karch, cross, cfg):
    """{symbol: kconfig default} for what conf asks for in cfg, and the symbols whose value
    in cfg conf drops as invalid."""
    new = kconf(src, objdir, karch, cross, cfg, 'listnewconfig')
    # the build runs syncconfig, which asks as oldconfig does; stdin is /dev/null here
    shutil.copy(cfg, cfg + '.oldconfig')
    ask = kconf(src, objdir, karch, cross, cfg + '.oldconfig', 'oldconfig')
    if new.returncode or ask.returncode:
        raise RuntimeError('kconfig failed:\n%s' % (new.stdout + ask.stdout)[-3000:])
    missing, asks = {}, asked(ask.stdout)
    for line in new.stdout.splitlines():
        m = SET_RE.match(line) or UNSET_RE.match(line)
        if m and m.group(1) in asks:
            missing[m.group(1)] = m.group(2) if m.re is SET_RE else 'n'
    return missing, set(INVALID_RE.findall(ask.stdout))


def check_one(prep, work, staging, overrides, kmods, job):
    target, sub, kver, info = job
    name = target + ('/' + sub if sub else '')
    src, (defined, tool, types), olock = prep.target(target, info)
    tag = re.sub(r'[^A-Za-z0-9_.-]', '_', '%s-%s-%s' % (kver, name, info['KARCH']))
    cfg = os.path.join(work, 'cfg', tag + '.config')
    os.makedirs(os.path.dirname(cfg), exist_ok=True)
    assemble(info, overrides[kver], cfg)
    cross = find_toolchain(staging, info['ARCHPKG'], info['ARCH'])
    objdir = src + '.obj-' + info['KARCH']
    kcfg = os.path.join(work, 'cfg', tag + '.kmods.config')
    kover, kpkgs = kmods[(target, sub, kver)]
    assemble(info, kover, kcfg)
    try:
        with olock:
            missing, _ = missing_in(src, objdir, info['KARCH'], cross, cfg)
            shutil.copy(cfg, cfg + '.olddef')
            old = kconf(src, objdir, info['KARCH'], cross, cfg + '.olddef', 'olddefconfig')
            if old.returncode:
                raise RuntimeError('kconfig failed:\n%s' % old.stdout[-3000:])
            # what only the KCONFIG of the selected kernel module packages makes asked
            kmissing, kinvalid = missing_in(src, objdir, info['KARCH'], cross, kcfg)
            kmissing = {s: v for s, v in kmissing.items() if s not in missing}
    except RuntimeError as e:
        raise RuntimeError('%s: %s' % (name, e))
    unknown = set(UNKNOWN_RE.findall(old.stdout))
    return {'name': name, 'target': target, 'sub': sub, 'kver': kver, 'info': info,
            'requested': parse_config(cfg), 'result': parse_config(cfg + '.olddef'),
            'missing': missing, 'kmissing': kmissing, 'kinvalid': kinvalid, 'kpkgs': kpkgs,
            'types': arch_types(types, info['KARCH']),
            'unknown': unknown, 'defined': defined, 'tool': tool, 'cross': cross}


def owner_of(path):
    rel = os.path.relpath(path, os.path.join(TOPDIR, 'target', 'linux'))
    parts = rel.split(os.sep)
    return 'generic' if parts[0] == 'generic' else '/'.join(parts[:-1])


def version_filter(kver, items):
    """The KCONFIG items scripts/package-metadata.pl keeps for kernel kver (@lt6.12 etc.)."""
    num = lambda v: tuple((int(x) for x in v.split('.')) if re.match(r'^\d+(\.\d+)+$', v) else ())
    ops = {'lt': lambda a, b: a < b, 'le': lambda a, b: a <= b, 'gt': lambda a, b: a > b,
           'ge': lambda a, b: a >= b, 'eq': lambda a, b: a == b, 'ne': lambda a, b: a != b}
    out = []
    for item in items:
        m = re.search(r'@(lt|le|gt|ge|eq|ne)(\d+(?:\.\d+)+)\b', item)
        if m:
            item = item[:m.start()] + item[m.end():]
            pad = lambda t: (t + (0, 0, 0, 0))[:4]
            if num(kver) and not ops[m.group(1)](pad(num(kver)), pad(num(m.group(2)))):
                continue
        out.append(item)
    return out


def kconfig_lines(makefile, sym):
    """file:line of each CONFIG_sym in the package's directory and the *.mk files it includes."""
    files = sorted(glob.glob(os.path.join(TOPDIR, 'include', '*.mk')))
    files += sorted(glob.glob(os.path.join(TOPDIR, 'target', 'linux', '*', 'modules.mk')))
    files += sorted(glob.glob(os.path.join(TOPDIR, 'target', 'linux', '*', 'modules', '*.mk')))
    top = os.path.dirname(os.path.join(TOPDIR, makefile))
    for root, dirs, fns in os.walk(top):
        dirs[:] = sorted(d for d in dirs if d not in ('src', 'files', 'patches'))
        files += [os.path.join(root, f) for f in sorted(fns) if f == 'Makefile' or f.endswith('.mk')]
    pat = re.compile(r'\bCONFIG_%s\b' % re.escape(sym))
    hits = []
    for path in files:
        try:
            for n, line in enumerate(open(path, errors='replace'), 1):
                if pat.search(line):
                    hits.append('%s:%d' % (os.path.relpath(path, TOPDIR), n))
        except OSError:
            pass
    return ', '.join(hits) or makefile


def kmod_types(packages, selected, types, kver):
    """[(package, symbol, value, where)] for KCONFIG values the symbol's type does not take."""
    out = []
    for pkg in sorted(selected & set(packages)):
        mk, items = packages[pkg]
        for item in version_filter(kver, items):
            sym, sep, val = item.partition('=')
            sym = sym[len('CONFIG_'):] if sym.startswith('CONFIG_') else sym
            # package-metadata.pl writes m for a symbol without a value
            val = val if sep else 'm'
            if sym in types and not re.fullmatch(VALID[types[sym]], val):
                out.append((pkg, sym, val, kconfig_lines(mk, sym)))
    return out


def analyse(runs, all_users, kernel_opts, generic_complete, packages):
    findings = []

    def add(owner, kver, cls, sym, detail, counts=False):
        findings.append({'owner': owner, 'kernel': kver, 'class': cls, 'symbol': 'CONFIG_' + sym,
                         'detail': detail, 'counts': counts})

    skip = lambda s: s in kernel_opts or 'INITRAMFS' in s
    suppressed = [0]
    frags = {}
    for r in runs:
        for f in r['info']['KCONFIG']:
            frags.setdefault((r['kver'], f), []).append(r)
    # static checks per fragment: DUPLICATE, REDUNDANT
    seen_files = {}
    for kver, f in sorted(frags):
        lines = parse_fragment(f)
        rel = os.path.relpath(f, TOPDIR)
        first = {}
        for n, sym, _ in lines:
            if sym in first:
                add(owner_of(f), kver, 'DUPLICATE', sym, '%s:%d and :%d' % (rel, first[sym], n))
            first[sym] = n
        seen_files[(kver, f)] = lines
    for r in runs:
        files = r['info']['KCONFIG']
        before = {}
        for i, f in enumerate(files):
            vals = {}
            for n, sym, val in seen_files[(r['kver'], f)]:
                vals[sym] = (n, val)
            if i:
                for sym, (n, val) in vals.items():
                    if sym in before and same_value(before[sym][1], val):
                        add(owner_of(f), r['kver'], 'REDUNDANT', sym, '%s:%d repeats %s:%d (%s)' % (
                            os.path.relpath(f, TOPDIR), n, os.path.relpath(before[sym][0], TOPDIR),
                            before[sym][2], val))
            for sym, (n, val) in vals.items():
                before[sym] = (f, val, n)
    # dynamic checks per line, over the subtargets using the fragment
    for (kver, f), users in sorted(frags.items()):
        owner = owner_of(f)
        rel = os.path.relpath(f, TOPDIR)
        total = all_users.get((kver, f), len(users))
        if owner == 'generic' and not generic_complete.get(kver):
            # targets still on another kernel use symbols the generic config keeps for them
            log('kconfig-check: generic config-%s: DEAD/INEFFECTIVE not judged, not every '
                'target uses kernel %s' % (kver, kver))
            continue
        if len(users) < total:
            # a shared line is judged over all subtargets using it: not all were checked
            suppressed[0] += 1
            continue
        last = {}
        for n, sym, val in seen_files[(kver, f)]:
            last[sym] = (n, val)
        for sym, (n, val) in sorted(last.items()):
            if skip(sym):
                continue
            if all(sym in r['unknown'] for r in users):
                # whether kconfig knows a symbol does not depend on the compiler
                where = users[0]['defined'].get(sym)
                why = ('unknown symbol' if not where else
                       'not in the kconfig of ARCH=%s, defined in %s' % (
                           ','.join(sorted({r['info']['KARCH'] for r in users})), where))
                add(owner, kver, 'DEAD', sym, '%s:%d %s' % (rel, n, why))
                continue
            host = any(not r['cross'] for r in users) and any(sym in r['tool'] for r in users)
            mark = ' [toolchain-dependent, host compiler]' if host else ''
            final = [r for r in users if r['requested'].get(sym) is not None
                     and same_value(r['requested'][sym], val) and sym not in r['unknown']]
            final = [r for r in final if _last_file(r, sym) == f]
            if not final:
                continue
            bad = [r for r in final if not same_value(r['result'].get(sym, 'n'), val)]
            if bad and len(bad) == len(final):
                got = sorted({r['result'].get(sym, 'unset (not visible)') for r in bad})
                add(owner, kver, 'INEFFECTIVE', sym, '%s:%d requests %s, kconfig sets %s%s' % (
                    rel, n, val, '/'.join(got), mark))
    # MISSING and KMOD-MISSING, per subtarget, folded into the target when all its subtargets
    # miss it
    bytarget = {}
    for r in runs:
        bytarget.setdefault((r['kver'], r['target']), []).append(r)
    for (kver, target), rs in sorted(bytarget.items()):
        for key, cls in (('missing', 'MISSING'), ('kmissing', 'KMOD-MISSING')):
            for sym in sorted(set().union(*(r[key] for r in rs))):
                if skip(sym):
                    continue
                has = [r for r in rs if sym in r[key]]
                host = any(not r['cross'] and sym in r['tool'] for r in has)
                mark = ' [toolchain-dependent, host compiler]' if host else ''
                dflt = '/'.join(sorted({r[key][sym] for r in has}))
                if key == 'kmissing' and any(sym in r['kinvalid'] for r in has):
                    mark += ' [a package value kconfig drops as invalid]'
                if len(has) == len(rs) and len(rs) > 1 or not rs[0]['sub']:
                    add(target, kver, cls, sym, 'no value, kconfig default %s%s' % (dflt, mark),
                        counts=not host)
                else:
                    for r in has:
                        add(r['name'], kver, cls, sym, 'no value, kconfig default %s%s' % (
                            r[key][sym], mark), counts=not host)
    # KMOD-TYPE, per package line over the subtargets selecting the package
    bad = {}
    for r in runs:
        for pkg, sym, val, where in kmod_types(packages, r['kpkgs'], r['types'], r['kver']):
            bad.setdefault((pkg, r['kver'], sym, val, r['types'][sym], where), []).append(r)
    for (pkg, kver, sym, val, typ, where), rs in sorted(bad.items()):
        dropped = [r for r in rs if sym in r['kinvalid']]
        add(pkg, kver, 'KMOD-TYPE', sym, '%s for a %s symbol, %s; %s' % (
            val, typ, where, 'kconfig drops it in %d of %d subtargets' % (len(dropped), len(rs))
            if dropped else 'another value replaces it in all %d subtargets' % len(rs)),
            counts=True)
    if suppressed[0]:
        log('kconfig-check: DEAD/INEFFECTIVE not judged for %d shared fragments: '
            'not all of their subtargets were checked' % suppressed[0])
    # REDUNDANT is found once per fragment pair and subtarget: fold duplicates
    uniq, out = set(), []
    for x in findings:
        k = (x['owner'], x['kernel'], x['class'], x['symbol'], x['detail'])
        if k not in uniq:
            uniq.add(k)
            out.append(x)
    return out


def _last_file(r, sym):
    """The fragment whose line for sym is the one in effect for run r."""
    lastf = None
    for f in r['info']['KCONFIG']:
        if sym in fragment_symbols(f):
            lastf = f
    return lastf


_frag_cache = {}


def fragment_symbols(f):
    if f not in _frag_cache:
        _frag_cache[f] = {s for _, s, _ in parse_fragment(f)}
    return _frag_cache[f]


def fix_places(runs, all_users, kernel_opts):
    """{fragment: {symbol: default}}: where --fix writes each KMOD-MISSING symbol, and
    {symbol: reason} for those it leaves."""
    frags, used = {}, {}
    for kver, f in all_users:
        frags.setdefault(kver, []).append(f)
    for r in runs:
        for f in r['info']['KCONFIG']:
            used[(r['kver'], f)] = used.get((r['kver'], f), 0) + 1
    out, skipped = {}, {}
    for r in runs:
        files = r['info']['KCONFIG']
        for sym, dflt in r['kmissing'].items():
            if sym in kernel_opts or 'INITRAMFS' in sym:
                continue
            if sym in r['kinvalid']:
                # a "not set" line would not stay: kconfig.pl m+ puts the package value over it
                skipped[sym] = 'a package value kconfig drops as invalid'
                continue
            if not r['cross'] and sym in r['tool']:
                skipped[sym] = 'toolchain-dependent, host compiler'
                continue
            answers = [f for f in frags.get(r['kver'], files)
                       if owner_of(f) != 'generic' and sym in fragment_symbols(f)]
            gen = [f for f in files if owner_of(f) == 'generic']
            # the generic config answers for every subtarget using it: only when all of them
            # were checked and none needs another value (MISSING without packages)
            if not answers and gen and used.get((r['kver'], gen[-1])) == all_users.get((r['kver'], gen[-1])) \
                    and not any(sym in x['missing'] for x in runs if x['kver'] == r['kver']):
                own = 'generic'
            elif not answers:
                own = r['target']
            elif any(owner_of(f).startswith(r['target'] + '/') for f in answers):
                # another subtarget of this target answers it on its own
                own = r['name']
            else:
                own = r['target']
            dst = [f for f in files if owner_of(f) == own] or \
                  [f for f in files if owner_of(f) in (r['name'], r['target'])]
            if dst:
                out.setdefault(dst[-1], {})[sym] = dflt
    return out, skipped


def write_unset(path, syms):
    """Insert "# CONFIG_X is not set" before the first line with a larger key, the order
    scripts/kconfig.pl writes; returns the symbols added."""
    with open(path) as f:
        lines = f.readlines()
    added = sorted(set(syms) - fragment_symbols(path))
    for sym in added:
        key = 'CONFIG_' + sym
        pos = len(lines)
        for i, line in enumerate(lines):
            m = SET_RE.match(line) or UNSET_RE.match(line)
            if m and 'CONFIG_' + m.group(1) > key:
                pos = i
                break
        lines.insert(pos, '# %s is not set\n' % key)
    with open(path, 'w') as f:
        f.writelines(lines)
    _frag_cache.pop(path, None)
    return added


def kernel_options():
    path = os.path.join(TOPDIR, 'config', 'Config-kernel.in')
    try:
        return set(re.findall(r'^\s*config\s+KERNEL_(\w+)', open(path).read(), re.M))
    except OSError:
        return set()


def plan(selected, kernel, tmpdir):
    targets = sorted(d for d in os.listdir(os.path.join(TOPDIR, 'target', 'linux'))
                     if d != 'generic' and os.path.isfile(os.path.join(TOPDIR, 'target', 'linux', d, 'Makefile')))
    want = {}
    for s in selected:
        t, _, sub = s.partition('/')
        if t not in targets:
            raise RuntimeError('no target %s' % t)
        want.setdefault(t, set()).add(sub or None)
    jobs, users, kvers, buildable = [], {}, {}, set()
    for t in targets:
        top = make_dump(t, tmpdir, dump=True)
        if not top.get('PATCHVER'):
            log('kconfig-check: %s: no kernel version, not buildable on this host, skipped' % t)
            continue
        buildable.add(t)
        for v in (top['PATCHVER'], top['TESTING']):
            if v:
                kvers.setdefault(v, set()).add(t)
        vers = []
        if kernel in ('default', 'all'):
            vers.append((top['PATCHVER'], False))
        if kernel in ('testing', 'all') and top['TESTING'] and top['TESTING'] != top['PATCHVER']:
            vers.append((top['TESTING'], True))
        if kernel not in ('default', 'testing', 'all'):
            if top['PATCHVER'] == kernel:
                vers.append((kernel, False))
            elif top['TESTING'] == kernel:
                vers.append((kernel, True))
        subs = top['SUBTARGETS'].split() or [None]
        for kver, testing in vers:
            for sub in subs:
                info = make_dump(t, tmpdir, sub, testing)
                for f in info['KCONFIG']:
                    users[(kver, f)] = users.get((kver, f), 0) + 1
                if t in want and None not in want[t] and sub not in want[t]:
                    continue
                if want and t not in want:
                    continue
                info['TESTINGRUN'] = testing
                jobs.append((t, sub, kver, info))
    return jobs, users, {v: ts == buildable for v, ts in kvers.items()}


def report(findings, show_all, as_json, runs, elapsed, disk):
    order = ['MISSING', 'KMOD-MISSING', 'KMOD-TYPE', 'DEAD'] + (
        ['INEFFECTIVE', 'REDUNDANT', 'DUPLICATE'] if show_all else [])
    findings = [x for x in findings if x['class'] in order]
    findings.sort(key=lambda x: (x['owner'], x['kernel'], order.index(x['class']), x['symbol']))
    counts = {c: sum(x['class'] == c for x in findings) for c in order}
    compilers = {r['name'] + ' ' + r['kver']: r['cross'] + 'gcc' if r['cross'] else 'host'
                 for r in runs}
    if as_json:
        json.dump({'counts': counts, 'findings': findings, 'compilers': compilers,
                   'runs': len(runs), 'seconds': round(elapsed), 'work_bytes': disk},
                  sys.stdout, indent=1)
        print()
    else:
        for x in findings:
            print('%s %s %s %s %s' % (x['owner'], x['kernel'], x['class'], x['symbol'], x['detail']))
    host = sorted(k for k, v in compilers.items() if v == 'host')
    log('kconfig-check: %d subtarget runs, %s; %ds, work dir peak %.1f GiB' % (
        len(runs), ', '.join('%d %s' % (counts[c], c) for c in order), elapsed, disk / 2**30))
    if host:
        log('kconfig-check: host compiler for %d of %d runs (no toolchain in the staging dir): '
            'toolchain-dependent symbols may differ from a real build' % (len(host), len(runs)))
    return 1 if any(x['counts'] for x in findings) else 0


def du(path):
    total, seen = 0, set()
    for root, _, files in os.walk(path):
        for fn in files:
            try:
                st = os.lstat(os.path.join(root, fn))
            except OSError:
                continue
            if st.st_ino not in seen:
                seen.add(st.st_ino)
                total += st.st_blocks * 512
    return total


def selftest():
    """KMOD-MISSING, KMOD-TYPE and --fix on generated trees, with OpenWrt's scripts/config/conf
    as the kernel's conf; exit 1 when a test fails."""
    global TOPDIR
    real, fails = TOPDIR, []
    tmp = tempfile.mkdtemp(prefix='kconfig-check-selftest.')

    def check(name, cond):
        log('kconfig-check: selftest %s: %s' % (name, 'ok' if cond else 'FAIL'))
        if not cond:
            fails.append(name)

    def put(rel, text):
        path = os.path.join(tmp, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, 'w') as f:
            f.write(text)
        return path
    try:
        p = run(['make', '-s', '-C', os.path.join(real, 'scripts', 'config'), 'conf'])
        if p.returncode:
            raise RuntimeError('make -C scripts/config conf: %s' % p.stdout[-2000:])
        TOPDIR = tmp
        os.symlink(os.path.join(real, 'scripts'), os.path.join(tmp, 'scripts'))
        # KMOD-MISSING: kmod-drm's KCONFIG turns DRM on, which makes PANEL visible
        src = os.path.dirname(put('linux/Kconfig', 'config MODULES\n\tbool\n\tdefault y\n\tmodules\n\n'
                                  'config DRM\n\ttristate "drm"\n\nconfig PANEL\n\ttristate "panel"\n'
                                  '\tdepends on DRM\n\nconfig NL\n\tbool "netlink"\n\n'
                                  'config NUM\n\tint "number"\n'))
        # DUMMY as a bool in kconfig's own tests, which the kernel never reads, walked before zz/
        put('linux/scripts/kconfig/tests/t/Kconfig', 'config DUMMY\n\tbool "dummy"\n')
        put('linux/zz/Kconfig', 'config DUMMY\n\ttristate "dummy"\n')
        # KVM: tristate for ARCH=x, bool for ARCH=y (Kconfig files conf does not read here)
        put('linux/arch/x/Kconfig', 'config KVM\n\ttristate "kvm"\n')
        put('linux/arch/y/Kconfig', 'config KVM\n\tbool "kvm"\n')
        put('linux/Makefile', 'listnewconfig oldconfig olddefconfig:\n'
            '\t@KCONFIG_CONFIG=$(KCONFIG_CONFIG) %s --$@ Kconfig\n' % os.path.join(real, 'scripts', 'config', 'conf'))
        gen = put('target/linux/generic/config-9.9', '# CONFIG_DRM is not set\n# CONFIG_NL is not set\nCONFIG_NUM=1\n')
        pkginfo = put('tmp/.packageinfo', 'Source-Makefile: package/drm/Makefile\nPackage: kmod-drm\n'
                      'Kernel-Config: CONFIG_DRM CONFIG_NL CONFIG_NUM=2 CONFIG_NUM=m@lt9.0\n\n')
        put('package/drm/Makefile', 'define KernelPackage/drm\n  KCONFIG:=CONFIG_DRM CONFIG_NL\nendef\n')
        over = {}
        for name, sel in (('none', ''), ('all', 'CONFIG_PACKAGE_kmod-drm=m\n')):
            over[name] = os.path.join(tmp, 'override-' + name)
            with open(over[name], 'w') as f:
                subprocess.run(['perl', os.path.join(real, 'scripts', 'package-metadata.pl'), 'kconfig',
                                pkginfo, put('openwrt-' + name, sel), '9.9'], stdout=f, check=True)

        class Prep1:
            def target(self, name, info):
                return src, kconfig_index(src), threading.Lock()
        info = {'KCONFIG': [gen], 'KARCH': 'x', 'ARCH': 'x', 'ARCHPKG': 'x'}
        r = check_one(Prep1(), tmp, None, {'9.9': over['none']},
                      {('t', None, '9.9'): (over['all'], {'kmod-drm'})}, ('t', None, '9.9', info))
        check('KMOD-MISSING asks nothing without packages', r['missing'] == {})
        # NL: kconfig.pl m+ puts the package's m over "not set", and kconfig drops m for a bool
        check('KMOD-MISSING with all kmods', r['kmissing'] == {'PANEL': 'n', 'NL': 'n'})
        check('KMOD-MISSING dropped value seen', r['kinvalid'] == {'NL'})
        # --fix leaves NL: a "not set" line would lose against the package's m again
        places, skipped = fix_places([r], {('9.9', gen): 1}, set())
        check('--fix leaves a dropped value', places == {gen: {'PANEL': 'n'}} and set(skipped) == {'NL'})
        # KMOD-TYPE: m for a bool; NUM=m only before 9.0
        pkgs = read_packageinfo(pkginfo)
        check('KMOD-TYPE 9.9', kmod_types(pkgs, {'kmod-drm'}, r['types'], '9.9') ==
              [('kmod-drm', 'NL', 'm', 'package/drm/Makefile:2')])
        check('KMOD-TYPE 8.1', [x[1:3] for x in kmod_types(pkgs, {'kmod-drm'}, r['types'], '8.1')] ==
              [('NL', 'm'), ('NUM', 'm')])
        check('KMOD-TYPE unselected', kmod_types(pkgs, set(), r['types'], '9.9') == [])
        kvm = {'kmod-kvm': ('package/drm/Makefile', ['CONFIG_KVM'])}
        types = kconfig_index(src)[2]
        check('KMOD-TYPE skips kconfig tests', types['DUMMY'] == {None: 'tristate'})
        vals = {'kmod-v': ('package/drm/Makefile', ['CONFIG_S=foo', 'CONFIG_S="a b"', 'CONFIG_I=n',
                                                    'CONFIG_I=08', 'CONFIG_H=0x1f', 'CONFIG_B=yes'])}
        check('KMOD-TYPE values as conf takes them', [x[1:3] for x in kmod_types(
            vals, {'kmod-v'}, {'S': 'string', 'I': 'int', 'H': 'hex', 'B': 'bool'}, '9.9')] ==
            [('S', 'foo'), ('I', 'n'), ('I', '08')])
        check('KMOD-TYPE per ARCH', [x[1] for x in kmod_types(kvm, {'kmod-kvm'}, arch_types(types, 'x'), '9.9')] == []
              and [x[1] for x in kmod_types(kvm, {'kmod-kvm'}, arch_types(types, 'y'), '9.9')] == ['KVM'])
        # --fix: X answered nowhere -> generic; Y answered by t1/s2 -> t1/s1; Z by t2 -> t1
        g = put('target/linux/generic/config-9.8', 'CONFIG_A=y\nCONFIG_ZZ=y\n')
        t1 = put('target/linux/t1/config-9.8', 'CONFIG_B=y\n')
        s1 = put('target/linux/t1/s1/config-9.8', '')
        s2 = put('target/linux/t1/s2/config-9.8', '# CONFIG_Y is not set\n')
        t2 = put('target/linux/t2/config-9.8', '# CONFIG_Z is not set\n')
        runs = [{'target': t, 'name': t + ('/' + s if s else ''), 'kver': '9.8', 'cross': None,
                 'info': {'KCONFIG': files}, 'kmissing': dict.fromkeys(syms, 'n'), 'missing': {},
                 'kinvalid': set(), 'tool': set()}
                for t, s, files, syms in (('t1', 's1', [g, t1, s1], 'XYZ'), ('t1', 's2', [g, t1, s2], 'X'),
                                          ('t2', None, [g, t2], 'X'))]
        users = {}
        for x in runs:
            for f in x['info']['KCONFIG']:
                users[('9.8', f)] = users.get(('9.8', f), 0) + 1

        def placed(rs, us):
            return {k: set(v) for k, v in fix_places(rs, us, set())[0].items()}
        check('--fix places', placed(runs, users) == {g: {'X'}, s1: {'Y'}, t1: {'Z'}})
        # not the generic config when a subtarget using it was not checked, or misses X
        # without packages and may need another value
        check('--fix generic only when all checked', placed(runs, {**users, ('9.8', g): 4}).get(t2) == {'X'})
        runs[2]['missing'] = {'X': 'y'}
        check('--fix generic only when no MISSING', placed(runs, users) == {t1: {'X', 'Z'}, s1: {'Y'}, t2: {'X'}})
        runs[2]['missing'] = {}
        places = placed(runs, users)
        for path, syms in places.items():
            write_unset(path, syms)
        check('--fix order', open(g).read() == 'CONFIG_A=y\n# CONFIG_X is not set\nCONFIG_ZZ=y\n'
              and open(t1).read() == 'CONFIG_B=y\n# CONFIG_Z is not set\n')
        check('--fix once', write_unset(g, {'X'}) == [] and open(g).read().count('CONFIG_X') == 1)
    except (RuntimeError, subprocess.CalledProcessError, OSError) as e:
        fails.append(str(e))
        log('kconfig-check: selftest: %s' % e)
    finally:
        TOPDIR = real
        shutil.rmtree(tmp, ignore_errors=True)
    return 1 if fails else 0


def main():
    ap = argparse.ArgumentParser(usage=USAGE, description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--target', action='append', default=[], metavar='T[/S]')
    ap.add_argument('--kernel', default='default', metavar='default|testing|all|X.Y')
    ap.add_argument('--all', action='store_true', help='also report INEFFECTIVE, REDUNDANT, DUPLICATE')
    ap.add_argument('--json', action='store_true')
    ap.add_argument('-j', type=int, default=1, dest='jobs')
    ap.add_argument('--dl-dir', action='append', default=[])
    ap.add_argument('--work-dir')
    ap.add_argument('--staging-dir', default=os.path.join(TOPDIR, 'staging_dir'))
    ap.add_argument('--keep', action='store_true', help='keep the prepared sources')
    ap.add_argument('--fix', action='store_true', help='write the KMOD-MISSING symbols as not set')
    ap.add_argument('--selftest', action='store_true')
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    start = time.time()
    dl = a.dl_dir or [os.environ.get('DL_DIR') or os.path.join(TOPDIR, 'dl')]
    work = a.work_dir or os.path.join(TOPDIR, 'tmp', 'kconfig-check')
    os.makedirs(work, exist_ok=True)
    work = tempfile.mkdtemp(prefix='run.', dir=work)
    global WORK_TMP
    WORK_TMP = os.path.join(work, 'tmp')
    os.makedirs(WORK_TMP)

    def terminate(*_):
        raise KeyboardInterrupt
    signal.signal(signal.SIGTERM, terminate)
    ex = ThreadPoolExecutor(max(1, a.jobs))
    try:
        tmpinfo = os.path.join(work, 'tmpinfo')
        jobs, users, complete = plan(a.target, a.kernel, tmpinfo)
        if not jobs:
            log('kconfig-check: nothing to check')
            return 2
        for src in sorted({j[3]['SOURCE'] for j in jobs}):
            if not any(os.path.isfile(os.path.join(d, src)) for d in dl):
                raise RuntimeError('%s not found in %s (download it, or pass --dl-dir)' % (
                    src, ' '.join(dl)))
        overrides = package_overrides(work, sorted({j[2] for j in jobs}), tmpinfo)
        kmods, packages = kmod_overrides(work, jobs)
        log('kconfig-check: %d subtarget runs, work dir %s' % (len(jobs), work))
        prep = Prep(work, dl)
        runs, errors = [], []

        def one(job):
            if STOP.is_set():
                return None
            try:
                r = check_one(prep, work, a.staging_dir, overrides, kmods, job)
                log('kconfig-check: %s %s done' % (r['name'], r['kver']))
                return r
            except Exception as e:
                errors.append(str(e))
                log('kconfig-check: %s' % e)
                return None
        for f in [ex.submit(one, j) for j in jobs]:
            r = f.result()
            if r:
                runs.append(r)
        disk = du(work)
        findings = analyse(runs, users, kernel_options(), complete, packages)
        rc = report(findings, a.all, a.json, runs, time.time() - start, disk)
        if a.fix:
            places, skipped = fix_places(runs, users, kernel_options())
            for sym, why in sorted(skipped.items()):
                log('kconfig-check: --fix: CONFIG_%s left: %s' % (sym, why))
            for path, syms in sorted(places.items()):
                added = write_unset(path, syms)
                if added:
                    log('kconfig-check: --fix: %s: %s' % (os.path.relpath(path, TOPDIR), ', '.join(
                        s + ('' if syms[s] == 'n' else ' (kconfig default %s)' % syms[s])
                        for s in added)))
        return 2 if errors else rc
    except RuntimeError as e:
        log('kconfig-check: %s' % e)
        return 2
    except KeyboardInterrupt:
        STOP.set()
        log('kconfig-check: interrupted')
        return 130
    finally:
        # running jobs end on their own (or on the terminal's SIGINT), queued ones are skipped
        STOP.set()
        ex.shutdown(wait=True)
        if not a.keep:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == '__main__':
    sys.exit(main())
