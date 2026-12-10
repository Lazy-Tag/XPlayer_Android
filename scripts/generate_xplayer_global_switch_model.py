#!/usr/bin/env python3
"""Generate the XPlayer count-weighted global switch model offline."""

from __future__ import annotations

import argparse
import os
import tempfile
from collections import defaultdict
from decimal import Decimal, InvalidOperation
from pathlib import Path


def decimal_text(value: Decimal) -> str:
    rendered = format(value, "f")
    if "." in rendered:
        rendered = rendered.rstrip("0").rstrip(".")
    return rendered or "0"


def generate(source_directory: Path, output: Path) -> tuple[int, int, Decimal]:
    sources = sorted(source_directory.glob("video_*.txt"), key=lambda path: path.name)
    if not sources:
        raise ValueError(f"no video_*.txt files in {source_directory}")

    counts: dict[Decimal, int] = defaultdict(int)
    max_total = Decimal("0")
    valid_source_count = 0

    for source in sources:
        with source.open("r", encoding="utf-8", errors="ignore") as stream:
            first = stream.readline().strip()
            try:
                total = Decimal(first)
            except InvalidOperation as error:
                raise ValueError(
                    f"invalid switch trace total length in {source}: {first!r}"
                ) from error
            if total <= 0:
                continue
            valid_source_count += 1
            max_total = max(max_total, total)

            for raw_line in stream:
                line = raw_line.strip()
                if not line or line.startswith("#"):
                    continue
                parts = line.split()
                try:
                    switch_time = Decimal(parts[0])
                except (InvalidOperation, IndexError):
                    continue
                if switch_time < 0 or switch_time >= total:
                    continue
                try:
                    count = int(parts[1]) if len(parts) >= 2 else 1
                except ValueError:
                    continue
                if count > 0:
                    counts[switch_time] += count

    if valid_source_count == 0 or max_total <= 0:
        raise ValueError(f"no valid switch models in {source_directory}")

    output.parent.mkdir(parents=True, exist_ok=True)
    descriptor, temporary_name = tempfile.mkstemp(
        prefix=f".{output.name}.",
        suffix=".tmp",
        dir=output.parent,
        text=True,
    )
    try:
        with os.fdopen(descriptor, "w", encoding="utf-8", newline="\n") as stream:
            stream.write(f"{decimal_text(max_total)}\n")
            for switch_time in sorted(counts):
                stream.write(f"{decimal_text(switch_time)} {counts[switch_time]}\n")
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(temporary_name, output)
        output.chmod(0o644)
    except BaseException:
        try:
            os.unlink(temporary_name)
        except FileNotFoundError:
            pass
        raise

    return valid_source_count, len(counts), max_total


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source_directory", type=Path)
    parser.add_argument("output", type=Path)
    arguments = parser.parse_args()
    source_count, bin_count, max_total = generate(
        arguments.source_directory,
        arguments.output,
    )
    print(
        f"generated {arguments.output}: sources={source_count}, "
        f"bins={bin_count}, total={decimal_text(max_total)}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
