#!/usr/bin/env python3
"""Parse VI_AutoAcq binary data and optionally export it as CSV.

The C++ logger writes little-endian IEEE-754 doubles in frame-major order:

    frame 0: ch0, ch1, ... ch7
    frame 1: ch0, ch1, ... ch7

Timestamps are reconstructed from the configured sample rate. The binary file
does not currently contain hardware timestamps.
"""

from __future__ import annotations

import argparse
import csv
import struct
import sys
from pathlib import Path
from typing import BinaryIO, Iterator


SCRIPT_DIRECTORY = Path(__file__).resolve().parent
PROJECT_DIRECTORY = SCRIPT_DIRECTORY.parent
DEFAULT_INPUT = PROJECT_DIRECTORY / "cmake-build-debug" / "vi_data.bin"
DEFAULT_CHANNELS = 8
DEFAULT_SAMPLE_RATE = 10_000.0
CHUNK_FRAMES = 8192


def positive_int(value: str) -> int:
    parsed = int(value)
    if parsed <= 0:
        raise argparse.ArgumentTypeError("value must be greater than zero")
    return parsed


def positive_float(value: str) -> float:
    parsed = float(value)
    if parsed <= 0.0:
        raise argparse.ArgumentTypeError("value must be greater than zero")
    return parsed


def frame_chunks(
    source: BinaryIO,
    frame_struct: struct.Struct,
    frame_count: int,
) -> Iterator[tuple[float, ...]]:
    remaining = frame_count
    while remaining:
        frames_to_read = min(remaining, CHUNK_FRAMES)
        expected_bytes = frames_to_read * frame_struct.size
        data = source.read(expected_bytes)
        if len(data) != expected_bytes:
            raise ValueError(
                f"unexpected end of file: expected {expected_bytes} bytes, "
                f"received {len(data)}"
            )
        yield from frame_struct.iter_unpack(data)
        remaining -= frames_to_read


def parse_arguments() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description=(
            "Parse interleaved binary doubles produced by VI_AutoAcq and "
            "export timestamped channel data."
        )
    )
    parser.add_argument(
        "input",
        nargs="?",
        type=Path,
        default=DEFAULT_INPUT,
        help=f"binary input file (default: {DEFAULT_INPUT})",
    )
    parser.add_argument(
        "-o",
        "--output",
        type=Path,
        help=(
            "CSV output file "
            "(default: test/<input filename>.csv)"
        ),
    )
    parser.add_argument(
        "-c",
        "--channels",
        type=positive_int,
        default=DEFAULT_CHANNELS,
        help=f"number of interleaved channels (default: {DEFAULT_CHANNELS})",
    )
    parser.add_argument(
        "-r",
        "--sample-rate",
        type=positive_float,
        default=DEFAULT_SAMPLE_RATE,
        help=(
            "sample rate per channel in samples/second "
            f"(default: {DEFAULT_SAMPLE_RATE:g})"
        ),
    )
    parser.add_argument(
        "--start-channel",
        type=int,
        default=0,
        help="physical number assigned to the first channel (default: 0)",
    )
    parser.add_argument(
        "--limit",
        type=positive_int,
        help="parse only the first N frames",
    )
    parser.add_argument(
        "--summary-only",
        action="store_true",
        help="calculate statistics without creating a CSV file",
    )
    parser.add_argument(
        "--strict-frames",
        action="store_true",
        help=(
            "reject a file with a partial final channel frame instead of "
            "warning and ignoring that incomplete tail"
        ),
    )
    return parser.parse_args()


def run(args: argparse.Namespace) -> int:
    input_path = args.input.expanduser().resolve()
    if not input_path.is_file():
        raise FileNotFoundError(f"input file does not exist: {input_path}")

    byte_count = input_path.stat().st_size
    bytes_per_value = struct.calcsize("<d")
    if byte_count % bytes_per_value:
        raise ValueError(
            f"{input_path} contains {byte_count} bytes, which is not a whole "
            "number of 64-bit values"
        )

    raw_value_count = byte_count // bytes_per_value
    trailing_value_count = raw_value_count % args.channels
    if trailing_value_count:
        message = (
            f"{raw_value_count} values contain {trailing_value_count} "
            f"trailing values that do not complete an "
            f"{args.channels}-channel frame"
        )
        if args.strict_frames:
            raise ValueError(message)
        print(f"warning: {message}; ignoring the incomplete tail", file=sys.stderr)

    # Older logger versions could write the driver's partial final scan.
    # Never invent missing channels; parse only the complete synchronized
    # frames that precede it.
    value_count = raw_value_count - trailing_value_count

    available_frames = value_count // args.channels
    frames_to_parse = (
        min(args.limit, available_frames)
        if args.limit is not None
        else available_frames
    )
    frame_struct = struct.Struct(f"<{args.channels}d")

    output_path = None
    if not args.summary_only:
        output_path = (
            args.output.expanduser().resolve()
            if args.output is not None
            else SCRIPT_DIRECTORY / f"{input_path.stem}.csv"
        )
        output_path.parent.mkdir(parents=True, exist_ok=True)

    channel_numbers = [
        args.start_channel + offset for offset in range(args.channels)
    ]
    minimums = [float("inf")] * args.channels
    maximums = [float("-inf")] * args.channels
    sums = [0.0] * args.channels

    csv_file = None
    try:
        if output_path is not None:
            csv_file = output_path.open("w", newline="", encoding="utf-8")
            writer = csv.writer(csv_file)
            writer.writerow(
                ["frame", "time_s"]
                + [f"ch{channel}" for channel in channel_numbers]
            )
        else:
            writer = None

        with input_path.open("rb") as source:
            for frame_index, frame in enumerate(
                frame_chunks(source, frame_struct, frames_to_parse)
            ):
                for channel_index, value in enumerate(frame):
                    minimums[channel_index] = min(
                        minimums[channel_index], value
                    )
                    maximums[channel_index] = max(
                        maximums[channel_index], value
                    )
                    sums[channel_index] += value

                if writer is not None:
                    writer.writerow(
                        [frame_index, frame_index / args.sample_rate, *frame]
                    )
    finally:
        if csv_file is not None:
            csv_file.close()

    duration = (
        (frames_to_parse - 1) / args.sample_rate
        if frames_to_parse > 1
        else 0.0
    )
    print(f"Input:           {input_path}")
    print(f"File size:       {byte_count:,} bytes")
    print(f"Channels:        {args.channels}")
    print(f"Trailing values: {trailing_value_count:>13,} (ignored)")
    print(f"Available frames:{available_frames:>13,}")
    print(f"Parsed frames:   {frames_to_parse:>13,}")
    print(f"Sample rate:     {args.sample_rate:>13,g} S/s/channel")
    print(f"Duration:        {duration:>13.6f} s")
    if output_path is not None:
        print(f"CSV output:      {output_path}")

    if frames_to_parse:
        print("\nChannel statistics:")
        print("channel              min              max             mean")
        for index, channel in enumerate(channel_numbers):
            mean = sums[index] / frames_to_parse
            print(
                f"ch{channel:<7}"
                f"{minimums[index]:>16.9g}"
                f"{maximums[index]:>17.9g}"
                f"{mean:>17.9g}"
            )
    else:
        print("\nNo frames were present in the input file.")

    return 0


def main() -> int:
    args = parse_arguments()
    try:
        return run(args)
    except (OSError, ValueError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
