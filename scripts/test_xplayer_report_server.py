#!/usr/bin/env python3

import importlib.util
import json
import tempfile
import threading
import unittest
import urllib.error
import urllib.request
from datetime import datetime, timezone
from pathlib import Path


MODULE_PATH = Path(__file__).with_name("xplayer_report_server.py")
SPEC = importlib.util.spec_from_file_location("xplayer_report_server", MODULE_PATH)
assert SPEC and SPEC.loader
SERVER = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(SERVER)


def valid_reference_qoe():
    qoe_details = []
    waste_details = []
    bitrate_rows = []
    consume_times = []
    for video in range(10):
        qoe_details.append({
            "video": video,
            "qoe": 1.25 - video * 0.01,
            "bitrateMbps": 2.5,
            "vmaf": 82.0,
            "rebufferingTimeSec": 0.05,
            "switchPenalty": 0.2,
            "ttffSec": 0.02,
        })
        waste_details.append({
            "video": video,
            "wasteRate": 0.1,
            "consumeTimeMs": 2_000.0,
            "recvVideoTimeMs": 4_000.0,
            "consumeBytes": 900,
            "recvBytes": 1_000,
            "consumeDataMiB": 900 / (1024 * 1024),
            "recvDataMiB": 1000 / (1024 * 1024),
        })
        bitrate_rows.append([1.0, 2.0])
        consume_times.append(2_000.0)
    return {
        "schemaVersion": 1,
        "calculation": "reference_xqc_log_qoe",
        "ttffPolicy": "video_0_zero_measure_videos_1_to_9",
        "videoCount": 10,
        "qoe": 1.205,
        "avgBitrateMbps": 2.5,
        "avgVmaf": 82.0,
        "switchPenalty": 0.2,
        "rebufferingTimeSec": 0.05,
        "ttffSec": 0.02,
        "playedTimeSec": 20.0,
        "wasteRate": 0.1,
        "consumeTimeMs": 20_000.0,
        "recvVideoTimeMs": 40_000.0,
        "receivedBytes": 12_000,
        "consumeBytes": 9_000,
        "recvVideoBytes": 10_000,
        "idleTimeSec": 0.25,
        "avgTaskTimeSec": 0.01,
        "qoeDetails": qoe_details,
        "wasteDetails": waste_details,
        "bitratesMbps": bitrate_rows,
        "videoConsumeTimeMs": consume_times,
    }


def valid_report(report_id: str = "report-1", rating=8):
    return {
        "schemaVersion": 2,
        "type": "xplayer_experience",
        "reportId": report_id,
        "runId": "run-1",
        "testId": "test-1",
        "testGroupIndex": 1,
        "testGroupCount": 4,
        "randomizedAlgorithmOrder": ["dashlet", "amphi", "gamora", "deload"],
        "createdAtMs": 1_786_435_200_000,
        "subjectiveRatingEnabled": rating is not None,
        "rating": rating,
        "transportMode": "QUIC",
        "quicAttempted": True,
        "algorithmEvidenceEligible": True,
        "fallbackReason": None,
        "quicAttemptDurationMs": None,
        "config": {"mode": "SEEDED_SIMULATION", "algorithm": "dashlet"},
        "metricScope": {
            "qoe": "video_cumulative",
            "bytes": "run_cumulative",
        },
        "telemetrySummary": {
            "qoe": 12.5,
            "qoeValid": True,
            "wasteRate": 0.1,
            "wasteRateValid": True,
            "playedTimeSec": 20.0,
            "rebufferingTimeSec": 0.5,
        },
        "qoeLog": [
            {
                "elapsedMs": 1000,
                "qoe": 12.5,
                "wasteRate": 0.1,
                "playedTimeSec": 20.0,
                "rebufferingTimeSec": 0.5,
            }
        ],
        "referenceQoe": valid_reference_qoe(),
    }


class ReportServerTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.temp_path = Path(self.temp.name)
        self.output = self.temp_path / "reports.jsonl"
        self.now = datetime(2026, 8, 13, 4, 0, tzinfo=timezone.utc).timestamp()
        self.playlist_path = self.temp_path / "resource" / "playlist.json"
        self.playlist_path.parent.mkdir(parents=True)
        self.playlist = self.make_playlist()
        self.write_playlist(self.playlist)
        self.store = SERVER.ReportStore(self.output, clock=lambda: self.now)
        self.server = SERVER.ReportHTTPServer(
            ("127.0.0.1", 0),
            self.store,
            65536,
            SERVER.PlaylistFile(self.playlist_path),
        )
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()
        self.base = f"http://127.0.0.1:{self.server.server_port}"

    def daily_output(self, day="2026-08-13"):
        return self.output.parent / day / self.output.name

    def tearDown(self):
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(timeout=2)
        self.temp.cleanup()

    def make_playlist(self):
        videos = []
        for index in range(10):
            video_id = f"video-{index}"
            mpd = self.playlist_path.parent / "videos" / video_id / "manifest.mpd"
            mpd.parent.mkdir(parents=True)
            mpd.write_text("<MPD><SegmentBase/></MPD>")
            videos.append(
                {
                    "id": video_id,
                    "title": f"Video {index}",
                    "mpdPath": f"videos/{video_id}/manifest.mpd",
                    "representations": [
                        {
                            "id": "v0",
                            "resolution": "180p",
                            "bandwidth": 300000,
                            "codecs": "avc1.4D4028",
                            "width": 320,
                            "height": 180,
                        },
                        {
                            "id": "v1",
                            "resolution": "360p",
                            "bandwidth": 750000,
                            "codecs": "avc1.4D4028",
                            "width": 640,
                            "height": 360,
                        },
                        {
                            "id": "v2",
                            "resolution": "432p",
                            "bandwidth": 1200000,
                            "codecs": "avc1.4D4028",
                            "width": 768,
                            "height": 432,
                        },
                        {
                            "id": "v3",
                            "resolution": "576p",
                            "bandwidth": 1850000,
                            "codecs": "avc1.4D4028",
                            "width": 1024,
                            "height": 576,
                        },
                        {
                            "id": "v4",
                            "resolution": "720p",
                            "bandwidth": 2850000,
                            "codecs": "avc1.4D4028",
                            "width": 1280,
                            "height": 720,
                        },
                        {
                            "id": "v5",
                            "resolution": "720p",
                            "bandwidth": 4300000,
                            "codecs": "avc1.4D4028",
                            "width": 1280,
                            "height": 720,
                        },
                    ],
                }
            )
        return {
            "schemaVersion": 1,
            "playlistId": "test-playlist",
            "formatId": "xplayer-avc-aac-segmentbase-2s-variable-ladder-v3",
            "ladderProfile": "bbb-fixed-6-v1",
            "durationSec": 30,
            "segmentDurationSec": 2,
            "chunkCount": 15,
            "audioRepresentation": {
                "id": "a0_128k",
                "bandwidth": 128000,
                "codecs": "mp4a.40.2",
                "sampleRate": 48000,
                "channels": 2,
            },
            "videos": videos,
        }

    def write_playlist(self, value):
        self.playlist_path.write_text(json.dumps(value), encoding="utf-8")

    def request(self, path, method="GET", body=None):
        data = None if body is None else json.dumps(body).encode()
        request = urllib.request.Request(
            self.base + path,
            data=data,
            method=method,
            headers={"Content-Type": "application/json"} if data else {},
        )
        try:
            with urllib.request.urlopen(request, timeout=2) as response:
                return response.status, json.loads(response.read())
        except urllib.error.HTTPError as error:
            return error.code, json.loads(error.read())

    def test_health_accept_and_idempotent_retry(self):
        status, health = self.request("/healthz")
        self.assertEqual(200, status)
        self.assertEqual("ok", health["status"])
        self.assertTrue(health["playlistReady"])
        self.assertEqual(10, health["playlistVideos"])

        status, playlist = self.request("/playlist")
        self.assertEqual(200, status)
        self.assertEqual("test-playlist", playlist["playlistId"])
        self.assertEqual(10, len(playlist["videos"]))

        status, accepted = self.request("/report", "POST", valid_report())
        self.assertEqual(201, status)
        self.assertFalse(accepted["duplicate"])

        status, duplicate = self.request("/report", "POST", valid_report())
        self.assertEqual(200, status)
        self.assertTrue(duplicate["duplicate"])

        lines = self.daily_output().read_text().splitlines()
        self.assertEqual(1, len(lines))
        self.assertEqual("report-1", json.loads(lines[0])["report"]["reportId"])
        reloaded = SERVER.ReportStore(self.output, clock=lambda: self.now)
        self.assertFalse(reloaded.append(valid_report(), "127.0.0.1"))
        self.assertEqual(1, len(self.daily_output().read_text().splitlines()))

    def test_reports_rotate_at_shanghai_midnight_and_remain_idempotent(self):
        self.now = datetime(2026, 8, 13, 15, 59, 59, tzinfo=timezone.utc).timestamp()
        status, first = self.request("/report", "POST", valid_report("before-midnight"))
        self.assertEqual(201, status)
        self.assertFalse(first["duplicate"])

        self.now = datetime(2026, 8, 13, 16, 0, 1, tzinfo=timezone.utc).timestamp()
        status, second = self.request("/report", "POST", valid_report("after-midnight"))
        self.assertEqual(201, status)
        self.assertFalse(second["duplicate"])
        status, duplicate = self.request(
            "/report", "POST", valid_report("before-midnight")
        )
        self.assertEqual(200, status)
        self.assertTrue(duplicate["duplicate"])

        day_one = self.daily_output("2026-08-13")
        day_two = self.daily_output("2026-08-14")
        self.assertEqual(
            ["before-midnight"],
            [json.loads(line)["report"]["reportId"] for line in day_one.read_text().splitlines()],
        )
        self.assertEqual(
            ["after-midnight"],
            [json.loads(line)["report"]["reportId"] for line in day_two.read_text().splitlines()],
        )
        reloaded = SERVER.ReportStore(self.output, clock=lambda: self.now)
        self.assertEqual(2, reloaded.accepted_count)
        self.assertFalse(reloaded.append(valid_report("before-midnight"), "127.0.0.1"))
        self.assertFalse(reloaded.append(valid_report("after-midnight"), "127.0.0.1"))

    def test_remote_algorithm_statistics_default_all_and_hour_ranges(self):
        base_ms = int(self.now * 1000)

        def report_for(report_id, algorithm, qoe, waste_rate, transport="QUIC"):
            report = valid_report(report_id, rating=None)
            remaining = [
                name for name in ("dashlet", "deload", "gamora", "amphi")
                if name != algorithm
            ]
            report["config"]["algorithm"] = algorithm
            report["randomizedAlgorithmOrder"] = [algorithm, *remaining]
            report["referenceQoe"]["qoe"] = qoe
            report["referenceQoe"]["wasteRate"] = waste_rate
            if transport == "TCP_FALLBACK":
                report.update({
                    "transportMode": "TCP_FALLBACK",
                    "algorithmEvidenceEligible": False,
                    "fallbackReason": "quic_startup_timeout",
                    "quicAttemptDurationMs": 15_000,
                    "referenceQoe": None,
                })
            return report

        no_evidence = report_for("stats-deload-no-evidence", "deload", 88.0, 0.8)
        no_evidence["algorithmEvidenceEligible"] = False
        cases = (
            (-5, no_evidence),
            (-4, report_for("stats-dashlet-old", "dashlet", 1.0, 0.1)),
            (-2, report_for("stats-dashlet-new", "dashlet", 3.0, 0.3)),
            (-1, report_for("stats-gamora-tcp", "gamora", 99.0, 0.9, "TCP_FALLBACK")),
            (0, report_for("stats-amphi", "amphi", 5.0, 0.5)),
        )
        for hours, report in cases:
            self.now = (base_ms + hours * 60 * 60 * 1000) / 1000
            status, payload = self.request("/report", "POST", report)
            self.assertEqual(201, status, payload)

        self.now = base_ms / 1000
        status, all_stats = self.request("/statistics")
        self.assertEqual(200, status)
        self.assertIsNone(all_stats["fromMs"])
        self.assertIsNone(all_stats["toMs"])
        self.assertEqual(2, all_stats["schemaVersion"])
        self.assertEqual("reference_xqc_log_qoe", all_stats["metricSource"])
        self.assertEqual("server_received_at_ms", all_stats["timeBasis"])
        self.assertEqual(5, all_stats["totalReportCount"])
        self.assertEqual(3, all_stats["referenceMetricReportCount"])
        self.assertEqual(2, all_stats["missingReferenceMetricReportCount"])
        rows = {row["algorithm"]: row for row in all_stats["algorithms"]}
        self.assertEqual(4, len(rows))
        self.assertEqual(2, rows["dashlet"]["reportCount"])
        dashlet_metrics = rows["dashlet"]["metrics"]
        self.assertEqual(set(SERVER.STATISTICS_REFERENCE_METRICS), set(dashlet_metrics))
        self.assertEqual(2, dashlet_metrics["qoe"]["sampleCount"])
        self.assertAlmostEqual(2.0, dashlet_metrics["qoe"]["average"])
        self.assertAlmostEqual(0.2, dashlet_metrics["wasteRate"]["average"])
        self.assertAlmostEqual(2.5, dashlet_metrics["avgBitrateMbps"]["average"])
        self.assertAlmostEqual(82.0, dashlet_metrics["avgVmaf"]["average"])
        self.assertAlmostEqual(0.2, dashlet_metrics["switchPenalty"]["average"])
        self.assertAlmostEqual(0.02, dashlet_metrics["ttffSec"]["average"])
        self.assertAlmostEqual(12_000.0, dashlet_metrics["receivedBytes"]["average"])
        self.assertEqual(1, rows["gamora"]["reportCount"])
        self.assertEqual(0, rows["gamora"]["metrics"]["qoe"]["sampleCount"])
        self.assertIsNone(rows["gamora"]["metrics"]["qoe"]["average"])
        self.assertEqual(1, rows["deload"]["reportCount"])
        self.assertEqual(0, rows["deload"]["metrics"]["qoe"]["sampleCount"])

        from_ms = base_ms - 3 * 60 * 60 * 1000
        to_ms = base_ms + 60 * 60 * 1000
        status, recent = self.request(f"/statistics?fromMs={from_ms}&toMs={to_ms}")
        self.assertEqual(200, status)
        self.assertEqual(from_ms, recent["fromMs"])
        self.assertEqual(to_ms, recent["toMs"])
        self.assertEqual(3, recent["totalReportCount"])
        recent_rows = {row["algorithm"]: row for row in recent["algorithms"]}
        self.assertEqual(1, recent_rows["dashlet"]["reportCount"])
        self.assertAlmostEqual(3.0, recent_rows["dashlet"]["metrics"]["qoe"]["average"])
        self.assertEqual(1, recent_rows["amphi"]["reportCount"])

    def test_statistics_rejects_partial_subhour_and_unknown_ranges(self):
        one_hour = 60 * 60 * 1000
        invalid_queries = (
            "fromMs=0",
            f"fromMs=0&toMs={one_hour - 1}",
            f"fromMs={one_hour}&toMs=0",
            f"fromMs=0&toMs={one_hour}&extra=1",
            f"fromMs=x&toMs={one_hour}",
            f"fromMs=0&fromMs=1&toMs={one_hour}",
        )
        for query in invalid_queries:
            status, payload = self.request(f"/statistics?{query}")
            self.assertEqual(400, status, query)
            self.assertEqual("invalid_time_range", payload["error"])

    def test_legacy_file_is_loaded_but_archive_directory_is_excluded(self):
        root = self.temp_path / "compatibility"
        output = root / "qoe-ratings.jsonl"
        archive = root / "archive" / "qoe-ratings-before-daily.jsonl"
        archive.parent.mkdir(parents=True)
        legacy_record = {"report": valid_report("legacy-active")}
        archived_record = {"report": valid_report("cleared-archive")}
        output.write_text(json.dumps(legacy_record) + "\n", encoding="utf-8")
        archive.write_text(json.dumps(archived_record) + "\n", encoding="utf-8")

        store = SERVER.ReportStore(output, clock=lambda: self.now)
        self.assertEqual(1, store.accepted_count)
        self.assertFalse(store.append(valid_report("legacy-active"), "127.0.0.1"))
        self.assertTrue(store.append(valid_report("cleared-archive"), "127.0.0.1"))
        daily = root / "2026-08-13" / "qoe-ratings.jsonl"
        self.assertEqual(
            "cleared-archive",
            json.loads(daily.read_text().strip())["report"]["reportId"],
        )

    def test_playlist_reload_and_invalid_release_are_visible(self):
        updated = dict(self.playlist)
        updated["title"] = "updated playlist"
        self.write_playlist(updated)
        status, payload = self.request("/playlist")
        self.assertEqual(200, status)
        self.assertEqual("updated playlist", payload["title"])

        standard_ladder = json.loads(json.dumps(updated))
        standard_ladder["videos"][0]["representations"] = \
            standard_ladder["videos"][0]["representations"][:-1]
        self.write_playlist(standard_ladder)
        status, payload = self.request("/playlist")
        self.assertEqual(503, status)
        self.assertEqual("playlist_unavailable", payload["error"])

        invalid = dict(updated)
        invalid["videos"] = updated["videos"][:4]
        self.write_playlist(invalid)
        status, payload = self.request("/playlist")
        self.assertEqual(503, status)
        self.assertEqual("playlist_unavailable", payload["error"])
        status, health = self.request("/healthz")
        self.assertEqual(200, status)
        self.assertFalse(health["playlistReady"])

    def test_playlist_accepts_exact_fixed_bbb_six_action_ladder(self):
        fixed_ladder = [
            {"id": "v0", "resolution": "180p", "bandwidth": 300000,
             "codecs": "avc1.4D4028", "width": 320, "height": 180},
            {"id": "v1", "resolution": "360p", "bandwidth": 750000,
             "codecs": "avc1.4D4028", "width": 640, "height": 360},
            {"id": "v2", "resolution": "432p", "bandwidth": 1200000,
             "codecs": "avc1.4D4028", "width": 768, "height": 432},
            {"id": "v3", "resolution": "576p", "bandwidth": 1850000,
             "codecs": "avc1.4D4028", "width": 1024, "height": 576},
            {"id": "v4", "resolution": "720p", "bandwidth": 2850000,
             "codecs": "avc1.4D4028", "width": 1280, "height": 720},
            {"id": "v5", "resolution": "720p", "bandwidth": 4300000,
             "codecs": "avc1.4D4028", "width": 1280, "height": 720},
        ]
        fixed = json.loads(json.dumps(self.playlist))
        fixed["ladderProfile"] = "bbb-fixed-6-v1"
        for video in fixed["videos"]:
            video["representations"] = fixed_ladder
        self.write_playlist(fixed)

        status, payload = self.request("/playlist")

        self.assertEqual(200, status)
        self.assertEqual("bbb-fixed-6-v1", payload["ladderProfile"])
        self.assertTrue(all(
            [item["bandwidth"] for item in video["representations"]]
            == [300000, 750000, 1200000, 1850000, 2850000, 4300000]
            for video in payload["videos"]
        ))

    def test_rating_bounds_and_route_are_enforced(self):
        for rating in (0, 11):
            status, payload = self.request(
                "/report", "POST", valid_report(f"bad-{rating}", rating)
            )
            self.assertEqual(400, status)
            self.assertEqual("invalid_report", payload["error"])
        status, _ = self.request("/reports", "POST", valid_report())
        self.assertEqual(404, status)

        boolean_schema = valid_report("boolean-schema")
        boolean_schema["schemaVersion"] = True
        status, payload = self.request("/report", "POST", boolean_schema)
        self.assertEqual(400, status)
        self.assertEqual("invalid_report", payload["error"])

        status, accepted = self.request(
            "/report", "POST", valid_report("objective-only", rating=None)
        )
        self.assertEqual(201, status)
        self.assertFalse(accepted["duplicate"])

        inconsistent = valid_report("inconsistent-rating", rating=None)
        inconsistent["rating"] = 5
        status, payload = self.request("/report", "POST", inconsistent)
        self.assertEqual(400, status)
        self.assertEqual("invalid_report", payload["error"])

    def test_randomized_four_group_identity_and_legacy_reports(self):
        mismatched = valid_report("wrong-group")
        mismatched["testGroupIndex"] = 2
        status, payload = self.request("/report", "POST", mismatched)
        self.assertEqual(400, status)
        self.assertEqual("invalid_report", payload["error"])

        amphi_only = valid_report("amphi-only", rating=None)
        amphi_only["testGroupIndex"] = 1
        amphi_only["testGroupCount"] = 1
        amphi_only["randomizedAlgorithmOrder"] = ["amphi"]
        amphi_only["config"]["algorithm"] = "amphi"
        status, accepted = self.request("/report", "POST", amphi_only)
        self.assertEqual(201, status)
        self.assertFalse(accepted["duplicate"])

        selected_pair = valid_report("selected-pair", rating=None)
        selected_pair["testGroupIndex"] = 2
        selected_pair["testGroupCount"] = 2
        selected_pair["randomizedAlgorithmOrder"] = ["gamora", "amphi"]
        selected_pair["config"]["algorithm"] = "amphi"
        status, accepted = self.request("/report", "POST", selected_pair)
        self.assertEqual(201, status)
        self.assertFalse(accepted["duplicate"])

        empty_selection = valid_report("empty-selection")
        empty_selection["testGroupCount"] = 0
        empty_selection["randomizedAlgorithmOrder"] = []
        status, payload = self.request("/report", "POST", empty_selection)
        self.assertEqual(400, status)
        self.assertEqual("invalid_report", payload["error"])

        duplicate_algorithm = valid_report("duplicate-algorithm")
        duplicate_algorithm["randomizedAlgorithmOrder"] = [
            "dashlet", "dashlet", "gamora", "deload"
        ]
        status, payload = self.request("/report", "POST", duplicate_algorithm)
        self.assertEqual(400, status)
        self.assertEqual("invalid_report", payload["error"])

        non_string_algorithm = valid_report("non-string-algorithm")
        non_string_algorithm["randomizedAlgorithmOrder"][1] = {"name": "amphi"}
        status, payload = self.request("/report", "POST", non_string_algorithm)
        self.assertEqual(400, status)
        self.assertEqual("invalid_report", payload["error"])

        partial = valid_report("partial-group")
        del partial["testGroupCount"]
        status, payload = self.request("/report", "POST", partial)
        self.assertEqual(400, status)
        self.assertEqual("invalid_report", payload["error"])

        legacy = valid_report("legacy-report")
        legacy["schemaVersion"] = 1
        del legacy["referenceQoe"]
        for field in (
            "testId", "testGroupIndex", "testGroupCount", "randomizedAlgorithmOrder"
        ):
            del legacy[field]
        status, payload = self.request("/report", "POST", legacy)
        self.assertEqual(201, status)
        self.assertFalse(payload["duplicate"])

    def test_non_finite_qoe_is_rejected(self):
        report = valid_report()
        report["telemetrySummary"]["qoe"] = float("nan")
        status, payload = self.request("/report", "POST", report)
        self.assertEqual(400, status)
        self.assertEqual("invalid_report", payload["error"])

    def test_reference_qoe_breakdown_is_required_and_strictly_validated(self):
        missing = valid_report("missing-reference")
        del missing["referenceQoe"]
        status, payload = self.request("/report", "POST", missing)
        self.assertEqual(400, status)
        self.assertEqual("invalid_report", payload["error"])

        wrong_calculation = valid_report("wrong-calculation")
        wrong_calculation["referenceQoe"]["calculation"] = "kotlin_approximation"
        status, payload = self.request("/report", "POST", wrong_calculation)
        self.assertEqual(400, status)
        self.assertEqual("invalid_report", payload["error"])

        wrong_ttff_policy = valid_report("wrong-ttff-policy")
        wrong_ttff_policy["referenceQoe"]["ttffPolicy"] = "include_video_0"
        status, payload = self.request("/report", "POST", wrong_ttff_policy)
        self.assertEqual(400, status)
        self.assertEqual("invalid_report", payload["error"])

        truncated = valid_report("truncated-details")
        truncated["referenceQoe"]["qoeDetails"].pop()
        status, payload = self.request("/report", "POST", truncated)
        self.assertEqual(400, status)
        self.assertEqual("invalid_report", payload["error"])

        non_finite = valid_report("non-finite-reference")
        non_finite["referenceQoe"]["wasteDetails"][3]["wasteRate"] = float("nan")
        status, payload = self.request("/report", "POST", non_finite)
        self.assertEqual(400, status)
        self.assertEqual("invalid_report", payload["error"])

    def test_tcp_fallback_is_accepted_but_never_algorithm_evidence(self):
        fallback = valid_report("tcp-fallback", rating=None)
        fallback.update({
            "transportMode": "TCP_FALLBACK",
            "algorithmEvidenceEligible": False,
            "fallbackReason": "quic_startup_timeout",
            "quicAttemptDurationMs": 15_000,
            "referenceQoe": None,
        })
        status, payload = self.request("/report", "POST", fallback)
        self.assertEqual(201, status)
        self.assertFalse(payload["duplicate"])

        invalid = valid_report("fake-quic-evidence", rating=None)
        invalid.update({
            "transportMode": "TCP_FALLBACK",
            "algorithmEvidenceEligible": True,
            "fallbackReason": "quic_native_error",
            "quicAttemptDurationMs": 500,
            "referenceQoe": None,
        })
        status, payload = self.request("/report", "POST", invalid)
        self.assertEqual(400, status)
        self.assertEqual("invalid_report", payload["error"])

        report = valid_report("huge-number")
        report["telemetrySummary"]["qoe"] = 10**400
        status, payload = self.request("/report", "POST", report)
        self.assertEqual(400, status)
        self.assertEqual("invalid_report", payload["error"])

    def test_storage_failure_is_retryable(self):
        def fail_append(_report, _remote_address):
            raise OSError("synthetic disk failure")

        self.store.append = fail_append
        status, payload = self.request("/report", "POST", valid_report("disk-full"))
        self.assertEqual(503, status)
        self.assertEqual("storage_unavailable", payload["error"])

if __name__ == "__main__":
    unittest.main()
