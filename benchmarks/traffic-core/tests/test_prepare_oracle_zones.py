#!/usr/bin/env python3
"""Направленность, воспроизводимость и повреждённые входы подготовки зон Oracle."""

import json
import os
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path


@unittest.skipUnless(os.environ.get("PREPARE_ORACLE_ZONES_BINARY"), "Утилита подготовки не задана")
class PrepareOracleZonesTests(unittest.TestCase):
    def setUp(self):
        self.binary = Path(os.environ["PREPARE_ORACLE_ZONES_BINARY"]).resolve()
        self.temporary = tempfile.TemporaryDirectory(prefix="oracle-zones-test-", dir="/var/tmp/scratch")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.data = self.root / "input"
        self.data.mkdir()
        self.output = self.root / "output"

    def fixture(self, nodes=5, arcs=None):
        if arcs is None:
            # 0,1,2 — SCC; 3 достигает её, 4 — недостижимый изолированный узел.
            arcs = [(0, 1, 1), (1, 2, 1), (2, 0, 1), (3, 0, 4)]
        for filename, oriented in (
            ("csr.bin", arcs), ("csr_rev.bin", [(v, u, w) for u, v, w in arcs]),
        ):
            rows, columns, weights = [0], [], []
            for node in range(nodes):
                for u, v, weight in oriented:
                    if u == node:
                        columns.append(v)
                        weights.append(weight)
                rows.append(len(columns))
            payload = struct.pack("<2I", nodes, len(columns))
            payload += struct.pack("<" + str(len(rows)) + "I", *rows)
            payload += struct.pack("<" + str(len(columns)) + "I", *columns)
            payload += struct.pack("<" + str(len(weights)) + "H", *weights)
            (self.data / filename).write_bytes(payload)
        geometry = struct.pack("<2I", nodes, nodes)
        geometry += struct.pack("<" + str(nodes + 1) + "I", *range(nodes + 1))
        geometry += bytes((-len(geometry)) % 8)
        geometry += b"".join(struct.pack("<2f", 49.0 + node * 0.001, 55.8) for node in range(nodes))
        geometry += bytes((-len(geometry)) % 8)
        geometry += struct.pack("<" + str(nodes) + "f", *([0.0] * nodes))
        (self.data / "geometry_flat.bin").write_bytes(geometry)

    def invoke(self, synthetic=True, output=None):
        command = [str(self.binary), "--data", str(self.data), "--output", str(output or self.output)]
        if synthetic:
            command.append("--synthetic")
        return subprocess.run(command, capture_output=True, text=True, timeout=20)

    def test_directed_coverage_and_hub_labels(self):
        self.fixture()
        result = self.invoke()
        self.assertEqual(result.returncode, 0, result.stderr)
        labels = struct.unpack("<5H", (self.output / "zone_labels.bin").read_bytes())
        hubs = struct.unpack("<512I", (self.output / "hub_nodes.bin").read_bytes())
        self.assertEqual(len(set(hubs)), 3)
        self.assertTrue(set(hubs) <= {0, 1, 2})
        for node in range(4):
            self.assertLess(labels[node], 512)
        self.assertEqual(labels[4], 65535)
        self.assertEqual(hubs[labels[3]], 0)
        for node in range(3):
            self.assertEqual(hubs[labels[node]], node)
        manifest = json.loads((self.output / "oracle_zones_manifest.json").read_text())
        self.assertEqual(manifest["largest_scc_nodes"], 3)
        self.assertEqual(manifest["distinct_hubs"], 3)
        self.assertEqual(manifest["covered_nodes"], 4)
        self.assertEqual(manifest["unreachable_nodes"], 1)
        self.assertEqual(manifest["coverage_fraction"], 0.8)
        self.assertEqual(sum(manifest["zone_sizes"]), 4)
        self.assertEqual(len(manifest["sources"]), 3)

    def test_small_graph_requires_explicit_synthetic(self):
        self.fixture()
        result = self.invoke(synthetic=False)
        self.assertEqual(result.returncode, 2)
        self.assertFalse(self.output.exists())

    def test_real_graph_requires_512_distinct_hubs(self):
        self.fixture(nodes=512, arcs=[(node, (node + 1) % 512, 1) for node in range(512)])
        result = self.invoke(synthetic=False)
        self.assertEqual(result.returncode, 0, result.stderr)
        hubs = struct.unpack("<512I", (self.output / "hub_nodes.bin").read_bytes())
        labels = struct.unpack("<512H", (self.output / "zone_labels.bin").read_bytes())
        self.assertEqual(len(set(hubs)), 512)
        self.assertTrue(all(hubs[labels[node]] == node for node in range(512)))

    def test_synthetic_is_not_allowed_for_real_graph(self):
        self.fixture(nodes=512, arcs=[(node, (node + 1) % 512, 1) for node in range(512)])
        self.assertEqual(self.invoke().returncode, 2)
        self.assertFalse(self.output.exists())

    def test_small_scc_does_not_create_fake_real_hubs(self):
        self.fixture(nodes=512)
        result = self.invoke(synthetic=False)
        self.assertEqual(result.returncode, 2)
        self.assertIn("недостаточно", result.stderr)
        self.assertFalse(self.output.exists())

    def test_identical_input_is_deterministic(self):
        self.fixture()
        self.assertEqual(self.invoke().returncode, 0)
        second = self.root / "second"
        self.assertEqual(self.invoke(output=second).returncode, 0)
        for filename in ("zone_labels.bin", "hub_nodes.bin"):
            self.assertEqual((self.output / filename).read_bytes(), (second / filename).read_bytes())

    def test_existing_result_is_not_overwritten(self):
        self.fixture()
        self.assertEqual(self.invoke().returncode, 0)
        original = (self.output / "zone_labels.bin").read_bytes()
        self.assertEqual(self.invoke().returncode, 2)
        self.assertEqual((self.output / "zone_labels.bin").read_bytes(), original)

    def test_reverse_must_be_exact_weighted_transpose(self):
        self.fixture()
        path = self.data / "csr_rev.bin"
        payload = bytearray(path.read_bytes())
        payload[-2:] = struct.pack("<H", 9)
        path.write_bytes(payload)
        result = self.invoke()
        self.assertEqual(result.returncode, 2)
        self.assertIn("транспозицией", result.stderr)
        self.assertFalse(self.output.exists())

    def test_damaged_headers_offsets_and_geometry_fail_safely(self):
        for damage in ("short", "size", "row", "column", "geometry", "coordinate"):
            with self.subTest(damage=damage):
                self.fixture()
                if damage in ("short", "size", "row", "column"):
                    path = self.data / "csr.bin"
                    payload = bytearray(path.read_bytes())
                    if damage == "short":
                        payload = payload[:3]
                    elif damage == "size":
                        payload = payload[:-1]
                    elif damage == "row":
                        payload[8:12] = struct.pack("<I", 1)
                    else:
                        payload[32:36] = struct.pack("<I", 999)
                else:
                    path = self.data / "geometry_flat.bin"
                    payload = bytearray(path.read_bytes())
                    if damage == "geometry":
                        payload[8:12] = struct.pack("<I", 999)
                    else:
                        payload[32:36] = struct.pack("<f", float("nan"))
                path.write_bytes(payload)
                result = self.invoke()
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertFalse(self.output.exists())


if __name__ == "__main__":
    unittest.main(verbosity=2)
