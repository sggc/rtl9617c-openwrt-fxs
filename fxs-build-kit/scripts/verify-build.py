#!/usr/bin/env python3
"""Fail closed on missing/inconsistent PT1570 FXS build outputs.

This checks static build artifacts only. It does not establish that the image
boots, the SLIC works, or an APK can be used with a previously installed ABI.
The Linux builder's own host apk tool is required for APK v3 metadata.
"""
from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys

# Same directory as prepare.py, including when invoked outside the kit.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from prepare import (DTS, FEED_COMMIT, FXS_COMMIT, OPENWRT_COMMIT, PROFILE,
                     assert_config, assert_default_packages, digest)

REQUIRED_PACKAGES = (
    "kmod-sound-core", "kmod-rtl9617c-fxs", "rtl9617c-fxs-tools",
    "luci-app-rtl9617c-fxs", "luci-i18n-rtl9617c-fxs-zh-cn",
)


def require_file(path: Path) -> Path:
    if not path.is_file() or path.stat().st_size == 0:
        raise ValueError(f"missing or empty artifact: {path}")
    return path


def read_manifest(text: str) -> dict[str, str]:
    result = {}
    for line in text.splitlines():
        if not line.strip():
            continue
        match = re.fullmatch(r"([A-Za-z0-9_.+\-]+)\s+-\s+(\S+)", line)
        if not match or match[1] in result:
            raise ValueError("invalid/duplicate manifest entry: " + line)
        result[match[1]] = match[2]
    for name in ("kernel", *REQUIRED_PACKAGES):
        if name not in result:
            raise ValueError("manifest lacks " + name)
    if "rtl9617c-fxs-v90d" in result:
        raise ValueError("manifest unexpectedly includes V90d")
    return result


def select_manifest(target: Path, prefix: str, profiles: dict) -> Path:
    device = target / f"{prefix}.manifest"
    if device.exists():
        return require_file(device)
    # Full source builds can leave PROFILE empty and emit a target-wide list.
    # It is safe to associate that list only when the generated profiles also
    # contain exactly our one device; assert_config separately checks .config.
    if set(profiles.get("profiles", {})) != {PROFILE}:
        raise ValueError("global manifest requires exactly the CU device in profiles.json")
    return require_file(target / "openwrt-rtl9617c-generic.manifest")


def scalar(text: str) -> str:
    text = text.strip()
    if text.startswith('"'):
        return json.loads(text)
    if len(text) >= 2 and text[0] == text[-1] == "'":
        return text[1:-1].replace("''", "'")
    return text


def parse_adbdump(text: str) -> dict:
    """Read only info scalars and the scalar dependency array, not all YAML.

    APK's dependency schema serializes each dependency as a single scalar.
    Unknown output shapes fail instead of inferring dependencies from filenames.
    """
    lines = text.splitlines()
    info = {}
    deps = []
    in_info = False
    info_indent = None
    deps_indent = None
    for line in lines:
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        indent = len(line) - len(line.lstrip())
        # apk-tools emits array headers such as "depends: # 3 items".
        token = re.sub(r"\s+#.*$", "", line.strip())
        if not in_info:
            if token == "info:":
                in_info, info_indent = True, indent
            continue
        if indent <= info_indent:
            break
        if deps_indent is not None:
            if token.startswith("- ") and indent >= deps_indent:
                value = scalar(token[2:])
                if not re.fullmatch(r"\S+", value):
                    raise ValueError("unsupported adbdump dependency: " + token)
                deps.append(value)
                continue
            if indent > deps_indent:
                raise ValueError("unsupported nested adbdump dependency format")
            deps_indent = None
        match = re.fullmatch(r"([\w-]+):(?:\s+(.*))?", token)
        if not match:
            continue
        key, value = match[1], match[2]
        if key in ("name", "version", "arch") and value is not None:
            info[key] = scalar(value)
        if key == "depends":
            if value and value != "[]":
                raise ValueError("unsupported inline adbdump dependency format")
            deps_indent = indent
    if not all(info.get(key) for key in ("name", "version", "arch")):
        raise ValueError("apk adbdump lacks info.name/version/arch")
    info["depends"] = deps
    return info


def check_metadata(info: dict, manifest: dict[str, str]) -> None:
    name = info["name"]
    if name not in manifest or info["version"] != manifest[name]:
        raise ValueError(f"APK {name} version does not match image manifest")
    if name.startswith("kmod-"):
        kernel_deps = [dep[len("kernel="):] for dep in info["depends"]
                       if dep.startswith("kernel=")]
        if kernel_deps != [manifest["kernel"]]:
            raise ValueError(f"{name} must depend on kernel={manifest['kernel']}; got {kernel_deps}")
        if info["arch"] == "all":
            raise ValueError(f"{name} unexpectedly has architecture all")
    if name == "kmod-rtl9617c-fxs" and not any(
            re.split(r"[<>=~]", dep, 1)[0] == "kmod-sound-core" for dep in info["depends"]):
        raise ValueError("FXS APK lacks kmod-sound-core dependency")
    if name == "rtl9617c-fxs-tools" and not any(
            re.split(r"[<>=~]", dep, 1)[0] == "kmod-rtl9617c-fxs" for dep in info["depends"]):
        raise ValueError("FXS tools APK lacks its driver dependency")


def git_head(root: Path) -> str:
    return subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=root,
                                   text=True).strip()


def verify(root: Path, apk: Path | None = None) -> Path:
    target = root / "bin/targets/rtl9617c/generic"
    report_path = target / "fxs-build-verification.json"
    # An interrupted later check must never leave a stale PASS report.
    if report_path.exists():
        report_path.unlink()
    source_path = require_file(root / ".fxs-build-source.json")
    source = json.loads(source_path.read_text(encoding="utf-8"))
    for key, wanted in (("openwrt_commit", OPENWRT_COMMIT),
                        ("rtl9617c_feed_commit", FEED_COMMIT),
                        ("fxs_commit", FXS_COMMIT), ("profile", PROFILE)):
        if source.get(key) != wanted:
            raise ValueError("preparation provenance mismatch: " + key)
    for path, expected in ((root, OPENWRT_COMMIT),
                           (root / "feeds/rtl9617c", FEED_COMMIT),
                           (root / "feeds/rtl9617c/rtl9617c-fxs", FXS_COMMIT)):
        if git_head(path) != expected:
            raise ValueError("source checkout moved since preparation: " + str(path))
    if source.get("status") != "configuration-checked":
        raise ValueError("preparation did not finish its configuration checks")
    default_packages = source.get("cu_default_packages")
    if not isinstance(default_packages, list) or not default_packages:
        raise ValueError("preparation provenance lacks the CU default package list")
    final_config = require_file(root / ".config").read_text(encoding="utf-8")
    assert_config(final_config)
    assert_default_packages(final_config, default_packages)
    if digest(root / DTS) != source.get("board_dts_after_sha256"):
        raise ValueError("prepared board DTS changed since preparation")
    required = [require_file(target / name) for name in
                ("config.buildinfo", "feeds.buildinfo", "version.buildinfo", "sha256sums", "profiles.json")]
    version = (target / "version.buildinfo").read_text(encoding="utf-8").strip()
    if OPENWRT_COMMIT[:7] not in version:
        raise ValueError("version.buildinfo does not identify pinned OpenWrt commit")
    feeds_text = (target / "feeds.buildinfo").read_text(encoding="utf-8")
    if FEED_COMMIT not in feeds_text:
        raise ValueError("feeds.buildinfo does not record the pinned RTL9617C feed")
    profiles = json.loads((target / "profiles.json").read_text(encoding="utf-8"))
    if PROFILE not in profiles.get("profiles", {}):
        raise ValueError("profiles.json lacks the CU device")
    prefix = f"openwrt-rtl9617c-generic-{PROFILE}"
    image = require_file(target / f"{prefix}-squashfs-sysupgrade.itb")
    with image.open("rb") as stream:
        if stream.read(4) != b"\xd0\x0d\xfe\xed":
            raise ValueError("sysupgrade ITB lacks FDT/FIT magic")
    manifest_path = select_manifest(target, prefix, profiles)
    manifest = read_manifest(manifest_path.read_text(encoding="utf-8"))
    checksums = {}
    for line in (target / "sha256sums").read_text(encoding="utf-8").splitlines():
        match = re.fullmatch(r"([a-fA-F0-9]{64})\s+\*?(.+)", line)
        if match:
            checksums[match[2].removeprefix("./")] = match[1].lower()
    if checksums.get(image.name) != digest(image):
        raise ValueError("sysupgrade ITB checksum is missing or incorrect")
    if apk is None:
        candidates = (root / "staging_dir/host/bin/apk", root / "staging_dir/host/bin/apk.static")
        apk = next((path for path in candidates if path.is_file()), None)
    if apk is None:
        raise ValueError("builder host apk is missing; pass --apk /path/to/apk")
    require_file(apk)
    # Verify every kmod in the image, plus the required FXS user-space packages.
    package_names = sorted(set(REQUIRED_PACKAGES) | {name for name in manifest if name.startswith("kmod-")})
    package_records = []
    for name in package_names:
        filename = f"{name}-{manifest[name]}.apk"
        candidates = sorted(set((root / "bin").rglob(filename)))
        if not candidates:
            raise ValueError("missing APK output: " + filename)
        hashes = {digest(path) for path in candidates}
        if len(hashes) != 1:
            raise ValueError("conflicting duplicate APK outputs: " + filename)
        package = candidates[0]
        dump = subprocess.check_output([str(apk.resolve()), "adbdump", str(package.resolve())],
                                       cwd=root, text=True)
        info = parse_adbdump(dump)
        if info["name"] != name:
            raise ValueError("APK name metadata differs from filename: " + filename)
        check_metadata(info, manifest)
        package_records.append({"path": str(package.relative_to(root)), "sha256": digest(package), **info})
    kmod_arches = {record["arch"] for record in package_records if record["name"].startswith("kmod-")}
    if len(kmod_arches) != 1:
        raise ValueError("kmod APK architectures differ: " + repr(kmod_arches))
    report = {
        "schema": 1, "static_artifact_checks": "passed",
        "hardware_validation": "not performed", "old_installed_abi_compatibility": "not asserted",
        "source": source, "kernel_package_version": manifest["kernel"],
        "image": {"path": str(image.relative_to(root)), "sha256": digest(image)},
        "manifest": {"path": str(manifest_path.relative_to(root)), "sha256": digest(manifest_path)},
        "buildinfo": {path.name: digest(path) for path in required},
        "packages": package_records,
    }
    report_path.write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    print(f"Static artifact checks passed: {report_path}")
    print("Boot, SLIC, analog line and loopback tests have NOT run. Old ABI compatibility is NOT claimed.")
    return report_path


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--openwrt", type=Path, required=True)
    parser.add_argument("--apk", type=Path, help="use the Linux builder's apk, not the device")
    args = parser.parse_args()
    try:
        verify(args.openwrt.resolve(), args.apk)
    except (ValueError, OSError, subprocess.CalledProcessError) as exc:
        print(f"VERIFY FAILED: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
