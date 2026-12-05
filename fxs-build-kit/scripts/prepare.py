#!/usr/bin/env python3
"""Prepare an explicitly pinned, clean OpenWrt checkout for PT1570 CU FXS.

Run on the Linux CI builder. This modifies only --openwrt, never a device.
The video feed is excluded. Remaining feeds retain their upstream definitions;
their resolved commits and submodule commits are recorded, so this is not a
claim of fully locked feeds.
"""
from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys

OPENWRT_COMMIT = "d92c331f0666b57ecf1e53d88d1c5ca48c9101ff"
FEED_COMMIT = "370ee78b32cb7b7b230d77c179280efbd075c1c2"
FXS_COMMIT = "aaf9adfd00a1fc0f3b5dbd608791d79a2ff02f93"
FEED_URL = "https://github.com/crysister/rtl9617c-packages.git"
PROFILE = "youhua_pt1570_h10_cu_2p5g"
DTS = "target/linux/rtl9617c/dts/rtl9617c-pt1570-h10-cu.dts"
# Explicit virtual names from the upstream CU defaults, default provider first.
DEFAULT_PACKAGE_PROVIDERS = {
    "tc": ("tc-tiny", "tc-bpf", "tc-full"),
    "mtr": ("mtr-nojson", "mtr-json"),
}
REQUIRED_CONFIG = (
    "TARGET_rtl9617c", "TARGET_rtl9617c_generic",
    "USE_APK", "JSON_OVERVIEW_IMAGE_INFO", "LUCI_LANG_zh_Hans",
    f"TARGET_rtl9617c_generic_DEVICE_{PROFILE}",
    "PACKAGE_audio-support", "PACKAGE_kmod-sound-core",
    "PACKAGE_kmod-rtl9617c-fxs", "PACKAGE_rtl9617c-fxs-tools",
    "PACKAGE_luci-app-firewall", "PACKAGE_luci-app-package-manager",
    "PACKAGE_luci-app-rtl9617c-fxs",
    "PACKAGE_luci-i18n-rtl9617c-fxs-zh-cn",
)
DTS_ADDITION = '\n/* fxs-build-kit: enable the native ZSI driver on the CU target. */\n&fxs {\n\tstatus = "okay";\n};\n'


def run(args: list[str], cwd: Path, *, capture: bool = False) -> str:
    print("+ " + " ".join(args), flush=True)
    result = subprocess.run(args, cwd=cwd, check=True, text=True,
                            stdout=subprocess.PIPE if capture else None)
    return result.stdout.strip() if capture else ""


def digest(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def config_values(text: str) -> dict[str, str]:
    values = {}
    for line in text.splitlines():
        assignment = re.fullmatch(r"CONFIG_([^=\s]+)=(.*)", line)
        disabled = re.fullmatch(r"# CONFIG_(\S+) is not set", line)
        if assignment:
            values[assignment[1]] = assignment[2]
        elif disabled:
            values[disabled[1]] = "n"
    return values


def assert_config(text: str) -> None:
    values = config_values(text)
    missing = ["CONFIG_" + name + "=y" for name in REQUIRED_CONFIG
               if values.get(name) != "y"]
    if missing:
        raise ValueError("defconfig did not select required symbols: " + ", ".join(missing))
    if values.get("PACKAGE_rtl9617c-fxs-v90d", "n") != "n":
        raise ValueError("rtl9617c-fxs-v90d must remain unselected")
    selected = [name for name, value in values.items()
                if name.startswith("TARGET_rtl9617c_generic_DEVICE_") and value == "y"]
    if selected != [f"TARGET_rtl9617c_generic_DEVICE_{PROFILE}"]:
        raise ValueError("expected exactly the PT1570 CU device profile: " + repr(selected))


def pin_feed(text: str) -> str:
    matches = re.findall(r"^(src-\S+\s+rtl9617c\s+.*)$", text, re.M)
    if len(matches) != 1:
        raise ValueError("expected exactly one rtl9617c feed definition")
    text = text.replace(matches[0], f"src-git-full rtl9617c {FEED_URL}^{FEED_COMMIT}")
    # This voice/network image has no video consumers. Even unselected video
    # packages introduced Qt Kconfig cycles when installing entire feeds.
    return "\n".join(line for line in text.splitlines()
                     if not re.match(r"src-\S+\s+video(?:\s|$)", line)) + "\n"


def cu_default_packages(text: str) -> list[str]:
    """Expand the simple COMMON + board package list in the pinned image file."""
    text = text.replace("\\\n", " ")
    common = []
    for operation, value in re.findall(
            r"^RTL9617C_COMMON_PACKAGES\s*(:=|\+=)\s*(.*)$", text, re.M):
        if operation == ":=":
            common = []
        common.extend(value.split("#", 1)[0].split())
    match = re.search(r"^define Device/" + re.escape(PROFILE) + r"\s*\n(.*?)^endef\s*$",
                      text, re.M | re.S)
    if not match:
        raise ValueError("pinned image Makefile lacks the CU profile")
    package_line = re.search(r"^\s*DEVICE_PACKAGES\s*:=\s*(.*)$", match[1], re.M)
    if not package_line or not common:
        raise ValueError("could not expand CU default package list")
    value = package_line[1].replace("$(RTL9617C_COMMON_PACKAGES)", " ".join(common))
    packages = value.split("#", 1)[0].split()
    if not packages or any(not re.fullmatch(r"[A-Za-z0-9_.+\-]+", item) for item in packages):
        raise ValueError("unsupported expression in CU default packages")
    return sorted(set(packages))


def assert_default_packages(text: str, packages: list[str]) -> None:
    values = config_values(text)
    missing = [name for name in packages if not any(
        values.get("PACKAGE_" + provider) == "y"
        for provider in DEFAULT_PACKAGE_PROVIDERS.get(name, (name,)))]
    if missing:
        raise ValueError("CU default packages were lost from defconfig: " + ", ".join(missing))


def check_defconfig_output(text: str) -> None:
    if re.search(r"recursive dependency detected|(?:^|\n)[^\n]*\berror:", text, re.I):
        raise ValueError("Kconfig reported an error despite make's exit status; inspect the defconfig log")


def run_defconfig(root: Path) -> None:
    print("+ make defconfig", flush=True)
    result = subprocess.run(["make", "defconfig"], cwd=root, text=True,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    print(result.stdout, end="", flush=True)
    result.check_returncode()
    check_defconfig_output(result.stdout)


def enable_fxs(text: str) -> str:
    if '"youhua,pt1570-h10-cu-2p5g"' not in text:
        raise ValueError("DTS is not the PT1570 CU board")
    if re.search(r"&fxs\s*\{", text):
        raise ValueError("unexpected existing board FXS override; review it before preparing")
    return text.rstrip() + "\n" + DTS_ADDITION


def prepare(root: Path, config: Path) -> None:
    if not (root / ".git").exists() or not (root / "scripts/feeds").is_file():
        raise ValueError("--openwrt must name an OpenWrt git checkout")
    if run(["git", "rev-parse", "HEAD"], root, capture=True) != OPENWRT_COMMIT:
        raise ValueError("OpenWrt HEAD must be exactly " + OPENWRT_COMMIT)
    if run(["git", "status", "--porcelain", "--untracked-files=no"], root, capture=True):
        raise ValueError("checkout has tracked changes; use a clean checkout")
    for name in (".config", "feeds.conf", ".fxs-build-source.json"):
        if (root / name).exists():
            raise ValueError(f"refusing to overwrite existing {name}; use a clean checkout")
    if (root / "feeds").exists() and any((root / "feeds").iterdir()):
        raise ValueError("feeds directory is not empty; use a fresh checkout")
    template = config.read_text(encoding="utf-8")
    assert_config(template)
    feed_text = pin_feed((root / "feeds.conf.default").read_text(encoding="utf-8"))
    dts_path = root / DTS
    dts_text = enable_fxs(dts_path.read_text(encoding="utf-8"))
    dts_before = digest(dts_path)
    (root / "feeds.conf").write_text(feed_text, encoding="utf-8")
    run(["./scripts/feeds", "update", "-a"], root)
    feed = root / "feeds/rtl9617c"
    if run(["git", "rev-parse", "HEAD"], feed, capture=True) != FEED_COMMIT:
        raise ValueError("rtl9617c feed did not resolve to the pinned commit")
    run(["git", "submodule", "update", "--init", "--recursive"], feed)
    fxs = feed / "rtl9617c-fxs"
    if run(["git", "rev-parse", "HEAD"], fxs, capture=True) != FXS_COMMIT:
        raise ValueError("FXS submodule does not match the reviewed commit")
    # Refresh the package index after initializing nested package repositories.
    run(["./scripts/feeds", "update", "-i", "rtl9617c"], root)
    default_packages = cu_default_packages(
        (root / "target/linux/rtl9617c/image/Makefile").read_text(encoding="utf-8"))
    requested_packages = sorted({DEFAULT_PACKAGE_PROVIDERS.get(name, (name,))[0]
                                 for name in default_packages} | {
        name.removeprefix("PACKAGE_") for name in REQUIRED_CONFIG if name.startswith("PACKAGE_")
    })
    run(["./scripts/feeds", "install", *requested_packages], root)
    dts_path.write_text(dts_text, encoding="utf-8")
    (root / ".config").write_text(template, encoding="utf-8")
    resolved = {}
    for directory in sorted((root / "feeds").iterdir()):
        if directory.is_dir() and (directory / ".git").exists():
            resolved[directory.name] = {
                "commit": run(["git", "rev-parse", "HEAD"], directory, capture=True),
                "submodules": run(["git", "submodule", "status", "--recursive"],
                                  directory, capture=True).splitlines(),
            }
    record = {
        "schema": 1, "openwrt_commit": OPENWRT_COMMIT,
        "rtl9617c_feed_commit": FEED_COMMIT, "fxs_commit": FXS_COMMIT,
        "profile": PROFILE, "config_template_sha256": digest(config),
        "status": "sources-ready-before-defconfig",
        "cu_default_packages": default_packages,
        "requested_feed_packages": requested_packages,
        "default_package_providers": DEFAULT_PACKAGE_PROVIDERS,
        "excluded_feeds": ["video"],
        "board_dts": DTS, "board_dts_before_sha256": dts_before,
        "board_dts_after_sha256": digest(dts_path),
        "board_change": "append &fxs status=okay; no pinmux or analog profile changes",
        "feeds": resolved,
        "scope": "new firmware and matching packages; not old ABI compatibility",
    }
    source_record = root / ".fxs-build-source.json"
    source_record.write_text(json.dumps(record, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    run_defconfig(root)
    final_config = (root / ".config").read_text(encoding="utf-8")
    assert_config(final_config)
    assert_default_packages(final_config, default_packages)
    record["status"] = "configuration-checked"
    record["prepared_config_sha256"] = digest(root / ".config")
    source_record.write_text(json.dumps(record, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    print("Preparation checks passed. Firmware build and hardware validation have NOT run.")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--openwrt", type=Path, required=True)
    parser.add_argument("--config", type=Path,
                        default=Path(__file__).resolve().parents[1] / "configs/pt1570-h10-fxs.config")
    args = parser.parse_args()
    try:
        prepare(args.openwrt.resolve(), args.config.resolve())
    except (ValueError, OSError, subprocess.CalledProcessError) as exc:
        print(f"PREPARE FAILED: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
