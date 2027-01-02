"""Assess write-verified bias sweep logs without opening or programming a camera."""
import argparse
import json
import math
from pathlib import Path


POLARITIES = {"bias_diff_on": "on", "bias_diff_off": "off"}


def read_log(path):
    expected = ("sweep.", "original.", "restore.", "sample.", "settle.")
    fields = {}
    for line in path.read_text().splitlines():
        key, separator, value = line.partition("=")
        if separator and key.startswith(expected):
            if key in fields:
                raise ValueError(f"repeated measurement {key}")
            fields[key] = value
    return fields


def finite(values, key, positive=False):
    number = float(values[key])
    if not math.isfinite(number) or (positive and number <= 0):
        raise ValueError(f"invalid measurement {key}")
    return number


def assess_log(fields, tolerance, max_cell):
    bias = fields["sweep.bias"]
    polarity = POLARITIES[bias]
    serial = fields["sweep.serial"]
    original = int(fields["sweep.original"])
    center = int(fields.get("sweep.center", original))
    originals = {key[9:]: int(value) for key, value in fields.items() if key.startswith("original.")}
    if not serial or fields["sweep.baseline_only"] != "0" or fields["sweep.performed"] != "1":
        raise ValueError("a completed write-verified sweep is required")
    if (originals[bias] != original or fields["restore.verified"] != "1" or
            any(int(fields[f"restore.{key}.readback"]) != value for key, value in originals.items())):
        raise ValueError("original bias restoration was not verified")
    indices = sorted(int(key.split(".")[1]) for key in fields
                     if key.startswith("sample.") and key.endswith(".requested"))
    if indices != list(range(9)):
        raise ValueError("expected nine bracketed measurements")
    requested = [int(fields[f"sample.{index}.requested"]) for index in indices]
    lower, upper = min(requested), max(requested)
    first, second = requested[1], requested[3]
    if (requested != [center, first, center, second, center, second, center, first, center]
            or {first, second} != {lower, upper} or not lower < center < upper or
            lower < int(fields["sweep.recommended_min"]) or upper > int(fields["sweep.recommended_max"])):
        raise ValueError("sweep does not bracket both supported directions")
    if any(int(fields[f"sample.{index}.readback"]) != value for index, value in enumerate(requested)):
        raise ValueError("sample did not use its requested register value")

    rates = [finite(fields, f"sample.{index}.{polarity}_rate_eps", positive=True) for index in indices]
    responses = []
    settling = []
    reasons = []
    if not lower <= original <= upper:
        reasons.append("the verified range excludes the startup bias")
    for index in (1, 3, 5, 7):
        prefix = f"sample.{index}"
        baseline = (rates[index - 1] + rates[index + 1]) / 2
        drift = abs(rates[index - 1] - rates[index + 1]) / baseline
        if drift > tolerance:
            reasons.append(f"sample {index} exceeded the baseline drift limit")
        response = (rates[index] - baseline) / baseline
        slope = response * (1 if requested[index] > center else -1)
        responses.append(slope)
        if abs(response) < tolerance:
            reasons.append(f"sample {index} response was below the repeatability threshold")
        hot = finite(fields, prefix + ".busiest_16x9_cell_events")
        total = finite(fields, prefix + ".total_events", positive=True)
        if hot / total > max_cell:
            reasons.append(f"sample {index} activity exceeded the spatial concentration limit")

        bins = sorted(int(key.split(".")[2]) for key in fields
                      if key.startswith(f"settle.{index}.") and key.endswith(".host_duration_s"))
        if bins != list(range(len(bins))) or len(bins) < 2:
            raise ValueError(f"sample {index} needs consecutive settling bins")
        elapsed = 0.0
        stable = []
        for measurement in bins:
            prefix = f"settle.{index}.{measurement}"
            elapsed += finite(fields, prefix + ".host_duration_s", positive=True)
            rate = finite(fields, prefix + f".{polarity}_rate_eps")
            if abs(rate - rates[index]) / rates[index] <= tolerance:
                stable.append(elapsed)
            else:
                stable.clear()
        if len(stable) < 2:
            reasons.append(f"sample {index} did not finish with two stable settling bins")
        else:
            settling.append(stable[0])
    if not (all(value > 0 for value in responses) or all(value < 0 for value in responses)):
        reasons.append("measured direction changed between visits")
    return {"serial": serial, "bias": bias, "originals": originals, "center": center, "limits": [lower, upper],
            "order": "lower-first" if first == lower else "upper-first",
            "relative_slopes": responses, "settling_bound_s": max(settling) if settling else None,
            "reasons": reasons}


def qualify(paths, tolerance, max_cell):
    runs = []
    for path in paths:
        try:
            runs.append(dict(path=str(path), **assess_log(read_log(path), tolerance, max_cell)))
        except (ValueError, KeyError) as failure:
            runs.append({"path": str(path), "reasons": [str(failure)]})
    reasons = []
    valid = [run for run in runs if not run["reasons"]]
    if len(valid) != len(runs):
        reasons.append("one or more sweeps failed screening")
    if valid and any(run["serial"] != valid[0]["serial"] or run["originals"] != valid[0]["originals"]
                     for run in valid):
        reasons.append("serial or original bias map changed between sweeps")
    for bias in POLARITIES:
        pair = [run for run in valid if run["bias"] == bias]
        if {run["order"] for run in pair} != {"lower-first", "upper-first"}:
            reasons.append(f"{bias} needs passing sweeps in both orders")
        if len({(run["center"], *run["limits"]) for run in pair}) > 1:
            reasons.append(f"{bias} sweep centers or limits differed")
        slopes = [value for run in pair for value in run["relative_slopes"]]
        if slopes and min(slopes) < 0 < max(slopes):
            reasons.append(f"{bias} direction changed across sweeps")
    return {"eligible_for_live_acceptance": not reasons, "tolerance": tolerance,
            "maximum_cell_fraction": max_cell, "reasons": reasons, "sweeps": runs}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("logs", nargs="+", type=Path)
    parser.add_argument("--tolerance", type=float, default=0.10)
    parser.add_argument("--max-cell-fraction", type=float, default=0.50)
    args = parser.parse_args()
    if not (0 < args.tolerance < 1 and 0 < args.max_cell_fraction <= 1):
        parser.error("screening thresholds must be fractions from 0 to 1")
    result = qualify(args.logs, args.tolerance, args.max_cell_fraction)
    print(json.dumps(result, indent=2))
    return 0 if result["eligible_for_live_acceptance"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
