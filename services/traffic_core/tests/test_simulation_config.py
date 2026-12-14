"""Проверки CLI/TOML настоящего simulation_benchmark без загрузки графа."""

import argparse
import json
import subprocess
import tempfile
import unittest
from pathlib import Path

BINARY = None
SCRATCH = Path("/var/tmp/scratch/aa0a7471-396a-4d64-894d-a4d3783fddae")


class SimulationConfigTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="config-tests-", dir=SCRATCH)
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.config = self.root / "run.toml"

    def invoke(self, text="", *args):
        self.config.write_text(text, encoding="utf-8")
        return subprocess.run(
            [str(BINARY), "--config", str(self.config), "--validate-config", *args],
            capture_output=True, text=True, check=False, timeout=10,
        )

    def test_policy_names_and_config_metadata(self):
        for policy in ("td_alt", "oracle_ue", "oracle_so"):
            with self.subTest(policy=policy):
                result = self.invoke(
                    f'policy="{policy}"\nduration=86400\nasf=2\nforecast_mode="rolling_edge_occupancy"\ndemand_mode="closed_loop"\n')
                self.assertEqual(result.returncode, 0, result.stderr)
                data = json.loads(result.stdout)
                self.assertEqual(data["policy"], policy)
                self.assertEqual(data["duration"], 86400)
                self.assertEqual(data["asf"], 2)
                self.assertEqual(data["demand_mode"], "closed_loop")
                self.assertEqual(data["demand_tape_hash"], None)
                self.assertEqual(data["forecast_mode"], "rolling_edge_occupancy")
                self.assertEqual(data["forecast"]["horizon_slots"], 32)
                self.assertEqual(data["forecast"]["horizon_sec"], 3600)
                self.assertEqual(data["forecast"]["slot_width_sec"], 112.5)
                self.assertEqual(data["forecast"]["semantics"], "vehicle_seconds_per_slot")
                self.assertTrue(data["forecast"]["live_occupancy_separate"])
                self.assertFalse(data["forecast"]["has_time_axis"])

    def test_unsupported_modes_rejected(self):
        for overrides in (
            ("forecast_mode", "off"),
            ("demand_mode", "fixed_replay"),
        ):
            with self.subTest(overrides=overrides):
                key, value = overrides
                result = self.invoke(f'{key}="{value}"\n')
                self.assertEqual(result.returncode, 2, result.stdout)

    def test_legacy_policy_aliases(self):
        for alias, canonical in (("ue", "oracle_ue"), ("so", "oracle_so")):
            with self.subTest(alias=alias):
                result = self.invoke("", "--policy", alias)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(json.loads(result.stdout)["policy"], canonical)

    def test_overrides_and_relative_paths(self):
        result = self.invoke(
            'policy="so"\nagents=17\nseed=21\ndt=0.5\n'
            'data="graph"\njson="result.json"\nwp_dist=[1.0]\n',
            "--policy", "ue", "--seed", "7", "--dt", "0.25",
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        data = json.loads(result.stdout)
        self.assertEqual((data["policy"], data["agents"], data["seed"], data["dt"]), ("oracle_ue", 17, 7, 0.25))
        self.assertEqual(data["data"], str(self.root / "graph"))
        self.assertEqual(data["json"], str(self.root / "result.json"))

    def test_unknown_keys_and_suite_rejected(self):
        for config in ('agnts=17\n', '[defaults]\nagents=17\n', '[experiment]\nname="x"\n'):
            with self.subTest(config=config):
                result = self.invoke(config)
                self.assertEqual(result.returncode, 2, result.stdout)

    def test_invalid_types_and_ranges(self):
        for config in (
            'agents="17"', 'agents=-1', 'agents=0', 'asf=65536', 'asf=0',
            'agents=1.5', 'respawn="false"', 'seed=-1', 'dt=nan', 'accel=inf',
            'dt=-0.5', 'chaos=101', 'policy="other"', 'forecast_mode="off"',
            'demand_mode="fixed_replay"', 'wp_dist=[]',
            'wp_dist=[0.0]', 'wp_dist=[-1.0,2.0]', 'wp_dist=[nan]', 'wp_dist=["one"]',
        ):
            with self.subTest(config=config):
                result = self.invoke(config + "\n")
                self.assertEqual(result.returncode, 2, result.stdout)

    def test_invalid_cli(self):
        for args in (
            ["--typo", "3"], ["--seed", "-1"], ["--agents", "4x"],
            ["--dt", "nan"], ["--respawn", "2"], ["--asf", "65536"], ["--dt"],
            ["--demand_mode", "fixed_replay"], ["--forecast_mode", "off"],
        ):
            with self.subTest(args=args):
                result = self.invoke("", *args)
                self.assertEqual(result.returncode, 2, result.stdout)

    def test_syntax_error_is_failure(self):
        result = self.invoke('agents=[\n')
        self.assertEqual(result.returncode, 2)

    def test_missing_oracle_data_does_not_produce_result(self):
        output = self.root / "metrics.json"
        result = subprocess.run(
            [str(BINARY), "--data", str(self.root / "missing"), "--use_affinity", "0",
             "--json", str(output)], capture_output=True, text=True, timeout=10, check=False,
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(output.exists())


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", type=Path, required=True)
    args, remaining = parser.parse_known_args()
    BINARY = args.binary.resolve()
    SCRATCH.mkdir(parents=True, exist_ok=True)
    unittest.main(argv=[__file__, *remaining])
