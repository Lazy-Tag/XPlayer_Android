#!/usr/bin/env python3
"""Build an XPlayer A/V DASH playlist from pinned open movies.

Each video owns an ascending H.264 ladder of one to six representations.  The
allowed raster classes are 360p, 480p, 540p, 720p, 1080p, 2K and 4K; videos do
not need to share representation counts or bandwidths. Audio is one fixed AAC
representation in a separate SegmentBase/SIDX MP4, so the native client can
issue an independent audio Range for the presentation interval of each video
decision without letting audio enter ABR.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import html
import json
import os
from pathlib import Path, PurePosixPath
import shutil
import struct
import subprocess
import sys
import tempfile
from typing import Any, Dict, Iterable, List, Optional, Sequence, Tuple


EXPECTED_SCHEMA_VERSION = 1
EXPECTED_FORMAT_ID = "xplayer-avc-aac-segmentbase-2s-variable-ladder-v3"
EXPECTED_VIDEO_COUNT = 10
MAX_VIDEO_REPRESENTATIONS = 6
FRAME_RATE = 25
VIDEO_TRACK_TIMESCALE = 90_000
AUDIO_TRACK_TIMESCALE = 48_000
AUDIO_DURATION_TOLERANCE_SEC = 0.05
SHA256_HEX_LENGTH = 64

ALLOWED_VIDEO_RESOLUTIONS = {
    "360p": (640, 360, "3.0", "avc1.4D401E"),
    "480p": (854, 480, "3.1", "avc1.4D401F"),
    "540p": (960, 540, "3.1", "avc1.4D401F"),
    "720p": (1280, 720, "3.1", "avc1.4D401F"),
    "1080p": (1920, 1080, "4.0", "avc1.4D4028"),
    "2k": (2560, 1440, "5.0", "avc1.4D4032"),
    "4k": (3840, 2160, "5.1", "avc1.4D4033"),
}


class BuildError(RuntimeError):
    pass


def _require(condition: bool, message: str) -> None:
    if not condition:
        raise BuildError(message)


def _safe_relative_mpd_path(value: Any, video_id: str) -> str:
    _require(isinstance(value, str) and value, f"{video_id}: mpdPath is required")
    _require("\\" not in value and not value.startswith("/"),
             f"{video_id}: mpdPath must be a relative POSIX path")
    path = PurePosixPath(value)
    _require(".." not in path.parts and "." not in path.parts,
             f"{video_id}: mpdPath must not contain dot segments")
    expected = PurePosixPath("videos") / video_id / "manifest.mpd"
    _require(path == expected, f"{video_id}: mpdPath must be {expected}")
    return value


def _validate_video_representations(video: Dict[str, Any],
                                    require_four_k: bool = False) -> None:
    video_id = video["id"]
    representations = video.get("representations")
    _require(isinstance(representations, list)
             and 1 <= len(representations) <= MAX_VIDEO_REPRESENTATIONS,
             f"{video_id}: representations must contain 1-"
             f"{MAX_VIDEO_REPRESENTATIONS} entries")
    rep_ids = set()
    resolution_labels = set()
    previous_bandwidth = 0
    previous_pixels = 0
    for index, rep in enumerate(representations):
        _require(isinstance(rep, dict),
                 f"{video_id}: representation {index} must be an object")
        rep_id = rep.get("id")
        _require(isinstance(rep_id, str) and rep_id and rep_id not in rep_ids,
                 f"{video_id}: representation {index} has an invalid/duplicate id")
        rep_ids.add(rep_id)
        label = rep.get("resolution")
        _require(label in ALLOWED_VIDEO_RESOLUTIONS,
                 f"{video_id}/{rep_id}: unsupported resolution {label}")
        _require(label not in resolution_labels,
                 f"{video_id}: duplicate resolution class {label}")
        resolution_labels.add(label)
        width, height, level, codecs = ALLOWED_VIDEO_RESOLUTIONS[label]
        _require(rep.get("width") == width and rep.get("height") == height,
                 f"{video_id}/{rep_id}: {label} must be {width}x{height}")
        _require(rep.get("level") == level and rep.get("codecs") == codecs,
                 f"{video_id}/{rep_id}: invalid H.264 level/codecs for {label}")
        bandwidth = rep.get("bandwidth")
        pixels = width * height
        _require(isinstance(bandwidth, int) and bandwidth > previous_bandwidth,
                 f"{video_id}: representation bandwidths must be positive and ascending")
        _require(pixels > previous_pixels,
                 f"{video_id}: representation resolutions must be ascending")
        previous_bandwidth = bandwidth
        previous_pixels = pixels
    if require_four_k:
        _require("4k" in resolution_labels,
                 f"{video_id}: every ladder must include a 4K rendition")


def load_catalog(path: Path) -> Dict[str, Any]:
    try:
        catalog = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
        raise BuildError(f"cannot read catalog {path}: {error}") from error
    _require(isinstance(catalog, dict), "catalog root must be an object")
    _require(catalog.get("schemaVersion") == EXPECTED_SCHEMA_VERSION,
             f"schemaVersion must be {EXPECTED_SCHEMA_VERSION}")
    _require(catalog.get("formatId") == EXPECTED_FORMAT_ID,
             f"formatId must be {EXPECTED_FORMAT_ID}")
    media_base_path = catalog.get("mediaBasePath")
    _require(media_base_path in ("/resource/", "/resource-4k/"),
             "mediaBasePath must be /resource/ or /resource-4k/")
    require_four_k = media_base_path == "/resource-4k/"
    duration = catalog.get("durationSec")
    segment = catalog.get("segmentDurationSec")
    chunks = catalog.get("chunkCount")
    _require(isinstance(duration, int) and duration > 0, "durationSec must be positive")
    _require(isinstance(segment, int) and segment > 0,
             "segmentDurationSec must be positive")
    _require(isinstance(chunks, int) and chunks > 0, "chunkCount must be positive")
    _require(duration == segment * chunks,
             "durationSec must equal segmentDurationSec * chunkCount")

    audio = catalog.get("audioRepresentation")
    _require(isinstance(audio, dict), "audioRepresentation must be an object")
    _require(audio.get("id") == "a0_128k", "audio id must be a0_128k")
    _require(audio.get("bandwidth") == 128000,
             "audio bandwidth must be fixed at 128000")
    _require(audio.get("codecs") == "mp4a.40.2",
             "audio codec must be AAC-LC (mp4a.40.2)")
    _require(audio.get("sampleRate") == AUDIO_TRACK_TIMESCALE,
             "audio sampleRate must be 48000")
    _require(audio.get("channels") == 2, "audio must be stereo")

    videos = catalog.get("videos")
    _require(isinstance(videos, list) and len(videos) == EXPECTED_VIDEO_COUNT,
             f"catalog must contain exactly {EXPECTED_VIDEO_COUNT} videos")
    video_ids = set()
    for index, video in enumerate(videos):
        _require(isinstance(video, dict), f"video {index} must be an object")
        video_id = video.get("id")
        _require(isinstance(video_id, str) and video_id and
                 all(char.islower() or char.isdigit() or char == "-" for char in video_id),
                 f"video {index}: id must contain lowercase ASCII, digits, or hyphens")
        _require(video_id not in video_ids, f"duplicate video id: {video_id}")
        video_ids.add(video_id)
        _safe_relative_mpd_path(video.get("mpdPath"), video_id)
        for field in ("title", "sourcePage", "sourceUrl", "license", "attribution"):
            _require(isinstance(video.get(field), str) and video[field].strip(),
                     f"{video_id}: {field} is required")
        _require(video["sourceUrl"].startswith((
                     "https://video.blender.org/",
                     "https://download.blender.org/",
                     "https://upload.wikimedia.org/wikipedia/commons/",
                 )),
                 f"{video_id}: sourceUrl must be pinned to an approved open-media host")
        source_size = video.get("sourceSizeBytes")
        source_sha256 = video.get("sourceSha256")
        source_duration = video.get("sourceDurationSec")
        source_width = video.get("sourceWidth")
        source_height = video.get("sourceHeight")
        four_k_source_mode = video.get("fourKSourceMode")
        clip_start = video.get("clipStartSec")
        _require(isinstance(source_size, int) and source_size > 0,
                 f"{video_id}: sourceSizeBytes must be positive")
        _require(isinstance(source_sha256, str)
                 and len(source_sha256) == SHA256_HEX_LENGTH
                 and all(char in "0123456789abcdef" for char in source_sha256),
                 f"{video_id}: sourceSha256 must be lowercase SHA-256 hex")
        _require(isinstance(source_duration, int) and source_duration >= duration,
                 f"{video_id}: sourceDurationSec is too short")
        _require(isinstance(source_width, int) and source_width > 0,
                 f"{video_id}: sourceWidth must be positive")
        _require(isinstance(source_height, int) and source_height > 0,
                 f"{video_id}: sourceHeight must be positive")
        _require(four_k_source_mode in ("native", "upscaled"),
                 f"{video_id}: fourKSourceMode must be native or upscaled")
        _require((four_k_source_mode == "native") == (source_width >= 3840),
                 f"{video_id}: fourKSourceMode does not match source raster")
        _require(isinstance(clip_start, int) and clip_start >= 0 and
                 clip_start + duration <= source_duration,
                 f"{video_id}: clipStartSec leaves less than {duration}s")
        _validate_video_representations(video, require_four_k=require_four_k)
    return catalog


def _run(command: Sequence[str]) -> None:
    printable = " ".join(command)
    print(f"+ {printable}", flush=True)
    try:
        subprocess.run(command, check=True)
    except (OSError, subprocess.CalledProcessError) as error:
        raise BuildError(f"command failed: {printable}") from error


def download_source(video: Dict[str, Any], cache_dir: Path, curl: str) -> Path:
    cache_dir.mkdir(parents=True, exist_ok=True)
    # Key the immutable cache by the pinned content digest rather than by a
    # mutable title or URL. The checked-in catalog currently uses ten distinct
    # films, while this also makes cache reuse safe if an origin mirrors an
    # identical open-media object at another URL.
    destination = cache_dir / f"{video['sourceSha256']}.source"
    expected_size = video["sourceSizeBytes"]
    expected_sha256 = video["sourceSha256"]
    if destination.is_file() and destination.stat().st_size == expected_size:
        actual_sha256 = _sha256_file(destination)
        if actual_sha256 == expected_sha256:
            print(f"source cache hit: {destination}")
            return destination
        print(f"discarding source cache with wrong SHA-256: {destination}")
    if destination.exists():
        destination.unlink()
    partial = destination.with_suffix(destination.suffix + ".part")
    if partial.exists() and partial.stat().st_size > expected_size:
        partial.unlink()
    command = [
        curl,
        "--fail",
        "--location",
        "--retry", "4",
        "--retry-delay", "2",
        "--connect-timeout", "15",
        "--continue-at", "-",
        "--output", str(partial),
        video["sourceUrl"],
    ]
    _run(command)
    actual_size = partial.stat().st_size
    _require(actual_size == expected_size,
             f"{video['id']}: source size {actual_size} != pinned {expected_size}")
    actual_sha256 = _sha256_file(partial)
    _require(actual_sha256 == expected_sha256,
             f"{video['id']}: source SHA-256 {actual_sha256} != pinned {expected_sha256}")
    os.replace(str(partial), str(destination))
    return destination


def _sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def _top_level_boxes(data: bytes) -> List[Tuple[int, int, bytes]]:
    boxes: List[Tuple[int, int, bytes]] = []
    offset = 0
    while offset + 8 <= len(data):
        size, kind = struct.unpack_from(">I4s", data, offset)
        header = 8
        if size == 1:
            _require(offset + 16 <= len(data), "truncated extended-size MP4 box")
            size = struct.unpack_from(">Q", data, offset + 8)[0]
            header = 16
        elif size == 0:
            size = len(data) - offset
        _require(size >= header and offset + size <= len(data),
                 f"invalid MP4 box at offset {offset}")
        boxes.append((offset, size, kind))
        offset += size
    _require(offset == len(data), "trailing bytes after top-level MP4 boxes")
    return boxes


def parse_sidx(path: Path) -> Dict[str, Any]:
    data = path.read_bytes()
    boxes = _top_level_boxes(data)
    sidx_boxes = [box for box in boxes if box[2] == b"sidx"]
    _require(len(sidx_boxes) == 1, f"{path}: expected exactly one top-level sidx")
    sidx_offset, sidx_size, _ = sidx_boxes[0]
    box_index = boxes.index(sidx_boxes[0])
    _require(box_index > 0 and boxes[box_index - 1][2] == b"moov",
             f"{path}: sidx must immediately follow moov")
    previous = boxes[box_index - 1]
    _require(previous[0] + previous[1] == sidx_offset,
             f"{path}: initialization and sidx ranges are not adjacent")

    cursor = sidx_offset + 8
    version = data[cursor]
    cursor += 4  # version + flags
    _require(version in (0, 1), f"{path}: unsupported sidx version {version}")
    _reference_id, timescale = struct.unpack_from(">II", data, cursor)
    cursor += 8
    if version == 0:
        earliest, first_offset = struct.unpack_from(">II", data, cursor)
        cursor += 8
    else:
        earliest, first_offset = struct.unpack_from(">QQ", data, cursor)
        cursor += 16
    cursor += 2  # reserved
    reference_count = struct.unpack_from(">H", data, cursor)[0]
    cursor += 2
    references = []
    for _ in range(reference_count):
        size_field, duration, sap = struct.unpack_from(">III", data, cursor)
        cursor += 12
        _require((size_field >> 31) == 0, f"{path}: indirect sidx reference is unsupported")
        references.append({
            "size": size_field & 0x7FFFFFFF,
            "duration": duration,
            "startsWithSap": (sap >> 31) & 1,
        })
    _require(cursor == sidx_offset + sidx_size,
             f"{path}: unexpected data at end of sidx")
    _require(first_offset == 0, f"{path}: sidx first_offset must be zero")
    media_offset = sidx_offset + sidx_size
    presentation_time = earliest
    for index, reference in enumerate(references):
        end = media_offset + reference["size"]
        _require(end <= len(data), f"{path}: reference {index} exceeds the file")
        fragment_boxes = _top_level_boxes(data[media_offset:end])
        _require(len(fragment_boxes) == 2 and
                 fragment_boxes[0][2] == b"moof" and fragment_boxes[1][2] == b"mdat",
                 f"{path}: reference {index} is not exactly moof+mdat")
        reference["rangeStart"] = media_offset
        reference["rangeEnd"] = end - 1
        reference["startTick"] = presentation_time
        reference["endTick"] = presentation_time + reference["duration"]
        presentation_time += reference["duration"]
        media_offset = end
    return {
        "initEnd": sidx_offset - 1,
        "indexStart": sidx_offset,
        "indexEnd": sidx_offset + sidx_size - 1,
        "timescale": timescale,
        "earliestPresentationTime": earliest,
        "references": references,
    }


def _probe_video(path: Path, ffprobe: str) -> Dict[str, Any]:
    command = [
        ffprobe, "-v", "error", "-select_streams", "v:0",
        "-show_entries", "stream=codec_name,profile,level,width,height,r_frame_rate",
        "-show_entries", "format=duration", "-of", "json", str(path),
    ]
    try:
        output = subprocess.check_output(command, text=True)
        parsed = json.loads(output)
        stream = parsed["streams"][0]
        stream["duration"] = float(parsed["format"]["duration"])
        return stream
    except (OSError, subprocess.CalledProcessError, KeyError, IndexError,
            ValueError, json.JSONDecodeError) as error:
        raise BuildError(f"cannot probe {path}: {error}") from error


def _probe_audio(path: Path, ffprobe: str) -> Dict[str, Any]:
    command = [
        ffprobe, "-v", "error", "-select_streams", "a:0",
        "-show_entries", "stream=codec_name,profile,sample_rate,channels,start_time,duration",
        "-show_entries", "format=duration", "-of", "json", str(path),
    ]
    try:
        output = subprocess.check_output(command, text=True)
        parsed = json.loads(output)
        stream = parsed["streams"][0]
        stream["duration"] = float(parsed["format"]["duration"])
        return stream
    except (OSError, subprocess.CalledProcessError, KeyError, IndexError,
            ValueError, json.JSONDecodeError) as error:
        raise BuildError(f"cannot probe audio in {path}: {error}") from error


def verify_source_media(path: Path, video: Dict[str, Any],
                        catalog: Dict[str, Any], ffprobe: str) -> None:
    video_probe = _probe_video(path, ffprobe)
    _require(video_probe.get("width") == video["sourceWidth"] and
             video_probe.get("height") == video["sourceHeight"],
             f"{video['id']}: source raster changed: {video_probe.get('width')}x"
             f"{video_probe.get('height')}")
    expected_mode = "native" if video_probe.get("width", 0) >= 3840 else "upscaled"
    _require(video["fourKSourceMode"] == expected_mode,
             f"{video['id']}: 4K source mode changed: {expected_mode}")
    _require(abs(video_probe["duration"] - video["sourceDurationSec"]) <= 1.0,
             f"{video['id']}: source duration changed: {video_probe['duration']}")
    _require(video_probe["duration"] + 0.01 >=
             video["clipStartSec"] + catalog["durationSec"],
             f"{video['id']}: source does not cover the requested excerpt")
    # Audio remains a separate fixed representation and never participates in
    # ABR, but every source must contain it so all ten clips are actually
    # playable with sound rather than silently falling back at build time.
    _probe_audio(path, ffprobe)


def verify_representation(path: Path, rep: Dict[str, Any], catalog: Dict[str, Any],
                          ffprobe: str) -> Dict[str, Any]:
    probe = _probe_video(path, ffprobe)
    expected_level = int(float(rep["level"]) * 10)
    _require(probe.get("codec_name") == "h264" and probe.get("profile") == "Main",
             f"{path}: expected H.264 Main, got {probe}")
    _require(probe.get("level") == expected_level,
             f"{path}: level {probe.get('level')} != {expected_level}")
    _require(probe.get("width") == rep["width"] and probe.get("height") == rep["height"],
             f"{path}: unexpected dimensions")
    _require(probe.get("r_frame_rate") == f"{FRAME_RATE}/1",
             f"{path}: frame rate must be {FRAME_RATE}/1")
    _require(abs(probe["duration"] - catalog["durationSec"]) <= 0.02,
             f"{path}: duration {probe['duration']} is not {catalog['durationSec']}s")

    sidx = parse_sidx(path)
    _require(sidx["timescale"] == VIDEO_TRACK_TIMESCALE,
             f"{path}: sidx timescale must be {VIDEO_TRACK_TIMESCALE}")
    _require(len(sidx["references"]) == catalog["chunkCount"],
             f"{path}: unexpected sidx reference count")
    expected_duration = catalog["segmentDurationSec"] * VIDEO_TRACK_TIMESCALE
    for index, reference in enumerate(sidx["references"]):
        _require(reference["duration"] == expected_duration,
                 f"{path}: fragment {index} is not exactly two seconds")
        _require(reference["startsWithSap"] == 1,
                 f"{path}: fragment {index} does not start with a random-access point")
    return sidx


def verify_audio_representation(path: Path, audio: Dict[str, Any],
                                catalog: Dict[str, Any], ffprobe: str) -> Dict[str, Any]:
    probe = _probe_audio(path, ffprobe)
    _require(probe.get("codec_name") == "aac",
             f"{path}: expected AAC audio, got {probe}")
    _require(int(probe.get("sample_rate", 0)) == audio["sampleRate"],
             f"{path}: unexpected audio sample rate")
    _require(probe.get("channels") == audio["channels"],
             f"{path}: unexpected audio channel count")
    _require(abs(float(probe.get("start_time", 0.0))) <= 0.001,
             f"{path}: audio timeline must start at zero")
    _require(catalog["durationSec"] <= probe["duration"] <=
             catalog["durationSec"] + AUDIO_DURATION_TOLERANCE_SEC,
             f"{path}: audio duration {probe['duration']} does not cover the 30s video")

    sidx = parse_sidx(path)
    _require(sidx["timescale"] == audio["sampleRate"],
             f"{path}: audio SIDX timescale must match sample rate")
    _require(sidx["earliestPresentationTime"] == 0,
             f"{path}: audio SIDX must start at zero")
    _require(len(sidx["references"]) == catalog["chunkCount"],
             f"{path}: audio must contain one near-two-second reference per video chunk")
    total_ticks = sum(item["duration"] for item in sidx["references"])
    total_sec = total_ticks / sidx["timescale"]
    _require(catalog["durationSec"] <= total_sec <=
             catalog["durationSec"] + AUDIO_DURATION_TOLERANCE_SEC,
             f"{path}: audio SIDX does not cover the video timeline")
    video_segment_ticks = catalog["segmentDurationSec"] * sidx["timescale"]
    # AAC access units are 1024 samples, so ffmpeg cannot always cut at an
    # exact two-second tick. The native client aligns by the real SIDX
    # intervals; constrain drift to less than one AAC frame per regular cut.
    for index, reference in enumerate(sidx["references"][:-1]):
        _require(abs(reference["duration"] - video_segment_ticks) <= 1024,
                 f"{path}: audio fragment {index} drifts by more than one AAC frame")
    return sidx


def _ffmpeg_representation(source: Path, destination: Path, video: Dict[str, Any],
                           rep: Dict[str, Any], catalog: Dict[str, Any],
                           ffmpeg: str, ffprobe: str, threads: int) -> Dict[str, Any]:
    width = rep["width"]
    height = rep["height"]
    bandwidth = rep["bandwidth"]
    buffer_size = bandwidth * 2
    vf = (
        f"fps={FRAME_RATE},"
        f"scale={width}:{height}:force_original_aspect_ratio=decrease,"
        f"pad={width}:{height}:(ow-iw)/2:(oh-ih)/2:black,setsar=1"
    )
    command = [
        ffmpeg, "-hide_banner", "-loglevel", "warning", "-y",
        "-ss", str(video["clipStartSec"]), "-i", str(source),
        "-t", str(catalog["durationSec"]), "-map", "0:v:0", "-an",
        "-map_metadata", "-1", "-vf", vf,
        "-c:v", "libx264", "-preset", "fast", "-profile:v", "main",
        "-level:v", rep["level"], "-pix_fmt", "yuv420p",
        # Devbox currently ships an FFmpeg predating -fps_mode. The fps
        # filter above already normalizes timestamps; -vsync cfr keeps the
        # same explicit CFR contract on both the old host and newer FFmpeg.
        "-r", str(FRAME_RATE), "-vsync", "cfr",
        "-frames:v", str(catalog["durationSec"] * FRAME_RATE),
        # B-frame decode delay makes FFmpeg 4.2 expose a 30.08s container for
        # a nominal 30s/750-frame clip. Disabling B frames gives every source
        # an exact zero-based 30s timeline and keeps all 15 SIDX references at
        # exactly two seconds, which is the native player's required shape.
        "-bf", "0",
        "-g", str(FRAME_RATE * catalog["segmentDurationSec"]),
        "-keyint_min", str(FRAME_RATE * catalog["segmentDurationSec"]),
        "-sc_threshold", "0", "-force_key_frames",
        f"expr:gte(t,n_forced*{catalog['segmentDurationSec']})",
        "-b:v", str(bandwidth), "-minrate", str(bandwidth),
        "-maxrate", str(bandwidth), "-bufsize", str(buffer_size),
        "-x264-params", "nal-hrd=cbr:force-cfr=1",
        "-threads", str(threads), "-video_track_timescale", str(VIDEO_TRACK_TIMESCALE),
        "-movflags", "+frag_keyframe+empty_moov+default_base_moof+global_sidx+dash",
        "-frag_duration", str(catalog["segmentDurationSec"] * 1_000_000),
        "-metadata", f"title={video['title']} · {rep['id']}",
        "-f", "mp4", str(destination),
    ]
    _run(command)
    return verify_representation(destination, rep, catalog, ffprobe)


def _ffmpeg_audio_representation(source: Path, destination: Path,
                                 video: Dict[str, Any], audio: Dict[str, Any],
                                 catalog: Dict[str, Any], ffmpeg: str,
                                 ffprobe: str) -> Dict[str, Any]:
    command = [
        ffmpeg, "-hide_banner", "-loglevel", "warning", "-y",
        "-ss", str(video["clipStartSec"]), "-i", str(source),
        "-t", str(catalog["durationSec"]), "-map", "0:a:0", "-vn",
        "-map_metadata", "-1",
        "-af", f"aresample={audio['sampleRate']}:async=1:first_pts=0,"
               f"atrim=duration={catalog['durationSec']},asetpts=PTS-STARTPTS",
        "-c:a", "aac", "-b:a", str(audio["bandwidth"]),
        "-ar", str(audio["sampleRate"]), "-ac", str(audio["channels"]),
        "-movflags", "+empty_moov+default_base_moof+global_sidx+dash",
        "-frag_duration", str(catalog["segmentDurationSec"] * 1_000_000),
        "-metadata", f"title={video['title']} · {audio['id']}",
        "-f", "mp4", str(destination),
    ]
    _run(command)
    return verify_audio_representation(destination, audio, catalog, ffprobe)


def render_mpd(video: Dict[str, Any], representations: List[Dict[str, Any]],
               metadata: Dict[str, Dict[str, Any]],
               audio_metadata: Dict[str, Any], catalog: Dict[str, Any]) -> str:
    duration = catalog["durationSec"]
    segment = catalog["segmentDurationSec"]
    lines = [
        '<?xml version="1.0" encoding="UTF-8"?>',
        '<MPD xmlns="urn:mpeg:dash:schema:mpd:2011"',
        '     profiles="urn:mpeg:dash:profile:isoff-on-demand:2011"',
        '     type="static"',
        f'     mediaPresentationDuration="PT{duration}S"',
        f'     minBufferTime="PT{segment}S"',
        f'     maxSegmentDuration="PT{segment}S">',
        '  <Period id="period0" start="PT0S">',
        # DASH defines AdaptationSet@id as an unsigned integer. Media3 parses
        # it with Long.parseLong(), so a descriptive value such as "video"
        # makes the manifest fail before any init/media request is opened.
        '    <AdaptationSet id="0" mimeType="video/mp4" '
        'segmentAlignment="true" startWithSAP="1">',
    ]
    for rep in representations:
        rep_id = rep["id"]
        sidx = metadata[rep_id]
        filename = f"{rep_id}.mp4"
        lines.extend([
            f'      <Representation id="{html.escape(rep_id)}" '
            f'bandwidth="{rep["bandwidth"]}" codecs="{rep["codecs"]}"',
            f'                      mimeType="video/mp4" width="{rep["width"]}" '
            f'height="{rep["height"]}" frameRate="{FRAME_RATE}/1">',
            f'        <BaseURL>{html.escape(filename)}</BaseURL>',
            f'        <SegmentBase indexRange="{sidx["indexStart"]}-{sidx["indexEnd"]}" '
            f'timescale="{sidx["timescale"]}">',
            f'          <Initialization range="0-{sidx["initEnd"]}"/>',
            '        </SegmentBase>',
            '      </Representation>',
        ])
    lines.extend([
        '    </AdaptationSet>',
        '    <AdaptationSet id="1" mimeType="audio/mp4" contentType="audio" '
        'segmentAlignment="true" startWithSAP="1">',
    ])
    audio = catalog["audioRepresentation"]
    lines.extend([
        f'      <Representation id="{html.escape(audio["id"])}" '
        f'bandwidth="{audio["bandwidth"]}" codecs="{audio["codecs"]}"',
        f'                      mimeType="audio/mp4" '
        f'audioSamplingRate="{audio["sampleRate"]}">',
        f'        <AudioChannelConfiguration '
        f'schemeIdUri="urn:mpeg:dash:23003:3:audio_channel_configuration:2011" '
        f'value="{audio["channels"]}"/>',
        f'        <BaseURL>{html.escape(audio["id"])}.mp4</BaseURL>',
        f'        <SegmentBase indexRange="{audio_metadata["indexStart"]}-'
        f'{audio_metadata["indexEnd"]}" timescale="{audio_metadata["timescale"]}">',
        f'          <Initialization range="0-{audio_metadata["initEnd"]}"/>',
        '        </SegmentBase>',
        '      </Representation>',
        '    </AdaptationSet>',
        '  </Period>',
        '</MPD>',
        '',
    ])
    return "\n".join(lines)


def verify_video_representations(video_dir: Path, catalog: Dict[str, Any],
                                 video: Dict[str, Any],
                                 ffprobe: str) -> Dict[str, Dict[str, Any]]:
    metadata: Dict[str, Dict[str, Any]] = {}
    for rep in video["representations"]:
        path = video_dir / f"{rep['id']}.mp4"
        _require(path.is_file() and path.stat().st_size > 0,
                 f"missing representation: {path}")
        metadata[rep["id"]] = verify_representation(path, rep, catalog, ffprobe)
    return metadata


def verify_video_directory(video_dir: Path, video: Dict[str, Any], catalog: Dict[str, Any],
                           ffprobe: str) -> None:
    metadata = verify_video_representations(video_dir, catalog, video, ffprobe)
    audio = catalog["audioRepresentation"]
    audio_path = video_dir / f"{audio['id']}.mp4"
    _require(audio_path.is_file() and audio_path.stat().st_size > 0,
             f"missing audio representation: {audio_path}")
    audio_metadata = verify_audio_representation(
        audio_path, audio, catalog, ffprobe,
    )
    expected_mpd = render_mpd(
        video, video["representations"], metadata, audio_metadata, catalog,
    )
    actual_mpd = (video_dir / "manifest.mpd").read_text(encoding="utf-8")
    _require(actual_mpd == expected_mpd, f"{video_dir}: manifest is stale or incompatible")


def build_video(video: Dict[str, Any], catalog: Dict[str, Any], output_dir: Path,
                cache_dir: Path, curl: str, ffmpeg: str, ffprobe: str,
                jobs: int, threads: int, force: bool) -> None:
    video_dir = output_dir / PurePosixPath(video["mpdPath"]).parent
    if video_dir.exists() and not force:
        try:
            verify_video_directory(video_dir, video, catalog, ffprobe)
            print(f"video already verified: {video['id']}")
            return
        except (BuildError, OSError, UnicodeDecodeError):
            # Upgrade an otherwise compatible video ladder by encoding only
            # the new fixed audio track. This path is intentionally attempted
            # only after the current per-video ladder has passed validation.
            try:
                metadata = verify_video_representations(
                    video_dir, catalog, video, ffprobe,
                )
                source = download_source(video, cache_dir, curl)
                verify_source_media(source, video, catalog, ffprobe)
                audio = catalog["audioRepresentation"]
                work_root = output_dir / ".work"
                work_root.mkdir(parents=True, exist_ok=True)
                temporary_audio_fd, temporary_audio_name = tempfile.mkstemp(
                    prefix=f"{video['id']}.audio.", suffix=".mp4",
                    dir=str(work_root),
                )
                os.close(temporary_audio_fd)
                temporary_audio = Path(temporary_audio_name)
                temporary_mpd = video_dir / ".manifest.mpd.tmp"
                try:
                    audio_metadata = _ffmpeg_audio_representation(
                        source, temporary_audio, video, audio, catalog,
                        ffmpeg, ffprobe,
                    )
                    mpd = render_mpd(
                        video, video["representations"], metadata,
                        audio_metadata, catalog,
                    )
                    temporary_mpd.write_text(mpd, encoding="utf-8")
                    os.replace(str(temporary_audio),
                               str(video_dir / f"{audio['id']}.mp4"))
                    os.replace(str(temporary_mpd), str(video_dir / "manifest.mpd"))
                    verify_video_directory(video_dir, video, catalog, ffprobe)
                    print(f"added fixed audio track: {video['id']}")
                    return
                finally:
                    if temporary_audio.exists():
                        temporary_audio.unlink()
                    if temporary_mpd.exists():
                        temporary_mpd.unlink()
            except (BuildError, OSError, UnicodeDecodeError):
                print(f"rebuilding invalid/stale video: {video['id']}")

    source = download_source(video, cache_dir, curl)
    verify_source_media(source, video, catalog, ffprobe)
    work_root = output_dir / ".work"
    work_root.mkdir(parents=True, exist_ok=True)
    temporary = Path(tempfile.mkdtemp(prefix=f"{video['id']}.", dir=str(work_root)))
    try:
        metadata: Dict[str, Dict[str, Any]] = {}

        def encode(rep: Dict[str, Any]) -> Tuple[str, Dict[str, Any]]:
            destination = temporary / f"{rep['id']}.mp4"
            result = _ffmpeg_representation(
                source, destination, video, rep, catalog, ffmpeg, ffprobe, threads,
            )
            return rep["id"], result

        with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as executor:
            futures = [
                executor.submit(encode, rep)
                for rep in video["representations"]
            ]
            for future in concurrent.futures.as_completed(futures):
                rep_id, result = future.result()
                metadata[rep_id] = result
        audio = catalog["audioRepresentation"]
        audio_metadata = _ffmpeg_audio_representation(
            source, temporary / f"{audio['id']}.mp4", video, audio,
            catalog, ffmpeg, ffprobe,
        )
        mpd = render_mpd(
            video, video["representations"], metadata,
            audio_metadata, catalog,
        )
        (temporary / "manifest.mpd").write_text(mpd, encoding="utf-8")
        verify_video_directory(temporary, video, catalog, ffprobe)
        video_dir.parent.mkdir(parents=True, exist_ok=True)
        if video_dir.exists():
            shutil.rmtree(video_dir)
        os.replace(str(temporary), str(video_dir))
        print(f"built video: {video['id']} -> {video_dir}")
    finally:
        if temporary.exists():
            shutil.rmtree(temporary)


def render_attribution(catalog: Dict[str, Any], videos: Iterable[Dict[str, Any]]) -> str:
    is_four_k_release = catalog.get("mediaBasePath") == "/resource-4k/"
    ladder_description = (
        "Every output ladder includes 4K; the item-level metadata below "
        "distinguishes native-4K sources from explicit upscales."
        if is_four_k_release else
        "Output ladders may contain one to six representations and do not "
        "implicitly claim a 4K rendition."
    )
    lines = [
        "# XPlayer playlist attribution",
        "",
        "Each experiment clip is a transcoded excerpt of a distinct, open-licensed ",
        "complete Blender Open Movie.",
        ladder_description,
        "The source page, creator attribution, and license label below are preserved ",
        "from the pinned catalog.",
        "",
    ]
    for video in videos:
        lines.extend([
            f"## {video['title']}",
            "",
            f"- Attribution: {video['attribution']}",
            f"- License: {video['license']}",
            f"- Source: {video['sourcePage']}",
            f"- Source raster: {video['sourceWidth']}x{video['sourceHeight']}",
            f"- 4K rendition source: {video['fourKSourceMode']}"
            if is_four_k_release else "- 4K rendition source: not required",
            f"- Experiment excerpt: {video['clipStartSec']}s–"
            f"{video['clipStartSec'] + catalog['durationSec']}s",
            "",
        ])
    return "\n".join(lines)


def write_playlist_files(output_dir: Path, catalog: Dict[str, Any],
                         selected_videos: List[Dict[str, Any]]) -> None:
    output = dict(catalog)
    output["videos"] = selected_videos
    output_dir.mkdir(parents=True, exist_ok=True)
    payload = json.dumps(output, ensure_ascii=False, indent=2) + "\n"
    temporary = output_dir / ".playlist.json.tmp"
    temporary.write_text(payload, encoding="utf-8")
    os.replace(str(temporary), str(output_dir / "playlist.json"))
    (output_dir / "ATTRIBUTION.md").write_text(
        render_attribution(catalog, selected_videos), encoding="utf-8",
    )


def reconcile_video_directories(output_dir: Path,
                                videos: Sequence[Dict[str, Any]],
                                prune: bool) -> None:
    """Reject or remove stale generated video directories.

    This is deliberately limited to direct, non-symlink directories below
    <output>/videos whose names are absent from the validated catalog.  Source
    caches and arbitrary files are never touched.
    """
    videos_dir = output_dir / "videos"
    if not videos_dir.exists():
        return
    _require(videos_dir.is_dir() and not videos_dir.is_symlink(),
             f"generated video root is not a safe directory: {videos_dir}")
    expected_ids = {video["id"] for video in videos}
    for entry in sorted(videos_dir.iterdir(), key=lambda path: path.name):
        if entry.name in expected_ids:
            continue
        _require(entry.is_dir() and not entry.is_symlink(),
                 f"unexpected non-directory generated entry: {entry}")
        if not prune:
            raise BuildError(f"stale generated video directory: {entry}")
        shutil.rmtree(entry)
        print(f"removed stale generated video: {entry.name}")


def parse_args(argv: Optional[Sequence[str]] = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--catalog", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--source-cache", type=Path, required=True)
    parser.add_argument("--only", action="append", default=[], metavar="VIDEO_ID")
    parser.add_argument("--jobs", type=int, default=2,
                        help="representations encoded concurrently per video")
    parser.add_argument("--threads", type=int, default=4,
                        help="libx264 threads allocated to each concurrent encoder")
    parser.add_argument("--force", action="store_true")
    parser.add_argument("--verify-only", action="store_true")
    parser.add_argument("--curl", default="curl")
    parser.add_argument("--ffmpeg", default="ffmpeg")
    parser.add_argument("--ffprobe", default="ffprobe")
    return parser.parse_args(argv)


def main(argv: Optional[Sequence[str]] = None) -> int:
    args = parse_args(argv)
    if args.jobs <= 0 or args.threads <= 0:
        raise SystemExit("--jobs and --threads must be positive")
    for tool in (args.curl, args.ffmpeg, args.ffprobe):
        if shutil.which(tool) is None:
            raise SystemExit(f"required command not found: {tool}")
    try:
        catalog = load_catalog(args.catalog)
        selected = catalog["videos"]
        if args.only:
            requested = set(args.only)
            selected = [video for video in selected if video["id"] in requested]
            found = {video["id"] for video in selected}
            _require(found == requested, f"unknown --only ids: {sorted(requested - found)}")
        args.output.mkdir(parents=True, exist_ok=True)
        if args.verify_only:
            for video in selected:
                video_dir = args.output / PurePosixPath(video["mpdPath"]).parent
                verify_video_directory(video_dir, video, catalog, args.ffprobe)
            if not args.only:
                reconcile_video_directories(args.output, catalog["videos"], False)
        else:
            for video in selected:
                build_video(
                    video, catalog, args.output, args.source_cache,
                    args.curl, args.ffmpeg, args.ffprobe,
                    args.jobs, args.threads, args.force,
                )
            if not args.only:
                reconcile_video_directories(args.output, catalog["videos"], True)
            write_playlist_files(args.output, catalog, selected)
        print(
            f"XPlayer playlist {'verified' if args.verify_only else 'built'}: "
            f"videos={len(selected)} output={args.output}"
        )
        return 0
    except (BuildError, OSError, UnicodeDecodeError) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
