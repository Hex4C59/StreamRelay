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


def number(value):
    if value is None:
        return "—"
    return "+inf" if math.isinf(value) else f"{value:.2f}"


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


def report(records):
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
    args = parser.parse_args()
    if args.self_test:
        self_test()
    elif not args.files:
        parser.error("provide at least one JSONL file")
    else:
        try:
            report(read_records(args.files))
        except (OSError, ValueError, KeyError, TypeError, ZeroDivisionError) as exc:
            parser.error(f"invalid input — {exc}")
