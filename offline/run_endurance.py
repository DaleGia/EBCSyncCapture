"""Run one live acquisition stream with bounded RAW retention and replay audits."""

import argparse
import csv
import hashlib
import json
import os
from datetime import datetime, timezone
from pathlib import Path
import shutil
import signal
import subprocess
import time


def utc_now():
    return datetime.now(timezone.utc).isoformat()


def save_json(path, value):
    temporary = path.with_suffix(".tmp")
    temporary.write_text(json.dumps(value, indent=2) + "\n")
    temporary.replace(path)


def footprint(root):
    size = 0
    for item in root.rglob("*"):
        try:
            if item.is_file():
                size += item.stat().st_blocks * 512
        except FileNotFoundError:
            # Publication can rename a recording while this scan is in flight.
            continue
    return size


class EnduranceRun:
    def __init__(self, args):
        self.args = args
        self.root = args.output.resolve()
        self.root.mkdir(parents=True)
        self.spool = self.root / "raw"
        self.spool.mkdir()
        self.status = dict(state="starting", started_utc=utc_now(),
                           duration_seconds=args.duration_seconds, observations=0,
                           verified_events=0, verified_payload_bytes=0, recorded_camera_us=0,
                           source_gap_events=0, epoch_adjusted_files=0, peak_storage_bytes=0,
                           peak_rss_bytes=0, peak_pool_bytes=0, peak_science_queue_bytes=0,
                           peak_raw_queue_bytes=0, peak_lag_us=0, peak_queue_fill=0.0,
                           samples=0, app_sha256=self.digest(args.app))
        self.started = time.monotonic()
        self.boot_to_mono = time.clock_gettime(time.CLOCK_BOOTTIME) - self.started
        self.abort = None
        self.previous = None
        self.camera_serial = None
        self.biases = None
        self.source_end = None
        self.camera_end = None
        self.segments = set()
        self.last_file = None
        self.validator = None
        self.offset = 0
        self.summary = None
        save_json(self.root / "progress.json", self.status)

    @staticmethod
    def digest(path):
        digest = hashlib.sha256()
        with path.open("rb") as handle:
            for chunk in iter(lambda: handle.read(1 << 20), b""):
                digest.update(chunk)
        return digest.hexdigest()

    def stop(self, signum, _frame):
        self.abort = f"stop requested (signal {signum})"

    def launch(self, log):
        config = self.root / "performance.json"
        save_json(config, {"policy": "preserve", "report_interval_ms": 5000})
        env = dict(os.environ, XDG_CONFIG_HOME=str(self.root / "config"),
                   XDG_STATE_HOME=str(self.root / "state"))
        args = [self.args.app, "--start-detection", "--bias-mode", "locked",
                "--target", "Covered-camera endurance validation", "--performance-config", config,
                "--pid-log", self.root / "pid.csv", "--raw-recording-root", self.spool,
                "--raw-cycle-ms", str(self.args.cycle_seconds * 1000), "--raw-gap-ms", "1000",
                "--raw-reserve-bytes", str(10 << 30),
                "--auto-exit-ms", str(self.args.duration_seconds * 1000)]
        save_json(self.root / "command.json", list(map(str, args)))
        return subprocess.Popen(args, env=env, stdout=log, stderr=subprocess.STDOUT)

    def read_telemetry(self, samples):
        with (self.root / "application.log").open(errors="replace") as log:
            log.seek(self.offset)
            while True:
                line = log.readline()
                if not line.endswith("\n"):
                    break
                self.offset = log.tell()
                if line.startswith("Performance sample "):
                    sample = json.loads(line.removeprefix("Performance sample "))
                    samples.write(json.dumps(sample) + "\n")
                    self.status["samples"] += 1
                    self.status["latest"] = sample
                    for name, value in (
                        ("peak_rss_bytes", sample["rss_bytes"]),
                        ("peak_pool_bytes", sample["pool_peak_bytes"]),
                        ("peak_science_queue_bytes", sample["science_queue_peak_bytes"]),
                        ("peak_raw_queue_bytes", sample["raw_queue_peak_bytes"]),
                        ("peak_lag_us", sample["lag_us"]),
                        ("peak_queue_fill", sample["queue_fill"]),
                    ):
                        self.status[name] = max(self.status[name], value)
                    if sample["segment"] >= 0:
                        self.status.setdefault("first_camera_sample", sample)
                        self.status["last_camera_sample"] = sample
                    if sample["stream_stalled"] or sample["failed"]:
                        self.status["unhealthy_samples"] = self.status.get("unhealthy_samples", 0) + 1
                elif line.startswith("Live processing summary: "):
                    self.summary = dict(value.split("=", 1) for value in line.split()[3:])
                elif line.startswith("Live processing integrity warning:"):
                    self.status["integrity_warning"] = line.strip()

    def verified(self, path, records):
        manifest = json.loads((path / "observation.json").read_text())
        proof = json.loads((path / "raw_verification.json").read_text())
        with (path / "timing_segments.csv").open(newline="") as stream:
            segments = list(csv.DictReader(stream))
        begin = proof["first_source_index"]
        end = begin + proof["events"]
        if (manifest["state"] != "complete" or not segments or
                int(segments[0]["start_source_index"]) != begin or
                int(segments[-1]["end_source_index"]) != end):
            raise RuntimeError(f"RAW clock coverage disagrees with certificate in {path.name}")
        serial = manifest["camera_serial"]
        if self.camera_serial is not None and self.camera_serial != serial:
            raise RuntimeError("camera identity changed during capture")
        self.camera_serial = serial
        biases = manifest["initial_biases"]
        if self.biases is not None and self.biases != biases:
            raise RuntimeError("locked bias readback changed between recordings")
        self.biases = biases
        segment_ids = {int(row["segment"]) for row in segments}
        if self.source_end is not None:
            if begin < self.source_end:
                raise RuntimeError(f"RAW source ranges overlap in {path.name}")
            self.status["source_gap_events"] += begin - self.source_end
            if segment_ids == self.segments and proof["first_camera_us"] < self.camera_end:
                raise RuntimeError(f"camera time decreased without a new timing segment in {path.name}")
        self.segments |= segment_ids
        self.source_end = end
        self.camera_end = proof["last_camera_us"]
        records.write(json.dumps(dict(manifest=manifest, certificate=proof, segments=segments)) + "\n")
        records.flush()
        self.status["observations"] += 1
        self.status["verified_events"] += proof["events"]
        self.status["verified_payload_bytes"] += proof["payload_bytes"]
        if len(segments) == 1:
            self.status["recorded_camera_us"] += proof["last_camera_us"] - proof["first_camera_us"]
        self.status["epoch_adjusted_files"] += int(proof["file_to_camera_offset_us"] > 0)
        self.status["segments"] = sorted(self.segments)
        self.status["camera_serial"] = serial
        if self.previous:
            shutil.rmtree(self.previous)
        self.previous = path
        self.status["retained_observation"] = path.name

    def check_files(self, records, validator_log):
        if self.validator:
            job, since = self.validator
            result = job.poll()
            if result is None:
                if time.monotonic() - since > 60:
                    raise RuntimeError(f"RAW replay audit timed out for {self.last_file.name}")
                return
            if result:
                raise RuntimeError(f"RAW replay audit failed for {self.last_file.name}")
            self.verified(self.last_file, records)
            self.validator = None
        available = [item for item in self.spool.iterdir() if item.is_dir()
                     and not item.is_symlink() and not item.name.endswith(".partial")
                     and item != self.previous]
        if available:
            self.last_file = min(available, key=lambda path: json.loads(
                (path / "raw_verification.json").read_text())["first_source_index"])
            self.validator = (subprocess.Popen([self.args.validator, self.last_file],
                              stdout=validator_log, stderr=subprocess.STDOUT), time.monotonic())

    def assess(self, code):
        partial = sorted(path.name for path in self.spool.glob("*.partial"))
        self.status.update(partials=partial, exit_code=code, summary=self.summary)
        first = self.status.get("first_camera_sample")
        last = self.status.get("last_camera_sample")
        if not first or not last:
            raise RuntimeError("no captured camera telemetry")
        self.status["stream_sample_span_seconds"] = (last["monotonic_ns"] - first["monotonic_ns"]) / 1e9
        if (code or partial or not self.summary or not self.status["observations"] or
                self.status["stream_sample_span_seconds"] < self.args.duration_seconds - 12):
            raise RuntimeError("capture did not complete and verify the requested stream duration")
        rejected = ("pool_rejected_events", "science_rejected_events", "ring_rejected_events",
                    "skipped_detection_bins", "lunar_history_budget_evictions", "lunar_pending_budget_rejections")
        if (self.summary.get("segments") != "1" or self.segments != {0}
                or any(int(self.summary.get(key, -1)) != 0 for key in rejected)
                or self.status.get("unhealthy_samples") or self.status["suspend_seconds"] > 1):
            raise RuntimeError("observed capture loss, timing segment changes, or processing interruptions")
        if self.status.get("integrity_warning"):
            raise RuntimeError("the application reported an integrity failure")

    def write_report(self):
        s = self.status
        last = s.get("latest", {})
        received = int((self.summary or {}).get("received_events", last.get("received_events", 0)))
        drops = int((self.summary or {}).get("pool_rejected_events", 0)) + int(
            (self.summary or {}).get("science_rejected_events", last.get("software_drops", 0)))
        lines = [
            "## Covered-camera endurance",
            "",
            f"Result **{s['state']}**. Requested acquisition was {s['duration_seconds'] / 3600:.2f} h. "
            f"Telemetry spanned {s.get('stream_sample_span_seconds', 0) / 3600:.3f} h.",
            f"Started {s['started_utc']} and finished {s['finished_utc']}. "
            f"Camera serial {s.get('camera_serial', 'unavailable')}.",
            "",
            f"- Received {received:,} decoded events. Independently verified {s['verified_events']:,} "
            f"events across {s['observations']:,} RAW files.",
            f"- Native RAW covered {s['recorded_camera_us'] / 3.6e9:.3f} h of camera time. "
            "Writer rotations introduce capture-file gaps while the acquisition stream continues.",
            f"- Timing segments in the verified files: {s.get('segments', [])}. "
            f"EVT3 epoch offsets checked in {s['epoch_adjusted_files']:,} files.",
            f"- Peak sampled RSS {s['peak_rss_bytes'] / 2**20:.1f} MiB, "
            f"temporary storage {s['peak_storage_bytes'] / 2**20:.1f} MiB and "
            f"science lag {max(s['peak_lag_us'], int((self.summary or {}).get('peak_sampled_processing_lag_us', 0))) / 1000:.1f} ms.",
            f"- Software pool and science queue rejections {drops:,}. Hardware transport loss remains unknown.",
            "",
            "The detector ran on a covered sensor with locked biases. The run supplies endurance evidence "
            "for this scene and duty cycle. Field performance and independent absolute UTC remain separate checks.",
        ]
        if s.get("failure"):
            lines.extend(["", f"Stopped with {s['failure']}."])
        (self.root / "report.md").write_text("\n".join(lines) + "\n")

    def run(self):
        signal.signal(signal.SIGINT, self.stop)
        signal.signal(signal.SIGTERM, self.stop)
        proc = None
        try:
            with ((self.root / "application.log").open("wb") as log,
                  (self.root / "telemetry.jsonl").open("w", buffering=1) as samples,
                  (self.root / "verified.jsonl").open("w", buffering=1) as records,
                  (self.root / "validator.log").open("wb") as validator_log):
                proc = self.launch(log)
                self.status.update(state="running", application_pid=proc.pid)
                while True:
                    self.read_telemetry(samples)
                    self.check_files(records, validator_log)
                    size = footprint(self.root)
                    elapsed = time.monotonic() - self.started
                    self.status.update(elapsed_seconds=round(elapsed, 1), storage_bytes=size,
                                       suspend_seconds=round(max(0, time.clock_gettime(time.CLOCK_BOOTTIME)
                                                             - time.monotonic() - self.boot_to_mono), 3),
                                       updated_utc=utc_now())
                    self.status["peak_storage_bytes"] = max(self.status["peak_storage_bytes"], size)
                    save_json(self.root / "progress.json", self.status)
                    if self.abort:
                        raise RuntimeError(self.abort)
                    if size >= self.args.budget_mib * (1 << 20) or shutil.disk_usage(self.root).free < (10 << 30):
                        raise RuntimeError("endurance storage budget or free-space reserve reached")
                    if proc.poll() is not None and not self.validator:
                        self.check_files(records, validator_log)
                        if self.validator:
                            continue
                        self.read_telemetry(samples)
                        self.assess(proc.returncode)
                        break
                    if elapsed > self.args.duration_seconds + 120:
                        raise RuntimeError("endurance test exceeded capture and finalization allowance")
                    time.sleep(2)
            self.status["state"] = "passed"
            return 0
        except Exception as error:
            self.status.update(state="failed", failure=str(error))
            if proc and proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=45)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
            if self.validator and self.validator[0].poll() is None:
                self.validator[0].kill()
                self.validator[0].wait()
            return 1
        finally:
            self.status["finished_utc"] = utc_now()
            save_json(self.root / "progress.json", self.status)
            self.write_report()
            print(json.dumps(self.status), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=lambda path: Path(path).resolve())
    parser.add_argument("validator", type=lambda path: Path(path).resolve())
    parser.add_argument("output", type=Path, help="New private directory for evidence and temporary RAW")
    parser.add_argument("--duration-seconds", type=int, default=12 * 3600)
    parser.add_argument("--cycle-seconds", type=int, default=31)
    parser.add_argument("--budget-mib", type=int, default=4096)
    args = parser.parse_args()
    if not 25 <= args.duration_seconds <= 86400 or not 5 <= args.cycle_seconds <= 60:
        parser.error("duration must be 25–86400 s and cycles must be 5–60 s")
    if not 512 <= args.budget_mib <= 8192:
        parser.error("the private storage budget must be 512–8192 MiB")
    return EnduranceRun(args).run()


if __name__ == "__main__":
    raise SystemExit(main())
