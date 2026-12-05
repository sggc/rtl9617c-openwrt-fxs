#!/usr/bin/env python3
"""Apply narrowly anchored SLIC diagnostics to the pinned aaf9 driver only.

Normal mode updates --source in place. --check uses a temporary copy and never
updates --source. Optional --evidence writes original/patched SHA256, a standard
unified diff and a JSON report. Checks are static; no target compilation or
hardware success is asserted. No SPI/SSP/DMA timing or register writes change.
"""
from __future__ import annotations

import argparse
import difflib
import hashlib
import json
from pathlib import Path
import re
import sys
import tempfile

PINNED_COMMIT = "aaf9adfd00a1fc0f3b5dbd608791d79a2ff02f93"
# Exact Git blob bytes and the verified Windows CRLF checkout of that same blob.
PINNED_LF_SHA256 = "10546a1d7282576ace41eb42703081dbe6406406b6f529ce6acb252dcc1f3d6d"
PINNED_CRLF_SHA256 = "d259ed532054918e19e9dc1f57cda2138d3854eeb3eeae3f118e80110b7b79d8"
PATCH_NAME = "rtl9617c-fxs.c"


def require(condition: bool, message: str) -> None:
    if not condition:
        raise ValueError(message)


def digest(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


PARAM_OLD = '''MODULE_PARM_DESC(force_probe, "Probe ZSI SLIC even without a Device Tree node");
'''
PARAM_NEW = PARAM_OLD + '''
/* Identification diagnostics stop before analog SLIC initialization. */
static bool diagnostic_only = false;
module_param(diagnostic_only, bool, 0444);
MODULE_PARM_DESC(diagnostic_only, "Identify SLIC only, then stop SSP/DMA without analog initialization or device nodes");
'''
TIMEOUT_OLD = '''		udelay(1);
	}
	return -ETIMEDOUT;
}
'''
TIMEOUT_NEW = '''		udelay(1);
	}
	dev_warn(fxs->dev,
		 "PER_SPI timeout: tx=0x%02x write=%u ctrl=0x%08x clk=0x%08x cfg=0x%08x mode=0x%08x\\n",
		 (unsigned int)tx, (unsigned int)is_write, ctrl,
		 readl(fxs->spi + PER_SPI_CLK), readl(fxs->spi + PER_SPI_CFG),
		 readl(fxs->spi + PER_SPI_MODE));
	return -ETIMEDOUT;
}
'''
IDENT_OLD = '''	u8 ec_rb = 0;
	const char *name;

	vp_mpi_nops(fxs, 16);
	if (vp_mpi_read(fxs, 0x01, VP886_R_RCNPCN_RD, rcn_pcn, 2))
		return -ENODEV;

	vp_mpi_w1(fxs, 0x01, VP886_R_EC_WR, 0x03);
	vp_mpi_read(fxs, 0x01, VP886_R_EC_RD, &ec_rb, 1);
'''
IDENT_NEW = '''	u8 ec_rb = 0;
	const char *name;
	int ret;

	vp_mpi_nops(fxs, 16);
	ret = vp_mpi_read(fxs, 0x01, VP886_R_RCNPCN_RD, rcn_pcn, 2);
	dev_info(fxs->dev, "SLIC RCNPCN read ret=%d\\n", ret);
	if (ret)
		return ret;
	dev_info(fxs->dev, "SLIC RCNPCN raw: RCN=0x%02x PCN=0x%02x\\n",
		 (unsigned int)rcn_pcn[0], (unsigned int)rcn_pcn[1]);

	ret = vp_mpi_w1(fxs, 0x01, VP886_R_EC_WR, 0x03);
	dev_info(fxs->dev, "SLIC EC write value=0x03 ret=%d\\n", ret);
	if (ret)
		return ret;
	ret = vp_mpi_read(fxs, 0x01, VP886_R_EC_RD, &ec_rb, 1);
	dev_info(fxs->dev, "SLIC EC read ret=%d\\n", ret);
	if (ret)
		return ret;
	dev_info(fxs->dev, "SLIC EC raw=0x%02x\\n", (unsigned int)ec_rb);
'''
PINMUX_OLD = '''	fxs->saved_mux1  = readl(fxs->pinctrl + 0x04);
	fxs->saved_gpio2 = readl(fxs->pinctrl + 0x18);
	writel(fxs->saved_mux1 | BIT(4) | BIT(6), fxs->pinctrl + 0x04);
	writel(fxs->saved_gpio2 & ~(0x0000000fU | 0x00000fc0U), fxs->pinctrl + 0x18);
'''
PINMUX_NEW = '''	fxs->saved_mux1  = readl(fxs->pinctrl + 0x04);
	fxs->saved_gpio2 = readl(fxs->pinctrl + 0x18);
	dev_info(dev, "SLIC pinmux before: mux1=0x%08x gpio2=0x%08x\\n",
		 readl(fxs->pinctrl + 0x04), readl(fxs->pinctrl + 0x18));
	writel(fxs->saved_mux1 | BIT(4) | BIT(6), fxs->pinctrl + 0x04);
	writel(fxs->saved_gpio2 & ~(0x0000000fU | 0x00000fc0U), fxs->pinctrl + 0x18);
	dev_info(dev, "SLIC pinmux after: mux1=0x%08x gpio2=0x%08x\\n",
		 readl(fxs->pinctrl + 0x04), readl(fxs->pinctrl + 0x18));
'''
GUARD_OLD = '''		if (ret) {
			dev_info(fxs->dev,
				 "no SLIC detected on ZSI bus (RCN=0x%02x PCN=0x%02x EC=0x%02x); "
'''
GUARD_NEW = '''		if (diagnostic_only) {
			dev_info(dev,
				 "SLIC_DIAG diagnostic_only: identification ret=%d RCN=0x%02x PCN=0x%02x EC=0x%02x; stopping before analog initialization\\n",
				 ret, (unsigned int)last_rcn, (unsigned int)last_pcn,
				 (unsigned int)last_ec);
			/* A diagnostic success must still unwind, never bind the device. */
			if (!ret)
				ret = -ENODEV;
			mutex_unlock(&fxs->spi_lock);
			goto err_stop_ssp;
		}
''' + GUARD_OLD
FAILURE_OLD = '''				 "assuming non-FXS hardware (e.g. PT1500-H01)\\n",
				 last_rcn, last_pcn, last_ec);
'''
FAILURE_NEW = '''				 "identification ret=%d\\n",
				 last_rcn, last_pcn, last_ec, ret);
'''
RX_OLD = '''\t\t\tif (rx)
\t\t\t\t*rx = (u8)(r1 & 0xff);
\t\t\tudelay(ZSI_SPI_DELAY_US);
'''
RX_NEW = '''\t\t\tif (rx)
\t\t\t\t*rx = (u8)(r1 & 0xff);
\t\t\tif (diagnostic_only && rx)
\t\t\t\tdev_info(fxs->dev, "PER_SPI RX: r1=0x%08x low8=0x%02x\\n",
\t\t\t\t\t r1, (unsigned int)(u8)(r1 & 0xff));
\t\t\tudelay(ZSI_SPI_DELAY_US);
'''
NOPS_OLD = '''static void vp_mpi_nops(struct rtl9617c_fxs *fxs, int count)
{
\tint i;

\tfor (i = 0; i < count; i++)
\t\tper_spi_byte(fxs, VP886_R_NOOP, true, NULL);
}
'''
NOPS_NEW = '''static void vp_mpi_nops(struct rtl9617c_fxs *fxs, int count)
{
\tint i, ret;

\tfor (i = 0; i < count; i++) {
\t\tret = per_spi_byte(fxs, VP886_R_NOOP, true, NULL);
\t\tif (diagnostic_only)
\t\t\tdev_info(fxs->dev, "SLIC NOP index=%d count=%d ret=%d\\n",
\t\t\t\t i, count, ret);
\t}
}
'''
PATCHES = (
    ("successful-rx-existing-variable", RX_OLD, RX_NEW),
    ("diagnostic-nop-return-codes", NOPS_OLD, NOPS_NEW),
    ("diagnostic-module-parameter", PARAM_OLD, PARAM_NEW),
    ("spi-timeout-register-snapshot", TIMEOUT_OLD, TIMEOUT_NEW),
    ("identification-errors-and-raw-values", IDENT_OLD, IDENT_NEW),
    ("pinmux-readbacks", PINMUX_OLD, PINMUX_NEW),
    ("diagnostic-only-unwind", GUARD_OLD, GUARD_NEW),
    ("identification-failure-reason", FAILURE_OLD, FAILURE_NEW),
)


def strip_c_literals(text: str) -> str:
    """Lex enough C to check delimiters; reject unterminated strings/comments."""
    pattern = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'', re.S)
    clean = pattern.sub(lambda m: "\n" * m[0].count("\n") or " ", text)
    require('/*' not in clean and '*/' not in clean and '"' not in clean and "'" not in clean,
            "unterminated C comment or literal")
    return clean


def function(text: str, name: str) -> str:
    clean = strip_c_literals(text)
    match = re.search(r"^static [^\n]*\b" + re.escape(name) + r"\([^;]*?\)\n\{", clean, re.M)
    require(match is not None, "missing C function: " + name)
    start = clean.index("{", match.start())
    depth = 0
    for index in range(start, len(clean)):
        if clean[index] == "{":
            depth += 1
        elif clean[index] == "}":
            depth -= 1
            if not depth:
                # Locate on original text using lines, as literals shorten columns.
                first = clean.count("\n", 0, match.start())
                last = clean.count("\n", 0, index) + 1
                return "\n".join(text.splitlines()[first:last]) + "\n"
    raise ValueError("unterminated function: " + name)


def static_checks(original: str, patched: str) -> list[str]:
    clean = strip_c_literals(patched)
    stack = []
    pairs = {')': '(', ']': '[', '}': '{'}
    for token in re.findall(r"[()\[\]{}]", clean):
        if token in "([{":
            stack.append(token)
        else:
            require(bool(stack) and stack.pop() == pairs[token], "unbalanced C delimiters")
    require(not stack, "unclosed C delimiters")
    pp = []
    for line in clean.splitlines():
        match = re.match(r"\s*#\s*(if|ifdef|ifndef|elif|else|endif)\b", line)
        if not match:
            continue
        directive = match[1]
        if directive in ("if", "ifdef", "ifndef"):
            pp.append(directive)
        elif directive == "endif":
            require(bool(pp), "unmatched #endif")
            pp.pop()
        else:
            require(bool(pp), "unmatched #else/#elif")
    require(not pp, "unclosed preprocessor condition")
    # Byte-preserve every register write, delay, DMA call and parameter define.
    for label, pattern in (
        ("SPI byte calls", r"\bper_spi_byte\s*\([^;]*;"),
        ("MMIO writes", r"\bwritel\s*\([^;]*;"),
        ("delays", r"\b(?:u|m)delay\s*\([^;]*;|\bmsleep\s*\([^;]*;"),
        ("DMA calls", r"\b(?:dma_\w+|ssp0_dma_\w+)\s*\([^;]*;"),
        ("parameter definitions", r"^#define[^\n]*"),
    ):
        require(re.findall(pattern, original, re.M) == re.findall(pattern, patched, re.M),
                label + " changed")
    for name in ("ssp0_dma_start", "ssp0_dma_stop", "fxs_init_slic_locked",
                 "fxs_powerdown_slic_locked", "vp_mpi_read", "vp_mpi_write"):
        require(function(original, name) == function(patched, name), "protected function changed: " + name)
    nops = function(patched, "vp_mpi_nops")
    require('for (i = 0; i < count; i++) {' in nops and
            nops.count('per_spi_byte(fxs, VP886_R_NOOP, true, NULL)') == 1 and
            'if (diagnostic_only)' in nops, "NOP stream/count changed")
    spi = function(patched, "per_spi_byte")
    require('for (timeout = 0; timeout < 10000; timeout++)' in spi, "SPI poll bound changed")
    require(spi.count("dev_warn(") == 1 and spi.index("dev_warn(") < spi.index("return -ETIMEDOUT;"),
            "missing bounded timeout diagnostic")
    require('ctrl,\n\t\t readl(fxs->spi + PER_SPI_CLK)' in spi,
            "timeout must report final polled CTRL and configured-register readbacks")
    ident = function(patched, "fxs_probe_slic")
    require(ident.count("\tif (ret)\n\t\treturn ret;") == 3,
            "identification transport errors must propagate at all three calls")
    require(ident.index('"SLIC RCNPCN raw:') > ident.index("\t\treturn ret;"), "RCNPCN raw logged before success")
    probe = function(patched, "rtl9617c_fxs_probe")
    guard_start = probe.index("\t\tif (diagnostic_only) {")
    guard_end = probe.index("\n\t\tif (ret) {", guard_start)
    guard = probe[guard_start:guard_end]
    require('if (!ret)\n\t\t\t\tret = -ENODEV;' in guard, "diagnostic success must return failure to unwind")
    require(guard.index("mutex_unlock(&fxs->spi_lock);") < guard.index("goto err_stop_ssp;"),
            "diagnostic path must unlock before cleanup")
    require(probe.index("ret = fxs_probe_slic(") < guard_start < probe.index('led_trigger_register_simple("fxs0"')
            < probe.index("fxs_init_slic_locked(fxs);") < probe.index("cdev_add("),
            "diagnostic guard must precede initialization and node creation")
    require('err_stop_ssp:\n\tssp0_dma_stop(fxs);\nerr_dma:' in probe,
            "cleanup must stop SSP then free DMA and restore pinmux")
    require('static bool diagnostic_only = false;' in patched, "diagnostic mode must default false")
    require('module_param(diagnostic_only, bool, 0444);' in patched, "diagnostic parameter must be read-only bool")
    require('for (attempt = 0; attempt < 4; attempt++)' in probe, "probe attempt count changed")
    return ["C lexical delimiters balanced", "preprocessor conditionals balanced",
            "all MMIO writes, delays, DMA calls and defines unchanged",
            "SSP/DMA and analog initialization function bodies unchanged",
            "three identification errors returned unchanged", "timeout uses final CTRL and read-only CLK/CFG/MODE",
            "diagnostic guard unlocks and unwinds before analog initialization and node creation",
            "original SPI polling and identification retry bounds unchanged"]


def instrument(raw: bytes) -> tuple[bytes, dict, str]:
    original_hash = digest(raw)
    require(original_hash in (PINNED_LF_SHA256, PINNED_CRLF_SHA256),
            "source SHA256 is not the pinned aaf9 LF blob or its verified CRLF checkout: " + original_hash)
    crlf = original_hash == PINNED_CRLF_SHA256
    original = raw.decode("utf-8").replace("\r\n", "\n")
    require(digest(original.encode("utf-8")) == PINNED_LF_SHA256, "normalized source differs from pinned blob")
    for name, old, _ in PATCHES:
        require(original.count(old) == 1, f"original anchor {name} must occur exactly once")
    patched = original
    for name, old, new in PATCHES:
        require(patched.count(old) == 1, f"patch anchor {name} must occur exactly once at application")
        patched = patched.replace(old, new, 1)
    checks = static_checks(original, patched)
    result = patched.replace("\n", "\r\n").encode("utf-8") if crlf else patched.encode("utf-8")
    diff = "".join(difflib.unified_diff(original.splitlines(keepends=True), patched.splitlines(keepends=True),
                                      fromfile="a/" + PATCH_NAME, tofile="b/" + PATCH_NAME))
    require(bool(diff), "empty patch")
    return result, {"schema": 1, "pinned_commit": PINNED_COMMIT,
                    "original_sha256": original_hash, "patched_sha256": digest(result),
                    "original_line_endings": "CRLF" if crlf else "LF",
                    "anchors": [name for name, _, _ in PATCHES], "static_checks": checks,
                    "target_compilation": "not performed", "hardware_validation": "not performed",
                    "static_check_limit": "Lexical and explicit invariants; not a C compiler or kernel type check."}, diff


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, required=True, help="pinned rtl9617c-fxs.c; normal mode patches in place")
    parser.add_argument("--check", action="store_true", help="validate and patch only a temporary copy, leaving source untouched")
    parser.add_argument("--evidence", type=Path, help="new evidence directory; existing evidence files are refused")
    args = parser.parse_args()
    try:
        source = args.source.resolve(strict=True)
        require(source.is_file(), "--source must be a regular file")
        raw = source.read_bytes()
        patched, report, diff = instrument(raw)
        report.update(source=str(source), mode="check" if args.check else "in-place",
                      result="CHECK_PASSED_SOURCE_UNCHANGED" if args.check else "PATCH_APPLIED")
        if args.evidence:
            evidence = args.evidence.resolve()
            names = ("original.sha256", "patched.sha256", "instrument-slic.diff", "instrument-slic.json")
            require(not any((evidence / name).exists() for name in names), "evidence files already exist; use a new directory")
            require(not source.is_relative_to(evidence), "evidence directory must not contain source")
        with tempfile.TemporaryDirectory(prefix="instrument-slic-") as scratch:
            candidate = Path(scratch) / PATCH_NAME
            candidate.write_bytes(raw)
            candidate.write_bytes(patched)
            require(candidate.read_bytes() == patched, "temporary patched copy differs")
            # Re-run all structure/invariant checks against the actual temporary file.
            static_checks(raw.decode("utf-8").replace("\r\n", "\n"),
                          candidate.read_bytes().decode("utf-8").replace("\r\n", "\n"))
        require(source.read_bytes() == raw, "source changed concurrently; refusing to write")
        if args.evidence:
            evidence.mkdir(parents=True, exist_ok=True)
            (evidence / "original.sha256").write_text(report["original_sha256"] + "  original/" + PATCH_NAME + "\n", encoding="utf-8")
            (evidence / "patched.sha256").write_text(report["patched_sha256"] + "  patched/" + PATCH_NAME + "\n", encoding="utf-8")
            (evidence / "instrument-slic.diff").write_text(diff, encoding="utf-8", newline="\n")
            (evidence / "instrument-slic.json").write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
        if not args.check:
            source.write_bytes(patched)
        require(digest(source.read_bytes()) == (report["original_sha256"] if args.check else report["patched_sha256"]),
                "final source hash differs from expected")
        report["result"] = "CHECK_PASSED_SOURCE_UNCHANGED" if args.check else "PATCH_APPLIED"
        print(json.dumps(report, indent=2, ensure_ascii=False))
        return 0
    except (OSError, ValueError, UnicodeError) as exc:
        print("instrument-slic: " + str(exc), file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
