#!/usr/bin/env python3
"""Проверки анализа парных политик на синтетических JSON без запуска симуляции."""

from __future__ import annotations

import contextlib
import copy
import csv
import importlib.util
import io
import json
import subprocess
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ET
from pathlib import Path
from unittest import mock


SUITE_DIR = Path(__file__).resolve().parents[1]
ANALYZER = SUITE_DIR / "analyze" / "compare_policy_runs.py"
SPEC = importlib.util.spec_from_file_location("compare_policy_runs", ANALYZER)
analysis = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(analysis)
SCRATCH = Path("/var/tmp/scratch/aa0a7471-396a-4d64-894d-a4d3783fddae")


def example(role: str) -> dict:
    # Завершённое время намеренно не совпадает с суммой по всем начатым поездкам.
    return {
        "schema_version": 1, "synthetic": True, "policy": f"oracle_{role}",
        "forecast_mode": "rolling_edge_occupancy", "demand_mode": "closed_loop",
        "forecast": {"horizon_slots": 32, "slot_width_sec": 112.5,
                     "semantics": "vehicle_seconds_per_slot", "live_occupancy_separate": True,
                     "has_time_axis": False},
        "demand_tape_enabled": False, "demand_tape_hash": None,
        "seed": 12648430, "initial_demand_hash": "fixture-od-001", "agents_configured": 10,
        "asf": 1, "duration_sec": 100, "actual_sim_time_sec": 100, "dt_sec": 1,
        "acceleration": 1000, "diurnal_profile_enabled": True, "demand_sequence_hash": "sequence-001",
        "chaos_percent": 0, "data_path": "/synthetic/graph",
        "interrupted": False, "wp_dist": [1.0],
        "build": {"router_threads": 8, "router_cores": "2,8,3,9,4,10,5,11", "openmp_max_threads": 12, "profiling": True},
        "deadlock": {"enabled": True, "mode": 0, "time_to_teleport_sec": 130,
                     "min_virtual_speed_mps": 2, "meso_jam_threshold_pct": 0.7},
        "oracle": {"cost_mode": f"oracle_{role}", "field_update_interval_sec": 120,
                   "field_update_count": 1, "field_update_time_us": 300, "field_last_update_time_us": 300},
        "metrics": {
            "completed_travel_time_sec": 40, "completed_travel_time_sq_sec2": 1000,
            "completed_trip_count": 4, "active_travel_time_sec": 60,
            "total_travel_time_sec": 100, "external_wait_time_sec": 50,
            "demand_time_sec": 150, "time_accounting_error_sec": 0,
            "routes_started": 8, "routes_completed": 4, "routes_unfinished": 4,
            "demand_requested": 10, "demand_unresolved": 6,
            "max_occupancy_conservation_error": 0, "initial_over_jam_edges": 0,
            "tti_sum": 4.0, "tti_sq_sum": 4.5,
        },
        "runtime": {"route_time_avg_us": 2500, "route_qps": 4.5, "peak_rss_kb": 2048},
        "certification": {"time_censored": True, "global_dso_proven": False, "ue_equilibrium_proven": False},
    }


def with_series(raw: dict) -> dict:
    """Короткий согласованный ряд с известными значениями, не симуляция."""
    raw = copy.deepcopy(raw)
    raw["time_series_sample_interval_sec"] = 50
    raw["time_series"] = []
    for index, stamp in enumerate((0, 50, 100)):
        raw["time_series"].append({
            "sim_time_sec": stamp, "completed_travel_time_sec": index * 20,
            "completed_travel_time_sq_sec2": index * 400, "completed_trip_count": index,
            "tti_sample_count": index, "tti_sum": index * 1.5, "tti_sq_sum": index * 2.5,
            "active_travel_time_sec": index * 30, "total_travel_time_sec": index * 50,
            "external_wait_time_sec": index * 25, "demand_time_sec": index * 75,
            "tti_sample_count": index, "tti": 1 + index / 2, "planned_vs_actual_ratio": 1 + index,
            "physical_free_flow_agents": 2, "physical_queue_agents": 1,
            "physical_in_queue_agents": 1, "virtual_buffer_agents": 1,
            "waiting_admission_agents": 2, "pending_route_agents": 3,
            "completed_trips": index * 2, "unfinished_trips": 4,
            "unresolved_demand": 6, "teleported_jam_count": 0,
            "occupancy_error": 0, "edge_occupancy_error_l1": 0, "edge_queue_error_l1": 0,
            "over_jam_edges": 0, "mean_physical_speed_mps": 10 - index,
            "physical_speed_stddev_mps": 2, "used_edges": 3, "max_edge_load": 0.5,
        })
    return raw


class PolicyAnalysisTests(unittest.TestCase):
    def setUp(self) -> None:
        SCRATCH.mkdir(parents=True, exist_ok=True)
        self.temporary = tempfile.TemporaryDirectory(prefix="analysis-tests-", dir=SCRATCH)
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.so, self.ue = example("so"), example("ue")
        self.ue["metrics"].update(completed_travel_time_sec=100, active_travel_time_sec=100,
                                  total_travel_time_sec=200, external_wait_time_sec=25,
                                  demand_time_sec=225)

    def load(self, raw: dict, role: str) -> dict:
        path = self.root / f"{role}.json"
        path.write_text(json.dumps(raw, ensure_ascii=False), encoding="utf-8")
        return analysis.load_run(path, role)

    def compare(self, archives: list | None = None) -> dict:
        return analysis.compare_runs(self.load(self.so, "so"), self.load(self.ue, "ue"), archives or [])

    def ratios(self, summary: dict) -> tuple[dict, dict]:
        return (summary["ratios"]["operational_ue_so_total_travel_time_ratio"],
                summary["ratios"]["operational_ue_so_demand_time_ratio"])

    def assert_disabled(self, summary: dict) -> None:
        for ratio in summary["ratios"].values():
            self.assertIsNone(ratio["value"])
            self.assertEqual(ratio["status"], "not_comparable")
            self.assertTrue(ratio["reasons"])

    def test_fixed_replay_requires_tape_metadata_beyond_hash(self) -> None:
        tape_hash = "a" * 64
        for raw in (self.so, self.ue):
            raw["demand_mode"] = "fixed_replay"
            raw["demand_tape_hash"] = tape_hash
            raw["demand_tape"] = {"schema_version": 1, "loaded_events": 10,
                "recorded_events": 0, "due_events": 10, "dispatched_events": 9,
                "pending_backlog_events": 1, "rejected_events": 0}
        summary = self.compare()
        self.assertTrue(summary["pairing"]["comparable"])
        self.ue["demand_tape"]["rejected_events"] = 1
        self.assert_disabled(self.compare())
        self.ue["demand_tape"]["rejected_events"] = 0
        self.ue["demand_tape"]["loaded_events"] = 9
        self.assert_disabled(self.compare())
        self.ue["demand_tape"]["loaded_events"] = 10
        self.ue["demand_tape"]["dispatched_events"] = 8
        self.assert_disabled(self.compare())

    def test_demand_sequence_hash_alone_does_not_enable_fixed_replay(self) -> None:
        self.so["demand_mode"] = self.ue["demand_mode"] = "fixed_replay"
        self.so["demand_sequence_hash"] = self.ue["demand_sequence_hash"] = "same"
        self.assert_disabled(self.compare())

    def test_closed_loop_sequence_hash_may_differ(self) -> None:
        self.so["demand_sequence_hash"] = "so-sequence"
        self.ue["demand_sequence_hash"] = "ue-sequence"
        travel, demand = self.ratios(self.compare())
        self.assertEqual(travel["value"], 2)
        self.assertEqual(demand["value"], 1.5)

    def test_total_time_includes_unfinished_not_only_completed(self) -> None:
        summary = self.compare()
        self.assertTrue(summary["pairing"]["comparable"])
        travel, demand = self.ratios(summary)
        self.assertEqual(summary["runs"]["so"]["metrics"]["completed_travel_time_sec"], 40)
        self.assertEqual(summary["runs"]["so"]["metrics"]["total_travel_time_sec"], 100)
        self.assertEqual(travel["value"], 2)
        self.assertEqual(demand["value"], 1.5)
        self.assertNotEqual(travel["value"], 100 / 40)
        self.assertTrue(summary["diagnostics"]["so"]["time_censored"])

        original = copy.deepcopy(self.ue)
        del self.ue["policy"]
        summary = self.compare()
        self.assertFalse(summary["pairing"]["comparable"])
        self.assertTrue(any("policy" in reason for reason in summary["pairing"]["reasons"]))
        self.ue = copy.deepcopy(original)
        self.ue["forecast_mode"] = "oracle_ue"
        self.assert_disabled(self.compare())
        self.ue = copy.deepcopy(original)
        self.ue["forecast"]["has_time_axis"] = True
        self.assert_disabled(self.compare())
        self.ue = copy.deepcopy(original)
        del self.ue["forecast"]["slot_width_sec"]
        self.assert_disabled(self.compare())

    def test_required_parameters_and_missing_fields_block_ratios(self) -> None:
        mutations = {
            "seed": 3, "agents_configured": 11, "asf": 2, "duration_sec": 101,
            "dt_sec": 2, "acceleration": 1, "diurnal_profile_enabled": False, "chaos_percent": 10,
            "data_path": "/other/graph", "actual_sim_time_sec": 99, "interrupted": True,
            "wp_dist": [0.5, 0.5],
        }
        original = copy.deepcopy(self.ue)
        for field, value in mutations.items():
            with self.subTest(field=field):
                self.ue = copy.deepcopy(original)
                self.ue[field] = value
                self.assert_disabled(self.compare())
        self.ue = copy.deepcopy(original)
        del self.ue["initial_demand_hash"]
        self.assert_disabled(self.compare())
        self.ue = copy.deepcopy(original)
        del self.ue["wp_dist"]
        self.assert_disabled(self.compare())

    def test_deadlock_and_build_must_match(self) -> None:
        original = copy.deepcopy(self.ue)
        for group, field, value in (
            ("deadlock", "mode", 1), ("deadlock", "time_to_teleport_sec", 131),
            ("deadlock", "enabled", False), ("deadlock", "min_virtual_speed_mps", 3),
            ("deadlock", "meso_jam_threshold_pct", 0.8),
            ("build", "router_threads", 4), ("build", "router_cores", "0,1"),
            ("build", "openmp_max_threads", 4), ("build", "profiling", False),
        ):
            with self.subTest(field=f"{group}.{field}"):
                self.ue = copy.deepcopy(original)
                self.ue[group][field] = value
                self.assert_disabled(self.compare())
        self.ue = copy.deepcopy(original)
        del self.so["build"]
        del self.ue["build"]
        self.assert_disabled(self.compare())

    def test_missing_invalid_or_inconsistent_time_is_not_replaced_by_zero(self) -> None:
        original = copy.deepcopy(self.ue)
        for field in ("total_travel_time_sec", "active_travel_time_sec", "time_accounting_error_sec", "demand_unresolved"):
            with self.subTest(missing=field):
                self.ue = copy.deepcopy(original)
                del self.ue["metrics"][field]
                self.assert_disabled(self.compare())
        for field, value in (("time_accounting_error_sec", 1e-4), ("demand_unresolved", -1),
                             ("active_travel_time_sec", -1), ("total_travel_time_sec", 201)):
            with self.subTest(invalid=field):
                self.ue = copy.deepcopy(original)
                self.ue["metrics"][field] = value
                self.assert_disabled(self.compare())
        self.ue = copy.deepcopy(original)
        del self.ue["metrics"]["demand_time_sec"]
        travel, demand = self.ratios(self.compare())
        self.assertEqual(travel["value"], 2)
        self.assertIsNone(demand["value"])

    def test_physical_invariant_failures_block_ratios_and_show_diagnostics(self) -> None:
        original = copy.deepcopy(self.ue)
        for field, value in (("max_occupancy_conservation_error", 279), ("initial_over_jam_edges", 3)):
            with self.subTest(field=field):
                self.ue = copy.deepcopy(original)
                self.ue["metrics"][field] = value
                summary = self.compare()
                self.assert_disabled(summary)
                self.assertFalse(summary["diagnostics"]["ue"]["physical_invariants_passed"])
                rendered = analysis.render_dashboard(summary, "A")
                self.assertIn("ВЫБОРОЧНЫЕ ПРОВЕРКИ ЗАНЯТОСТИ НЕ ПРОЙДЕНЫ", rendered)
                self.assertIn("только диагностический", rendered)
        self.ue = copy.deepcopy(original)
        self.ue["certification"]["physical_invariants_passed"] = False
        self.assert_disabled(self.compare())
        self.ue = copy.deepcopy(original)
        for raw in (self.so, self.ue):
            raw["metrics"].update(max_occupancy_conservation_error=0, initial_over_jam_edges=0,
                                  peak_virtual_buffer_agents_sampled=407,
                                  virtual_buffer_agent_sec_sampled=18771,
                                  peak_queue_agents_sampled=956, queue_agent_sec_sampled=124586,
                                  edges_crossed=None, transition_candidates_last_substep_sum=109437)
        summary = self.compare()
        self.assertTrue(summary["pairing"]["comparable"])
        self.assertTrue(summary["diagnostics"]["so"]["physical_invariants_passed"])
        self.assertEqual(summary["diagnostics"]["so"]["peak_virtual_buffer_agents_sampled"], 407)
        self.assertIsNone(summary["runs"]["so"]["metrics"]["edges_crossed"])
        self.assertEqual(summary["runs"]["so"]["metrics"]["transition_candidates_last_substep_sum"], 109437)
        self.assertIn("Фактическое / начальное плановое", analysis.render_dashboard(summary, "V"))

    def test_missing_global_occupancy_checks_block_both_ratios(self) -> None:
        original_so, original_ue = copy.deepcopy(self.so), copy.deepcopy(self.ue)
        for missing_fields in (("max_occupancy_conservation_error",), ("initial_over_jam_edges",),
                               ("max_occupancy_conservation_error", "initial_over_jam_edges")):
            with self.subTest(missing=missing_fields):
                self.so, self.ue = copy.deepcopy(original_so), copy.deepcopy(original_ue)
                for raw in (self.so, self.ue):
                    for field in missing_fields:
                        del raw["metrics"][field]
                summary = self.compare()
                self.assert_disabled(summary)
                self.assertIsNone(summary["diagnostics"]["so"]["physical_invariants_passed"])
                self.assertIsNone(summary["diagnostics"]["ue"]["physical_invariants_passed"])
        for field in ("max_occupancy_conservation_error", "initial_over_jam_edges"):
            for value in (-1, None, False, "0"):
                with self.subTest(field=field, value=value):
                    self.so, self.ue = copy.deepcopy(original_so), copy.deepcopy(original_ue)
                    self.ue["metrics"][field] = value
                    self.assert_disabled(self.compare())

    def test_per_edge_checks_require_both_fields_in_both_runs(self) -> None:
        baseline_so, baseline_ue = copy.deepcopy(self.so), copy.deepcopy(self.ue)
        edge_fields = ("max_edge_occupancy_conservation_error_l1", "max_invalid_physical_edge_agents")
        for field in edge_fields:
            for value in (0, 1, -1, None, False):
                with self.subTest(field=field, value=value):
                    self.so, self.ue = copy.deepcopy(baseline_so), copy.deepcopy(baseline_ue)
                    self.ue["metrics"][field] = value
                    self.assert_disabled(self.compare())
        for raw in (self.so, self.ue):
            raw["metrics"].update({field: 0 for field in edge_fields})
        summary = self.compare()
        self.assertTrue(summary["pairing"]["comparable"])
        self.assertTrue(summary["diagnostics"]["so"]["per_edge_checks_present"])
        self.assertTrue(summary["diagnostics"]["so"]["physical_invariants_passed"])
        for field in edge_fields:
            self.ue["metrics"][field] = 1
            self.assert_disabled(self.compare())
            self.ue["metrics"][field] = 0
        del self.ue["metrics"][edge_fields[0]]
        self.assert_disabled(self.compare())

    def test_legacy_global_checks_are_compatible_but_not_full_certification(self) -> None:
        summary = self.compare()
        self.assertTrue(summary["pairing"]["comparable"])
        self.assertFalse(summary["diagnostics"]["so"]["per_edge_checks_present"])
        self.assertIsNone(summary["diagnostics"]["so"]["max_edge_occupancy_conservation_error_l1"])
        self.assertIn("Глобальная сумма занятости может скрыть компенсацию", " ".join(summary["limitations"]))
        rendered = analysis.render_dashboard(summary, "V")
        self.assertIn("Выборочные проверки занятости пройдены", rendered)
        self.assertNotIn("Физические инварианты подтверждены", rendered)
        self.assertIn("не все физические инварианты", rendered)

    def test_diurnal_profile_sequence_hash_is_diagnostic_not_pairing_gate(self) -> None:
        del self.so["demand_sequence_hash"]
        del self.ue["demand_sequence_hash"]
        travel, demand = self.ratios(self.compare())
        self.assertEqual(travel["value"], 2)
        self.assertEqual(demand["value"], 1.5)
        self.so["demand_sequence_hash"] = "all-emitted-trips"
        self.ue["demand_sequence_hash"] = "different-emitted-trips"
        travel, demand = self.ratios(self.compare())
        self.assertEqual(travel["value"], 2)
        self.assertEqual(demand["value"], 1.5)


    def test_ratios_are_operational_not_equilibrium_or_optimality_claims(self) -> None:
        summary = self.compare()
        for identifier, ratio in summary["ratios"].items():
            self.assertTrue(identifier.startswith("operational_ue_so_"))
            self.assertIn("operational UE/SO", ratio["label"])
            self.assertEqual(ratio["numerator"], "UE")
            self.assertEqual(ratio["denominator"], "SO")
            self.assertIn("не доказательство", ratio["limitations"])
        self.assertNotIn("price_of_anarchy", summary["ratios"])
        rendered = analysis.render_dashboard(summary, "V")
        self.assertIn("SYNTHETIC", rendered)
        self.assertIn("не доказывают равновесие или оптимум", rendered)
        self.assertIn("Цензура временем", rendered)
        self.assertNotIn("<script", rendered)

    def test_four_real_archives_preserve_every_algorithm_queue_and_na(self) -> None:
        archives = analysis.load_archives(SUITE_DIR / "stats")
        counts = {}
        for row in archives:
            name = Path(row["source"]["path"]).name
            counts[name] = counts.get(name, 0) + 1
            self.assertEqual(row["kind"], "archival_route_benchmark")
            for key in ("total_travel_time_sec", "demand_time_sec", "routes_completed", "tti", "edge_load_max"):
                self.assertIsNone(row["metrics"][key])
            self.assertEqual(len(row["reported_metrics"]), 10)
        self.assertEqual(counts, {"stats_summary.txt": 72, "stats_summary-15.05.26-23:00.txt": 28,
                                  "stats_summary-16.05.26-00:00.txt": 28, "stats_summary-16.05.26-02:00.txt": 28})
        self.assertEqual(len(archives), 156)
        self.assertIn("Bi-Dijkstra", {row["algorithm"] for row in archives})
        self.assertIn("ALT w=1.2", {row["algorithm"] for row in archives})
        self.assertIn("quickheap", {row["queue"] for row in archives})
        summary = self.compare(archives)
        output = self.root / "output"
        analysis.write_outputs(summary, output)
        with (output / "metrics.csv").open(encoding="utf-8", newline="") as stream:
            rows = list(csv.DictReader(stream))
        self.assertEqual(len(rows), 158)
        self.assertTrue(all(row["demand_time_sec"] == "N/A" for row in rows[2:]))
        saved = json.loads((output / "summary.json").read_text())
        self.assertIsNone(saved["archives"][0]["metrics"]["total_travel_time_sec"])

    def test_zero_tti_sample_count_masks_fallback_without_changing_raw_json(self) -> None:
        self.so["metrics"].update(tti_sample_count=0, tti=1.0, planned_vs_actual_ratio=1.0)
        self.so["runtime"]["route_observation_wall_sec"] = 3.5
        run = self.load(self.so, "so")
        self.assertIsNone(run["metrics"]["tti"])
        self.assertIsNone(run["metrics"]["planned_vs_actual_ratio"])
        self.assertEqual(run["raw"]["metrics"]["tti"], 1.0)
        self.assertEqual(run["raw"]["metrics"]["planned_vs_actual_ratio"], 1.0)
        self.assertEqual(json.loads((self.root / "so.json").read_text())["metrics"]["tti"], 1.0)
        self.assertEqual(run["metrics"]["route_observation_wall_sec"], 3.5)
        self.so["metrics"]["tti_sample_count"] = 1
        self.assertEqual(self.load(self.so, "so")["metrics"]["tti"], 1.0)

    def test_unit_conversion_is_shared_between_dashboards(self) -> None:
        summary = self.compare()
        self.assertEqual(summary["runs"]["so"]["metrics"]["route_time_avg_ms"], 2.5)
        self.assertEqual(summary["runs"]["so"]["metrics"]["peak_rss_mib"], 2)
        for variant in ("A", "B", "V"):
            rendered = analysis.render_dashboard(summary, variant)
            self.assertIn("Среднее время вычисления маршрута", rendered)
            self.assertIn("агент·с", rendered)
            self.assertIn(">2.5<", rendered)
            self.assertIn(summary["runs"]["so"]["provenance"]["result"]["uri"], rendered)
            self.assertIn("N/A", rendered)

    def test_manifest_and_json_provenance_with_cli_no_subprocesses(self) -> None:
        self.load(self.so, "so")
        self.load(self.ue, "ue")
        manifest = self.root / "manifest.json"
        manifest.write_text(json.dumps({"git_revision": "test-revision", "effective_config": {"policy": "so"}}))
        with mock.patch.object(subprocess, "run", side_effect=AssertionError("Запуск процесса запрещён")), \
                mock.patch.object(subprocess, "Popen", side_effect=AssertionError("Запуск процесса запрещён")), \
                contextlib.redirect_stdout(io.StringIO()):
            result = analysis.main(["--so", str(self.root / "so.json"), "--ue", str(self.root / "ue.json"),
                                    "--archives-dir", str(SUITE_DIR / "stats"), "--output", str(self.root / "output"), "--synthetic"])
        self.assertEqual(result, 0)
        files = {path.name for path in (self.root / "output").iterdir()}
        expected = {"summary.json", "metrics.csv", "time_series.csv", "dashboard_A.html", "dashboard_B.html", "dashboard_V.html"}
        for variant in ("A", "B", "V"):
            expected.update(f'chart_{variant}_{model["id"]}.svg' for model in analysis.chart_models(self.compare(analysis.load_archives(SUITE_DIR / "stats")), variant))
        self.assertEqual(files, expected)
        saved = json.loads((self.root / "output" / "summary.json").read_text())
        self.assertEqual(saved["runs"]["so"]["provenance"]["manifest_record"]["git_revision"], "test-revision")
        self.assertEqual(len(saved["runs"]["so"]["provenance"]["result"]["sha256"]), 64)
        self.assertTrue(saved["synthetic"])

    def test_time_series_numbers_shared_domains_and_ten_temporal_panels(self) -> None:
        self.so, self.ue = with_series(self.so), with_series(self.ue)
        self.ue["time_series"][-1].update(demand_time_sec=300, total_travel_time_sec=200,
            completed_travel_time_sec=100, active_travel_time_sec=100, external_wait_time_sec=100)
        summary = self.compare()
        models = {variant: analysis.chart_models(summary, variant) for variant in ("A", "B", "V")}
        for variant in models:
            self.assertEqual(sum(model["kind"] == "time_series" for model in models[variant]), 10)
            self.assertEqual(models[variant][0]["x_domain"], [0, 100])
            self.assertEqual(models[variant][0]["y_domain"], [0, 324])
        demand = models["A"][0]["series"][0]
        self.assertEqual(demand["points"], [[0, 0], [50, 75], [100, 150]])
        svg = analysis.svg_chart(models["A"][0])
        root = ET.fromstring(svg)
        ns = {"s": "http://www.w3.org/2000/svg"}
        line = root.find('.//s:g[@data-series="so.demand_time_sec"]', ns)
        self.assertEqual(line.attrib["data-point-count"], "3")
        self.assertEqual([float(point.attrib["data-y"]) for point in line.findall("s:circle", ns)], [0, 75, 150])
        for variant in ("A", "B", "V"):
            rendered = analysis.render_dashboard(summary, variant)
            self.assertIn("Внешнее ожидание до начала", rendered)
            self.assertIn("фактический интервал 50…50 с", rendered)
            self.assertNotIn("<script", rendered)
            self.assertNotIn("https://", rendered)

    def test_missing_invalid_and_single_sample_never_invent_curves(self) -> None:
        missing = self.compare()
        self.assertEqual(missing["runs"]["so"]["time_series"]["status"], "missing")
        self.assertIn("Нет наблюдений — кривая не построена", analysis.render_dashboard(missing, "V"))
        self.assertTrue(all(not line["points"] for model in analysis.chart_models(missing, "V") for line in model["series"]))
        original = with_series(self.so)
        for samples in ({}, [{"sim_time_sec": -1}], [{"sim_time_sec": 1}, {"sim_time_sec": 1}],
                        [{"sim_time_sec": 2}, {"sim_time_sec": 1}], [False]):
            with self.subTest(samples=samples):
                raw = copy.deepcopy(original)
                raw["time_series"] = samples
                series = self.load(raw, "so")["time_series"]
                self.assertEqual(series["status"], "invalid")
                self.assertFalse(series["points"])
        self.so = copy.deepcopy(original)
        self.so["time_series"] = [original["time_series"][1]]
        summary = self.compare()
        svg = analysis.svg_chart(analysis.chart_models(summary, "B")[0])
        root = ET.fromstring(svg)
        ns = {"s": "http://www.w3.org/2000/svg"}
        line = root.find('.//s:g[@data-series="so.demand_time_sec"]', ns)
        self.assertEqual(len(line.findall("s:circle", ns)), 1)
        self.assertEqual(len(line.findall("s:path", ns)), 0)

    def test_tti_mask_gaps_and_speed_null_do_not_mutate_raw(self) -> None:
        self.so = with_series(self.so)
        self.so["time_series"][1]["demand_time_sec"] = -1
        self.so["time_series"][2].update(physical_free_flow_agents=0, physical_queue_agents=0)
        run = self.load(self.so, "so")
        self.assertIsNone(run["time_series"]["points"][0]["tti"])
        self.assertEqual(run["raw"]["time_series"][0]["tti"], 1)
        self.assertIsNone(run["time_series"]["points"][1]["demand_time_sec"])
        self.assertIsNone(run["time_series"]["points"][2]["mean_physical_speed_mps"])
        summary = analysis.compare_runs(run, self.load(self.ue, "ue"), [])
        root = ET.fromstring(analysis.svg_chart(analysis.chart_models(summary, "B")[0]))
        ns = {"s": "http://www.w3.org/2000/svg"}
        line = root.find('.//s:g[@data-series="so.demand_time_sec"]', ns)
        self.assertEqual(line.attrib["data-point-count"], "2")
        self.assertFalse(line.findall("s:path", ns), "Пробел нельзя соединять линией")
        self.assertIn("пробел", " ".join(run["time_series"]["issues"]))

    def test_state_subsets_not_stacked_and_bad_sums_warn(self) -> None:
        self.so, self.ue = with_series(self.so), with_series(self.ue)
        summary = self.compare()
        series = summary["runs"]["so"]["time_series"]
        self.assertFalse(series["issues"])
        models = {model["id"]: model for model in analysis.chart_models(summary, "V")}
        fields = {line["field"] for line in models["physical_states"]["series"]}
        self.assertNotIn("pending_route_agents", fields)
        self.assertNotIn("physical_in_queue_agents", fields)
        self.assertNotIn("finished", fields)
        rendered = analysis.render_dashboard(summary, "V")
        self.assertIn("Эти линии нельзя складывать", rendered)
        self.so["time_series"][1].update(physical_in_queue_agents=99, unfinished_trips=1)
        issues = self.compare()["runs"]["so"]["time_series"]["issues"]
        self.assertTrue(any("несогласованная сумма состояний" in issue for issue in issues))
        self.assertTrue(any("in_queue" in issue for issue in issues))

    def test_new_queue_and_jam_checks_or_series_violations_block(self) -> None:
        for field in analysis.OPTIONAL_INVARIANT_FIELDS:
            baseline_so, baseline_ue = copy.deepcopy(self.so), copy.deepcopy(self.ue)
            for value in (None, -1, False, 1):
                with self.subTest(field=field, value=value):
                    self.so, self.ue = copy.deepcopy(baseline_so), copy.deepcopy(baseline_ue)
                    self.so["metrics"][field] = 0
                    self.ue["metrics"][field] = value
                    self.assert_disabled(self.compare())
            self.so, self.ue = copy.deepcopy(baseline_so), copy.deepcopy(baseline_ue)
            self.so["metrics"][field] = self.ue["metrics"][field] = 0
            self.assertTrue(self.compare()["pairing"]["comparable"])
        self.so = with_series(self.so)
        self.so["time_series"][1]["edge_queue_error_l1"] = 3
        summary = self.compare()
        self.assert_disabled(summary)
        self.assertFalse(summary["diagnostics"]["so"]["physical_invariants_passed"])
        self.assertIn("not_comparable", analysis.render_dashboard(summary, "V"))

    def test_archives_distributions_preserve_all_rows_no_time_axis(self) -> None:
        summary = self.compare(analysis.load_archives(SUITE_DIR / "stats"))
        for variant in ("A", "B"):
            distributions = [model for model in analysis.chart_models(summary, variant) if model["kind"] == "archive_distribution"]
            self.assertEqual(len(distributions), 2)
            for model in distributions:
                self.assertEqual(sum(len(line["points"]) for line in model["series"]), 156)
                self.assertEqual(sorted(len(line["points"]) for line in model["series"]), [28, 28, 28, 72])
                self.assertEqual(model["y_domain"], [0, 1])
                self.assertNotIn("время, с", model["xlabel"])
                self.assertIn("Не временной ряд", model["note"])
        self.assertEqual(len(analysis.chart_models(summary, "V")), 10)

    def test_svg_csv_exports_are_full_and_png_is_explicit(self) -> None:
        self.so, self.ue = with_series(self.so), with_series(self.ue)
        summary = self.compare()
        output = self.root / "charts"
        with mock.patch.object(analysis, "export_png") as png:
            analysis.write_outputs(summary, output)
            png.assert_not_called()
            analysis.write_outputs(summary, output, png=True)
            self.assertEqual(png.call_count, 3)
        with (output / "time_series.csv").open(newline="") as stream:
            rows = list(csv.DictReader(stream))
        self.assertEqual(len(rows), 6)
        self.assertEqual(rows[0]["tti"], "N/A")
        self.assertEqual(rows[2]["demand_time_sec"], "150")
        for path in output.glob("*.svg"):
            ET.fromstring(path.read_text())

    def test_repeatability_keeps_n3_values_and_never_averages_series(self) -> None:
        pairs = [{"ordinal": index + 1, "so": (None, self.root / f"so{index}.json"),
                  "ue": (None, self.root / f"ue{index}.json")} for index in range(3)]
        manifest_path = self.root / "run_manifest.jsonl"
        manifest_records = []
        for index, pair in enumerate(pairs):
            so = with_series(example("so"))
            ue = with_series(example("ue"))
            for raw in (so, ue):
                raw["duration_sec"] = raw["actual_sim_time_sec"] = 3600
                raw["metrics"].update(routes_unfinished=4, demand_unresolved=4)
                raw["time_series"][-1].update(
                    physical_free_flow_agents=4, physical_queue_agents=0,
                    physical_in_queue_agents=0, virtual_buffer_agents=0,
                    waiting_admission_agents=0, pending_route_agents=0,
                    unfinished_trips=4, unresolved_demand=4)
            so["metrics"]["demand_time_sec"] += index * 100
            ue["metrics"]["demand_time_sec"] += index * 150
            for role, raw in (("so", so), ("ue", ue)):
                pair[role][1].write_text(json.dumps(raw), encoding="utf-8")
                if index:
                    snapshot = self.root / f"{role}{index}-source-suite.toml"
                    snapshot.write_text("# test config\n", encoding="utf-8")
                    record = {"run_id": f"{role}-repeat-{index}",
                        "source_snapshot_path": str(snapshot), "run_manifest_path": str(manifest_path)}
                    pair[role] = (record, pair[role][1])
                    manifest_records.append(record)
        manifest_path.write_text("\n".join(json.dumps(record) for record in manifest_records), encoding="utf-8")
        result = analysis.summarize_repeatability(pairs)
        self.assertEqual(result["pairing_status"], "static_inputs_match")
        self.assertEqual(result["statistics"]["demand_time_sec"]["so"]["values"], [150, 250, 350])
        self.assertEqual(result["paired_differences"]["demand_time_sec"]["values_ue_minus_so"], [0, 50, 100])
        self.assertIn("pathwise", result["interpretation"])
        self.assertEqual(result["runs"]["so"][0]["time_series"]["sample_count"], 3)
        output = self.root / "repeatability"
        analysis.write_repeatability_outputs(result, output)
        with (output / "repeatability_runs.csv").open(encoding="utf-8", newline="") as stream:
            repeat_rows = list(csv.DictReader(stream))
        self.assertEqual(len(repeat_rows), 6)
        self.assertEqual([sum(row["role"] == role for row in repeat_rows) for role in ("so", "ue")], [3, 3])
        self.assertTrue(all(row["sample_count"] == "3" for row in repeat_rows))
        self.assertEqual({row["role"] for row in repeat_rows}, {"so", "ue"})
        self.assertEqual({row["final_physical_free_flow_agents"] for row in repeat_rows}, {"4"})
        self.assertEqual({row["final_unfinished_trips"] for row in repeat_rows}, {"4"})
        self.assertEqual({row["final_unresolved_demand"] for row in repeat_rows}, {"4"})
        self.assertEqual({run["run_manifest"]["path"] for role in ("so", "ue") for run in result["runs"][role][1:]},
                         {str(manifest_path.resolve())})
        self.assertTrue(all(run["source_config"]["path"].endswith("-source-suite.toml")
                            for role in ("so", "ue") for run in result["runs"][role][1:]))
        saved = json.loads((output / "repeatability_summary.json").read_text())
        self.assertEqual(saved["runs"]["ue"][2]["metrics"]["demand_time_sec"], 450)
        self.assertEqual(saved["runs"]["so"][1]["time_series"]["final_state"]["physical_free_flow_agents"], 4)
        self.assertIn("Временные ряды повторов хранятся только как отдельные исходные запуски", (output / "repeatability.html").read_text())
        root = ET.fromstring((output / "repeatability_demand_time_sec.svg").read_text())
        self.assertEqual(len(root.findall('.//{http://www.w3.org/2000/svg}circle')), 8)

    def test_repeat_manifest_uses_manifest_runs_without_duplicating_baseline(self) -> None:
        records = []
        baseline_paths = {}
        for role in ("so", "ue"):
            baseline = self.root / f"{role}-baseline.json"
            raw = with_series(example(role))
            raw["duration_sec"] = raw["actual_sim_time_sec"] = 3600
            raw["metrics"].update(routes_unfinished=4, demand_unresolved=4)
            raw["time_series"][-1].update(physical_free_flow_agents=4, physical_queue_agents=0,
                physical_in_queue_agents=0, virtual_buffer_agents=0, waiting_admission_agents=0,
                pending_route_agents=0, unfinished_trips=4, unresolved_demand=4)
            baseline.write_text(json.dumps(raw), encoding="utf-8")
            baseline_paths[role] = baseline
            for repeat in range(1, 4):
                path = baseline if repeat == 1 else self.root / f"{role}-repeat-{repeat}.json"
                if repeat > 1:
                    repeated = copy.deepcopy(raw)
                    repeated["metrics"]["demand_time_sec"] += repeat * (100 if role == "so" else 150)
                    repeated["metrics"]["total_travel_time_sec"] += repeat * 10
                    path.write_text(json.dumps(repeated), encoding="utf-8")
                snapshot = self.root / f"{role}-repeat-{repeat}.toml"
                snapshot.write_text("# synthetic config\n", encoding="utf-8")
                records.append({"status": "completed", "exit_code": 0, "policy": role, "repeat": repeat,
                    "effective_config": {"seed": raw["seed"]}, "metrics_path": str(path),
                    "source_snapshot_path": str(snapshot), "run_id": f"{role}-{repeat}"})
        manifest = self.root / "manifest-three.jsonl"
        manifest.write_text("\n".join(json.dumps(record) for record in records), encoding="utf-8")
        pairs = analysis.load_repeatability_pairs(baseline_paths["so"], baseline_paths["ue"], manifest)
        self.assertEqual(len(pairs), 3)
        self.assertEqual([pair["so"][1] for pair in pairs], [baseline_paths["so"], self.root / "so-repeat-2.json", self.root / "so-repeat-3.json"])
        result = analysis.summarize_repeatability(pairs)
        self.assertEqual(result["sample_count"], 3)
        self.assertEqual(result["statistics"]["demand_time_sec"]["so"]["values"], [150, 350, 450])
        self.assertEqual(result["kind"], "descriptive_repeatability_n3")

        output = self.root / "repeatability-general"
        analysis.write_repeatability_outputs(result, output)
        with (output / "repeatability.csv").open(encoding="utf-8", newline="") as stream:
            rows = list(csv.reader(stream))
        self.assertEqual(len(rows[0]), 3 + 3 + 2 + 3 + 2 + 3)
        self.assertIn("n=3", (output / "repeatability.html").read_text(encoding="utf-8"))
        root = ET.fromstring((output / "repeatability_demand_time_sec.svg").read_text(encoding="utf-8"))
        self.assertEqual(len(root.findall('.//{http://www.w3.org/2000/svg}circle')), 8)

        result_n4 = analysis.summarize_repeatability(pairs + [{"ordinal": 4, "so": pairs[2]["so"], "ue": pairs[2]["ue"]}])
        self.assertEqual(result_n4["sample_count"], 4)
        self.assertEqual(result_n4["statistics"]["demand_time_sec"]["so"]["mean"], 350)
        svg_n4 = ET.fromstring(analysis.render_repeatability_svg(result_n4, "demand_time_sec"))
        self.assertEqual(len(svg_n4.findall('.//{http://www.w3.org/2000/svg}circle')), 10)

    def test_repeat_manifest_rejects_missing_or_nonsequential_repeats(self) -> None:
        paths, records = [], []
        for role, repeat in (("so", 1), ("so", 3), ("ue", 1), ("ue", 3)):
            path = self.root / f"{role}-{repeat}.json"
            raw = with_series(example(role))
            raw["duration_sec"] = raw["actual_sim_time_sec"] = 3600
            path.write_text(json.dumps(raw), encoding="utf-8")
            paths.append(path)
            records.append({"status": "completed", "exit_code": 0, "policy": role, "repeat": repeat,
                "effective_config": {"seed": 12648430}, "metrics_path": str(path)})
        manifest = self.root / "manifest-gap.jsonl"
        manifest.write_text("\n".join(json.dumps(record) for record in records), encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "подряд от 1"):
            analysis.load_repeatability_pairs(paths[0], paths[2], manifest)

    def test_nonfinite_json_rejected_and_archive_metric_missing_is_na(self) -> None:
        path = self.root / "invalid.json"
        for text in ('{"metrics": {"tti": NaN}}', '{"metrics": {"tti": 1e9999}}'):
            with self.subTest(text=text):
                path.write_text(text)
                with self.assertRaises(ValueError):
                    analysis.read_json(path)
        archive = self.root / "stats_summary-example.txt"
        archive.write_text("=== GLOBAL BENCHMARK SUMMARY ===\n\nAlgorithm: ALT, Queue: radix\n  Mean Time: 2.5 ms\n")
        row = analysis.parse_archive(archive)[0]
        self.assertEqual(row["metrics"]["route_time_avg_ms"], 2.5)
        self.assertIsNone(row["metrics"]["route_qps"])
        self.assertIsNone(row["metrics"]["routes_completed"])


if __name__ == "__main__":
    unittest.main()
