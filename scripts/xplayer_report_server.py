#!/usr/bin/env python3
"""Small, dependency-free receiver for XPlayer QoE/rating reports.

The service intentionally exposes four endpoints:

* ``GET /healthz`` for deployment checks;
* ``GET /playlist`` for the current, validated media playlist;
* ``GET /statistics`` for aggregate Reference QoE by algorithm;
* ``POST /report`` for schema-version-1/2 reports.

Accepted reports are appended as one canonical JSON object per line under a
daily ``YYYY-MM-DD`` directory based on the server receive time in
``Asia/Shanghai`` by default.  A ``reportId`` is idempotent across every day,
so an Android outbox may safely retry after a timeout without creating
duplicate experiment rows.
"""

from __future__ import annotations

import argparse
import fcntl
import hashlib
import json
import math
import os
import re
import signal
import socket
import sys
import threading
import time
from datetime import datetime
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any, Callable
from urllib.parse import parse_qs, urlsplit
from zoneinfo import ZoneInfo, ZoneInfoNotFoundError


DEFAULT_MAX_BODY_BYTES = 1024 * 1024
MAX_QOE_SAMPLES = 4096
MAX_PLAYLIST_BYTES = 256 * 1024
PLAYLIST_FORMAT_ID = "xplayer-avc-aac-segmentbase-2s-variable-ladder-v3"
MAX_VIDEO_REPRESENTATIONS = 6
VIDEO_RESOLUTION_CONTRACTS = {
    "180p": (320, 180),
    "360p": (640, 360),
    "432p": (768, 432),
    "480p": (854, 480),
    "540p": (960, 540),
    "576p": (1024, 576),
    "720p": (1280, 720),
    "1080p": (1920, 1080),
    "2k": (2560, 1440),
    "4k": (3840, 2160),
}
VIDEO_CODECS = {
    "avc1.4D401E",
    "avc1.4D401F",
    "avc1.4D4028",
    "avc1.4D4032",
    "avc1.4D4033",
}
FIXED_LADDER_PROFILES = {
    "bbb-fixed-6-v1": (
        ("v0", "180p", 300000, "avc1.4D4028", 320, 180),
        ("v1", "360p", 750000, "avc1.4D4028", 640, 360),
        ("v2", "432p", 1200000, "avc1.4D4028", 768, 432),
        ("v3", "576p", 1850000, "avc1.4D4028", 1024, 576),
        ("v4", "720p", 2850000, "avc1.4D4028", 1280, 720),
        ("v5", "720p", 4300000, "avc1.4D4028", 1280, 720),
    ),
    "uhd-fixed-6-v1": (
        ("v0_360p_700k", "360p", 700000, "avc1.4D401E", 640, 360),
        ("v1_480p_1200k", "480p", 1200000, "avc1.4D401F", 854, 480),
        ("v2_720p_3000k", "720p", 3000000, "avc1.4D401F", 1280, 720),
        ("v3_1080p_5500k", "1080p", 5500000, "avc1.4D4028", 1920, 1080),
        ("v4_2k_9000k", "2k", 9000000, "avc1.4D4032", 2560, 1440),
        ("v5_4k_14000k", "4k", 14000000, "avc1.4D4033", 3840, 2160),
    ),
}
SAFE_ID = re.compile(r"^[A-Za-z0-9._:-]{1,128}$")
DAILY_DIRECTORY = re.compile(r"^[0-9]{4}-[0-9]{2}-[0-9]{2}$")
DEFAULT_STORAGE_TIMEZONE = "Asia/Shanghai"
STATISTICS_MIN_RANGE_MS = 60 * 60 * 1000
STATISTICS_ALGORITHMS = ("dashlet", "deload", "gamora", "amphi")
STATISTICS_REFERENCE_METRICS = (
    "qoe",
    "avgBitrateMbps",
    "avgVmaf",
    "switchPenalty",
    "rebufferingTimeSec",
    "ttffSec",
    "wasteRate",
    "playedTimeSec",
    "consumeTimeMs",
    "recvVideoTimeMs",
    "idleTimeSec",
    "avgTaskTimeSec",
    "receivedBytes",
    "consumeBytes",
    "recvVideoBytes",
)


class ValidationError(ValueError):
    """A client report does not conform to the fixed wire schema."""


class PlaylistUnavailable(RuntimeError):
    """The configured media playlist is missing or invalid."""


def parse_statistics_range(query: str) -> tuple[int | None, int | None]:
    """Parse an optional, inclusive/exclusive server-receive-time range."""
    if not query:
        return None, None
    try:
        fields = parse_qs(query, keep_blank_values=True, strict_parsing=True)
    except ValueError as error:
        raise ValidationError("statistics query is invalid") from error
    if set(fields) != {"fromMs", "toMs"} or any(len(values) != 1 for values in fields.values()):
        raise ValidationError("statistics requires exactly one fromMs and toMs")

    def parse_boundary(name: str) -> int:
        text = fields[name][0]
        if not text.isascii() or not text.isdigit():
            raise ValidationError(f"statistics {name} must be a non-negative integer")
        value = int(text)
        if value > 2**63 - 1:
            raise ValidationError(f"statistics {name} is out of range")
        return value

    from_ms = parse_boundary("fromMs")
    to_ms = parse_boundary("toMs")
    if to_ms <= from_ms or to_ms - from_ms < STATISTICS_MIN_RANGE_MS:
        raise ValidationError("statistics range must span at least one hour")
    return from_ms, to_ms


def _finite_number(value: Any, field: str) -> float:
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        raise ValidationError(f"{field} must be a number")
    try:
        number = float(value)
    except (OverflowError, ValueError) as error:
        raise ValidationError(f"{field} must be finite") from error
    if not math.isfinite(number):
        raise ValidationError(f"{field} must be finite")
    return number


def _non_negative_integer(value: Any, field: str) -> int:
    if isinstance(value, bool) or not isinstance(value, int) or value < 0:
        raise ValidationError(f"{field} must be a non-negative integer")
    return value


def _validate_reference_qoe(value: Any) -> None:
    if not isinstance(value, dict):
        raise ValidationError("referenceQoe must be an object")
    if value.get("schemaVersion") != 1:
        raise ValidationError("referenceQoe.schemaVersion must be 1")
    if value.get("calculation") != "reference_xqc_log_qoe":
        raise ValidationError("referenceQoe.calculation is invalid")
    ttff_policy = value.get("ttffPolicy")
    if ttff_policy is not None and ttff_policy != \
            "video_0_zero_measure_videos_1_to_9":
        raise ValidationError("referenceQoe.ttffPolicy is invalid")
    video_count = value.get("videoCount")
    if isinstance(video_count, bool) or video_count != 10:
        raise ValidationError("referenceQoe.videoCount must be 10")

    aggregate_numbers = (
        "qoe", "avgBitrateMbps", "avgVmaf", "switchPenalty",
        "rebufferingTimeSec", "ttffSec", "playedTimeSec", "wasteRate",
        "consumeTimeMs", "recvVideoTimeMs", "idleTimeSec", "avgTaskTimeSec",
    )
    for field in aggregate_numbers:
        number = _finite_number(value.get(field), f"referenceQoe.{field}")
        if field == "wasteRate" and not 0.0 <= number <= 1.0:
            raise ValidationError("referenceQoe.wasteRate must be in 0..1")
    for field in ("receivedBytes", "consumeBytes", "recvVideoBytes"):
        _non_negative_integer(value.get(field), f"referenceQoe.{field}")

    qoe_details = value.get("qoeDetails")
    waste_details = value.get("wasteDetails")
    bitrate_rows = value.get("bitratesMbps")
    consume_times = value.get("videoConsumeTimeMs")
    for name, rows in (
        ("qoeDetails", qoe_details),
        ("wasteDetails", waste_details),
        ("bitratesMbps", bitrate_rows),
        ("videoConsumeTimeMs", consume_times),
    ):
        if not isinstance(rows, list) or len(rows) != video_count:
            raise ValidationError(f"referenceQoe.{name} must contain 10 entries")

    for index, detail in enumerate(qoe_details):
        if not isinstance(detail, dict) or detail.get("video") != index:
            raise ValidationError(f"referenceQoe.qoeDetails[{index}] is invalid")
        for field in (
            "qoe", "bitrateMbps", "vmaf", "rebufferingTimeSec",
            "switchPenalty", "ttffSec",
        ):
            _finite_number(
                detail.get(field), f"referenceQoe.qoeDetails[{index}].{field}"
            )

    for index, detail in enumerate(waste_details):
        if not isinstance(detail, dict) or detail.get("video") != index:
            raise ValidationError(f"referenceQoe.wasteDetails[{index}] is invalid")
        waste = _finite_number(
            detail.get("wasteRate"),
            f"referenceQoe.wasteDetails[{index}].wasteRate",
        )
        if not 0.0 <= waste <= 1.0:
            raise ValidationError(
                f"referenceQoe.wasteDetails[{index}].wasteRate must be in 0..1"
            )
        for field in (
            "consumeTimeMs", "recvVideoTimeMs", "consumeDataMiB", "recvDataMiB",
        ):
            _finite_number(
                detail.get(field), f"referenceQoe.wasteDetails[{index}].{field}"
            )
        for field in ("consumeBytes", "recvBytes"):
            _non_negative_integer(
                detail.get(field), f"referenceQoe.wasteDetails[{index}].{field}"
            )

    for index, row in enumerate(bitrate_rows):
        if not isinstance(row, list):
            raise ValidationError(f"referenceQoe.bitratesMbps[{index}] must be an array")
        if len(row) > 4096:
            raise ValidationError(f"referenceQoe.bitratesMbps[{index}] is too long")
        for chunk, bitrate in enumerate(row):
            number = _finite_number(
                bitrate, f"referenceQoe.bitratesMbps[{index}][{chunk}]"
            )
            if number < 0.0:
                raise ValidationError("referenceQoe bitrate must be non-negative")
    for index, consume_time in enumerate(consume_times):
        number = _finite_number(
            consume_time, f"referenceQoe.videoConsumeTimeMs[{index}]"
        )
        if number < 0.0:
            raise ValidationError("referenceQoe consume time must be non-negative")


def validate_report(value: Any) -> dict[str, Any]:
    if not isinstance(value, dict):
        raise ValidationError("request body must be a JSON object")
    schema_version = value.get("schemaVersion")
    if isinstance(schema_version, bool) or schema_version not in (1, 2):
        raise ValidationError("schemaVersion must be 1 or 2")
    if value.get("type") != "xplayer_experience":
        raise ValidationError("type must be xplayer_experience")

    for field in ("reportId", "runId"):
        identifier = value.get(field)
        if not isinstance(identifier, str) or not SAFE_ID.fullmatch(identifier):
            raise ValidationError(f"{field} is missing or invalid")

    subjective_rating_enabled = value.get("subjectiveRatingEnabled", True)
    if not isinstance(subjective_rating_enabled, bool):
        raise ValidationError("subjectiveRatingEnabled must be a boolean")
    rating = value.get("rating")
    if subjective_rating_enabled:
        if (isinstance(rating, bool) or not isinstance(rating, int) or
                not 1 <= rating <= 10):
            raise ValidationError("rating must be an integer from 1 to 10")
    elif rating is not None:
        raise ValidationError("rating must be null when subjective rating is disabled")

    created_at = value.get("createdAtMs")
    if isinstance(created_at, bool) or not isinstance(created_at, int) or created_at <= 0:
        raise ValidationError("createdAtMs must be a positive integer")

    config = value.get("config")
    if not isinstance(config, dict):
        raise ValidationError("config must be an object")
    for field in ("mode", "algorithm"):
        if not isinstance(config.get(field), str) or not config[field]:
            raise ValidationError(f"config.{field} must be a non-empty string")

    transport_mode = value.get("transportMode", "QUIC")
    if transport_mode not in ("QUIC", "TCP_FALLBACK"):
        raise ValidationError("transportMode must be QUIC or TCP_FALLBACK")
    quic_attempted = value.get("quicAttempted", True)
    if quic_attempted is not True:
        raise ValidationError("every report must be preceded by a QUIC attempt")
    algorithm_evidence = value.get(
        "algorithmEvidenceEligible", transport_mode == "QUIC"
    )
    if not isinstance(algorithm_evidence, bool):
        raise ValidationError("algorithmEvidenceEligible must be a boolean")
    fallback_reason = value.get("fallbackReason")
    attempt_duration = value.get("quicAttemptDurationMs")
    if transport_mode == "TCP_FALLBACK":
        if (not isinstance(fallback_reason, str) or not fallback_reason or
                len(fallback_reason) > 96):
            raise ValidationError("TCP_FALLBACK requires fallbackReason")
        if (isinstance(attempt_duration, bool) or
                not isinstance(attempt_duration, int) or attempt_duration < 0):
            raise ValidationError("TCP_FALLBACK requires non-negative quicAttemptDurationMs")
        if algorithm_evidence:
            raise ValidationError("TCP_FALLBACK cannot be algorithm evidence")
    elif fallback_reason is not None or attempt_duration is not None:
        raise ValidationError("QUIC report cannot contain fallback details")

    reference_qoe = value.get("referenceQoe")
    if schema_version >= 2:
        if transport_mode == "QUIC":
            _validate_reference_qoe(reference_qoe)
        elif reference_qoe is not None:
            raise ValidationError("TCP_FALLBACK referenceQoe must be null")
    elif reference_qoe is not None:
        _validate_reference_qoe(reference_qoe)

    # Schema-v1 reports created before randomized selected-group tests did not
    # contain these fields. Accept those pending outbox entries, but require a
    # complete, internally consistent grouping envelope whenever any new field
    # is present.
    test_fields = (
        "testId",
        "testGroupIndex",
        "testGroupCount",
        "randomizedAlgorithmOrder",
    )
    if any(field in value for field in test_fields):
        if not all(field in value for field in test_fields):
            raise ValidationError("randomized test grouping fields must be complete")
        test_id = value["testId"]
        if not isinstance(test_id, str) or not SAFE_ID.fullmatch(test_id):
            raise ValidationError("testId is missing or invalid")
        group_index = value["testGroupIndex"]
        group_count = value["testGroupCount"]
        if isinstance(group_index, bool) or not isinstance(group_index, int):
            raise ValidationError("testGroupIndex must be an integer")
        algorithms = {"dashlet", "deload", "gamora", "amphi"}
        if (isinstance(group_count, bool) or not isinstance(group_count, int) or
                not 1 <= group_count <= len(algorithms)):
            raise ValidationError("testGroupCount must be between 1 and 4")
        if not 1 <= group_index <= group_count:
            raise ValidationError("testGroupIndex is outside the selected-group test")
        order = value["randomizedAlgorithmOrder"]
        if (not isinstance(order, list) or len(order) != group_count or
                not all(isinstance(item, str) for item in order) or
                len(set(order)) != group_count or
                not set(order).issubset(algorithms)):
            raise ValidationError(
                "randomizedAlgorithmOrder must contain each selected algorithm once"
            )
        if order[group_index - 1] != config["algorithm"]:
            raise ValidationError("config.algorithm does not match its randomized group")

    metric_scope = value.get("metricScope")
    if not isinstance(metric_scope, dict):
        raise ValidationError("metricScope must be an object")

    summary = value.get("telemetrySummary")
    if not isinstance(summary, dict):
        raise ValidationError("telemetrySummary must be an object")
    for field in ("qoe", "wasteRate", "playedTimeSec", "rebufferingTimeSec"):
        if field in summary and summary[field] is not None:
            _finite_number(summary[field], f"telemetrySummary.{field}")

    samples = value.get("qoeLog")
    if not isinstance(samples, list):
        raise ValidationError("qoeLog must be an array")
    if len(samples) > MAX_QOE_SAMPLES:
        raise ValidationError(f"qoeLog exceeds {MAX_QOE_SAMPLES} samples")
    for index, sample in enumerate(samples):
        if not isinstance(sample, dict):
            raise ValidationError(f"qoeLog[{index}] must be an object")
        elapsed = sample.get("elapsedMs")
        if isinstance(elapsed, bool) or not isinstance(elapsed, int) or elapsed < 0:
            raise ValidationError(f"qoeLog[{index}].elapsedMs must be non-negative")
        for field in ("qoe", "wasteRate", "playedTimeSec", "rebufferingTimeSec"):
            if field in sample and sample[field] is not None:
                _finite_number(sample[field], f"qoeLog[{index}].{field}")

    # A canonical JSON round-trip also rejects values unsupported by the
    # persistent JSONL format and detaches the stored object from the parser.
    encoded = json.dumps(value, ensure_ascii=False, allow_nan=False, separators=(",", ":"))
    return json.loads(encoded)


class ReportStore:
    """Append reports to one JSONL file per server-receive date.

    ``output`` remains a file-shaped CLI argument for deployment compatibility.
    Its parent is the data root and its name is reused inside daily directories,
    for example ``data/2026-08-13/qoe-ratings.jsonl``.  A legacy file directly
    under the data root is read for idempotency, but all new writes are daily.
    """

    def __init__(
        self,
        output: Path,
        timezone_name: str = DEFAULT_STORAGE_TIMEZONE,
        clock: Callable[[], float] = time.time,
    ) -> None:
        if not output.name or output.name in (".", ".."):
            raise ValueError("output must include a file name")
        try:
            storage_timezone = ZoneInfo(timezone_name)
        except ZoneInfoNotFoundError as error:
            raise ValueError(f"unknown storage timezone: {timezone_name}") from error
        self.output = output
        self.timezone_name = timezone_name
        self._timezone = storage_timezone
        self._clock = clock
        self._lock = threading.Lock()
        self._known_ids: set[str] = set()
        output.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
        self._load_ids()

    @property
    def output_pattern(self) -> Path:
        return self.output.parent / "YYYY-MM-DD" / self.output.name

    def output_for_received_at_ms(self, received_at_ms: int) -> Path:
        received = datetime.fromtimestamp(received_at_ms / 1000, tz=self._timezone)
        return self.output.parent / received.date().isoformat() / self.output.name

    def _existing_outputs(self) -> list[Path]:
        outputs: list[Path] = []
        # Read the pre-daily-layout file on upgrade so an Android retry does
        # not duplicate a report already accepted before deployment.
        if self.output.is_file():
            outputs.append(self.output)
        for candidate in sorted(self.output.parent.glob(f"????-??-??/{self.output.name}")):
            if not candidate.is_file() or not DAILY_DIRECTORY.fullmatch(candidate.parent.name):
                continue
            try:
                datetime.strptime(candidate.parent.name, "%Y-%m-%d")
            except ValueError:
                continue
            outputs.append(candidate)
        return outputs

    def _load_ids(self) -> None:
        for output in self._existing_outputs():
            with output.open("r", encoding="utf-8") as stream:
                for line in stream:
                    try:
                        record = json.loads(line)
                        report_id = record.get("report", {}).get("reportId")
                        if isinstance(report_id, str):
                            self._known_ids.add(report_id)
                    except (json.JSONDecodeError, AttributeError):
                        # Preserve an existing damaged line for forensic analysis;
                        # it must not prevent the receiver from starting.
                        continue

    @property
    def accepted_count(self) -> int:
        with self._lock:
            return len(self._known_ids)

    def append(self, report: dict[str, Any], remote_address: str) -> bool:
        report_id = report["reportId"]
        with self._lock:
            if report_id in self._known_ids:
                return False
            received_at_ms = int(self._clock() * 1000)
            daily_output = self.output_for_received_at_ms(received_at_ms)
            daily_output.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
            record = {
                "receivedAtMs": received_at_ms,
                "remoteAddress": remote_address,
                "report": report,
            }
            line = (
                json.dumps(record, ensure_ascii=False, allow_nan=False, separators=(",", ":"))
                + "\n"
            ).encode("utf-8")
            fd = os.open(daily_output, os.O_APPEND | os.O_CREAT | os.O_WRONLY, 0o600)
            try:
                fcntl.flock(fd, fcntl.LOCK_EX)
                view = memoryview(line)
                while view:
                    written = os.write(fd, view)
                    view = view[written:]
                os.fsync(fd)
            finally:
                try:
                    fcntl.flock(fd, fcntl.LOCK_UN)
                finally:
                    os.close(fd)
            self._known_ids.add(report_id)
            return True

    def algorithm_statistics(
        self,
        from_ms: int | None = None,
        to_ms: int | None = None,
    ) -> dict[str, Any]:
        """Aggregate run-level Reference QoE using server receive timestamps."""
        if (from_ms is None) != (to_ms is None):
            raise ValueError("statistics boundaries must both be set or both be absent")
        if from_ms is not None and to_ms is not None:
            if from_ms < 0 or to_ms - from_ms < STATISTICS_MIN_RANGE_MS:
                raise ValueError("statistics range must span at least one hour")

        rows = {
            algorithm: {
                "algorithm": algorithm,
                "reportCount": 0,
                "metrics": {
                    metric: {"sampleCount": 0, "average": None}
                    for metric in STATISTICS_REFERENCE_METRICS
                },
            }
            for algorithm in STATISTICS_ALGORITHMS
        }
        total_reports = 0
        reference_reports = 0

        def add_average(metric: dict[str, Any], value: float) -> None:
            count = metric["sampleCount"] + 1
            previous = metric["average"] or 0.0
            metric["sampleCount"] = count
            metric["average"] = previous + (value - previous) / count

        with self._lock:
            outputs = self._existing_outputs()
            for output in outputs:
                with output.open("r", encoding="utf-8") as stream:
                    for line in stream:
                        try:
                            stored = json.loads(line)
                            report = stored.get("report")
                            received_at_ms = stored.get("receivedAtMs")
                        except (json.JSONDecodeError, AttributeError):
                            continue
                        if not isinstance(report, dict):
                            continue
                        if from_ms is not None and to_ms is not None:
                            if (isinstance(received_at_ms, bool) or
                                    not isinstance(received_at_ms, int) or
                                    not from_ms <= received_at_ms < to_ms):
                                continue
                        config = report.get("config")
                        algorithm = config.get("algorithm") if isinstance(config, dict) else None
                        if algorithm not in rows:
                            continue
                        row = rows[algorithm]
                        row["reportCount"] += 1
                        total_reports += 1

                        reference = report.get("referenceQoe")
                        if (report.get("transportMode", "QUIC") == "QUIC" and
                                report.get("algorithmEvidenceEligible", True) is True and
                                isinstance(reference, dict) and
                                reference.get("calculation") == "reference_xqc_log_qoe"):
                            accepted_reference = False
                            for metric_name in STATISTICS_REFERENCE_METRICS:
                                try:
                                    value = _finite_number(
                                        reference.get(metric_name),
                                        f"referenceQoe.{metric_name}",
                                    )
                                    if metric_name == "wasteRate" and not 0.0 <= value <= 1.0:
                                        continue
                                except ValidationError:
                                    continue
                                add_average(row["metrics"][metric_name], value)
                                accepted_reference = True
                            if accepted_reference:
                                reference_reports += 1

            generated_at_ms = int(self._clock() * 1000)

        return {
            "schemaVersion": 2,
            "metricSource": "reference_xqc_log_qoe",
            "timeBasis": "server_received_at_ms",
            "generatedAtMs": generated_at_ms,
            "fromMs": from_ms,
            "toMs": to_ms,
            "totalReportCount": total_reports,
            "referenceMetricReportCount": reference_reports,
            "missingReferenceMetricReportCount": total_reports - reference_reports,
            "algorithms": [rows[algorithm] for algorithm in STATISTICS_ALGORITHMS],
        }


class PlaylistFile:
    """Reloadable, validated playlist behind the media release's current link."""

    def __init__(self, path: Path) -> None:
        self.path = path
        self._lock = threading.Lock()
        self._file_identity: tuple[int, int, int, int] | None = None
        self._payload = b""
        self._etag = ""
        self._video_count = 0

    def snapshot(self) -> tuple[bytes, str, int]:
        with self._lock:
            try:
                stat = self.path.stat()
            except OSError as error:
                raise PlaylistUnavailable(f"playlist is unavailable: {self.path}") from error
            identity = (stat.st_dev, stat.st_ino, stat.st_mtime_ns, stat.st_size)
            if identity == self._file_identity:
                return self._payload, self._etag, self._video_count
            if stat.st_size <= 0 or stat.st_size > MAX_PLAYLIST_BYTES:
                raise PlaylistUnavailable("playlist size is invalid")
            try:
                parsed = json.loads(self.path.read_text(encoding="utf-8"))
                video_count = self._validate(parsed)
                payload = (
                    json.dumps(
                        parsed,
                        ensure_ascii=False,
                        allow_nan=False,
                        separators=(",", ":"),
                    )
                    + "\n"
                ).encode("utf-8")
            except (OSError, UnicodeDecodeError, json.JSONDecodeError,
                    ValidationError, OverflowError) as error:
                raise PlaylistUnavailable(f"playlist validation failed: {error}") from error
            self._file_identity = identity
            self._payload = payload
            self._etag = '"' + hashlib.sha256(payload).hexdigest() + '"'
            self._video_count = video_count
            return payload, self._etag, video_count

    def _validate(self, value: Any) -> int:
        if not isinstance(value, dict):
            raise ValidationError("playlist root must be an object")
        if value.get("schemaVersion") != 1:
            raise ValidationError("playlist schemaVersion must be 1")
        if value.get("formatId") != PLAYLIST_FORMAT_ID:
            raise ValidationError("playlist formatId is incompatible")
        if value.get("durationSec") != 30 or value.get("segmentDurationSec") != 2:
            raise ValidationError("playlist must use 30s media and 2s fragments")
        if value.get("chunkCount") != 15:
            raise ValidationError("playlist must contain 15 chunks per video")
        expected_ladder = FIXED_LADDER_PROFILES.get(value.get("ladderProfile"))
        if expected_ladder is None:
            raise ValidationError("playlist must declare a supported fixed ladder")
        if value.get("audioRepresentation") != {
            "id": "a0_128k",
            "bandwidth": 128000,
            "codecs": "mp4a.40.2",
            "sampleRate": 48000,
            "channels": 2,
        }:
            raise ValidationError("playlist must define the fixed AAC representation")
        videos = value.get("videos")
        if not isinstance(videos, list) or len(videos) != 10:
            raise ValidationError("playlist must contain exactly 10 videos")
        known_ids: set[str] = set()
        for index, video in enumerate(videos):
            if not isinstance(video, dict):
                raise ValidationError(f"videos[{index}] must be an object")
            video_id = video.get("id")
            if not isinstance(video_id, str) or not re.fullmatch(r"[a-z0-9-]{1,64}", video_id):
                raise ValidationError(f"videos[{index}].id is invalid")
            if video_id in known_ids:
                raise ValidationError(f"duplicate video id: {video_id}")
            known_ids.add(video_id)
            title = video.get("title")
            if not isinstance(title, str) or not 1 <= len(title.strip()) <= 160:
                raise ValidationError(f"videos[{index}].title is invalid")
            expected = f"videos/{video_id}/manifest.mpd"
            if video.get("mpdPath") != expected:
                raise ValidationError(f"videos[{index}].mpdPath must be {expected}")
            representations = video.get("representations")
            if not isinstance(representations, list) or len(representations) != len(
                    expected_ladder):
                raise ValidationError(
                    f"videos[{index}] must define the selected fixed ladder"
                )
            known_rep_ids: set[str] = set()
            previous_bandwidth = 0
            previous_pixels = 0
            for rep_index, (representation, expected_representation) in enumerate(
                    zip(representations, expected_ladder)):
                if not isinstance(representation, dict):
                    raise ValidationError(
                        f"videos[{index}].representations[{rep_index}] must be an object"
                    )
                rep_id = representation.get("id")
                if (not isinstance(rep_id, str) or not 1 <= len(rep_id) <= 64
                        or rep_id in known_rep_ids):
                    raise ValidationError(
                        f"videos[{index}].representations[{rep_index}].id is invalid"
                    )
                known_rep_ids.add(rep_id)
                resolution = representation.get("resolution")
                contract = VIDEO_RESOLUTION_CONTRACTS.get(resolution)
                if contract is None:
                    raise ValidationError(
                        f"videos[{index}] has an unsupported resolution"
                    )
                width, height = contract
                codecs = representation.get("codecs")
                bandwidth = representation.get("bandwidth")
                pixels = width * height
                if (not isinstance(bandwidth, int) or isinstance(bandwidth, bool)
                        or bandwidth <= previous_bandwidth
                        or pixels < previous_pixels):
                    raise ValidationError(
                        f"videos[{index}] ladder must be ascending"
                    )
                if (representation.get("width") != width
                        or representation.get("height") != height
                        or codecs not in VIDEO_CODECS):
                    raise ValidationError(
                        f"videos[{index}].representations[{rep_index}] "
                        "does not match its resolution contract"
                    )
                actual = (
                    rep_id,
                    resolution,
                    bandwidth,
                    codecs,
                    representation.get("width"),
                    representation.get("height"),
                )
                if actual != expected_representation:
                    raise ValidationError(
                        f"videos[{index}].representations[{rep_index}] "
                        "does not match the selected fixed ladder"
                    )
                previous_bandwidth = bandwidth
                previous_pixels = pixels
            if not (self.path.parent / expected).is_file():
                raise ValidationError(f"missing MPD for {video_id}")
        return len(videos)


class ReportHTTPServer(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(
        self,
        address: tuple[str, int],
        store: ReportStore,
        max_body: int,
        playlist: PlaylistFile | None = None,
    ) -> None:
        super().__init__(address, ReportHandler)
        self.store = store
        self.max_body = max_body
        self.playlist = playlist


class ReportHandler(BaseHTTPRequestHandler):
    server: ReportHTTPServer
    protocol_version = "HTTP/1.1"
    server_version = "XPlayerReport/1"

    def setup(self) -> None:
        super().setup()
        # Do not allow a client to reserve a ThreadingHTTPServer worker forever
        # by sending only part of a declared request body.
        self.connection.settimeout(10.0)

    def _reply(self, status: HTTPStatus, payload: dict[str, Any]) -> None:
        body = json.dumps(payload, separators=(",", ":"), allow_nan=False).encode("utf-8")
        self._reply_bytes(status, body, "no-store")

    def _reply_bytes(
        self,
        status: HTTPStatus,
        body: bytes,
        cache_control: str,
        etag: str | None = None,
    ) -> None:
        self.send_response(status.value)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", cache_control)
        if etag is not None:
            self.send_header("ETag", etag)
        self.end_headers()
        if body:
            self.wfile.write(body)

    def do_GET(self) -> None:  # noqa: N802 - BaseHTTPRequestHandler API
        target = urlsplit(self.path)
        path = target.path
        if path == "/playlist":
            playlist = self.server.playlist
            if playlist is None:
                self._reply(HTTPStatus.SERVICE_UNAVAILABLE, {"error": "playlist_unavailable"})
                return
            try:
                payload, etag, _video_count = playlist.snapshot()
            except PlaylistUnavailable:
                self._reply(HTTPStatus.SERVICE_UNAVAILABLE, {"error": "playlist_unavailable"})
                return
            if self.headers.get("If-None-Match") == etag:
                self._reply_bytes(HTTPStatus.NOT_MODIFIED, b"", "no-cache", etag)
                return
            self._reply_bytes(HTTPStatus.OK, payload, "no-cache", etag)
            return
        if path == "/statistics":
            try:
                from_ms, to_ms = parse_statistics_range(target.query)
                payload = self.server.store.algorithm_statistics(from_ms, to_ms)
            except ValidationError as error:
                self._reply(
                    HTTPStatus.BAD_REQUEST,
                    {"error": "invalid_time_range", "detail": str(error)},
                )
                return
            except OSError:
                self._reply(HTTPStatus.SERVICE_UNAVAILABLE, {"error": "storage_unavailable"})
                return
            self._reply(HTTPStatus.OK, payload)
            return
        if path != "/healthz":
            self._reply(HTTPStatus.NOT_FOUND, {"error": "not_found"})
            return
        playlist_ready = False
        playlist_videos = 0
        if self.server.playlist is not None:
            try:
                _payload, _etag, playlist_videos = self.server.playlist.snapshot()
                playlist_ready = True
            except PlaylistUnavailable:
                pass
        self._reply(
            HTTPStatus.OK,
            {
                "status": "ok",
                "schemaVersion": 1,
                "accepted": self.server.store.accepted_count,
                "playlistReady": playlist_ready,
                "playlistVideos": playlist_videos,
            },
        )

    def do_POST(self) -> None:  # noqa: N802 - BaseHTTPRequestHandler API
        if urlsplit(self.path).path != "/report":
            self._reply(HTTPStatus.NOT_FOUND, {"error": "not_found"})
            return
        content_type = self.headers.get("Content-Type", "").lower()
        if not content_type.startswith("application/json"):
            self._reply(HTTPStatus.UNSUPPORTED_MEDIA_TYPE, {"error": "application_json_required"})
            return
        try:
            content_length = int(self.headers.get("Content-Length", ""))
        except ValueError:
            self._reply(HTTPStatus.LENGTH_REQUIRED, {"error": "content_length_required"})
            return
        if content_length <= 0 or content_length > self.server.max_body:
            self._reply(HTTPStatus.REQUEST_ENTITY_TOO_LARGE, {"error": "invalid_body_size"})
            return
        try:
            raw = self.rfile.read(content_length)
            if len(raw) != content_length:
                raise ValidationError("truncated request body")
            parsed = json.loads(
                raw.decode("utf-8"),
                parse_constant=lambda token: (_ for _ in ()).throw(
                    ValidationError(f"non-finite JSON constant: {token}")
                ),
            )
            report = validate_report(parsed)
        except (socket.timeout, TimeoutError):
            self._reply(HTTPStatus.REQUEST_TIMEOUT, {"error": "request_body_timeout"})
            return
        except (UnicodeDecodeError, json.JSONDecodeError, ValidationError) as error:
            self._reply(HTTPStatus.BAD_REQUEST, {"error": "invalid_report", "detail": str(error)})
            return

        try:
            created = self.server.store.append(report, self.client_address[0])
        except OSError:
            # Disk-full/permission failures must be retryable responses, not a
            # silently reset connection that looks like an ambiguous success.
            self._reply(HTTPStatus.SERVICE_UNAVAILABLE, {"error": "storage_unavailable"})
            return
        self._reply(
            HTTPStatus.CREATED if created else HTTPStatus.OK,
            {"status": "accepted", "duplicate": not created, "reportId": report["reportId"]},
        )

    def log_message(self, fmt: str, *args: Any) -> None:
        sys.stderr.write(
            "%s - - [%s] %s\n"
            % (self.client_address[0], self.log_date_time_string(), fmt % args)
        )


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bind", default="0.0.0.0")
    parser.add_argument("--port", type=int, default=8444)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument(
        "--timezone",
        default=DEFAULT_STORAGE_TIMEZONE,
        help="IANA timezone used for daily report directories",
    )
    parser.add_argument(
        "--playlist",
        type=Path,
        help="generated resource/playlist.json served at GET /playlist",
    )
    parser.add_argument("--max-body-bytes", type=int, default=DEFAULT_MAX_BODY_BYTES)
    parser.add_argument("--check", action="store_true", help="validate startup and exit")
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    if not 1 <= args.port <= 65535:
        raise SystemExit("port must be in 1..65535")
    if args.max_body_bytes <= 0:
        raise SystemExit("max-body-bytes must be positive")
    os.umask(0o077)
    try:
        store = ReportStore(args.output, timezone_name=args.timezone)
    except ValueError as error:
        raise SystemExit(str(error)) from error
    playlist = PlaylistFile(args.playlist) if args.playlist is not None else None
    if args.check:
        suffix = ""
        if playlist is not None:
            _payload, _etag, video_count = playlist.snapshot()
            suffix = f" playlist={args.playlist} videos={video_count}"
        print(
            "report receiver check passed: "
            f"output={store.output_pattern} timezone={store.timezone_name}{suffix}"
        )
        return 0

    server = ReportHTTPServer(
        (args.bind, args.port), store, args.max_body_bytes, playlist,
    )

    def stop(_signum: int, _frame: Any) -> None:
        threading.Thread(target=server.shutdown, daemon=True).start()

    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    print(
        f"XPlayer report receiver listening on {args.bind}:{args.port}; "
        f"output={store.output_pattern}; timezone={store.timezone_name}; "
        f"playlist={args.playlist}",
        flush=True,
    )
    try:
        server.serve_forever(poll_interval=0.5)
    finally:
        server.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
