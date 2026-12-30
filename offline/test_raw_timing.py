import json
from pathlib import Path
import tempfile
import unittest

from raw_timing import RawTimingAudit, _RECEIPT, _RECEIPT_MAGIC


class RawTimingTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        (self.root / "observation.json").write_text(json.dumps(
            dict(schema="EBC-observation-session-1", state="complete")))
        (self.root / "timing_segments.csv").write_text(
            "segment,origin_camera_us,session_start_us,start_source_index,end_source_index\n"
            "4,100,0,1000,1010\n5,5,1000,1010,1012\n")
        self.header = "segment,source_index,camera_us,receipt_monotonic_ns,receipt_utc_ns,host_step_detected\n"
        self.rows = ("4,1000,100,1000000,1800000000000000001,0\n"
                     "4,1009,200,1100000,1800000000000100001,0\n"
                     "5,1010,5,2000000,1800000000001000001,0\n"
                     "5,1011,6,2001000,1800000000001001001,0\n")
        self.write_anchors(self.rows)

    def write_anchors(self, rows):
        (self.root / "system_clock.csv").write_text(self.header + rows)

    def test_integer_reconstruction_reset_and_duplicate_timestamp(self):
        audit = RawTimingAudit(self.root)
        event = audit.event_time(4, 1005, 150)
        self.assertEqual(event["host_utc_ns"], 1800000000000050001)
        self.assertEqual(event["session_us"], 50)
        self.assertIsNone(event["gnss_utc_ns"])
        self.assertIsNone(event["host_uncertainty_ns"])
        self.assertEqual(audit.event_time(5, 1011, 6)["session_us"], 1001)
        self.assertEqual(audit.event_time(4, 1001, 100)["host_utc_ns"],
                         audit.event_time(4, 1000, 100)["host_utc_ns"])

    def test_exact_block_receipts_disambiguate_host_step(self):
        path = self.root / "block_receipts.bin"
        rows = ((4, 1000, 5, 150, 1_010_000, 1_800_000_000_000_000_001, 0),
                (4, 1005, 5, 200, 1_020_000, 1_799_999_999_990_000_000, 1),
                (5, 1010, 2, 6, 2_000_000, -1, 0))
        path.write_bytes(_RECEIPT_MAGIC + b"".join(_RECEIPT.pack(*row) for row in rows))
        audit = RawTimingAudit(self.root)
        left = audit.event_time(4, 1004, 150)
        right = audit.event_time(4, 1005, 150)
        self.assertEqual(left["host_utc_ns"], rows[0][5])
        self.assertEqual(right["host_utc_ns"], rows[1][5] - 50_000)
        self.assertTrue(right["host_step_before_block"])
        self.assertFalse(left["host_step_before_block"])
        self.assertIsNone(audit.event_time(5, 1011, 6)["host_utc_ns"])

    def test_dated_pps_anchors_ignore_edge_only_estimates(self):
        (self.root / "pps.csv").write_text(
            "segment,camera_us,receipt_monotonic_ns,utc_ns,uncertainty_ns,interval_us,jitter_us,quality,association_status\n"
            "4,100,100000,1800000000000000123,5000,,,ACQUIRING,matched\n"
            "4,150,110000,1800000000000099999,9999,,,LOCKED,accepted_unassociated\n"
            "4,1000100,200000,1800000001000000123,6000,1000000,0,LOCKED,matched\n")
        audit = RawTimingAudit(self.root)
        result = audit.event_time(4, 1005, 150)
        self.assertEqual(result["gnss_utc_ns"], 1800000000000050123)
        self.assertEqual(result["gnss_uncertainty_ns"], 6000)
        self.assertEqual(result["gnss_quality"], "RETROSPECTIVE")
        self.assertEqual(audit.event_time(4, 1000, 100)["gnss_quality"], "ACQUIRING")
        self.assertEqual(audit.event_time(5, 1010, 5)["gnss_quality"], "UNAVAILABLE")

    def test_no_extrapolation_or_implicit_raw_index_alignment(self):
        self.write_anchors(self.rows.replace("4,1000,100,", "4,1001,100,"))
        audit = RawTimingAudit(self.root)
        self.assertIsNone(audit.event_time(4, 1000, 100)["host_utc_ns"])
        for index, camera in [(0, 100), (1010, 200), (1009, 199), (1005, 201)]:
            with self.assertRaises(ValueError):
                audit.event_time(4, index, camera)

    def test_delimited_gnss_dropout_brackets(self):
        path = self.root / "pps.csv"
        prefix = (
            "segment,camera_us,receipt_monotonic_ns,utc_ns,uncertainty_ns,quality,association_status\n"
            "4,100,100000,1800000000000000000,5000,LOCKED,matched\n"
        )
        for seconds in (2, 11):
            path.write_text(prefix + f"4,{100 + seconds * 1000000},200000,"
                            f"{1800000000000000000 + seconds * 1000000000},6000,LOCKED,matched\n")
            # Sparse host bounds end at 200 us, so check the PPS mapping
            # directly for this longer dropout interval.
            result = RawTimingAudit(self.root)._gnss_time(4, 1_000_100)
            if seconds == 2:
                self.assertEqual(result, (1800000001000000000, 11000, "RETROSPECTIVE"))
            else:
                self.assertEqual(result, (None, None, "UNAVAILABLE"))

    def test_reject_step_even_without_flag(self):
        for rows in (self.rows.replace("0000100001,0", "0000100001,1"),
                     self.rows.replace("0000100001,0", "0002100001,0")):
            self.write_anchors(rows)
            self.assertIsNone(RawTimingAudit(self.root).event_time(4, 1005, 150)["host_utc_ns"])

    def test_malformed_or_incomplete_audit(self):
        self.write_anchors(self.rows + self.rows.splitlines()[0] + "\n")
        with self.assertRaises(ValueError):
            RawTimingAudit(self.root)

    def test_verified_raw_after_evt3_rollover(self):
        offset = 1 << 24
        (self.root / "timing_segments.csv").write_text(
            "segment,origin_camera_us,session_start_us,start_source_index,end_source_index\n"
            f"4,{offset + 100},0,1000,1002\n")
        self.write_anchors(f"4,1001,{offset + 150},1100000,1800000000000100001,0\n")
        proof = dict(schema="EBC-raw-verification-1", verified=True, timestamp_shift="preserve",
                     events=2, first_source_index=1000, file_to_camera_offset_us=offset)
        proof_path = self.root / "raw_verification.json"
        proof_path.write_text(json.dumps(proof))
        clock = RawTimingAudit(self.root).raw_event_time(1, 150)
        self.assertEqual(clock["camera_us"], offset + 150)
        self.assertEqual(clock["host_utc_ns"], 1800000000000100001)
        self.assertEqual(clock["session_us"], 50)
        proof["file_to_camera_offset_us"] = offset - 1
        proof_path.write_text(json.dumps(proof))
        with self.assertRaises(ValueError):
            RawTimingAudit(self.root).raw_event_time(1, 150)

    def test_verified_raw_file_index_mapping(self):
        with self.assertRaises(ValueError):
            RawTimingAudit(self.root).raw_event_time(0, 100)
        (self.root / "raw_verification.json").write_text(json.dumps(dict(
            schema="EBC-raw-verification-1", verified=True, timestamp_shift="preserve",
            events=12, first_source_index=1000)))
        reader = RawTimingAudit(self.root)
        self.assertEqual(reader.raw_event_time(5, 150)["session_us"], 50)
        self.assertEqual(reader.raw_event_time(11, 6)["session_us"], 1001)
        with self.assertRaises(ValueError):
            reader.raw_event_time(12, 6)
        self.write_anchors(self.rows)
        (self.root / "observation.json").write_text(json.dumps(
            dict(schema="EBC-observation-session-1", state="failed")))
        with self.assertRaises(ValueError):
            RawTimingAudit(self.root)


if __name__ == "__main__":
    unittest.main()
