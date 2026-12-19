#!/usr/bin/env python3
"""Assert that third-party workflow actions are pinned to immutable commits."""

from __future__ import annotations

import re
import unittest
from pathlib import Path

WORKFLOWS = Path(__file__).resolve().parents[1] / ".github" / "workflows"
USES_RE = re.compile(r"^\s*uses:\s*(\S+)\s*(?:#\s*(.*))?$")
SHA_RE = re.compile(r"^[0-9a-f]{40}$")
VERSION_RE = re.compile(r"^v\d+\.\d+\.\d+")


def scan() -> tuple[list[tuple[str, int, str, str]], list[tuple[str, int, str, str]]]:
    local: list[tuple[str, int, str, str]] = []
    remote: list[tuple[str, int, str, str]] = []
    for path in sorted(WORKFLOWS.glob("*.yml")):
        for lineno, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
            match = USES_RE.match(line)
            if not match:
                continue
            ref, comment = match.group(1), match.group(2) or ""
            row = (path.name, lineno, ref, comment)
            (local if ref.startswith("./") else remote).append(row)
    return local, remote


class WorkflowPinTests(unittest.TestCase):
    def test_control_pinned_ref_and_local_ref_are_classified_correctly(self) -> None:
        local, remote = scan()
        self.assertTrue(local, "no local reusable workflow uses: line found")
        self.assertTrue(any(name == "release.yml" and ref == "./.github/workflows/gdextest.yml"
                            for name, _, ref, _ in local))
        self.assertTrue(any(name == "cla.yml" and lineno == 31 and "@" in ref
                            and SHA_RE.match(ref.split("@", 1)[1])
                            for name, lineno, ref, _ in remote))
        self.assertEqual({name for name, _, _, _ in local + remote},
                         {"cla.yml", "gdextest.yml", "release.yml"})

    def test_every_remote_uses_ref_is_pinned_to_a_full_commit_sha(self) -> None:
        _, remote = scan()
        offenders = [f"{name}:{lineno}: {ref}"
                     for name, lineno, ref, _ in remote
                     if "@" not in ref or not SHA_RE.match(ref.rsplit("@", 1)[1])]
        self.assertEqual(offenders, [], "remote uses: refs must be pinned to a 40-hex commit")

    def test_every_remote_uses_ref_has_a_same_line_version_comment(self) -> None:
        _, remote = scan()
        missing = [f"{name}:{lineno}: {ref}"
                   for name, lineno, ref, comment in remote if not VERSION_RE.match(comment)]
        self.assertEqual(missing, [], "pinned uses: refs need a same-line # vX.Y.Z comment")


if __name__ == "__main__":
    unittest.main()
