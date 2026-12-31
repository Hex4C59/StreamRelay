import math
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import m15_report


def record(run, first_frame_ms=100.0):
    return {
        "player": "vlc",
        "mode": "first-frame",
        "config": "caching=300",
        "run": run,
        "ok": first_frame_ms is not None,
        "first_frame_ms": first_frame_ms,
        "first_byte_ms": None,
        "extra": {"label": "p1-main"},
        "colors": {},
        "tones": {},
    }


class M15ReportTest(unittest.TestCase):
    def test_p1_nearest_rank_keeps_precision_and_failures(self):
        values = [100.0] * 28 + [500.001, 900.0]
        self.assertEqual(m15_report.percentile(values, 95), 500.001)
        values = [500.0] * 29 + [math.inf]
        self.assertEqual(m15_report.percentile(values, 95), 500.0)
        self.assertEqual(m15_report.number(500.001), "500.001")

    def test_p1_rejects_incomplete_and_duplicate_attempts(self):
        with self.assertRaises(ValueError):
            m15_report.validate_p1_records([record(i) for i in range(1, 30)])
        duplicate = [record(i) for i in range(1, 30)] + [record(29)]
        with self.assertRaises(ValueError):
            m15_report.validate_p1_records(duplicate)

    def test_p1_accepts_timeout_as_a_complete_attempt(self):
        rows = [record(i) for i in range(1, 30)] + [record(30, None)]
        m15_report.validate_p1_records(rows)

    def test_join_window_uses_half_open_video_dts_ranges(self):
        expected = {
            0: "near-idr", 299: "near-idr", 300: "out-of-window",
            799: "out-of-window", 800: "mid-gop", 1199: "mid-gop",
            1200: "out-of-window",
        }
        for delta, window in expected.items():
            self.assertEqual(m15_report.classify_join_window(delta), window)
        with self.assertRaises(ValueError):
            m15_report.classify_join_window(-1)

    def test_absolute_lag_gate_uses_end_of_window_and_maximum(self):
        rows = [
            {"absolute_lag_at_end_ms": 420.0},
            {"absolute_lag_at_end_ms": 500.0},
            {"absolute_lag_at_end_ms": 501.0},
            {"other_metric": 12},
        ]
        summary = m15_report.absolute_lag_summary(rows)
        self.assertEqual(summary["samples"], 3)
        self.assertEqual(summary["p95_ms"], 501.0)
        self.assertEqual(summary["max_ms"], 501.0)
        self.assertFalse(summary["passed"])

    def test_absolute_lag_gate_rejects_missing_or_invalid_samples(self):
        with self.assertRaises(ValueError):
            m15_report.absolute_lag_summary([{"first_frame_ms": 100.0}])
        with self.assertRaises(ValueError):
            m15_report.absolute_lag_summary([{"absolute_lag_at_end_ms": -1.0}])
        with self.assertRaises(ValueError):
            m15_report.absolute_lag_summary([{"absolute_lag_at_end_ms": 100.0}], -1)


if __name__ == "__main__":
    unittest.main()
