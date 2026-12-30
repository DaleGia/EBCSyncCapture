"""Guardrails for retrospective UTC through missing PPS intervals."""

MAX_PPS_BRACKET_SECONDS = 10
# The live model defaults to 5 ppm, or one nanosecond per 200 microseconds.
PPS_DRIFT_US_PER_NS = 200
