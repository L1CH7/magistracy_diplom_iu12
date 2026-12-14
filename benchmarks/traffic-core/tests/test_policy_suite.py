#!/usr/bin/env python3
"""Проверки обёртки серий без графов и без запуска архивного baseline."""

from __future__ import annotations

import contextlib
import hashlib
import importlib.util
import io
import json
import os
import subprocess
import sys
import tempfile
import time
import tomllib
import unittest
from datetime import datetime
from pathlib import Path
from unittest import mock


SUITE_DIR = Path(__file__).resolve().parents[1]
RUNNER = SUITE_DIR / "run_policy_suite.py"
SPEC = importlib.util.spec_from_file_location("policy_suite", RUNNER)
suite = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(suite)


class PolicySuiteTests(unittest.TestCase):
    def setUp(self) -> None:
        scratch = Path("/var/tmp/scratch/aa0a7471-396a-4d64-894d-a4d3783fddae")
        scratch.mkdir(parents=True, exist_ok=True)
        self.temporary = tempfile.TemporaryDirectory(prefix="policy-suite-test-", dir=scratch)
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.config = self.root / "nested" / "config" / "suite.toml"
        self.config.parent.mkdir(parents=True)
        self.output = self.root / "results"
        self.stub = self.root / "stub.py"
        self.write_stub()

    def write_stub(self, behavior: str = "valid", delay: float = 0.0) -> None:
        # Настоящий отдельный процесс принимает тот же плоский TOML-контракт, что C++.
        self.stub.write_text(
            f"#!{sys.executable}\n"
            "import json, pathlib, sys, time, tomllib\n"
            "if len(sys.argv) > 1 and sys.argv[1] == '--help':\n"
            "    print('demand_mode closed_loop record fixed_replay demand_tape')\n"
            "    raise SystemExit(0)\n"
            "config = tomllib.loads(pathlib.Path(sys.argv[2]).read_text())\n"
            f"time.sleep({delay!r})\n"
            "print('stub stdout', flush=True)\n"
            "print('stub stderr', file=sys.stderr, flush=True)\n"
            "result = pathlib.Path(config['json'])\n"
            + {
                "valid": "result.write_text(json.dumps({'policy': config['policy'], 'forecast_mode': config['forecast_mode'], 'value': 1.0}))\n",
                "missing": "pass\n",
                "invalid": "result.write_text('{broken')\n",
                "empty": "result.write_text('{}')\n",
                "array": "result.write_text('[]')\n",
                "nonfinite": "result.write_text('{\"value\": NaN}')\n",
                "overflow": "result.write_text('{\"value\": 1e9999}')\n",
                "exit": "sys.exit(7)\n",
            }[behavior],
            encoding="utf-8",
        )
        self.stub.chmod(0o755)

    def write_suite(self, runs: str = "", extra: str = "", defaults: str = "") -> None:
        if not runs:
            runs = '[[runs]]\nname = "oracle_so"\ngroups = ["oracle", "fast"]\npolicy = "so"\n'
        self.config.write_text(
            '[experiment]\nname = "test-suite"\nroot = "../.."\n'
            'binary = "stub.py"\noutput_dir = "results"\n'
            + extra + '\n[defaults]\ndata = "graphs"\n'
            + ('' if 'wp_dist' in defaults else 'wp_dist = [1.0]\n')
            + defaults + '\n' + runs,
            encoding="utf-8",
        )

    def invoke(self, *arguments: str, cwd: Path | None = None) -> subprocess.CompletedProcess:
        return subprocess.run(
            [sys.executable, str(RUNNER), "--config", str(self.config), *arguments],
            cwd=cwd or self.root, capture_output=True, text=True, check=False, timeout=20,
        )

    def records(self) -> list[dict]:
        return [json.loads(line) for line in (self.output / "run_manifest.jsonl").read_text().splitlines()]

    def test_success_links_source_effective_config_and_logs(self) -> None:
        self.write_suite()
        result = self.invoke()
        self.assertEqual(result.returncode, 0, result.stderr)
        record, = self.records()
        self.assertEqual(record["policy"], "oracle_so")
        self.assertEqual(record["forecast_mode"], "rolling_edge_occupancy")
        self.assertEqual(record["exit_code"], 0)
        self.assertIsNone(record["error"])
        self.assertEqual(record["source_config_path"], str(self.config))
        source = self.config.read_bytes()
        self.assertEqual(Path(record["source_snapshot_path"]).read_bytes(), source)
        self.assertEqual(record["source_config_sha256"], hashlib.sha256(source).hexdigest())
        effective = Path(record["config_path"]).read_bytes()
        self.assertEqual(record["config_sha256"], hashlib.sha256(effective).hexdigest())
        config = tomllib.loads(effective.decode())
        self.assertEqual(config, record["effective_config"])
        self.assertEqual(config["data"], str(self.root / "graphs"))
        self.assertEqual(config["policy"], "oracle_so")
        self.assertEqual(config["forecast_mode"], "rolling_edge_occupancy")
        self.assertEqual(record["demand_mode"], "closed_loop")
        self.assertFalse(record["demand_tape_enabled"])
        self.assertIsNone(record["demand_tape_hash"])
        self.assertEqual(config["json"], record["metrics_path"])
        self.assertEqual(set(config), set(suite.RUN_DEFAULTS) | {"json"})
        self.assertNotIn("demand_mode", config)
        self.assertEqual(record["command"], [str(self.stub), "--config", record["config_path"]])
        self.assertEqual(record["cwd"], str(self.root))
        self.assertIn("stub stdout", Path(record["stdout_path"]).read_text())
        self.assertIn("stub stderr", Path(record["stderr_path"]).read_text())
        self.assertLessEqual(datetime.fromisoformat(record["started_at"]), datetime.fromisoformat(record["finished_at"]))
        self.assertGreaterEqual(record["elapsed_sec"], 0)
        self.assertIn("git_revision", record)
        self.assertIn("git_dirty", record)
        self.assertEqual(json.loads((Path(record["config_path"]).parent / "manifest.json").read_text()), record)
        self.assertFalse((self.output / "runs.sqlite3").exists())

    def test_default_root_is_config_directory(self) -> None:
        self.config.write_text('[defaults]\ndata = "graphs"\n[[runs]]\nname = "a"\n', encoding="utf-8")
        experiment, _, runs = suite.load_suite(self.config)
        self.assertEqual(experiment["root"], self.config.parent)
        self.assertEqual(runs[0]["values"]["data"], str(self.config.parent / "graphs"))

    def test_cli_paths_are_relative_to_cwd(self) -> None:
        self.write_suite()
        result = self.invoke("--binary", "stub.py", "--output", "overridden")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(self.output.exists())
        records = [json.loads(line) for line in (self.root / "overridden" / "run_manifest.jsonl").read_text().splitlines()]
        self.assertEqual(records[0]["command"][0], str(self.stub))

    def test_group_intersection_name_and_repeats(self) -> None:
        self.write_suite(
            runs='[[runs]]\nname = "a"\ngroups = ["fast", "oracle"]\n'
                 '[[runs]]\nname = "b"\ngroups = ["slow", "oracle"]\nrepeats = 3\npolicy = "ue"\n',
            extra='repeats = 2\n',
        )
        result = self.invoke("--group", "oracle", "--only", "a")
        self.assertEqual(result.returncode, 0, result.stderr)
        records = self.records()
        self.assertEqual([record["run_name"] for record in records], ["a", "a"])
        self.assertEqual([record["repeat"] for record in records], [1, 2])
        result = self.invoke("--group", "slow")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual([record["repeat"] for record in self.records()[2:]], [1, 2, 3])
        self.assertEqual(len({record["run_id"] for record in self.records()}), 5)

    def test_unknown_names_or_groups_fail_before_any_run(self) -> None:
        self.write_suite()
        for arguments in (("--only", "oracle_so", "--only", "typo"),
                          ("--group", "oracle", "--group", "typo")):
            with self.subTest(arguments=arguments):
                result = self.invoke(*arguments)
                self.assertEqual(result.returncode, 2)
                self.assertIn("Неизвестный отбор", result.stderr)
                self.assertFalse(self.output.exists())

    def test_duplicate_names_are_rejected(self) -> None:
        self.write_suite('[[runs]]\nname = "same"\n[[runs]]\nname = "same"\n')
        result = self.invoke()
        self.assertEqual(result.returncode, 2)
        self.assertIn("Повторяющийся", result.stderr)
        self.assertFalse(self.output.exists())

    def test_dry_run_has_no_files_and_does_not_require_binary(self) -> None:
        self.write_suite(extra='repeats = 2\n')
        result = self.invoke("--dry-run", "--binary", "nonexistent")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("План: 2 прогонов", result.stdout)
        self.assertFalse(self.output.exists())

    def test_second_suite_invocation_preserves_first_results(self) -> None:
        self.write_suite()
        self.assertEqual(self.invoke().returncode, 0)
        record, = self.records()
        original = {path: path.read_bytes() for path in Path(record["config_path"]).parent.iterdir()}
        self.assertEqual(self.invoke().returncode, 0)
        records = self.records()
        self.assertNotEqual(records[0]["run_id"], records[1]["run_id"])
        for path, payload in original.items():
            self.assertEqual(path.read_bytes(), payload)

    def test_collision_never_rewrites_existing_directory(self) -> None:
        self.write_suite()
        self.output.mkdir()
        protected = self.output / "collision"
        protected.mkdir()
        sentinel = protected / "effective.toml"
        sentinel.write_text("KEEP", encoding="utf-8")
        with mock.patch.object(suite.uuid, "uuid4", return_value=mock.Mock(hex="collision")):
            with contextlib.redirect_stdout(io.StringIO()):
                with self.assertRaises(FileExistsError):
                    suite.main(["--config", str(self.config)])
        self.assertEqual(sentinel.read_text(), "KEEP")
        self.assertFalse((self.output / "run_manifest.jsonl").exists())

    def test_exec_error_is_recorded(self) -> None:
        self.write_suite()
        result = self.invoke("--binary", str(self.root / "missing-executable"))
        self.assertEqual(result.returncode, 1)
        record, = self.records()
        self.assertEqual(record["status"], "failed")
        self.assertIsNone(record["exit_code"])
        self.assertIn("exec:", record["error"])
        self.assertIn("exec", Path(record["stderr_path"]).read_text())

    def test_nonzero_child_exit_is_recorded(self) -> None:
        self.write_suite()
        self.write_stub("exit")
        result = self.invoke()
        self.assertEqual(result.returncode, 1)
        record, = self.records()
        self.assertEqual(record["exit_code"], 7)
        self.assertEqual(record["status"], "failed")
        self.assertIn("кодом 7", record["error"])

    def test_missing_invalid_and_empty_metrics_are_failures(self) -> None:
        self.write_suite()
        for behavior in ("missing", "invalid", "empty", "array", "nonfinite", "overflow"):
            with self.subTest(behavior=behavior):
                self.write_stub(behavior)
                result = self.invoke()
                self.assertEqual(result.returncode, 1, result.stderr)
                record = self.records()[-1]
                self.assertEqual(record["exit_code"], 0)
                self.assertEqual(record["status"], "failed")
                self.assertIn("metrics:", record["error"])

    def test_schema_errors_fail_without_results(self) -> None:
        invalid_defaults = (
            'unknown = 1\n', 'agents = true\n', 'dt = -1.0\n',
            'wp_dist = []\n', 'wp_dist = [nan]\n', 'wp_dist = [0.0]\n',
            'wp_dist = [-1.0]\n', 'wp_dist = [' + ', '.join(['1.0'] * 16) + ']\n',
            'policy = "baseline"\n', 'json = "stolen.json"\n', 'respawn = 1\n',
            'diurnal_profile_enabled = false\n',
        )
        for invalid in invalid_defaults:
            with self.subTest(invalid=invalid):
                self.write_suite(defaults=invalid)
                result = self.invoke()
                self.assertEqual(result.returncode, 2)
                self.assertFalse(self.output.exists())

    @unittest.skipUnless(os.environ.get("SIMULATION_BENCHMARK_BINARY"), "C++ бинарник не задан")
    def test_effective_toml_is_accepted_by_cpp_validator(self) -> None:
        binary = Path(os.environ["SIMULATION_BENCHMARK_BINARY"]).resolve()
        self.write_suite(
            '[[runs]]\nname = "so"\npolicy = "so"\n'
            '[[runs]]\nname = "ue"\npolicy = "ue"\n',
        )
        # Сначала штатная обёртка создаёт настоящие effective TOML через заглушку.
        result = self.invoke()
        self.assertEqual(result.returncode, 0, result.stderr)
        for record in self.records():
            with self.subTest(policy=record["policy"]):
                self.assertEqual(record["effective_config"]["accel"], 1000.0)
                self.assertEqual(record["effective_config"]["wp_dist"], [1.0])
                validated = subprocess.run(
                    [str(binary), "--config", record["config_path"], "--validate-config"],
                    capture_output=True, text=True, check=False, timeout=10,
                )
                self.assertEqual(validated.returncode, 0, validated.stderr)
                values = json.loads(validated.stdout)
                for key in ("policy", "agents", "seed", "dt", "data", "json"):
                    self.assertEqual(values[key], record["effective_config"][key])
                self.assertEqual(values["forecast_mode"], "rolling_edge_occupancy")
                self.assertNotIn("respawn", values)

    def test_tape_plan_dry_run_is_five_runs_and_creates_no_files(self) -> None:
        config = SUITE_DIR / "configs" / "policy_modes_with_tape.toml"
        output = SUITE_DIR / "results" / "policy_modes_with_tape"
        result = subprocess.run(
            [sys.executable, str(RUNNER), "--config", str(config), "--dry-run"],
            capture_output=True, text=True, check=False, cwd=self.root, timeout=20,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("План: 5 прогонов", result.stdout)
        names = [line.split(":", 1)[0] for line in result.stdout.splitlines()
                 if line.startswith(("td_alt_record:", "oracle_"))]
        self.assertEqual(names, ["td_alt_record", "oracle_ue_fixed_replay", "oracle_so_fixed_replay",
                                 "oracle_ue_closed_loop", "oracle_so_closed_loop"])
        self.assertFalse(output.exists())

    def test_tape_execution_fails_closed_before_creating_results_without_capability(self) -> None:
        runs = ('[[runs]]\nname = "record"\npolicy = "td_alt"\n'
                'demand_mode = "record"\ndemand_tape = "tape.bin"\n')
        self.write_suite(runs=runs)
        self.stub.write_text(f"#!{sys.executable}\nprint('closed_loop only')\n", encoding="utf-8")
        self.stub.chmod(0o755)
        result = self.invoke()
        self.assertEqual(result.returncode, 2)
        self.assertIn("tape capability", result.stderr)
        self.assertFalse(self.output.exists())

    def test_tape_record_refuses_existing_output(self) -> None:
        tape = self.root / "tape.bin"
        tape.write_bytes(b"existing")
        runs = ('[[runs]]\nname = "record"\npolicy = "td_alt"\n'
                'demand_mode = "record"\ndemand_tape = "tape.bin"\n')
        self.write_suite(runs=runs)
        self.write_stub()
        result = self.invoke("--binary", str(self.stub))
        self.assertEqual(result.returncode, 2)
        self.assertIn("перезапись запрещена", result.stderr)
        self.assertFalse(self.output.exists())

    def test_tape_schema_requires_dependency_and_hash_source(self) -> None:
        runs = ('[[runs]]\nname = "replay"\npolicy = "oracle_ue"\n'
                'demand_mode = "fixed_replay"\ndemand_tape = "tape.bin"\n')
        self.write_suite(runs=runs)
        result = self.invoke("--dry-run")
        self.assertEqual(result.returncode, 2)
        self.assertIn("требуются depends_on", result.stderr)

    def test_git_revision_is_collected_for_repository_root(self) -> None:
        provenance = suite.git_state(SUITE_DIR)
        self.assertRegex(provenance["git_revision"], r"^[0-9a-f]{40}$")
        self.assertIsInstance(provenance["git_dirty"], bool)

    def test_heartbeat_for_silent_child(self) -> None:
        self.write_suite()
        self.write_stub(delay=5.3)
        started = time.monotonic()
        process = subprocess.Popen(
            [sys.executable, str(RUNNER), "--config", str(self.config)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        self.addCleanup(lambda: process.kill() if process.poll() is None else None)
        first_line = process.stdout.readline()
        heartbeat = process.stdout.readline()
        heartbeat_elapsed = time.monotonic() - started
        remaining, stderr = process.communicate(timeout=15)
        self.assertEqual(process.returncode, 0, stderr)
        self.assertIn("--config", first_line)
        self.assertIn("выполняется, прошло 5.0 с", heartbeat)
        self.assertLess(heartbeat_elapsed, 7.0)
        self.assertIn("готово", remaining)


if __name__ == "__main__":
    unittest.main(verbosity=2)
