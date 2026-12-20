#!/usr/bin/env python3
"""Preflight changed C/C++ translation units under the template_release configuration.

A debug build defines DEBUG_ENABLED/DEV_ENABLED, so a file-scope declaration
placed inside those guards compiles in every debug and test build even when an
unguarded use of it fails in template_release with C2065. This gate builds just
the release objects for the changed translation units through SCons, which uses
the real compiler and the exact flags of a template_release build.

It does not link and does not deploy. Building the objects is enough to catch
config-conditional compile errors in seconds instead of a full release build.

Exit codes: 0 on success, 1 on a release-only compile error, 2 when the check
could not run. C1083/C1087 are compiler file-I/O failures (a missing or
unreadable generated header in the shared godot-cpp/gen cache), not source
regressions, so they are environment failures (exit 2) as well.
"""

import argparse
import re
import subprocess
import sys
from pathlib import Path

SOURCE_EXTS = {".c", ".cpp", ".cc", ".cxx"}
HEADER_EXTS = {".h", ".hh", ".hpp", ".hxx"}
GIT_PATTERNS = ["*.c", "*.cpp", "*.cc", "*.cxx", "*.h", "*.hh", "*.hpp", "*.hxx"]


def log(message: str) -> None:
    print(f"[release-syntax] {message}")


def run(argv, cwd):
    try:
        result = subprocess.run(
            argv,
            cwd=str(cwd),
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
    except OSError as exc:
        return None, str(exc)
    return result, None


def git_text(root, args):
    result, _ = run(["git", "-C", str(root)] + args, root)
    if result is None or result.returncode != 0:
        return ""
    return result.stdout.strip()


def git_paths(root, args):
    result, _ = run(["git", "-C", str(root)] + args, root)
    if result is None or result.returncode != 0:
        return []
    return [line.strip().replace("\\", "/") for line in result.stdout.splitlines() if line.strip()]


def normalize(path: str) -> str:
    return path.replace("\\", "/").lstrip("./").lower()


def classify_failure(interesting):
    """Map filtered SCons lines to (exit code, summary line).

    C1083/C1087 are compiler file-I/O failures, not source regressions. Worktrees
    preflight concurrently through a shared godot-cpp generated-header cache, so
    a transient gap there produces one of these even when the changed TU is clean.
    Any other numbered error still fails closed as a code regression.
    """
    compile_pattern = re.compile(r"error C[0-9]+|error LNK[0-9]+")
    env_pattern = re.compile(r"error C(?:1083|1087)\b")
    compile_errors = [
        line for line in interesting
        if compile_pattern.search(line) and not env_pattern.search(line)
    ]
    if compile_errors:
        return 1, f"FAILED: {len(compile_errors)} release-only compile error(s)."
    if any(env_pattern.search(line) for line in interesting):
        return 2, (
            "ERROR: SCons hit a generated-header/file-I/O failure (C1083/C1087) "
            "through the shared godot-cpp/gen cache. This is an environment "
            "failure, not a compile regression; retry after other builds settle."
        )
    return 2, "ERROR: SCons failed without a compiler diagnostic; the check could not run."


def resolve_base_ref(root, supplied):
    """A worktree branch is checked from where it diverged from the primary branch."""
    if supplied:
        return supplied
    common = git_text(root, ["rev-parse", "--git-common-dir"])
    if common:
        common_path = Path(common)
        if not common_path.is_absolute():
            common_path = root / common_path
        primary_root = common_path.resolve().parent
        if (primary_root / ".git").exists():
            primary_branch = git_text(primary_root, ["branch", "--show-current"])
            head = git_text(root, ["rev-parse", "HEAD"])
            if primary_branch:
                merge_base = git_text(root, ["merge-base", "HEAD", primary_branch])
                if merge_base and merge_base != head:
                    return merge_base
    if git_text(root, ["rev-parse", "--verify", "--quiet", "HEAD~1"]):
        return "HEAD~1"
    return ""


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", default="", help="Repository or worktree root")
    parser.add_argument("--arch", choices=("x86_64", "arm64"), default="x86_64")
    parser.add_argument("--scons", default="scons", help="SCons executable")
    parser.add_argument("--base-ref", default="", help="Git ref to diff for committed changes")
    parser.add_argument("--files", nargs="*", default=[], help="Explicit source paths instead of git detection")
    args = parser.parse_args()

    root = Path(args.root).resolve() if args.root else Path(__file__).resolve().parent.parent
    if not root.is_dir():
        log(f"ERROR: root directory not found at '{root}'.")
        return 2

    changed = []
    if args.files:
        changed = [normalize(path) for path in args.files if path.strip()]
    else:
        base_ref = resolve_base_ref(root, args.base_ref)
        if base_ref:
            changed += git_paths(root, ["diff", "--name-only", "--diff-filter=ACMR", base_ref, "--"] + GIT_PATTERNS)
        changed += git_paths(root, ["diff", "--name-only", "--diff-filter=ACMR", "HEAD", "--"] + GIT_PATTERNS)
        changed += git_paths(root, ["ls-files", "--others", "--exclude-standard", "--"] + GIT_PATTERNS)

    changed = sorted({path for path in changed if path})
    sources = {path for path in changed if Path(path).suffix.lower() in SOURCE_EXTS}

    # A changed header can break an unchanged translation unit. Expand changed
    # headers to the tracked sources that include them by basename.
    header_names = [Path(path).name for path in changed if Path(path).suffix.lower() in HEADER_EXTS]
    if header_names:
        includes = [
            re.compile(r'^\s*#\s*include\s*["<][^">]*' + re.escape(name) + r'[" >]', re.MULTILINE)
            for name in header_names
        ]
        for source in git_paths(root, ["ls-files", "--"] + GIT_PATTERNS):
            normalized = normalize(source)
            if Path(normalized).suffix.lower() not in SOURCE_EXTS:
                continue
            full = root / source
            if not full.is_file():
                continue
            text = full.read_text(encoding="utf-8", errors="replace")
            if any(pattern.search(text) for pattern in includes):
                sources.add(normalized)

    # gdextest compiles test TUs with target=editor, so DEBUG_ENABLED is always
    # defined there; they cannot carry a release-only error into a shipped DLL,
    # and the main SCons build has no template_release objects for them.
    sources = sorted(path for path in sources if not path.startswith("tests/"))

    if not sources:
        log("PASS: no changed C/C++ translation units; nothing to check.")
        return 0

    # SConstruct routes main-build objects under build/obj/ with godot-cpp's
    # OBJSUFFIX (.<platform>.<target>[.dev].<arch>.obj).
    # template_release dev_build=no has no .dev segment.
    suffix = f".windows.template_release.{args.arch}.obj"
    objects = [
        str(Path("build/obj") / Path(path).with_suffix("")).replace("/", "\\") + suffix
        for path in sources
    ]

    log(f"compiling {len(objects)} changed translation unit(s) under template_release...")
    command = [
        args.scons,
        "-Q",
        "platform=windows",
        f"arch={args.arch}",
        "target=template_release",
        "dev_build=no",
    ] + objects
    result, error = run(command, root)
    if result is None:
        log(f"ERROR: could not start scons: {error}")
        return 2

    if result.returncode == 0:
        log("PASS: changed translation units compile under template_release.")
        return 0

    # Surface only what explains the failure; SCons chatter is noise here.
    interesting = [
        line for line in result.stdout.splitlines()
        if re.search(r"error C[0-9]+|error LNK[0-9]+|Compiling shared|scons: \*\*\*", line)
    ]
    for line in interesting:
        log("    " + line.rstrip())

    exit_code, summary = classify_failure(interesting)
    log(summary)
    return exit_code


if __name__ == "__main__":
    sys.exit(main())
