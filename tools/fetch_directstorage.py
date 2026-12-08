#!/usr/bin/env python3
"""Fetch Microsoft DirectStorage runtime packages for either repository layout.

This is the opt-in Python companion to tools/fetch_directstorage.ps1. The
PowerShell script stays the production path for this repository; this variant
exists so the same tool can be copied into a benchmark checkout with a different
runtime pin and different output layout.

Flow:
  1. Resolve a manifest (runtime_versions.json) for the selected version.
  2. Download or reuse the pinned NuGet package, verifying size and base64
     SHA-512 before anything is extracted.
  3. Extract LICENSE.txt, show it, and require an explicit accept decision.
  4. Extract runtime payload into the selected targets.

Layouts are detected but every derived path can be overridden, so dry runs and
A/B staging into scratch directories are possible without touching an active
addon. Exit codes: 0 success, 1 declined or invalid request, 2 environment or
package verification failure.
"""

import argparse
import base64
import datetime
import hashlib
import json
import os
import pydoc
import re
import shutil
import subprocess
import sys
import urllib.error
import urllib.request
import zipfile
from pathlib import Path

DEFAULT_VERSION = "1.3.0"

# The source checkout keeps the addon under project/; a game or benchmark
# checkout keeps it at the repository root.
MANIFEST_RELPATHS = (
    Path("project/addons/directstorage_accelerator/runtime_versions.json"),
    Path("addons/directstorage_accelerator/runtime_versions.json"),
)
ADDON_RELPATHS = (
    Path("project/addons/directstorage_accelerator"),
    Path("addons/directstorage_accelerator"),
)
SDK_RELPATH = Path("thirdparty/directstorage")

DLL_NAMES = ("dstorage.dll", "dstoragecore.dll")
ENTRY_ARCH = {"x64": "x64", "arm64": "ARM64"}
ARCHITECTURES = ("x64", "arm64")
TARGET_CHOICES = ("sdk", "addon", "version-cache", "none", "all")
VERSION_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._+-]*$")
DOWNLOAD_TIMEOUT_SECONDS = 120


class FetchError(Exception):
    """A fatal, user-facing failure with a process exit code."""

    def __init__(self, message, code=2):
        super().__init__(message)
        self.code = code


def step(message):
    print("[directstorage] " + message)


def info(message):
    print("  " + message)


def warn(message):
    print("WARNING: " + message)


def display_path(path, repo_root):
    """Show a path relative to the repo root when possible."""
    try:
        return str(Path(path).resolve().relative_to(repo_root))
    except (ValueError, OSError):
        return str(path)


def safe_component(value, label):
    """Reject version strings that could escape a cache or staging directory."""
    if not isinstance(value, str) or not VERSION_RE.match(value) or ".." in value:
        raise FetchError("Invalid %s: %r" % (label, value), 1)
    return value


def detect_layout(repo_root):
    """Return (layout_name, addon_dir, manifest_path) using known paths."""
    for rel_addon, rel_manifest in zip(ADDON_RELPATHS, MANIFEST_RELPATHS):
        addon_dir = repo_root / rel_addon
        manifest_path = repo_root / rel_manifest
        if addon_dir.is_dir() or manifest_path.is_file():
            return "source" if rel_addon == ADDON_RELPATHS[0] else "addon-only", addon_dir, manifest_path
    return "unknown", None, None


def read_json(path, label):
    try:
        text = Path(path).read_text(encoding="utf-8")
    except OSError as exc:
        raise FetchError("Cannot read %s %s: %s" % (label, path, exc))
    try:
        return json.loads(text)
    except json.JSONDecodeError as exc:
        raise FetchError("Invalid JSON in %s %s: %s" % (label, path, exc))


def write_text_bomless(path, text):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(text)


def read_manifest_entry(manifest_path, version):
    manifest = read_json(manifest_path, "manifest")
    if not isinstance(manifest, dict):
        raise FetchError("Manifest must be a JSON object: %s" % manifest_path)
    entry = manifest.get(version)
    if not isinstance(entry, dict):
        known = ", ".join(manifest.keys()) or "none"
        raise FetchError("Unknown DirectStorage version '%s'. Known versions: %s" % (version, known), 1)

    url = str(entry.get("url", "") or "")
    sha512 = str(entry.get("sha512", "") or "")
    if not url.lower().startswith("https://"):
        raise FetchError("Manifest entry '%s' has no https URL." % version)
    if not sha512:
        raise FetchError("Manifest entry '%s' has no SHA-512; refusing to install unverified bytes." % version)
    try:
        size = int(entry.get("size", 0))
    except (TypeError, ValueError):
        size = 0
    if size <= 0:
        raise FetchError("Manifest entry '%s' has no positive size." % version)

    import_lib = bool(entry.get("import_lib", False))
    preview = bool(entry.get("preview", False))
    return {
        "url": url,
        "sha512": sha512,
        "size": size,
        "import_lib": import_lib,
        "preview": preview,
    }


def sha512_base64(path):
    digest = hashlib.sha512()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return base64.b64encode(digest.digest()).decode("ascii")


def package_is_valid(path, size, sha512):
    try:
        if not Path(path).is_file() or Path(path).stat().st_size != size:
            return False
    except OSError:
        return False
    return sha512_base64(path) == sha512


def download_package(url, destination, size, sha512, repo_root):
    destination = Path(destination)
    destination.parent.mkdir(parents=True, exist_ok=True)
    if package_is_valid(destination, size, sha512):
        info("Using cached package: %s" % display_path(destination, repo_root))
        return

    temp_path = destination.with_name(destination.name + ".tmp")
    if temp_path.exists():
        temp_path.unlink()
    info("Downloading %s" % url)
    try:
        request = urllib.request.Request(url, headers={"User-Agent": "dsgd-fetch/1.0"})
        with urllib.request.urlopen(request, timeout=DOWNLOAD_TIMEOUT_SECONDS) as response, open(temp_path, "wb") as out:
            shutil.copyfileobj(response, out, length=1024 * 1024)
    except (OSError, urllib.error.URLError) as exc:
        if temp_path.exists():
            temp_path.unlink()
        raise FetchError("Download failed: %s" % exc)

    try:
        actual_size = temp_path.stat().st_size
        if actual_size != size:
            raise FetchError("Package size mismatch: got %d bytes, expected %d." % (actual_size, size))
        actual_hash = sha512_base64(temp_path)
        if actual_hash != sha512:
            raise FetchError("Package SHA-512 does not match the pinned hash; download discarded.")
        os.replace(temp_path, destination)
    except Exception:
        if temp_path.exists():
            temp_path.unlink()
        raise
    info("Verified SHA-512 and size.")


def _write_bytes_atomic(destination, payload, repo_root):
    destination = Path(destination)
    destination.parent.mkdir(parents=True, exist_ok=True)
    temp_path = destination.with_name(destination.name + ".tmp")
    try:
        temp_path.write_bytes(payload)
        os.replace(temp_path, destination)
    except OSError as exc:
        if temp_path.exists():
            try:
                temp_path.unlink()
            except OSError:
                pass
        raise FetchError(
            "Cannot write %s (is it in use by another process?): %s"
            % (display_path(destination, repo_root), exc)
        )


def extract_license(nupkg, license_path, repo_root):
    try:
        with zipfile.ZipFile(nupkg) as archive:
            payload = archive.read("LICENSE.txt")
    except (OSError, zipfile.BadZipFile, KeyError) as exc:
        raise FetchError("Cannot read LICENSE.txt from the verified package: %s" % exc)
    if not payload:
        raise FetchError("The package license is empty; refusing to install.")
    _write_bytes_atomic(license_path, payload, repo_root)
    info("Package license: %s (%d bytes)" % (display_path(license_path, repo_root), len(payload)))
    try:
        return payload.decode("utf-8")
    except UnicodeDecodeError:
        return payload.decode("utf-8", errors="replace")


def read_license_cache(path):
    if not Path(path).is_file():
        return {}
    cache = read_json(path, "license cache")
    if not isinstance(cache, dict):
        warn("License cache is not a JSON object; ignoring it: %s" % path)
        return {}
    return cache


def save_license_cache(path, cache):
    text = json.dumps(cache, indent=2, sort_keys=True) + "\n"
    write_text_bomless(path, text)


def record_decision(decision_path, accepted):
    write_text_bomless(decision_path, "accept" if accepted else "decline")


def run_license_prompt_ui(license_path, version, decision_path):
    """Display LICENSE.txt and loop until the user types ACCEPT or DECLINE."""
    license_file = Path(license_path)
    if not license_file.is_file():
        raise FetchError("License file not found: %s" % license_file)
    try:
        license_text = license_file.read_text(encoding="utf-8", errors="replace")
    except OSError as exc:
        raise FetchError("Cannot read license file %s: %s" % (license_file, exc))
    if not license_text:
        raise FetchError("The package license is empty; refusing to install.")

    print("")
    print("Microsoft DirectStorage SDK %s" % version)
    print("Read the license below, then type ACCEPT to install or DECLINE to cancel.")
    print("Nothing is extracted into the repository unless you accept.")
    print("")
    if sys.stdin.isatty() and sys.stdout.isatty():
        try:
            pydoc.ttypager(license_text)
        except Exception:
            print(license_text)
    else:
        print(license_text)
    print("")

    while True:
        try:
            answer = input("Type ACCEPT or DECLINE: ")
        except (EOFError, KeyboardInterrupt):
            print("")
            print("No answer recorded; treating as declined.")
            return 1
        normalized = answer.strip().upper()
        if normalized == "ACCEPT":
            record_decision(decision_path, True)
            print("License accepted. You can close this window.")
            return 0
        if normalized == "DECLINE":
            record_decision(decision_path, False)
            print("License declined; nothing was installed.")
            return 1
        print("Please type ACCEPT or DECLINE.")


def decide_license(args, cache, cache_path, version, sha512, license_text):
    license_cache_path = cache_path
    decision_path = Path(args.cache_dir_resolved) / ("decision-%s.txt" % version)
    license_path = Path(args.cache_dir_resolved) / ("license-%s.txt" % version)

    if args.reset_license:
        if version in cache:
            cache.pop(version)
            save_license_cache(license_cache_path, cache)
        if decision_path.exists():
            decision_path.unlink()
        info("Cleared the cached license decision for %s." % version)

    entry = cache.get(version)
    cached_matches = isinstance(entry, dict) and str(entry.get("sha512", "")) == sha512
    cached_accepted = cached_matches and bool(entry.get("accepted", False))
    cached_declined = cached_matches and not bool(entry.get("accepted", False))

    if cached_declined and not args.force_prompt and not args.decision:
        raise FetchError(
            "The %s license was declined previously. Pass --reset-license or "
            "--force-prompt to decide again. Nothing was installed." % version,
            1,
        )

    accepted = False
    if cached_accepted and not args.force_prompt:
        info("License already accepted for %s (hash matches); skipping the prompt." % version)
        accepted = True
    elif args.decision:
        accepted = args.decision == "accept"
        record_decision(decision_path, accepted)
        info("License %s by --decision." % ("accepted" if accepted else "declined"))
    else:
        if decision_path.exists():
            decision_path.unlink()
        if os.name == "nt" and not args.inline_prompt:
            info("Opening the license in a separate console window...")
            cmd = [
                sys.executable,
                str(Path(__file__).resolve()),
                "--license-prompt",
                "--prompt-license-file",
                str(license_path),
                "--prompt-version",
                version,
                "--prompt-decision-file",
                str(decision_path),
            ]
            try:
                proc = subprocess.run(cmd, creationflags=subprocess.CREATE_NEW_CONSOLE, check=False)
                viewer_exit = proc.returncode
            except OSError:
                viewer_exit = run_license_prompt_ui(license_path, version, decision_path)
        else:
            viewer_exit = run_license_prompt_ui(license_path, version, decision_path)

        decision_text = ""
        if decision_path.is_file():
            try:
                decision_text = decision_path.read_text(encoding="utf-8").strip().lower()
            except OSError:
                decision_text = ""

        if decision_text == "accept":
            accepted = True
        elif decision_text == "decline":
            accepted = False
            info("License declined; nothing was installed.")
        else:
            warn(
                "No decision file was written (viewer exit %s); closing or aborting never counts as acceptance."
                % viewer_exit
            )
            raise FetchError("No valid license decision was recorded. Nothing was installed.", 1)

    cache[version] = {
        "accepted": accepted,
        "sha512": sha512,
        "decided_at": datetime.datetime.now(datetime.timezone.utc).isoformat(),
    }
    save_license_cache(license_cache_path, cache)
    if not accepted:
        raise FetchError("Nothing was installed. Re-run with --reset-license or --force-prompt to decide again.", 1)
    return license_path


def parse_targets(raw, layout):
    if raw is None:
        return ["sdk", "addon"] if layout == "source" else ["version-cache"]
    requested = set()
    for part in raw.split(","):
        part = part.strip().lower()
        if part not in TARGET_CHOICES:
            raise FetchError("Unknown target '%s'. Choose from: %s" % (part, ", ".join(TARGET_CHOICES)), 1)
        requested.add(part)
    if "none" in requested:
        if len(requested) > 1:
            raise FetchError("--target none cannot be combined with other targets.", 1)
        return []
    if "all" in requested:
        if len(requested) > 1:
            raise FetchError("--target all cannot be combined with other targets.", 1)
        return ["sdk", "addon", "version-cache"]
    return [name for name in ("sdk", "addon", "version-cache") if name in requested]


def user_path(value, base=None):
    """Resolve a CLI path, optionally anchoring a relative path to base.

    --repo-root is resolved from the caller's current directory; every other
    path option is relative to that one resolved root. This keeps '..' to a
    single place in the command line. Both slash styles are accepted so the
    same command works on Windows and POSIX.
    """
    text = str(value)
    if os.name != "nt":
        text = text.replace("\\", "/")
    path = Path(text).expanduser()
    if not path.is_absolute() and base is not None:
        path = base / path
    return path.resolve()


def build_targets(targets, args, repo_root, addon_dir, version, import_lib):
    """Return (entry_name, destination) pairs plus the version cache dir."""
    plan = []
    arch_list = ARCHITECTURES if args.arch == "all" else (args.arch,)
    addon_bin = args.addon_bin_resolved or (addon_dir / "bin" if addon_dir else None)
    sdk_root = args.sdk_root_resolved or repo_root

    if "sdk" in targets and args.sdk_root_resolved is None and not (repo_root / SDK_RELPATH).parent.is_dir():
        raise FetchError(
            "No SDK tree was detected. Pass --sdk-root (or use --target addon/version-cache).",
            2,
        )
    if "addon" in targets and addon_bin is None:
        raise FetchError("No addon directory was detected. Pass --addon-bin.", 2)
    needs_cache = "version-cache" in targets or args.activate
    if needs_cache and addon_bin is None:
        raise FetchError("Version staging needs an addon bin. Pass --addon-bin.", 2)

    version_cache_dir = addon_bin / ".versions" / version if needs_cache and addon_bin else None

    for arch in arch_list:
        entry_arch = ENTRY_ARCH[arch]
        dll_entries = ["native/bin/%s/%s" % (entry_arch, name) for name in DLL_NAMES]
        for entry in dll_entries:
            basename = entry.rsplit("/", 1)[1]
            if "sdk" in targets:
                plan.append((entry, sdk_root / SDK_RELPATH / "bin" / arch / basename))
            if "addon" in targets:
                plan.append((entry, addon_bin / arch / basename))
            if "version-cache" in targets:
                plan.append((entry, version_cache_dir / arch / basename))
        # The import library is a build input, not an addon payload. Only the
        # sdk sink receives it, matching the PowerShell tool.
        if import_lib and "sdk" in targets:
            lib_entry = "native/lib/%s/dstorage.lib" % entry_arch
            plan.append((lib_entry, sdk_root / SDK_RELPATH / "lib" / arch / "dstorage.lib"))
    return plan, version_cache_dir


def extract_payload(nupkg, plan, version_cache_dir, repo_root):
    try:
        with zipfile.ZipFile(nupkg) as archive:
            for entry, destination in plan:
                try:
                    payload = archive.read(entry)
                except KeyError:
                    raise FetchError("Package is missing %s" % entry)
                if not payload:
                    raise FetchError("Extracted an empty file: %s" % entry)
                _write_bytes_atomic(destination, payload, repo_root)
                info(
                    "Extracted %s -> %s (%d bytes)"
                    % (entry, display_path(destination, repo_root), len(payload))
                )
            if version_cache_dir is not None:
                for name in ("LICENSE.txt", "NOTICES.txt"):
                    try:
                        payload = archive.read(name)
                    except KeyError:
                        continue
                    destination = version_cache_dir / name
                    _write_bytes_atomic(destination, payload, repo_root)
                    info("Extracted %s -> %s" % (name, display_path(destination, repo_root)))
    except (OSError, zipfile.BadZipFile) as exc:
        raise FetchError("Verified package is not a readable zip: %s" % exc)


def write_pending(addon_bin, version, repo_root):
    pending = addon_bin / ".pending.json"
    write_text_bomless(pending, json.dumps({"version": version}) + "\n")
    warn("Staged %s in %s; the editor applies it on the next start." % (version, display_path(pending, repo_root)))


def build_parser():
    parser = argparse.ArgumentParser(
        description="Fetch a pinned Microsoft DirectStorage runtime for either repo layout.",
        epilog=(
            "--repo-root is resolved from the current working directory; other paths "
            "are relative to that root. '..' climbs once in --repo-root, and both / "
            "and \\ work as separators.\n"
            "Examples:\n"
            "  python tools/fetch_directstorage.py --version 1.4.0 --decision accept\n"
            "  python tools/fetch_directstorage.py --repo-root <other-checkout> "
            "--target version-cache --version <version-key> --decision accept\n"
            "  python tools/fetch_directstorage.py --repo-root <other-checkout> "
            "--manifest relative/pin.json --target version-cache "
            "--version <version-key> --decision accept\n"
            "  python tools/fetch_directstorage.py --dry-run --target all"
        ),
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument("--version", default=DEFAULT_VERSION, help="Key in runtime_versions.json (default: %(default)s).")
    parser.add_argument("--repo-root", default="", help="Checkout to operate on; relative to the current directory (default: this script's parent directory).")
    parser.add_argument("--manifest", default="", help="Package pin file, relative to --repo-root. Defaults to the detected checkout's runtime_versions.json.")
    parser.add_argument("--cache-dir", default="", help="Download and license cache, relative to --repo-root. Defaults to <repo-root>/.cache/directstorage.")
    parser.add_argument("--arch", choices=("all",) + ARCHITECTURES, default="all", help="Payload architectures (default: %(default)s).")
    parser.add_argument(
        "--target",
        default=None,
        help="Comma-separated subset of sdk,addon,version-cache, or all/none. Default: source repo -> sdk,addon; addon-only repo -> version-cache.",
    )
    parser.add_argument("--sdk-root", default="", help="Directory containing thirdparty/directstorage, relative to --repo-root.")
    parser.add_argument("--addon-bin", default="", help="Addon bin directory for addon and version-cache targets, relative to --repo-root.")
    parser.add_argument("--decision", choices=("accept", "decline"), default=None, help="Record a license decision without prompting (CI seam).")
    parser.add_argument("--force-prompt", action="store_true", help="Prompt again even when a decision is cached.")
    parser.add_argument("--reset-license", action="store_true", help="Clear the cached decision for this version first.")
    parser.add_argument("--inline-prompt", action="store_true", help="Prompt in the current terminal instead of opening a separate console window on Windows.")
    parser.add_argument("--activate", action="store_true", help="Write .pending.json so the editor activates a staged version-cache on next start.")
    parser.add_argument("--dry-run", action="store_true", help="Resolve layout, manifest and targets, then print the plan without writing.")
    parser.add_argument("--license-prompt", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--prompt-license-file", default="", help=argparse.SUPPRESS)
    parser.add_argument("--prompt-version", default="", help=argparse.SUPPRESS)
    parser.add_argument("--prompt-decision-file", default="", help=argparse.SUPPRESS)
    return parser


def main(argv=None):
    args = build_parser().parse_args(argv)
    try:
        if args.license_prompt:
            if not args.prompt_license_file or not args.prompt_version or not args.prompt_decision_file:
                raise FetchError("Internal --license-prompt requires license, version and decision paths.", 1)
            return run_license_prompt_ui(
                args.prompt_license_file,
                safe_component(args.prompt_version, "version"),
                args.prompt_decision_file,
            )

        version = safe_component(args.version, "version")
        repo_root = user_path(args.repo_root) if args.repo_root else Path(__file__).resolve().parent.parent
        if not repo_root.is_dir():
            raise FetchError("Repository root not found: %s" % repo_root)

        layout, addon_dir, detected_manifest = detect_layout(repo_root)
        manifest_path = user_path(args.manifest, repo_root) if args.manifest else detected_manifest
        if not manifest_path:
            raise FetchError("No runtime_versions.json found. Pass --manifest.")
        if not manifest_path.is_file():
            raise FetchError("Manifest not found: %s" % manifest_path)

        cache_dir = user_path(args.cache_dir, repo_root) if args.cache_dir else repo_root / ".cache" / "directstorage"
        cache_path = cache_dir / "licenses.json"
        packages_dir = cache_dir / "packages"
        nupkg_path = packages_dir / ("%s.nupkg" % version)

        args.cache_dir_resolved = str(cache_dir)
        args.sdk_root_resolved = user_path(args.sdk_root, repo_root) if args.sdk_root else None
        args.addon_bin_resolved = user_path(args.addon_bin, repo_root) if args.addon_bin else None

        targets = parse_targets(args.target, layout)
        package = read_manifest_entry(manifest_path, version)

        step("DirectStorage %s%s" % (version, " (preview)" if package["preview"] else ""))
        info("Layout: %s" % layout)
        info("Manifest: %s" % display_path(manifest_path, repo_root))
        info("Targets: %s" % (", ".join(targets) if targets else "none"))

        plan, version_cache_dir = build_targets(
            targets, args, repo_root, addon_dir, version, package["import_lib"]
        )
        if args.activate and "version-cache" not in targets:
            raise FetchError("--activate requires --target version-cache (or all).", 1)

        if args.dry_run:
            info("Dry run: no files will be written.")
            info("Package: %s (%d bytes)" % (package["url"], package["size"]))
            for entry, destination in plan:
                info("Would extract %s -> %s" % (entry, display_path(destination, repo_root)))
            if args.activate:
                addon_bin = args.addon_bin_resolved or (addon_dir / "bin" if addon_dir else None)
                if addon_bin:
                    info("Would stage: %s" % display_path(addon_bin / ".pending.json", repo_root))
            return 0

        packages_dir.mkdir(parents=True, exist_ok=True)
        cache_dir.mkdir(parents=True, exist_ok=True)
        download_package(package["url"], nupkg_path, package["size"], package["sha512"], repo_root)
        license_text = extract_license(nupkg_path, cache_dir / ("license-%s.txt" % version), repo_root)
        cache = read_license_cache(cache_path)
        decide_license(args, cache, cache_path, version, package["sha512"], license_text)

        extract_payload(nupkg_path, plan, version_cache_dir, repo_root)
        if "sdk" in targets and package["import_lib"]:
            info("Build baseline updated: the import library is now %s." % version)
        elif plan:
            info("Runtime DLLs updated. Import libraries and headers were left untouched.")
        else:
            info("Package verified and cached; no payload files were extracted.")

        if args.activate:
            addon_bin = args.addon_bin_resolved or addon_dir / "bin"
            write_pending(addon_bin, version, repo_root)

        step("DirectStorage %s is ready." % version)
        return 0
    except FetchError as exc:
        print("ERROR: %s" % exc, file=sys.stderr)
        return exc.code


if __name__ == "__main__":
    sys.exit(main())
