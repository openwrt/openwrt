#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# Copyright (C) 2026 Julius Bairaktaris <julius@bairaktaris.de>

"""Check that kernel backports cite a commit of Linus' tree.

A backport (NNN-vX.Y-*.patch or NNN-SS-vX.Y-*.patch) names its upstream commit
in the "From <id> Mon Sep 17 00:00:00 2001" line. When a maintainer rebases a
tree before it is merged, or the patch was taken from the mailing list, that id
does not exist upstream. The commit is then looked up by its subject and author,
and by the author date when that leaves several.

  STALE      the cited id is not upstream, the commit was merged under another
  MISSING    the patch cites no id
  AMBIGUOUS  the cited id is not upstream and the subject is not enough: several
             commits have it, or one by another author
  UNKNOWN    neither the id nor the subject is upstream: the change is not
             merged yet, or was merged under another subject

UNKNOWN is only listed, the others set the exit status to 1.

The lookup needs the history of Linus' tree since the oldest backport, but not
its files. This clone has it and takes 130 MB:

  git clone --bare --filter=tree:0 --shallow-since=2025-01-01 \\
      https://github.com/torvalds/linux linux-commits.git
  scripts/backport-ids.py --linux linux-commits.git [--fix] [PATH...]
"""

from __future__ import annotations

import argparse
import bisect
import email
import email.policy
import email.utils
import re
import subprocess
import sys
from pathlib import Path
from typing import NamedTuple, Optional

TOPDIR = Path(__file__).resolve().parent.parent
PATCH_DIRS = (
    "target/linux/generic/backport-*",
    "target/linux/*/patches-*",
    "target/linux/*/*/patches-*",
    "package/kernel/mac80211/patches/*",
)
BACKPORT = re.compile(r"\d+[a-z]?(-\w+)?-v\d+\.\d+-.*\.patch")
FROM_LINE = re.compile(r"From ([0-9a-f]{7,40}) .*\n")
FROM_DATE = "Mon Sep 17 00:00:00 2001"


class Commit(NamedTuple):
    id: str
    author: str
    date: int
    subject: str


class Result(NamedTuple):
    state: str
    cited: str
    merged: Optional[Commit]
    candidates: list[Commit]


def normalize(subject: str) -> str:
    subject = " ".join(subject.split())
    return re.sub(r"^(\[[^]]*\] ?)+", "", subject).casefold()


class History:
    """The commits reachable from the given refs of a kernel repository."""

    def __init__(self, repo: Path, refs: list[str]) -> None:
        log = subprocess.run(
            ["git", "-C", str(repo), "log", "--format=%H%x00%ae%x00%at%x00%s", *refs, "--"],
            check=True,
            stdout=subprocess.PIPE,
            encoding="utf-8",
            errors="replace",
        ).stdout
        self.by_subject: dict[str, list[Commit]] = {}
        self.ids: list[str] = []
        for line in log.rstrip("\n").split("\n"):
            commit_id, author, date, subject = line.split("\0", 3)
            commit = Commit(commit_id, author.casefold(), int(date), subject)
            self.ids.append(commit_id)
            self.by_subject.setdefault(normalize(subject), []).append(commit)
        self.ids.sort()

    def __contains__(self, commit_id: str) -> bool:
        i = bisect.bisect_left(self.ids, commit_id)
        return i < len(self.ids) and self.ids[i].startswith(commit_id)


def read(path: Path) -> str:
    with path.open(encoding="utf-8", errors="surrogateescape", newline="") as f:
        return f.read()


def check(path: Path, history: History) -> Result:
    text = read(path)
    match = FROM_LINE.match(text)
    cited = match.group(1) if match and match.group(1).strip("0") else ""
    if cited and cited in history:
        return Result("OK", cited, None, [])

    header = email.message_from_string(
        text[match.end() :] if match else text, policy=email.policy.default
    )
    candidates = history.by_subject.get(normalize(str(header["Subject"] or "")), [])
    author = email.utils.parseaddr(str(header["From"] or ""))[1].casefold()
    matches = [c for c in candidates if c.author == author]
    if len(matches) > 1:
        date = email.utils.parsedate_tz(str(header["Date"] or ""))
        time = email.utils.mktime_tz(date) if date else None
        matches = [c for c in matches if c.date == time]
    merged = matches[0] if len(matches) == 1 else None

    if not cited:
        state = "MISSING"
    elif not candidates:
        state = "UNKNOWN"
    else:
        state = "STALE" if merged else "AMBIGUOUS"
    return Result(state, cited, merged, candidates)


def fix(path: Path, commit: Commit) -> None:
    text = read(path)
    match = FROM_LINE.match(text)
    if match:
        text = text[match.end() :]
    with path.open("w", encoding="utf-8", errors="surrogateescape", newline="") as f:
        f.write(f"From {commit.id} {FROM_DATE}\n{text}")


def find_backports(paths: list[Path]) -> list[Path]:
    patches: set[Path] = set()
    for path in paths:
        if path.is_dir():
            dirs = [d for pattern in PATCH_DIRS for d in path.glob(pattern)] or [path]
            patches.update(p for d in dirs for p in d.glob("*.patch") if BACKPORT.fullmatch(p.name))
        else:
            patches.add(path)
    return sorted(patches)


def main() -> int:
    description, _, details = (__doc__ or "").partition("\n")
    parser = argparse.ArgumentParser(
        description=description,
        epilog=details,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument(
        "--linux", type=Path, required=True, metavar="GITDIR", help="repository with Linus' tree"
    )
    parser.add_argument(
        "--ref", action="append", help="ref to look in, can be repeated (default: HEAD)"
    )
    parser.add_argument(
        "--fix", action="store_true", help="write the id of the merged commit into the patch"
    )
    parser.add_argument(
        "path",
        type=Path,
        nargs="*",
        default=[TOPDIR],
        help="OpenWrt tree, patch directory or patch (default: this tree)",
    )
    args = parser.parse_args()
    for path in args.path:
        if not path.exists():
            parser.error(f"{path} does not exist")

    try:
        history = History(args.linux, args.ref or ["HEAD"])
    except subprocess.CalledProcessError as error:
        return error.returncode
    counts: dict[str, int] = {}
    open_issues = 0
    for path in find_backports(args.path):
        state, cited, merged, candidates = check(path, history)
        counts[state] = counts.get(state, 0) + 1
        if state == "OK":
            continue
        commits = [merged] if merged else candidates
        found = ", ".join(f"{c.id} {c.subject}" for c in commits) or "not found"
        print(f"{state}: {path}: {cited or 'no id'} -> {found}")
        if args.fix and merged:
            fix(path, merged)
        elif state != "UNKNOWN":
            open_issues += 1
    print(", ".join(f"{n} {state}" for state, n in sorted(counts.items())) or "no backports found")
    return 1 if open_issues else 0


if __name__ == "__main__":
    sys.exit(main())
