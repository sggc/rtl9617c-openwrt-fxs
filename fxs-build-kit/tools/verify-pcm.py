#!/usr/bin/env python3
"""Independently verify /dev/fxs0 S16_LE evidence at one fixed sample delay.

Usage: python3 verify-pcm.py NEW_OUTPUT_DIR
       python3 verify-pcm.py --self-test

Default acceptance: >=8000 consecutive exact samples, >=95% of the entire
requested TX sequence present in RX, zero mismatches anywhere in that single
aligned overlap, no streaming faults/overruns/underruns, and confirmed cleanup.
Leading RX samples and trailing drain samples are outside the checked window.
No piecewise re-alignment, value-range matching, gain correction or resampling.
The result concerns recorded digital data only, not an independent observation
of the analog line or of the hardware path that produced those files.
"""
from __future__ import annotations

import argparse
import array
import hashlib
import json
import math
from pathlib import Path
import re
import sys

RATE = 8000
SEED = 0x6D2B79F5
SEQUENCE = "xorshift32-mod8191-minus4095-v1"
MAX_FILE_BYTES = 600_000
BOUNDARIES = [
    "Verifies saved digital PCM only; files do not independently attest their hardware origin.",
    "TX is the sequence accepted by write(), not a physical bus capture.",
    "One fixed sample delay; no insertion/deletion repair, piecewise alignment or tolerance.",
    "Leading RX and trailing drain samples outside the overlap are not compared.",
    "Counters are driver streaming snapshots, not independent hardware measurements.",
    "No proof of analog voltage, handset audio, ringing, ALSA API, H.248 or operator service.",
    "Cleanup is driver sysfs readback; process/power loss and a stuck kernel are outside its guarantee.",
]


def sequence_bytes(count: int) -> bytes:
    """Independent Python implementation of the documented unsigned32 sequence."""
    x = SEED
    result = bytearray()
    for _ in range(count):
        x ^= (x << 13) & 0xFFFFFFFF
        x ^= x >> 17
        x ^= (x << 5) & 0xFFFFFFFF
        sample = x % 8191 - 4095
        result.extend(sample.to_bytes(2, "little", signed=True))
    return bytes(result)


def samples(raw: bytes) -> array.array:
    if len(raw) % 2:
        raise ValueError("odd byte count in S16_LE evidence")
    result = array.array("h")
    if result.itemsize != 2:
        raise ValueError("host signed short is not 16 bits")
    result.frombytes(raw)
    if sys.byteorder != "little":
        result.byteswap()
    return result


def counters(text: object) -> dict[str, int]:
    if not isinstance(text, str):
        raise ValueError("missing stats text")
    result = {}
    for name in ("rx_frames", "tx_frames", "rx_overruns", "tx_underruns", "faults"):
        values = re.findall(r"(?:^|\s)" + name + r"=(\d+)(?=\s|$)", text)
        if len(values) != 1:
            raise ValueError("missing/duplicate stats counter: " + name)
        result[name] = int(values[0])
    return result


def verify_data(tx_raw: bytes, rx_raw: bytes, summary: dict, *,
                min_contiguous: int = RATE, min_coverage: float = 0.95,
                max_delay: int = 2 * RATE) -> dict:
    if not (RATE <= min_contiguous <= 30 * RATE):
        raise ValueError("min_contiguous must be 8000..240000 samples")
    if not math.isfinite(min_coverage) or not 0.95 <= min_coverage <= 1:
        raise ValueError("min_coverage must be 0.95..1")
    if not 0 <= max_delay <= 4 * RATE:
        raise ValueError("max_delay must be 0..32000 samples")
    if max(len(tx_raw), len(rx_raw)) > MAX_FILE_BYTES:
        raise ValueError("raw evidence exceeds bounded file size")
    tx, rx = samples(tx_raw), samples(rx_raw)
    reasons = []
    expected = summary.get("requested_samples")
    if type(expected) is not int or not RATE <= expected <= 30 * RATE:
        raise ValueError("requested_samples must be an integer in 8000..240000")
    if (type(summary.get("requested_seconds")) is not int or
            expected != summary["requested_seconds"] * RATE):
        reasons.append("requested duration/sample count inconsistent")
    for key, wanted in (("schema", 1), ("tool", "fxs-pcm-test"),
                        ("status", "CAPTURED_REQUIRES_VERIFICATION"),
                        ("sample_rate", RATE), ("format", "S16_LE mono"),
                        ("sequence", SEQUENCE), ("seed", SEED)):
        if summary.get(key) != wanted:
            reasons.append("unexpected collector metadata: " + key)
    if summary.get("capture_complete") is not True:
        reasons.append("collector did not complete capture")
    if summary.get("restored") is not True:
        reasons.append("collector did not confirm restoration")
    for key in ("signal", "capture_error", "ioctl_errors", "restore_errors"):
        if type(summary.get(key)) is not int or summary[key] != 0:
            reasons.append("collector reported/missed " + key)
    if summary.get("tx_samples") != len(tx) or summary.get("rx_samples") != len(rx):
        reasons.append("raw file lengths differ from collector summary")
    if len(tx) != expected:
        reasons.append("TX was truncated or longer than requested")
    if not rx:
        reasons.append("RX is empty")
    if tx_raw != sequence_bytes(len(tx)):
        reasons.append("TX is not the complete deterministic changing sequence")
    original, final = summary.get("original_controls"), summary.get("final_controls")
    valid_controls = isinstance(original, dict) and isinstance(final, dict)
    if valid_controls:
        for key, maximum in (("state", 1), ("tone", 0), ("ring", 0),
                             ("loopback", 0), ("auto_mode", 1)):
            if (type(original.get(key)) is not int or not 0 <= original[key] <= maximum or
                    type(final.get(key)) is not int or final[key] != original[key]):
                valid_controls = False
    if not valid_controls:
        reasons.append("original/final controls missing, unsafe or not restored")
    delta = {}
    try:
        before, after = counters(summary.get("stats_before")), counters(summary.get("stats_after"))
        delta = {key: after[key] - before[key] for key in before}
        if delta["rx_frames"] <= 0 or delta["tx_frames"] <= 0:
            reasons.append("driver PCM frame counters did not advance")
        for key in ("rx_overruns", "tx_underruns", "faults"):
            if delta[key] != 0:
                reasons.append("driver streaming counter changed: " + key)
    except ValueError as exc:
        reasons.append(str(exc))

    # Long anchors identify candidate fixed offsets. They do not establish PASS:
    # every aligned sample is compared below. No per-block offset changes exist.
    anchor_samples = 32
    candidates = set()
    if len(tx) >= anchor_samples:
        for at in sorted({0, len(tx) // 4, len(tx) // 2, 3 * len(tx) // 4}):
            if at + anchor_samples > len(tx):
                continue
            anchor = tx_raw[at * 2:(at + anchor_samples) * 2]
            found = rx_raw.find(anchor)
            while found >= 0:
                if not found % 2:
                    delay = found // 2 - at
                    if 0 <= delay <= max_delay:
                        candidates.add(delay)
                if len(candidates) > 64:
                    raise ValueError("ambiguous/repeated anchor evidence exceeds 64 candidates")
                found = rx_raw.find(anchor, found + 1)
    alignments = []
    for delay in sorted(candidates):
        overlap = max(0, min(len(tx), len(rx) - delay))
        matched = longest = run = 0
        longest_start = first_mismatch = None
        for i in range(overlap):
            if tx[i] == rx[i + delay]:
                matched += 1
                run += 1
                if run > longest:
                    longest = run
                    longest_start = i - run + 1
            else:
                if first_mismatch is None:
                    first_mismatch = i
                run = 0
        alignments.append({
            "delay_samples": delay, "delay_ms": delay / RATE * 1000,
            "compared_samples": overlap, "exact_samples": matched,
            "mismatches": overlap - matched,
            "tx_overlap_fraction": overlap / expected,
            "tx_exact_fraction": matched / expected,
            "longest_contiguous_samples": longest,
            "longest_contiguous_tx_start": longest_start,
            "first_mismatch_tx_index": first_mismatch,
        })
    qualifying = [a for a in alignments if
                  a["mismatches"] == 0 and
                  a["longest_contiguous_samples"] >= min_contiguous and
                  a["tx_overlap_fraction"] >= min_coverage]
    if len(qualifying) != 1:
        reasons.append("no unique fixed-delay exact overlap satisfies duration and coverage")
    best = max(alignments, key=lambda a: (a["exact_samples"], a["longest_contiguous_samples"]), default=None)
    return {
        "schema": 1, "verdict": "PASS" if not reasons else "FAIL",
        "scope": "recorded digital PCM at one fixed sample delay",
        "reasons": reasons,
        "thresholds": {"min_contiguous_samples": min_contiguous,
                       "min_tx_overlap_fraction": min_coverage,
                       "allowed_mismatches_in_overlap": 0,
                       "max_delay_samples": max_delay},
        "tx_samples": len(tx), "rx_samples": len(rx), "requested_samples": expected,
        "tx_sha256": hashlib.sha256(tx_raw).hexdigest(),
        "rx_sha256": hashlib.sha256(rx_raw).hexdigest(),
        "candidate_delays": len(candidates), "qualifying_delays": len(qualifying),
        "best_alignment": best, "streaming_counter_deltas": delta,
        "boundaries": BOUNDARIES,
    }


def self_test() -> dict:
    """Synthetic counterexamples only, never presented as an FXS device test."""
    import copy
    tx = sequence_bytes(3 * RATE)
    delay = bytes(2 * 240)
    stats = "rx_frames=1 tx_frames=1 rx_overruns=0 tx_underruns=0 faults=0"
    original = {"state": 1, "tone": 0, "ring": 0, "loopback": 0, "auto_mode": 1}
    summary = {
        "schema": 1, "tool": "fxs-pcm-test", "status": "CAPTURED_REQUIRES_VERIFICATION",
        "sample_rate": RATE, "format": "S16_LE mono", "sequence": SEQUENCE, "seed": SEED,
        "requested_samples": 3 * RATE, "requested_seconds": 3,
        "tx_samples": 3 * RATE, "rx_samples": 3 * RATE + 480,
        "capture_complete": True, "restored": True,
        "signal": 0, "capture_error": 0, "ioctl_errors": 0, "restore_errors": 0,
        "original_controls": original, "final_controls": original.copy(),
        "stats_before": stats, "stats_after": stats.replace("frames=1", "frames=301"),
    }
    positive = delay + tx + delay
    cases = []

    def check(name: str, sent: bytes, received: bytes, wanted: str, changes: dict | None = None):
        data = copy.deepcopy(summary)
        data["tx_samples"] = len(sent) // 2
        data["rx_samples"] = len(received) // 2
        if changes:
            data.update(changes)
        try:
            result = verify_data(sent, received, data)
            verdict = result["verdict"]
        except ValueError:
            verdict = "FAIL"
        cases.append({"name": name, "expected": wanted, "actual": verdict})
        if verdict != wanted:
            raise AssertionError(name + ": unexpected " + verdict)

    check("exact changing sequence at fixed 240 sample delay", tx, positive, "PASS")
    check("95 percent exact continuous overlap", tx, delay + tx[:int(len(tx) * 0.95)], "PASS")
    check("94 percent overlap is insufficient", tx, delay + tx[:int(len(tx) * 0.94)], "FAIL")
    check("empty RX", tx, b"", "FAIL")
    check("range-only constant RX", tx, b"\x00\x01" * (3 * RATE), "FAIL")
    check("repeated first 160 sample block", tx, tx[:320] * 150, "FAIL")
    check("only one valid block", tx, delay + tx[:320], "FAIL")
    check("truncated TX", tx[:16000], delay + tx[:16000], "FAIL")
    changed = bytearray(positive); changed[2 * (240 + 12000)] ^= 1
    check("single corrupted sample", tx, bytes(changed), "FAIL")
    check("inserted sample causes delay slip", tx, delay + tx[:24000] + b"\x00\x00" + tx[24000:], "FAIL")
    check("deleted sample causes delay slip", tx, delay + tx[:24000] + tx[24002:], "FAIL")
    check("swapped halves", tx, delay + tx[24000:] + tx[:24000], "FAIL")
    check("odd raw length", tx, positive + b"x", "FAIL")
    check("fixed/replayed TX pattern", b"\x01\x00" * (3 * RATE), b"\x01\x00" * (3 * RATE), "FAIL")
    check("overly large delay", tx, bytes(2 * 16001) + tx, "FAIL")
    check("capture ioctl failed", tx, positive, "FAIL", {"ioctl_errors": 1})
    check("interrupted capture", tx, positive, "FAIL", {"signal": 2})
    check("restore not confirmed", tx, positive, "FAIL", {"restored": False})
    active = dict(original, state=2)
    check("non-idle original controls", tx, positive, "FAIL", {"original_controls": active, "final_controls": active})
    check("counter overrun", tx, positive, "FAIL", {"stats_after": summary["stats_after"].replace("overruns=0", "overruns=1")})
    check("no frame progress", tx, positive, "FAIL", {"stats_after": stats})
    return {"self_test": "PASS", "hardware_test": False, "cases": cases, "count": len(cases)}


def bounded_read(path: Path) -> bytes:
    if path.stat().st_size > MAX_FILE_BYTES:
        raise ValueError("evidence file is too large: " + path.name)
    with path.open("rb") as stream:
        raw = stream.read(MAX_FILE_BYTES + 1)
    if len(raw) > MAX_FILE_BYTES:
        raise ValueError("evidence file grew beyond size limit: " + path.name)
    return raw


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", nargs="?", type=Path)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--min-contiguous", type=int, default=RATE)
    parser.add_argument("--min-coverage", type=float, default=0.95)
    parser.add_argument("--max-delay", type=int, default=2 * RATE, help="samples, default 16000")
    args = parser.parse_args()
    try:
        if args.self_test:
            if args.directory:
                parser.error("--self-test takes no evidence directory")
            result = self_test()
            code = 0
        else:
            if not args.directory:
                parser.error("an evidence directory is required")
            summary = json.loads(bounded_read(args.directory / "summary.json"))
            if not isinstance(summary, dict):
                raise ValueError("summary must be a JSON object")
            result = verify_data(bounded_read(args.directory / "tx.s16le"),
                                 bounded_read(args.directory / "rx.s16le"), summary,
                                 min_contiguous=args.min_contiguous,
                                 min_coverage=args.min_coverage, max_delay=args.max_delay)
            code = 0 if result["verdict"] == "PASS" else 1
    except (OSError, ValueError, TypeError, AssertionError) as exc:
        result = {"schema": 1, "verdict": "FAIL", "error": str(exc), "boundaries": BOUNDARIES}
        code = 1
    print(json.dumps(result, indent=2, ensure_ascii=False, allow_nan=False))
    return code


if __name__ == "__main__":
    raise SystemExit(main())
