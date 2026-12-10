#!/usr/bin/env python3
"""Package ten existing video units into one fixed-BBB A/V server feed.

The video inputs are the already encoded ``fixed-bbb/<video-id>`` units used
by the reference experiments.  Audio is copied from the corresponding
``1080p/<video-id>`` unit and remains a separate, fixed AAC representation.
No source movie is downloaded and no video is re-encoded by this packager.
"""

from __future__ import annotations

import argparse
import copy
import json
import os
from pathlib import Path, PurePosixPath
import shutil
import tempfile
from typing import Any
import xml.etree.ElementTree as ET


MPD_NAMESPACE = "urn:mpeg:dash:schema:mpd:2011"
NS = {"dash": MPD_NAMESPACE}
ET.register_namespace("", MPD_NAMESPACE)

FORMAT_ID = "xplayer-avc-aac-segmentbase-2s-variable-ladder-v3"
LADDER_PROFILE = "bbb-fixed-6-v1"
VIDEO_COUNT = 10
FIXED_VIDEO_LADDER = (
    ("v0", "180p", 300_000, "avc1.4D4028", 320, 180),
    ("v1", "360p", 750_000, "avc1.4D4028", 640, 360),
    ("v2", "432p", 1_200_000, "avc1.4D4028", 768, 432),
    ("v3", "576p", 1_850_000, "avc1.4D4028", 1024, 576),
    ("v4", "720p", 2_850_000, "avc1.4D4028", 1280, 720),
    ("v5", "720p", 4_300_000, "avc1.4D4028", 1280, 720),
)
AUDIO_REPRESENTATION = {
    "id": "a0_128k",
    "bandwidth": 128_000,
    "codecs": "mp4a.40.2",
    "sampleRate": 48_000,
    "channels": 2,
}


class PackageError(RuntimeError):
    pass


def require(condition: bool, message: str) -> None:
    if not condition:
        raise PackageError(message)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--metadata-playlist", type=Path, required=True)
    parser.add_argument("--fixed-root", type=Path, required=True)
    parser.add_argument("--audio-root", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    return parser.parse_args()


def parse_xml(path: Path) -> ET.ElementTree:
    try:
        return ET.parse(path)
    except (OSError, ET.ParseError) as error:
        raise PackageError(f"cannot parse MPD {path}: {error}") from error


def adaptation_sets(root: ET.Element) -> list[ET.Element]:
    return root.findall("./dash:Period/dash:AdaptationSet", NS)


def is_video_adaptation(element: ET.Element) -> bool:
    return (element.get("contentType") == "video"
            or element.get("mimeType", "").startswith("video/"))


def is_audio_adaptation(element: ET.Element) -> bool:
    return (element.get("contentType") == "audio"
            or element.get("mimeType", "").startswith("audio/"))


def required_base_url(representation: ET.Element, label: str) -> ET.Element:
    element = representation.find("dash:BaseURL", NS)
    require(element is not None and element.text and element.text.strip(),
            f"{label}: BaseURL is missing")
    return element


def fixed_video_adaptation(source_dir: Path) -> ET.Element:
    tree = parse_xml(source_dir / "manifest.mpd")
    candidates = [item for item in adaptation_sets(tree.getroot())
                  if is_video_adaptation(item)]
    require(len(candidates) == 1,
            f"{source_dir}: expected one video AdaptationSet")
    adaptation = copy.deepcopy(candidates[0])
    representations = adaptation.findall("dash:Representation", NS)
    require(len(representations) == len(FIXED_VIDEO_LADDER),
            f"{source_dir}: expected six fixed BBB representations")
    for representation, expected in zip(representations, FIXED_VIDEO_LADDER):
        rep_id, _, bandwidth, codecs, width, height = expected
        actual = (
            representation.get("id"),
            int(representation.get("bandwidth", "0")),
            representation.get("codecs"),
            int(representation.get("width", "0")),
            int(representation.get("height", "0")),
        )
        require(actual == (rep_id, bandwidth, codecs, width, height),
                f"{source_dir}/{rep_id}: fixed BBB contract changed: {actual}")
        base_url = required_base_url(representation, f"{source_dir}/{rep_id}")
        source_media = source_dir / base_url.text.strip()
        require(source_media.is_file() and source_media.stat().st_size > 0,
                f"missing fixed video media: {source_media}")
        base_url.text = f"{rep_id}.mp4"
    adaptation.set("id", "0")
    return adaptation


def fixed_audio_adaptation(source_dir: Path) -> tuple[ET.Element, Path]:
    tree = parse_xml(source_dir / "manifest.mpd")
    candidates = [item for item in adaptation_sets(tree.getroot())
                  if is_audio_adaptation(item)]
    require(len(candidates) == 1,
            f"{source_dir}: expected one audio AdaptationSet")
    adaptation = copy.deepcopy(candidates[0])
    representations = adaptation.findall("dash:Representation", NS)
    require(len(representations) == 1,
            f"{source_dir}: expected one audio representation")
    representation = representations[0]
    require(representation.get("id") == AUDIO_REPRESENTATION["id"],
            f"{source_dir}: unexpected audio id")
    require(int(representation.get("bandwidth", "0"))
            == AUDIO_REPRESENTATION["bandwidth"],
            f"{source_dir}: unexpected audio bandwidth")
    require(representation.get("codecs") == AUDIO_REPRESENTATION["codecs"],
            f"{source_dir}: unexpected audio codec")
    base_url = required_base_url(representation, f"{source_dir}/audio")
    source_media = source_dir / base_url.text.strip()
    require(source_media.is_file() and source_media.stat().st_size > 0,
            f"missing fixed audio media: {source_media}")
    base_url.text = f"{AUDIO_REPRESENTATION['id']}.mp4"
    adaptation.set("id", "1")
    return adaptation, source_media


def link_or_copy(source: Path, destination: Path) -> None:
    try:
        os.link(source, destination)
    except OSError:
        shutil.copy2(source, destination)


def fixed_representations() -> list[dict[str, Any]]:
    return [
        {
            "id": rep_id,
            "resolution": resolution,
            "bandwidth": bandwidth,
            "codecs": codecs,
            "width": width,
            "height": height,
        }
        for rep_id, resolution, bandwidth, codecs, width, height
        in FIXED_VIDEO_LADDER
    ]


def write_video(video: dict[str, Any], fixed_root: Path,
                audio_root: Path, output_root: Path) -> None:
    video_id = video["id"]
    fixed_dir = fixed_root / video_id
    audio_dir = audio_root / video_id
    video_adaptation = fixed_video_adaptation(fixed_dir)
    audio_adaptation, audio_media = fixed_audio_adaptation(audio_dir)

    output_dir = output_root / "videos" / video_id
    output_dir.mkdir(parents=True)
    for representation in video_adaptation.findall("dash:Representation", NS):
        rep_id = representation.get("id")
        source_manifest = parse_xml(fixed_dir / "manifest.mpd")
        source_rep = next(
            item for item in source_manifest.getroot().findall(
                ".//dash:Representation", NS)
            if item.get("id") == rep_id
        )
        source_url = required_base_url(source_rep, f"{video_id}/{rep_id}").text.strip()
        link_or_copy(fixed_dir / source_url, output_dir / f"{rep_id}.mp4")
    link_or_copy(audio_media, output_dir / f"{AUDIO_REPRESENTATION['id']}.mp4")

    root = parse_xml(fixed_dir / "manifest.mpd").getroot()
    periods = root.findall("./dash:Period", NS)
    require(len(periods) == 1, f"{fixed_dir}: expected one Period")
    period = periods[0]
    for item in list(period):
        if item.tag == f"{{{MPD_NAMESPACE}}}AdaptationSet":
            period.remove(item)
    period.append(video_adaptation)
    period.append(audio_adaptation)
    root.set("mediaPresentationDuration", "PT30S")
    ET.ElementTree(root).write(
        output_dir / "manifest.mpd",
        encoding="utf-8",
        xml_declaration=True,
    )


def read_metadata(path: Path) -> dict[str, Any]:
    try:
        value = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
        raise PackageError(f"cannot read metadata playlist {path}: {error}") from error
    require(isinstance(value, dict), "metadata playlist must be an object")
    videos = value.get("videos")
    require(isinstance(videos, list) and len(videos) == VIDEO_COUNT,
            "metadata playlist must contain ten videos")
    ids = [video.get("id") for video in videos if isinstance(video, dict)]
    require(len(ids) == VIDEO_COUNT and len(set(ids)) == VIDEO_COUNT,
            "metadata playlist has invalid or duplicate video ids")
    return value


def attribution(feed: dict[str, Any]) -> str:
    lines = [
        "# XPlayer fixed-BBB playlist attribution",
        "",
        "All ten clips use the exact six-action BBB video ladder. Audio is a ",
        "separate fixed AAC-LC representation and does not participate in ABR.",
        "",
    ]
    for video in feed["videos"]:
        lines.extend([
            f"## {video.get('title', video['id'])}",
            "",
            f"- Attribution: {video.get('attribution', '')}",
            f"- License: {video.get('license', '')}",
            f"- Source: {video.get('sourcePage', '')}",
            "",
        ])
    return "\n".join(lines)


def package(args: argparse.Namespace) -> None:
    metadata = read_metadata(args.metadata_playlist)
    output_parent = args.output.parent
    output_parent.mkdir(parents=True, exist_ok=True)
    require(not args.output.exists(), f"output already exists: {args.output}")
    temporary = Path(tempfile.mkdtemp(
        prefix=f".{args.output.name}.", dir=output_parent,
    ))
    try:
        for video in metadata["videos"]:
            write_video(video, args.fixed_root, args.audio_root, temporary)

        feed = dict(metadata)
        feed.update({
            "schemaVersion": 1,
            "playlistId": "blender-open-movies-fixed-bbb-av-30s-v1",
            "title": "Blender Open Movies · fixed BBB six-rung A/V feed",
            "formatId": FORMAT_ID,
            "ladderProfile": LADDER_PROFILE,
            "mediaBasePath": "/resource/",
            "durationSec": 30,
            "segmentDurationSec": 2,
            "chunkCount": 15,
            "audioRepresentation": AUDIO_REPRESENTATION,
        })
        normalized_videos = []
        for video in metadata["videos"]:
            normalized = dict(video)
            normalized["mpdPath"] = str(
                PurePosixPath("videos") / video["id"] / "manifest.mpd"
            )
            normalized["representations"] = fixed_representations()
            normalized_videos.append(normalized)
        feed["videos"] = normalized_videos
        (temporary / "playlist.json").write_text(
            json.dumps(feed, ensure_ascii=False, indent=2) + "\n",
            encoding="utf-8",
        )
        (temporary / "ATTRIBUTION.md").write_text(
            attribution(feed), encoding="utf-8",
        )
        os.replace(temporary, args.output)
    finally:
        if temporary.exists():
            shutil.rmtree(temporary)


def main() -> int:
    args = parse_args()
    try:
        package(args)
        print(
            "Packaged fixed BBB feed: "
            f"videos={VIDEO_COUNT} ladder={[item[2] for item in FIXED_VIDEO_LADDER]} "
            f"output={args.output}"
        )
        return 0
    except (PackageError, OSError, StopIteration, ValueError) as error:
        print(f"ERROR: {error}", file=os.sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
