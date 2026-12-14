#!/usr/bin/env python3
"""Синтетические тесты рендерера временных окон, без запуска симуляции."""

from __future__ import annotations

import csv
import importlib.util
import json
import math
import tempfile
import unittest
from pathlib import Path


ANALYZER = Path(__file__).resolve().parents[1] / "analyze" / "render_daily.py"
SPEC = importlib.util.spec_from_file_location("render_daily", ANALYZER)
daily = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(daily)


def sample(time: int, *, tti_sum: float = 0, tti_sq: float = 0, tti_count: int = 0,
           ttt_sum: float = 0, ttt_sq: float = 0, ttt_count: int = 0,
           state: int = 0) -> dict:
    return {
        "sim_time_sec": time,
        "tti_sum": tti_sum, "tti_sq_sum": tti_sq, "tti_sample_count": tti_count,
        "completed_travel_time_sec": ttt_sum,
        "completed_travel_time_sq_sec2": ttt_sq, "completed_trip_count": ttt_count,
        "physical_free_flow_agents": state, "physical_queue_agents": state // 2,
        "virtual_buffer_agents": 0, "waiting_admission_agents": 0,
        "pending_route_agents": 0, "demand_time_sec": time * 2,
        "total_travel_time_sec": time, "external_wait_time_sec": time,
        "requested_trips": time // 10, "completed_trips": ttt_count,
        "unfinished_trips": 1, "unresolved_demand": 2,
        "max_edge_load": state / 10, "over_jam_edges": 0,
        "teleported_jam_count": 0, "edge_queue_error_l1": 0,
        "edge_occupancy_error_l1": 0,
    }


def run_json(duration: int, actual: int, samples: list[dict]) -> dict:
    return {"schema_version": 1, "policy": "oracle_so", "forecast_mode": "rolling_edge_occupancy",
            "demand_mode": "closed_loop", "demand_tape_enabled": False, "demand_tape_hash": None,
            "forecast": {"horizon_slots": 32, "slot_width_sec": 112.5,
                         "semantics": "vehicle_seconds_per_slot", "live_occupancy_separate": True,
                         "has_time_axis": False}, "duration_sec": duration,
            "actual_sim_time_sec": actual, "time_series_sample_interval_sec": 300,
            "metrics": {"demand_requested": 10, "demand_unresolved": 2,
                        "completed_trip_count": 6, "completed_travel_time_sec": 60,
                        "completed_travel_time_sq_sec2": 700, "tti_sample_count": 6,
                        "tti_sum": 9, "tti_sq_sum": 15},
            "time_series": samples}


class DailyRendererTests(unittest.TestCase):
    def setUp(self) -> None:
        self.temporary = tempfile.TemporaryDirectory(prefix="daily-renderer-")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)

    def write_manifest(self, raw: dict) -> Path:
        metrics = self.root / "metrics.json"
        metrics.write_text(json.dumps(raw), encoding="utf-8")
        manifest = self.root / "run_manifest.jsonl"
        manifest.write_text(json.dumps({"status": "completed", "exit_code": 0,
            "policy": "so", "run_id": "run-1", "run_name": "oracle_so",
            "metrics_path": str(metrics)}) + "\n", encoding="utf-8")
        return manifest

    def test_exact_window_delta_mean_sd_and_sample_boundary_exclusion(self) -> None:
        samples = [
            sample(0, state=0),
            sample(300, tti_sum=2, tti_sq=4, tti_count=1, ttt_sum=10, ttt_sq=100, ttt_count=1, state=2),
            sample(600, tti_sum=5, tti_sq=13, tti_count=2, ttt_sum=30, ttt_sq=500, ttt_count=2, state=4),
            sample(900, tti_sum=9, tti_sq=29, tti_count=3, ttt_sum=60, ttt_sq=1400, ttt_count=3, state=6),
            sample(1200, tti_sum=14, tti_sq=54, tti_count=4, ttt_sum=100, ttt_sq=3000, ttt_count=4, state=8),
            sample(1500, tti_sum=20, tti_sq=92, tti_count=5, ttt_sum=150, ttt_sq=5500, ttt_count=5, state=10),
            sample(1800, tti_sum=27, tti_sq=141, tti_count=6, ttt_sum=210, ttt_sq=9100, ttt_count=6, state=12),
        ]
        manifest = self.write_manifest(run_json(1800, 1800, samples))
        summary = daily.build_summary(manifest, 900)
        self.assertEqual(len(summary["runs"]), 1, "одна запись manifest должна дать один run")
        overall = summary["runs"][0]["overall"]
        self.assertEqual(overall["requested_trips"], 10)
        self.assertEqual(overall["completed_trips"], 6)
        self.assertEqual(overall["completion_rate_pct"], 60)
        self.assertEqual(overall["unresolved_trips"], 2)
        self.assertEqual(overall["mean_ttt_sec"], 10)
        self.assertAlmostEqual(overall["ttt_sample_sd_sec"], math.sqrt(20))
        self.assertEqual(overall["mean_tti"], 1.5)
        self.assertAlmostEqual(overall["tti_sample_sd"], math.sqrt(0.3))
        windows = summary["runs"][0]["windows"]
        self.assertEqual([window["status"] for window in windows], ["complete", "complete"])
        self.assertEqual([window["time_series_sample_count"] for window in windows], [3, 3])
        self.assertEqual(windows[0]["distributions"]["tti"]["count"], 3)
        self.assertAlmostEqual(windows[0]["distributions"]["tti"]["mean"], 3.0)
        self.assertAlmostEqual(windows[0]["distributions"]["tti"]["sample_sd"], 1.0)
        self.assertEqual(windows[0]["distributions"]["ttt"]["count"], 3)
        self.assertAlmostEqual(windows[0]["distributions"]["ttt"]["mean"], 20.0)
        self.assertAlmostEqual(windows[0]["distributions"]["ttt"]["sample_sd"], 10.0)
        # В точке 900 — cumulative конечная граница окна 0, но state sample относится окну 1.
        self.assertAlmostEqual(windows[0]["state"]["physical_free_flow_agents"]["mean"], 2.0)
        self.assertAlmostEqual(windows[1]["state"]["physical_free_flow_agents"]["mean"], 8.0)
        self.assertTrue("не доверительный интервал" in summary["interpretation"])

    def test_partial_final_window_is_retained_with_observed_coverage(self) -> None:
        samples = [sample(0, state=1), sample(300, state=3), sample(600, state=5), sample(900, state=7),
                   sample(1200, state=9), sample(1500, state=11)]
        manifest = self.write_manifest(run_json(1800, 1500, samples))
        row = daily.build_summary(manifest, 900)["runs"][0]["windows"][1]
        self.assertEqual(row["status"], "partial")
        self.assertEqual(row["start_sec"], 900)
        self.assertEqual(row["end_sec"], 1800)
        self.assertAlmostEqual(row["coverage"], 600 / 900)
        self.assertEqual(row["observed_end_sec"], 1500)
        self.assertAlmostEqual(row["state"]["physical_free_flow_agents"]["mean"], 8.0)
        self.assertEqual(row["time_series_sample_count"], 2)

    def test_missing_exact_cumulative_boundary_does_not_interpolate(self) -> None:
        samples = [sample(0), sample(300, tti_sum=1, tti_sq=1, tti_count=1),
                   sample(600, tti_sum=2, tti_sq=2, tti_count=2),
                   sample(1200, tti_sum=4, tti_sq=4, tti_count=4)]
        manifest = self.write_manifest(run_json(1200, 1200, samples))
        windows = daily.build_summary(manifest, 900)["runs"][0]["windows"]
        self.assertEqual(windows[0]["distributions"]["tti"]["status"], "missing_boundary")
        self.assertIsNone(windows[0]["distributions"]["tti"]["mean"])

    def test_invalid_nonmonotonic_cumulative_is_not_reported(self) -> None:
        samples = [sample(0, tti_sum=2, tti_sq=4, tti_count=1),
                   sample(900, tti_sum=1, tti_sq=1, tti_count=2)]
        manifest = self.write_manifest(run_json(900, 900, samples))
        distribution = daily.build_summary(manifest, 900)["runs"][0]["windows"][0]["distributions"]["tti"]
        self.assertEqual(distribution["status"], "invalid_nonmonotonic_cumulative")
        self.assertIsNone(distribution["mean"])

    def test_outputs_include_json_csv_and_all_dashboard_panels(self) -> None:
        samples = [sample(0), sample(300, tti_sum=2, tti_sq=4, tti_count=1, ttt_sum=10, ttt_sq=100, ttt_count=1, state=2), sample(600, tti_sum=5, tti_sq=13, tti_count=2, ttt_sum=30, ttt_sq=500, ttt_count=2, state=3), sample(900, tti_sum=9, tti_sq=29, tti_count=3, ttt_sum=60, ttt_sq=1400, ttt_count=3, state=4)]
        so_metrics = self.root / "metrics.json"
        so_metrics.write_text(json.dumps(run_json(900, 900, samples)), encoding="utf-8")
        ue_metrics = self.root / "metrics_ue.json"
        ue_raw = run_json(900, 900, samples)
        ue_raw["policy"] = "oracle_ue"
        ue_metrics.write_text(json.dumps(ue_raw), encoding="utf-8")
        records = [
            {"status": "completed", "exit_code": 0, "policy": "so", "run_id": "run-so",
             "run_name": "oracle_so", "metrics_path": str(so_metrics)},
            {"status": "completed", "exit_code": 0, "policy": "ue", "run_id": "run-ue",
             "run_name": "oracle_ue", "metrics_path": str(ue_metrics)},
        ]
        manifest = self.root / "run_manifest.jsonl"
        manifest.write_text("".join(json.dumps(record) + "\n" for record in records), encoding="utf-8")
        summary = daily.build_summary(manifest, 900)
        output = self.root / "rendered"
        daily.write_outputs(summary, output)
        self.assertEqual({path.name for path in output.iterdir()}, {
            "daily_summary.json", "daily_windows.csv", "daily_dashboard.html",
            "daily_tti.svg", "daily_ttt.svg", "daily_cumulative.svg", "daily_state.svg", "daily_demand.svg", "daily_congestion.svg"})
        saved = json.loads((output / "daily_summary.json").read_text(encoding="utf-8"))
        self.assertEqual(saved["runs"][0]["windows"][0]["status"], "complete")
        self.assertEqual(saved["runs"][0]["overall"]["completion_rate_pct"], 60)
        html = (output / "daily_dashboard.html").read_text(encoding="utf-8")
        self.assertIn("Доля завершения", html)
        self.assertIn("Среднее TTT завершённых поездок", html)
        with (output / "daily_windows.csv").open(encoding="utf-8", newline="") as stream:
            rows = list(csv.DictReader(stream))
        self.assertEqual(len(summary["runs"]), 2)
        self.assertEqual([run["policy"] for run in summary["runs"]], ["so", "ue"])
        self.assertEqual(len(rows), 2)
        html = (output / "daily_dashboard.html").read_text(encoding="utf-8")
        self.assertIn("межпоездочное стандартное отклонение", html)
        self.assertIn("Coverage samples", html)
        tti_svg = (output / "daily_tti.svg").read_text(encoding="utf-8")
        self.assertIn('data-series="so.closed_loop.oracle_so.tti"', tti_svg)
        self.assertIn('data-band="so.closed_loop.oracle_so.tti"', tti_svg)
        cumulative_svg = (output / "daily_cumulative.svg").read_text(encoding="utf-8")
        self.assertEqual(cumulative_svg.count('data-series='), 6)
        self.assertEqual(cumulative_svg.count('data-panel='), 3)
        for field in ("completed_travel_time_sec", "completed_trip_count", "cumulative_mean_ttt_sec"):
            self.assertIn(f'data-panel="{field}"', cumulative_svg)
        self.assertIn('data-series="so.closed_loop.oracle_so.completed_travel_time_sec"', cumulative_svg)
        self.assertIn('data-series="ue.closed_loop.oracle_ue.completed_travel_time_sec"', cumulative_svg)
        self.assertIn('data-band="so.closed_loop.oracle_so.cumulative_mean_ttt_sec"', cumulative_svg)
        self.assertIn('data-band="ue.closed_loop.oracle_ue.cumulative_mean_ttt_sec"', cumulative_svg)
        for path in output.glob("*.svg"):
            self.assertTrue(path.read_text(encoding="utf-8").startswith("<svg"))

    def test_tape_modes_and_td_alt_are_kept_as_distinct_runs(self) -> None:
        cases = (("td_alt", "record"), ("oracle_ue", "fixed_replay"),
                 ("oracle_so", "fixed_replay"), ("oracle_ue", "closed_loop"),
                 ("oracle_so", "closed_loop"))
        records = []
        for index, (policy, demand_mode) in enumerate(cases):
            metrics = self.root / f"metrics-{index}.json"
            raw = run_json(900, 900, [sample(0), sample(300), sample(600), sample(900)])
            raw["policy"] = policy
            raw["demand_mode"] = demand_mode
            raw["demand_tape_enabled"] = demand_mode != "closed_loop"
            raw["demand_tape_hash"] = "a" * 64 if demand_mode != "closed_loop" else None
            raw["demand_tape"] = {"schema_version": 1, "loaded_events": 3, "recorded_events": 3 if demand_mode == "record" else 0,
                "due_events": 3, "dispatched_events": 2, "pending_backlog_events": 1, "rejected_events": 0} if demand_mode != "closed_loop" else None
            metrics.write_text(json.dumps(raw), encoding="utf-8")
            records.append({"status": "completed", "exit_code": 0, "policy": policy,
                            "demand_mode": demand_mode, "run_id": f"run-{index}",
                            "run_name": f"{policy}-{demand_mode}", "metrics_path": str(metrics)})
        manifest = self.root / "five-run-manifest.jsonl"
        manifest.write_text("".join(json.dumps(record) + "\n" for record in records), encoding="utf-8")
        summary = daily.build_summary(manifest, 900)
        self.assertEqual(len(summary["runs"]), 5)
        self.assertEqual([run["policy"] for run in summary["runs"]], ["td_alt", "ue", "so", "ue", "so"])
        self.assertEqual([run["demand_mode"] for run in summary["runs"]],
                         ["record", "fixed_replay", "fixed_replay", "closed_loop", "closed_loop"])

    def test_failed_manifest_records_are_skipped_but_empty_manifest_fails(self) -> None:
        raw = run_json(900, 900, [sample(0), sample(300), sample(600), sample(900)])
        manifest = self.write_manifest(raw)
        failed = {"status": "failed", "exit_code": 1, "policy": "ue", "metrics_path": "/missing"}
        manifest.write_text(manifest.read_text() + json.dumps(failed) + "\n", encoding="utf-8")
        self.assertEqual(len(daily.load_manifest(manifest)), 1)
        manifest.write_text(json.dumps(failed), encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "нет завершённых"):
            daily.load_manifest(manifest)


if __name__ == "__main__":
    unittest.main(verbosity=2)
