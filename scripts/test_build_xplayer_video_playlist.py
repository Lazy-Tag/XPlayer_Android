#!/usr/bin/env python3

import importlib.util
import copy
from pathlib import Path
import struct
import tempfile
import unittest


MODULE_PATH = Path(__file__).with_name("build_xplayer_video_playlist.py")
SPEC = importlib.util.spec_from_file_location("build_xplayer_video_playlist", MODULE_PATH)
assert SPEC and SPEC.loader
BUILDER = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(BUILDER)


def box(kind: bytes, payload: bytes = b"") -> bytes:
    return struct.pack(">I4s", len(payload) + 8, kind) + payload


class PlaylistBuilderTest(unittest.TestCase):
    def test_standard_catalog_uses_exact_fixed_bbb_ladder_for_every_video(self):
        import json
        catalog = json.loads(
            (MODULE_PATH.parent / "catalog/xplayer_playlist.json").read_text(
                encoding="utf-8"
            )
        )
        expected = [300000, 750000, 1200000, 1850000, 2850000, 4300000]
        self.assertEqual("bbb-fixed-6-v1", catalog["ladderProfile"])
        self.assertEqual(10, len(catalog["videos"]))
        self.assertTrue(all(
            [rep["bandwidth"] for rep in video["representations"]] == expected
            for video in catalog["videos"]
        ))
        self.assertTrue(all(
            [rep["resolution"] for rep in video["representations"]]
            == ["180p", "360p", "432p", "576p", "720p", "720p"]
            for video in catalog["videos"]
        ))

    def test_checked_in_catalog_has_ten_distinct_movies_and_every_ladder_has_4k(self):
        catalog = BUILDER.load_catalog(
            MODULE_PATH.parent / "catalog/xplayer_playlist_4k.json"
        )
        self.assertEqual(10, len(catalog["videos"]))
        self.assertEqual("blender-open-movies-4k-30s-v1", catalog["playlistId"])
        self.assertEqual("uhd-fixed-6-v1", catalog["ladderProfile"])
        expected_resolutions = ["360p", "480p", "720p", "1080p", "2k", "4k"]
        expected_bandwidths = [700000, 1200000, 3000000, 5500000, 9000000, 14000000]
        self.assertTrue(all(
            [rep["resolution"] for rep in video["representations"]]
            == expected_resolutions
            for video in catalog["videos"]
        ))
        self.assertTrue(all(
            [rep["bandwidth"] for rep in video["representations"]]
            == expected_bandwidths
            for video in catalog["videos"]
        ))
        self.assertTrue(all(
            any(rep["resolution"] == "4k" for rep in video["representations"])
            for video in catalog["videos"]
        ))
        self.assertEqual(
            {"native": 7, "upscaled": 3},
            {
                mode: sum(video["fourKSourceMode"] == mode
                          for video in catalog["videos"])
                for mode in ("native", "upscaled")
            },
        )
        self.assertEqual(10, len({video["sourceUrl"] for video in catalog["videos"]}))
        charge = next(video for video in catalog["videos"] if video["id"] == "charge")
        self.assertEqual(15, catalog["chunkCount"])
        self.assertEqual(30, catalog["durationSec"])
        self.assertEqual("/resource-4k/", catalog["mediaBasePath"])
        self.assertEqual(
            {
                "id": "a0_128k",
                "bandwidth": 128000,
                "codecs": "mp4a.40.2",
                "sampleRate": 48000,
                "channels": 2,
            },
            catalog["audioRepresentation"],
        )
        self.assertTrue(all(
            len(item["sourceSha256"]) == 64
            and set(item["sourceSha256"]) <= set("0123456789abcdef")
            for item in catalog["videos"]
        ))

    def test_catalog_rejects_more_than_six_and_nonascending_ladders(self):
        catalog = BUILDER.load_catalog(
            MODULE_PATH.parent / "catalog/xplayer_playlist_4k.json"
        )
        too_many = copy.deepcopy(catalog)
        charge = next(video for video in too_many["videos"] if video["id"] == "charge")
        charge["representations"].append({
            "id": "v6_impossible", "resolution": "540p", "bandwidth": 15000000,
            "codecs": "avc1.4D401F", "width": 960, "height": 540, "level": "3.1",
        })
        with self.assertRaises(BUILDER.BuildError):
            BUILDER._validate_video_representations(charge)

        descending = copy.deepcopy(catalog["videos"][0])
        descending["representations"][1]["bandwidth"] = 1
        with self.assertRaises(BUILDER.BuildError):
            BUILDER._validate_video_representations(descending)

        no_4k = copy.deepcopy(catalog["videos"][0])
        no_4k["representations"] = [
            rep for rep in no_4k["representations"] if rep["resolution"] != "4k"
        ]
        BUILDER._validate_video_representations(no_4k)
        with self.assertRaises(BUILDER.BuildError):
            BUILDER._validate_video_representations(no_4k, require_four_k=True)

    def test_sidx_validator_accepts_exact_fifteen_two_second_fragments(self):
        fragments = []
        sizes = []
        for _ in range(15):
            fragment = box(b"moof") + box(b"mdat", b"payload")
            fragments.append(fragment)
            sizes.append(len(fragment))
        sidx_payload = bytearray()
        sidx_payload += b"\x00\x00\x00\x00"  # version 0 + flags
        sidx_payload += struct.pack(">II", 1, 90000)
        sidx_payload += struct.pack(">II", 0, 0)
        sidx_payload += struct.pack(">HH", 0, len(fragments))
        for size in sizes:
            sidx_payload += struct.pack(">III", size, 180000, 0x90000000)
        payload = box(b"ftyp") + box(b"moov") + box(b"sidx", bytes(sidx_payload))
        payload += b"".join(fragments)

        with tempfile.TemporaryDirectory() as directory:
            media = Path(directory) / "media.mp4"
            media.write_bytes(payload)
            parsed = BUILDER.parse_sidx(media)

        self.assertEqual(15, len(parsed["references"]))
        self.assertEqual(90000, parsed["timescale"])
        self.assertTrue(all(item["duration"] == 180000 for item in parsed["references"]))
        self.assertEqual(parsed["initEnd"] + 1, parsed["indexStart"])

    def test_rendered_mpd_uses_media3_compatible_numeric_adaptation_set_id(self):
        catalog = BUILDER.load_catalog(
            MODULE_PATH.parent / "catalog/xplayer_playlist_4k.json"
        )
        metadata = {
            representation["id"]: {
                "indexStart": 100,
                "indexEnd": 199,
                "initEnd": 99,
                "timescale": 90000,
            }
            for representation in catalog["videos"][0]["representations"]
        }
        audio_metadata = {
            "indexStart": 200,
            "indexEnd": 299,
            "initEnd": 199,
            "timescale": 48000,
        }
        manifest = BUILDER.render_mpd(
            catalog["videos"][0], catalog["videos"][0]["representations"], metadata,
            audio_metadata, catalog,
        )

        self.assertIn('<AdaptationSet id="0"', manifest)
        self.assertIn('<AdaptationSet id="1" mimeType="audio/mp4"', manifest)
        self.assertIn('<Representation id="a0_128k"', manifest)
        self.assertIn('<BaseURL>a0_128k.mp4</BaseURL>', manifest)
        self.assertNotIn('<AdaptationSet id="video"', manifest)

    def test_sidx_exposes_exact_presentation_intervals(self):
        fragments = [box(b"moof") + box(b"mdat", b"audio") for _ in range(2)]
        durations = [96256, 96256]
        sidx_payload = bytearray()
        sidx_payload += b"\x00\x00\x00\x00"
        sidx_payload += struct.pack(">II", 2, 48000)
        sidx_payload += struct.pack(">II", 0, 0)
        sidx_payload += struct.pack(">HH", 0, len(fragments))
        for fragment, duration in zip(fragments, durations):
            sidx_payload += struct.pack(">III", len(fragment), duration, 0x90000000)
        payload = box(b"ftyp") + box(b"moov") + box(b"sidx", bytes(sidx_payload))
        payload += b"".join(fragments)

        with tempfile.TemporaryDirectory() as directory:
            media = Path(directory) / "audio.mp4"
            media.write_bytes(payload)
            parsed = BUILDER.parse_sidx(media)

        self.assertEqual(0, parsed["references"][0]["startTick"])
        self.assertEqual(96256, parsed["references"][0]["endTick"])
        self.assertEqual(96256, parsed["references"][1]["startTick"])
        self.assertEqual(192512, parsed["references"][1]["endTick"])

    def test_reconcile_rejects_then_prunes_only_stale_video_directories(self):
        videos = [{"id": "kept-video"}]
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory)
            kept = output / "videos/kept-video"
            stale = output / "videos/retired-video"
            kept.mkdir(parents=True)
            stale.mkdir()
            (kept / "manifest.mpd").write_text("kept", encoding="utf-8")
            (stale / "manifest.mpd").write_text("stale", encoding="utf-8")

            with self.assertRaises(BUILDER.BuildError):
                BUILDER.reconcile_video_directories(output, videos, False)
            self.assertTrue(stale.is_dir())

            BUILDER.reconcile_video_directories(output, videos, True)
            self.assertTrue(kept.is_dir())
            self.assertFalse(stale.exists())


if __name__ == "__main__":
    unittest.main()
