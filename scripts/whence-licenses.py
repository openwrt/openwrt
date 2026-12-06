#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""
Derive the licence of a linux-firmware package from WHENCE.

usage: whence-licenses.py [--strict] <linux-firmware source dir> <install dir>

Every regular file below the install directory is matched by content
against the files WHENCE lists. Prints the SPDX expression covering the
matched files:

    License: <expression>
"""

import argparse
import hashlib
import os
import re
import sys


class Group:
    def __init__(self, driver):
        self.driver = driver
        self.paths = []
        self.spdx = None


def unquote(text):
    return text.strip().replace("\\ ", " ").replace('"', "")


def whence_parse(path):
    groups = []
    driver = ""
    group = Group("")
    closed = None

    with open(path, encoding="utf-8") as whence:
        for line in whence:
            line = line.rstrip("\n")

            if line.startswith("-----"):
                driver = ""
                group = Group("")
                closed = None
                continue

            match = re.match(r"Driver:\s*(.*)", line)
            if match:
                driver = match.group(1)
                group.driver = group.driver or driver
                closed = None
                continue

            match = re.match(r"(?:RawFile|File):\s*(.*)", line)
            if match:
                group.paths.append(unquote(match.group(1)))
                closed = None
                continue

            if re.match(r"Licen[cs]e:", line):
                groups.append(group)
                closed = group
                group = Group(driver)
                continue

            if closed is None:
                continue

            match = re.match(r"SPDX-License-Identifier:\s*(.*)", line)
            if match:
                closed.spdx = match.group(1).strip()
                closed = None

    return groups


def source_files(group, source):
    for path in group.paths:
        full = os.path.join(source, path)
        if not path.endswith("/"):
            yield full
            continue
        for base, _, names in os.walk(full):
            for name in names:
                yield os.path.join(base, name)


def file_digest(path):
    digest = hashlib.sha256()
    with open(path, "rb") as blob:
        for chunk in iter(lambda: blob.read(1 << 20), b""):
            digest.update(chunk)
    return digest.digest()


def installed_files(root):
    for base, _, names in os.walk(root):
        for name in names:
            path = os.path.join(base, name)
            if os.path.isfile(path) and not os.path.islink(path):
                yield path


def origin_groups(origins, name):
    """Identical content may be listed more than once: prefer the entry
    the file was installed from, by path, then by file name."""
    for same in (lambda path: ("/" + name).endswith("/" + path),
                 lambda path: os.path.basename(path) == os.path.basename(name)):
        groups = [group for group, path in origins if same(path)]
        if groups:
            return groups
    return [group for group, path in origins]


def expression(values):
    values = sorted(values)
    if len(values) < 2:
        return "".join(values)
    return " AND ".join("(%s)" % v if " " in v else v for v in values)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--strict", action="store_true",
                        help="fail when a file cannot be resolved")
    parser.add_argument("source")
    parser.add_argument("install")
    args = parser.parse_args()

    problems = []
    installed = {}
    for path in installed_files(args.install):
        installed.setdefault(os.path.getsize(path), []).append(path)

    by_digest = {}
    for group in whence_parse(os.path.join(args.source, "WHENCE")):
        for path in source_files(group, args.source):
            if not os.path.isfile(path) or os.path.getsize(path) not in installed:
                continue
            origin = (group, os.path.relpath(path, args.source))
            by_digest.setdefault(file_digest(path), []).append(origin)

    spdx = set()
    for paths in installed.values():
        for path in paths:
            name = os.path.relpath(path, args.install)
            origins = by_digest.get(file_digest(path))
            if not origins:
                problems.append("%s: not listed in WHENCE" % name)
                continue
            for group in origin_groups(origins, name):
                if not group.spdx:
                    problems.append("%s: no SPDX identifier in WHENCE (%s)" %
                                    (name, group.driver))
                    continue
                spdx.add(group.spdx)

    for problem in problems:
        print("%s: %s" % (os.path.basename(sys.argv[0]), problem), file=sys.stderr)
    if problems and args.strict:
        return 1

    print("License: " + expression(spdx))
    return 0


if __name__ == "__main__":
    sys.exit(main())
