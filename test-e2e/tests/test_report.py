import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from report import render


def record(variant, **fields):
    return {
        "case": "sqlite3", "opt": "O2", "sanitizer": "asan", "variant": variant,
        "mair_status": "baseline" if variant == "baseline" else "active",
        "binary_bytes": 8000, "text_bytes": 4000, "static_check_refs": 60,
        "wall_ns": [1_000_000, 2_000_000, 12_000_000],
        "perf": {"status": "ok", "reason": None, "instructions": 1000, "branches": 200,
                 "branch_misses": 10, "cache_references": 50, "cache_misses": 5},
        **fields,
    }


class ReportTests(unittest.TestCase):
    def test_paired_measurements_and_median_change(self):
        baseline = record("baseline")
        active = record("mair", binary_bytes=7000, text_bytes=4500, static_check_refs=0,
                        wall_ns=[2_000_000, 1_000_000],
                        perf={**baseline["perf"], "cache_misses": 0})
        summary = render([active, baseline])
        for row in (
            "| Binary (B) | 8,000 | 7,000 | -12.50% |",
            "| `.text` (B) | 4,000 | 4,500 | +12.50% |",
            "| Static check refs (count) | 60 | 0 | -100.00% |",
            "| Wall median (ms) | 2 (n=3, range 1–12) | 1.5 (n=2, range 1–2) | -25.00% |",
            "| Instructions (count) | 1,000 | 1,000 | +0.00% |",
            "| Branches (count) | 200 | 200 | +0.00% |",
            "| Branch misses (count) | 10 | 10 | +0.00% |",
            "| Cache references (count) | 50 | 50 | +0.00% |",
            "| Cache misses (count) | 5 | 0 | -100.00% |",
        ):
            with self.subTest(row=row):
                self.assertIn(row, summary.splitlines())

    def test_disabled_at_o0_keeps_raw_values_and_suppresses_all_changes(self):
        summary = render([record("baseline", opt="O0"),
                          record("mair", opt="O0", mair_status="disabled-at-O0", binary_bytes=7)])
        self.assertIn("disabled-at-O0", summary)
        self.assertIn("| Binary (B) | 8,000 | 7 | N/A |", summary)
        self.assertNotRegex(summary, r"[+-]\d+\.\d+%")

    def test_single_sample_is_smoke_even_if_peer_has_repeats(self):
        summary = render([record("baseline", wall_ns=[500_000]), record("mair")])
        self.assertIn("| Wall median (ms) | 0.5 (n=1, smoke) | 2 (n=3, range 1–12) | N/A |", summary)
        self.assertIn("| Binary (B) | 8,000 | 8,000 | +0.00% |", summary)

    def test_no_samples_and_zero_denominators(self):
        summary = render([record("baseline", static_check_refs=0, wall_ns=[0, 0]), record("mair")])
        self.assertIn("| Static check refs (count) | 0 | 60 | N/A |", summary)
        self.assertIn("| Wall median (ms) | 0 (n=2, range 0–0) | 2 (n=3, range 1–12) | N/A |", summary)
        self.assertIn("| Wall median (ms) | N/A (n=0) |", render([record("baseline", wall_ns=[])]))

    def test_groups_are_order_independent_and_never_pair_across_dimensions(self):
        records = [record("baseline"), record("mair", case="re2"),
                   record("mair", opt="Og"), record("mair", sanitizer="tsan")]
        summary = render(records)
        self.assertEqual(summary, render(list(reversed(records))))
        self.assertEqual(summary.count("| Binary (B) | N/A | 8,000 | N/A |"), 3)
        self.assertEqual(summary.count("| Binary (B) | 8,000 | N/A | N/A |"), 1)
        headings = [line for line in summary.splitlines() if line.startswith("## ")]
        self.assertEqual(headings, ["## re2 / O2 / asan", "## sqlite3 / O2 / asan",
                                    "## sqlite3 / O2 / tsan", "## sqlite3 / Og / asan"])

    def test_unavailable_and_partial_perf(self):
        baseline = record("baseline", perf={"status": "unavailable", "reason": "denied |\n<not counted>"})
        active = record("mair", perf={"status": "partial", "reason": "cache event unsupported",
                                     "instructions": 0, "cache_misses": None})
        summary = render([baseline, active])
        self.assertIn(r"unavailable (denied \| &lt;not counted&gt;)", summary)
        self.assertIn("partial (cache event unsupported)", summary)
        self.assertIn("| Instructions (count) | N/A | 0 | N/A |", summary)
        self.assertIn("| Cache misses (count) | N/A | N/A | N/A |", summary)
        self.assertIn("no perf record", render([record("mair", perf=None)]))

    def test_partial_perf_compares_only_the_events_measured_on_both_sides(self):
        baseline = record("baseline")
        partial = {**baseline["perf"], "status": "partial", "reason": "cache misses unsupported",
                   "instructions": 700, "cache_misses": None}
        summary = render([baseline, record("mair", perf=partial)])
        self.assertIn("| Instructions (count) | 1,000 | 700 | -30.00% |", summary)
        self.assertIn("| Cache misses (count) | 5 | N/A | N/A |", summary)

    def test_duplicate_variant_cannot_overwrite_a_measurement(self):
        with self.assertRaisesRegex(ValueError, "duplicate.*baseline"):
            render([record("baseline"), record("baseline")])

    def test_empty_run(self):
        self.assertIn("No records", render([]))


if __name__ == "__main__":
    unittest.main()
