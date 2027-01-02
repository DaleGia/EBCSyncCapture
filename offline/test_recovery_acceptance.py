"""Regressions for the independent window journal and bias qualification."""
import json
from pathlib import Path
import tempfile
import unittest

from qualify_bias_sweeps import qualify
from window_audit import load_window_audit, replay_window_mask, unknown_window_spans


class RecoveryAcceptanceTests(unittest.TestCase):
    def test_crash_tail_and_uncovered_raw(self):
        header = {"record": "header", "schema": "EBC-window-audit-1"}
        window = {"record": "window", "segment": 1, "begin_camera_us": 10,
                  "end_camera_us": 30, "available_end_camera_us": 25, "coverage_known": False}
        with tempfile.TemporaryDirectory() as root:
            journal = Path(root) / "audit"
            journal.write_text(json.dumps(header) + "\n" + json.dumps(window) + '\n{"record":')
            audit = load_window_audit(journal)
        self.assertFalse(audit["tail_known"])
        self.assertEqual(replay_window_mask([10, 13, 22, 25, 30], audit, 1).tolist(),
                         [True, True, True, True, False])
        self.assertEqual(unknown_window_spans(audit, 1, [(12, 18), (22, 25)]),
                         [(10, 12), (18, 22), (25, 30)])

    @staticmethod
    def sweep(bias, upper_first, slope=1, restore=0, center=None):
        polarity = "on" if bias.endswith("_on") else "off"
        fields = {"sweep.bias": bias, "sweep.serial": "synthetic-rehearsal",
                  "sweep.original": 0, "sweep.recommended_min": -10,
                  "sweep.recommended_max": 10, "sweep.baseline_only": 0,
                  "sweep.performed": 1, "restore.verified": 1,
                  "original.bias_diff_on": 0, "original.bias_diff_off": 0,
                  "restore.bias_diff_on.readback": restore, "restore.bias_diff_off.readback": 0}
        first = 2 if upper_first else -2
        if center is not None:
            fields["sweep.center"] = center
        for index, offset in enumerate((0, first, 0, -first, 0, -first, 0, first, 0)):
            bias_value = (center or 0) + offset
            rate = 100_000 + slope * bias_value * 10_000
            fields.update({f"sample.{index}.requested": bias_value, f"sample.{index}.readback": bias_value,
                           f"sample.{index}.{polarity}_rate_eps": rate, f"sample.{index}.total_events": 200_000,
                           f"sample.{index}.busiest_16x9_cell_events": 2_000})
            for bin_index in range(3):
                prefix = f"settle.{index}.{bin_index}"
                fields.update({prefix + ".host_duration_s": 0.5,
                               prefix + f".{polarity}_rate_eps": rate if bin_index else 1.4 * rate})
        return "".join(f"{key}={value}\n" for key, value in fields.items())

    def test_bias_both_orders_and_restoration(self):
        with tempfile.TemporaryDirectory() as root:
            paths = []
            for bias in ("bias_diff_on", "bias_diff_off"):
                for order in (False, True):
                    path = Path(root) / f"{bias}-{order}.log"
                    path.write_text(self.sweep(bias, order))
                    paths.append(path)
            passing = qualify(paths, 0.10, 0.50)
            self.assertTrue(passing["eligible_for_live_acceptance"])
            self.assertEqual([run["settling_bound_s"] for run in passing["sweeps"]], [1.0] * 4)
            paths[-1].write_text(self.sweep("bias_diff_off", True, slope=-1))
            self.assertFalse(qualify(paths, 0.10, 0.50)["eligible_for_live_acceptance"])
            paths[-1].write_text(self.sweep("bias_diff_off", True, restore=1))
            self.assertFalse(qualify(paths, 0.10, 0.50)["eligible_for_live_acceptance"])

            paths[-2].write_text(self.sweep("bias_diff_off", False, center=2))
            paths[-1].write_text(self.sweep("bias_diff_off", True, center=2))
            passing = qualify(paths, 0.10, 0.50)
            self.assertTrue(passing["eligible_for_live_acceptance"])
            self.assertEqual([run["limits"] for run in passing["sweeps"][-2:]], [[0, 4], [0, 4]])

            paths[-1].write_text(self.sweep("bias_diff_off", True, center=1))
            self.assertIn("bias_diff_off sweep centers or limits differed", qualify(paths, 0.10, 0.50)["reasons"])

            paths[-1].write_text(self.sweep("bias_diff_off", True, center=3))
            self.assertIn("the verified range excludes the startup bias",
                          qualify(paths, 0.10, 0.50)["sweeps"][-1]["reasons"])


if __name__ == "__main__":
    unittest.main()
