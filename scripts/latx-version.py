#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Derive the LATX display version from VERSION and git metadata."""

import argparse
import re
import subprocess
from pathlib import Path


VERSION_TAG_MATCHES = (
    "--match", "[0-9]*.[0-9]*.[0-9]*",
    "--match", "v[0-9]*.[0-9]*.[0-9]*",
)
VERSION_TAG_RE = re.compile(r"^v?\d+\.\d+\.\d+(?:-[0-9A-Za-z][0-9A-Za-z.-]*)?$")
DESCRIBE_SUFFIX_RE = re.compile(r"-\d+-g[0-9a-f]+$")


def run_git(root, *args):
    try:
        result = subprocess.run(
            ["git", "-C", str(root), *args],
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            check=False,
        )
    except OSError:
        return ""
    if result.returncode != 0:
        return ""
    return result.stdout.strip()


def read_base_version(root, explicit_version):
    if explicit_version:
        return explicit_version.strip()
    version_file = root / "VERSION"
    if version_file.is_file():
        return version_file.read_text(encoding="utf-8").strip()
    return ""


def matches_version_series(desc, base_version):
    if not base_version:
        return False
    match = DESCRIBE_SUFFIX_RE.search(desc)
    if match is None:
        return False
    tag = desc[:match.start()]
    if not VERSION_TAG_RE.fullmatch(tag):
        return False
    clean_tag = tag[1:] if tag.startswith("v") else tag
    clean_base = base_version[1:] if base_version.startswith("v") else base_version
    return clean_tag == clean_base or clean_tag.startswith(clean_base + "-")


def resolve_version(root, explicit_version=""):
    root = Path(root).resolve()
    base_version = read_base_version(root, explicit_version)

    if not (root / ".git").exists():
        return base_version or "unknown"

    exact_tag = run_git(root, "describe", "--exact-match", "--tags", *VERSION_TAG_MATCHES)
    if exact_tag and VERSION_TAG_RE.fullmatch(exact_tag):
        return exact_tag

    desc = run_git(root, "describe", "--tags", *VERSION_TAG_MATCHES)
    if desc and matches_version_series(desc, base_version):
        return desc

    sha = run_git(root, "rev-parse", "--short", "HEAD")
    if base_version and sha:
        return f"{base_version}-g{sha}"
    if base_version:
        return base_version
    if sha:
        return sha
    return "unknown"


def main():
    parser = argparse.ArgumentParser(
        description="Print the LATX version string for the given source tree."
    )
    parser.add_argument("--root", type=Path, default=Path("."))
    parser.add_argument("--version", default="")
    arguments = parser.parse_args()
    print(resolve_version(arguments.root, arguments.version))


if __name__ == "__main__":
    main()
