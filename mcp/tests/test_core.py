import csv
import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "src"))

from openhantek_mcp.device import DeviceManager  # noqa: E402


class TestSimulatorFlow(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dev = DeviceManager(backend="simulator", capture_dir=self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def test_config_validation(self):
        with self.assertRaises(ValueError):
            self.dev.set_channel("ch1", volts_per_div=3.0)
        with self.assertRaises(ValueError):
            self.dev.set_scope(sample_rate=12345)
        cfg = self.dev.set_channel("ch2", enabled=True, volts_per_div=0.5,
                                   probe_attenuation=10)
        self.assertEqual(cfg["scope"]["ch2"]["probe_attenuation"], 10)

    def test_start_stop_single_capture_files(self):
        self.dev.set_channel("ch2", enabled=True)
        self.dev.set_trigger(mode="single", level_v=0.0, edge="rising")
        self.assertEqual(self.dev.start()["state"], "running")
        self.assertEqual(self.dev.stop()["state"], "stopped")
        result = self.dev.single()
        self.assertEqual(self.dev.state, "stopped")
        for path in result["files"].values():
            self.assertTrue(Path(path).exists(), path)
        with open(result["files"]["csv"]) as fh:
            rows = list(csv.reader(fh))
        self.assertEqual(rows[0], ["time_s", "ch1_v", "ch2_v"])
        self.assertGreater(len(rows), 1000)
        m = result["measurements"]["ch1"]
        # simulator: sine at cal_output_hz=1 kHz, amp 0.6*4 V
        self.assertAlmostEqual(m["frequency_hz"], 1000.0, delta=20)
        self.assertAlmostEqual(m["vpp"], 4.8, delta=0.3)
        self.assertIn("phase_ch2_vs_ch1_deg", result["measurements"])
        json.loads(Path(result["files"]["json"]).read_text())

    def test_logic_capture(self):
        self.dev.set_logic(channels=list(range(8)), record_length=10_000)
        result = self.dev.capture(kind="logic")
        self.assertEqual(result["kind"], "logic")
        self.assertTrue(Path(result["files"]["csv"]).exists())
        self.assertGreater(result["measurements"]["d0"]["transitions"], 0)

    def test_spectrum_and_experiment(self):
        self.dev.capture(kind="scope")
        spec = self.dev.spectrum("ch1")
        self.assertAlmostEqual(spec["dominant_frequency_hz"], 1000.0, delta=60)
        manifest = self.dev.experiment_run([
            {"set_trigger": {"level_v": 0.5}},
            {"repeat": 2, "steps": [{"capture": {"kind": "scope", "label": "x"}}]},
            {"measure": {}},
        ])
        self.assertTrue(Path(manifest["manifest_file"]).exists())
        self.assertEqual(len(self.dev.list_captures()), 3)


if __name__ == "__main__":
    unittest.main()
