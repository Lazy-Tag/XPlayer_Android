#!/usr/bin/env python3
"""Export a Gamora PyTorch checkpoint into the Android native actor format.

The output intentionally contains only the ``joint`` actor used by
``TorchPolicy``.  Optimizer state, the value head, training metadata and Python
pickles are not shipped to the APK.  Version 1 is the fixed
``joint_cnn_fc_v3`` architecture trained for the stable six-action ladder.
"""

from __future__ import annotations

import argparse
import binascii
import hashlib
import importlib
import json
import math
import os
from pathlib import Path
import struct
import sys
from typing import Dict, Iterable, List, Sequence, Tuple


MAGIC = b"XGAMR01\0"
FORMAT_VERSION = 1
ENDIAN_MARKER = 0x01020304
CANDIDATE_DIM = 13
GLOBAL_DIM = 7
HIDDEN = 64
MAX_RATES = 6

TENSORS: Tuple[Tuple[str, Tuple[int, ...]], ...] = (
    ("joint.conv.0.weight", (64, 1, 3)),
    ("joint.conv.0.bias", (64,)),
    ("joint.conv.2.weight", (64, 64, 3)),
    ("joint.conv.2.bias", (64,)),
    ("joint.fc.0.weight", (64, 1280)),
    ("joint.fc.0.bias", (64,)),
    ("joint.fc.2.weight", (64, 64)),
    ("joint.fc.2.bias", (64,)),
    ("joint.fc.4.weight", (64, 64)),
    ("joint.fc.4.bias", (64,)),
    ("joint.fc.6.weight", (64, 64)),
    ("joint.fc.6.bias", (64,)),
    ("joint.fc.8.weight", (64, 64)),
    ("joint.fc.8.bias", (64,)),
    ("joint.fc.10.weight", (64, 64)),
    ("joint.fc.10.bias", (64,)),
    ("joint.fc.12.weight", (64, 64)),
    ("joint.fc.12.bias", (64,)),
    ("joint.fc.14.weight", (1, 64)),
    ("joint.fc.14.bias", (1,)),
)

HEADER_STRUCT = struct.Struct("<8s10I32s6f20I")


def _product(values: Sequence[int]) -> int:
    result = 1
    for value in values:
        result *= int(value)
    return result


def _sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as source:
        for block in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def _load_checkpoint(path: Path):
    import torch

    try:
        return torch.load(path, map_location="cpu", weights_only=True)
    except TypeError:
        return torch.load(path, map_location="cpu")


def _validate_checkpoint(checkpoint: Dict) -> Tuple[List[float], List[bytes]]:
    expected_scalars = {
        "arch": "joint_cnn_fc_v3",
        "candidate_feature_dim": CANDIDATE_DIM,
        "global_feature_dim": GLOBAL_DIM,
        "hidden": HIDDEN,
        "max_rates": MAX_RATES,
    }
    for key, expected in expected_scalars.items():
        actual = checkpoint.get(key)
        if actual != expected:
            raise ValueError(f"{key}: expected {expected!r}, found {actual!r}")

    rates = [float(value) for value in checkpoint.get("rates_kbps", [])]
    if len(rates) != MAX_RATES or any(not math.isfinite(value) for value in rates):
        raise ValueError(f"expected {MAX_RATES} finite rates, found {rates!r}")

    state = checkpoint.get("model")
    if not isinstance(state, dict):
        raise ValueError("checkpoint has no model state dictionary")

    payload_parts: List[bytes] = []
    for name, expected_shape in TENSORS:
        tensor = state.get(name)
        if tensor is None:
            raise ValueError(f"missing actor tensor {name}")
        actual_shape = tuple(int(value) for value in tensor.shape)
        if actual_shape != expected_shape:
            raise ValueError(
                f"{name}: expected shape {expected_shape}, found {actual_shape}"
            )
        tensor = tensor.detach().cpu().contiguous().to(dtype=__import__("torch").float32)
        if not bool(__import__("torch").isfinite(tensor).all().item()):
            raise ValueError(f"{name} contains NaN or infinity")
        # NumPy explicitly fixes byte order; Android's supported ABIs are
        # little-endian, while the C loader still decodes every u32 explicitly.
        payload_parts.append(tensor.numpy().astype("<f4", copy=False).tobytes())
    return rates, payload_parts


def export_checkpoint(checkpoint_path: Path, output_path: Path) -> Dict:
    checkpoint_bytes = checkpoint_path.read_bytes()
    checkpoint_sha = hashlib.sha256(checkpoint_bytes).digest()
    checkpoint = _load_checkpoint(checkpoint_path)
    rates, payload_parts = _validate_checkpoint(checkpoint)
    counts = [_product(shape) for _, shape in TENSORS]
    payload = b"".join(payload_parts)
    float_count = sum(counts)
    if len(payload) != float_count * 4:
        raise AssertionError("actor payload size is inconsistent")
    payload_crc = binascii.crc32(payload) & 0xFFFFFFFF
    header = HEADER_STRUCT.pack(
        MAGIC,
        FORMAT_VERSION,
        HEADER_STRUCT.size,
        ENDIAN_MARKER,
        CANDIDATE_DIM,
        GLOBAL_DIM,
        HIDDEN,
        MAX_RATES,
        len(TENSORS),
        float_count,
        payload_crc,
        checkpoint_sha,
        *rates,
        *counts,
    )

    output_path.parent.mkdir(parents=True, exist_ok=True)
    temporary = output_path.with_name(output_path.name + ".tmp")
    with temporary.open("wb") as sink:
        sink.write(header)
        sink.write(payload)
        sink.flush()
        os.fsync(sink.fileno())
    temporary.replace(output_path)

    return {
        "schema_version": FORMAT_VERSION,
        "architecture": "joint_cnn_fc_v3",
        "checkpoint_sha256": checkpoint_sha.hex(),
        "export_sha256": _sha256(output_path),
        "payload_crc32": f"{payload_crc:08x}",
        "header_bytes": len(header),
        "actor_float_count": float_count,
        "actor_parameter_bytes": len(payload),
        "rates_kbps": rates,
        "tensor_counts": dict(zip((name for name, _ in TENSORS), counts)),
    }


def _golden_states() -> List[Dict]:
    rates = [300.0, 750.0, 1200.0, 1850.0, 2850.0, 4300.0]
    return [
        {
            "version": 1,
            "curr": 0,
            "duration": 2.0,
            "bandwidth_mbps": 3.25,
            "latency_s": 0.046,
            "packet_loss": 0.012,
            "curr_buffer": 1.35,
            "total_buffer": 5.75,
            "buffer_max": 8.0,
            "min_play_prob": 0.1,
            "queue_size": 4,
            "rates_kbps": rates,
            "candidates": [
                {
                    "idx": 0, "video": 0, "chunk": 0, "priority": 0,
                    "play_prob": 1.0, "buffer": 1.35,
                    "expected_start": 0.0, "last_rep": 0, "aoi": 0.0,
                    "chunk_size_mbit": 2.10, "download_time": 0.646153846,
                    "rep_chunk_mbits": [0.61, 1.49, 2.36, 3.59, 5.48, 8.16],
                },
                {
                    "idx": 1, "video": 1, "chunk": 2, "priority": 1,
                    "play_prob": 0.72, "buffer": 2.75,
                    "expected_start": 3.2, "last_rep": 2, "aoi": 1.0,
                    "chunk_size_mbit": 2.22, "download_time": 0.683076923,
                    "rep_chunk_mbits": [0.58, 1.46, 2.31, 3.66, 5.55, 8.41],
                },
                {
                    "idx": 2, "video": 2, "chunk": 4, "priority": 2,
                    "play_prob": 0.41, "buffer": 1.65,
                    "expected_start": 6.8, "last_rep": 4, "aoi": 2.0,
                    "chunk_size_mbit": 2.28, "download_time": 0.701538462,
                    "rep_chunk_mbits": [0.63, 1.51, 2.41, 3.72, 5.70, 8.55],
                },
                {
                    "idx": 3, "video": 3, "chunk": 1, "priority": 3,
                    "play_prob": 0.19, "buffer": 0.0,
                    "expected_start": 10.4, "last_rep": 1, "aoi": 3.0,
                    "chunk_size_mbit": 2.05, "download_time": 0.630769231,
                    "rep_chunk_mbits": [0.55, 1.41, 2.24, 3.50, 5.36, 8.02],
                },
            ],
        },
        {
            "version": 1,
            "curr": 3,
            "duration": 2.0,
            "bandwidth_mbps": 0.82,
            "latency_s": 0.31,
            "packet_loss": 0.08,
            "curr_buffer": 0.25,
            "total_buffer": 1.1,
            "buffer_max": 6.0,
            "min_play_prob": 0.1,
            "queue_size": 3,
            "rates_kbps": rates,
            "candidates": [
                {
                    "idx": 0, "video": 3, "chunk": 7, "priority": 0,
                    "play_prob": 1.0, "buffer": 0.25,
                    "expected_start": 0.0, "last_rep": 3, "aoi": 0.0,
                    "chunk_size_mbit": 2.0, "download_time": 2.44,
                    "rep_chunk_mbits": [0.60, 1.50, 2.40, 3.70, 5.70, 8.60],
                },
                {
                    "idx": 1, "video": 4, "chunk": 1, "priority": 1,
                    "play_prob": 0.88, "buffer": 0.5,
                    "expected_start": 1.1, "last_rep": 1, "aoi": 1.0,
                    "chunk_size_mbit": 2.0, "download_time": 2.44,
                    "rep_chunk_mbits": [0.62, 1.52, 2.45, 3.75, 5.80, 8.75],
                },
                {
                    "idx": 2, "video": 5, "chunk": 1, "priority": 2,
                    "play_prob": 0.05, "buffer": 0.35,
                    "expected_start": 4.0, "last_rep": 0, "aoi": 2.0,
                    "chunk_size_mbit": 2.0, "download_time": 2.44,
                    "rep_chunk_mbits": [0.57, 1.43, 2.30, 3.52, 5.42, 8.20],
                },
            ],
        },
    ]


def write_golden(checkpoint_path: Path, policy_dir: Path, output_path: Path,
                 metadata: Dict) -> None:
    sys.path.insert(0, str(policy_dir))
    try:
        policy_module = importlib.import_module("gamora_policy")
        policy = policy_module.TorchPolicy(str(checkpoint_path))
        torch = policy.torch
        vectors = []
        for state in _golden_states():
            candidate_x = [
                [
                    policy_module.candidate_features(
                        state, candidate, policy.candidate_feature_dim, rep=rep
                    )
                    for rep in range(policy.max_rates)
                ]
                for candidate in state["candidates"]
            ]
            global_x = policy_module.global_features(
                state, policy.global_feature_dim
            )
            with torch.no_grad():
                logits_tensor = policy.net(
                    torch.tensor(candidate_x, dtype=torch.float32),
                    torch.tensor([global_x], dtype=torch.float32),
                )
            logits = [[float(value) for value in row] for row in logits_tensor]
            raw = policy.decide(state)
            adjusted = policy_module.adjust_decision(state, raw)
            vectors.append(
                {
                    "state": state,
                    "candidate_features": candidate_x,
                    "global_features": global_x,
                    "logits": logits,
                    "raw": json.loads(raw.to_json()),
                    "adjusted": json.loads(adjusted.to_json()),
                }
            )
    finally:
        sys.path.pop(0)

    document = dict(metadata)
    document["vectors"] = vectors
    output_path.parent.mkdir(parents=True, exist_ok=True)
    output_path.write_text(
        json.dumps(document, indent=2, sort_keys=True) + "\n",
        encoding="utf-8",
    )


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser()
    parser.add_argument("checkpoint", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--metadata", type=Path)
    parser.add_argument("--golden", type=Path)
    parser.add_argument(
        "--policy-dir",
        type=Path,
        help="directory containing gamora_policy.py (required with --golden)",
    )
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    checkpoint = args.checkpoint.resolve()
    output = args.output.resolve()
    if not checkpoint.is_file():
        raise FileNotFoundError(checkpoint)
    metadata = export_checkpoint(checkpoint, output)
    if args.metadata:
        args.metadata.parent.mkdir(parents=True, exist_ok=True)
        args.metadata.write_text(
            json.dumps(metadata, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )
    if args.golden:
        if not args.policy_dir:
            raise ValueError("--policy-dir is required with --golden")
        write_golden(checkpoint, args.policy_dir.resolve(), args.golden, metadata)
    print(json.dumps(metadata, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
