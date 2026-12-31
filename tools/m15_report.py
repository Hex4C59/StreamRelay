"""Summarize M1.5 probe JSONL files as Markdown tables."""
import argparse
from collections import defaultdict
import html
import json
import math
from pathlib import Path


def percentile(values, percent):
    ordered = sorted(values)
    rank = (len(ordered) * percent + 99) // 100
    return ordered[rank - 1]


def classify_join_window(video_delta_ms):
    if (not isinstance(video_delta_ms, (int, float)) or
            isinstance(video_delta_ms, bool) or
            not math.isfinite(video_delta_ms) or video_delta_ms < 0):
        raise ValueError("video DTS delta must be a finite non-negative number")
    if video_delta_ms < 300:
        return "near-idr"
    if 800 <= video_delta_ms < 1200:
        return "mid-gop"
    return "out-of-window"


def number(value, precision=3):
    if value is None:
        return "—"
    return "+inf" if math.isinf(value) else f"{value:.{precision}f}"


def distribution(values):
    if not values:
        return ["—"] * 3
    return [number(percentile(values, p)) for p in (50, 95, 100)]


def table(title, headers, rows):
    if not rows:
        return

    def cell(value):
        text = html.escape(str(value), quote=False).replace("\\", "\\\\").replace("|", r"\|")
        return " ".join(text.splitlines())

    print(f"### {title}\n")
    columns = ["Player", "Mode", "Config", "Label", *headers]
    for row in [columns, ["---"] * len(columns), *rows]:
        print("| " + " | ".join(map(cell, row)) + " |")
    print()


def validate_p1_records(records, expected_runs=30):
    groups = defaultdict(list)
    required = {"player", "mode", "config", "run", "ok", "first_frame_ms", "extra"}
    for record in records:
        missing = required.difference(record)
        if missing:
            raise ValueError(f"missing fields: {', '.join(sorted(missing))}")
        extra = record["extra"]
        if not isinstance(extra, dict):
            raise ValueError("extra must be an object")
        label = extra.get("label", "")
        key = (record["player"], record["mode"], record["config"], label)
        groups[key].append(record)

    if not groups:
        raise ValueError("no observations")
    for key, rows in groups.items():
        if key[1] != "first-frame":
            raise ValueError(f"P1 main measurement must use first-frame mode: {key}")
        run_ids = [row["run"] for row in rows]
        if any(not isinstance(run, int) or isinstance(run, bool) for run in run_ids):
            raise ValueError(f"run must be an integer: {key}")
        if len(rows) != expected_runs:
            raise ValueError(f"{key} has {len(rows)} attempts, expected {expected_runs}")
        if len(set(run_ids)) != len(run_ids):
            raise ValueError(f"{key} contains duplicate run numbers")
        if set(run_ids) != set(range(1, expected_runs + 1)):
            raise ValueError(f"{key} must contain run numbers 1..{expected_runs}")
        for row in rows:
            value = row["first_frame_ms"]
            if value is not None and (not isinstance(value, (int, float)) or
                                      not math.isfinite(value) or value < 0):
                raise ValueError(f"{key} run {row['run']} has invalid first_frame_ms")
            if row["ok"] and value is None:
                raise ValueError(f"{key} run {row['run']} is OK without first_frame_ms")


def absolute_lag_summary(records, limit_ms=500.0):
    """Summarize optional publish-to-display lag samples and apply the gate."""
    if (not isinstance(limit_ms, (int, float)) or isinstance(limit_ms, bool) or
            not math.isfinite(limit_ms) or limit_ms < 0):
        raise ValueError("absolute lag limit must be a finite non-negative number")
    values = []
    for record in records:
        value = record.get("absolute_lag_at_end_ms")
        if value is None:
            continue
        if (not isinstance(value, (int, float)) or isinstance(value, bool) or
                not math.isfinite(value) or value < 0):
            raise ValueError("absolute_lag_at_end_ms must be a finite non-negative number")
        values.append(value)
    if not values:
        raise ValueError("no absolute lag samples")
    p95 = percentile(values, 95)
    return {
        "samples": len(values),
        "p95_ms": p95,
        "max_ms": max(values),
        "limit_ms": limit_ms,
        "passed": max(values) <= limit_ms,
    }


def report(records, p1=False):
    records = list(records)
    if p1:
        validate_p1_records(records)
    groups = defaultdict(list)
    for r in records:
        key = (r["player"], r["mode"], r["config"], r["extra"].get("label", ""))
        groups[key].append(r)
    if not groups:
        raise ValueError("no observations")

    latency, continuous, content = [], [], []
    for key, rows in sorted(groups.items()):
        successes = [r for r in rows if r["ok"] and r["first_frame_ms"] is not None]
        failures = len(rows) - len(successes)
        if key[1] == "continuous":
            frames = sum(r["frames"] for r in rows)
            expected = sum(r["extra"].get("duration_s", 600) * 30 for r in rows)
            gaps = [r["max_gap_ms"] for r in rows if r["max_gap_ms"] is not None]
            drops = [r["dropped"] for r in rows]
            continuous.append([
                *key, len(rows), failures, frames, f"{expected:g}", f"{frames / expected:.2%}",
                number(max(gaps, default=None)), sum(r["stalls"] for r in rows),
                "—" if None in drops else sum(drops),
            ])
        else:
            frames = [r["first_frame_ms"] for r in successes]
            first_bytes = [r["first_byte_ms"] for r in successes if r["first_byte_ms"] is not None]
            p95 = percentile(frames + [math.inf] * failures, 95)
            latency.append([
                *key, len(rows), failures, *distribution(frames), *distribution(first_bytes),
                number(p95), "PASS" if p95 <= 500 else "FAIL",
            ])
        totals = [sum(r[kind].get(name, 0) for r in rows)
                  for kind, names in [("colors", ("A", "B", "unknown")), ("tones", ("440", "880", "none"))]
                  for name in names]
        content.append([*key, *totals, sum(bool(r.get("ended")) for r in rows)])

    table("Latency in ms (successful runs for distributions, failures at +inf for the limit)",
          ["n", "Failures", "Frame P50", "Frame P95", "Frame max", "Byte P50", "Byte P95",
           "Byte max", "All P95", "≤ 500 ms"], latency)
    table("Continuous playback at 30 fps",
          ["n", "Failures", "Frames", "Expected", "Ratio", "Max gap (ms)", "Stalls", "Dropped"],
          continuous)
    table("Color and tone samples", ["A", "B", "Unknown", "440 Hz", "880 Hz", "None", "Ended"], content)


def read_records(paths):
    for path in paths:
        with path.open(encoding="utf-8-sig") as source:
            for line_no, line in enumerate(source, 1):
                if not line.strip():
                    continue
                try:
                    record = json.loads(line)
                    for name in ("first_frame_ms", "first_byte_ms"):
                        value = record[name]
                        if value is not None and (not math.isfinite(value) or value < 0):
                            raise ValueError(f"invalid {name}")
                except (ValueError, KeyError, TypeError) as exc:
                    raise ValueError(f"{path} line {line_no} — {exc}") from exc
                yield record


def self_test():
    for values, p50, p95 in [
        (range(100, 0, -1), 50, 95),
        (range(1, 31), 15, 29),
        ([500], 500, 500),
        ([500] * 29 + [math.inf], 500, 500),
        ([500] * 28 + [math.inf] * 2, 500, math.inf),
        ([math.inf], math.inf, math.inf),
    ]:
        for percent, expected in [(50, p50), (95, p95)]:
            actual = percentile(values, percent)
            if actual != expected:
                raise SystemExit(f"n={len(values)} P{percent} expected {expected}, got {actual}")
    print("Nearest-rank percentiles and failure ranks passed.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("files", type=Path, nargs="*")
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--p1", action="store_true",
                        help="require complete 30-attempt first-frame groups")
    parser.add_argument("--absolute-lag-gate", action="store_true",
                        help="apply the publish-to-display absolute lag gate")
    parser.add_argument("--absolute-lag-limit-ms", type=float, default=500.0,
                        help="maximum allowed absolute lag in milliseconds")
    args = parser.parse_args()
    if args.self_test:
        self_test()
    elif not args.files:
        parser.error("provide at least one JSONL file")
    else:
        try:
            records = list(read_records(args.files))
            report(records, p1=args.p1)
            if args.absolute_lag_gate:
                summary = absolute_lag_summary(records, args.absolute_lag_limit_ms)
                status = "PASS" if summary["passed"] else "FAIL"
                print(
                    f"Absolute lag P95 {number(summary['p95_ms'])} ms, "
                    f"max {number(summary['max_ms'])} ms, "
                    f"limit {number(summary['limit_ms'])} ms, {status}"
                )
                if not summary["passed"]:
                    raise SystemExit(1)
        except (OSError, ValueError, KeyError, TypeError, ZeroDivisionError) as exc:
            parser.error(f"invalid input — {exc}")
