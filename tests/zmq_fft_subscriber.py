#!/usr/bin/env python3
"""Subscribe to VI_AutoAcq batches and report per-channel FFT peaks."""

from __future__ import annotations

import argparse
import json
import sys

import numpy as np
import zmq

from zmq_stream_protocol import (
    DEFAULT_ENDPOINT,
    DEFAULT_TOPIC,
    decode_message,
)


def parse_arguments() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description=(
            "Receive VI_AutoAcq ZeroMQ batches and calculate one FFT per "
            "channel for every complete batch."
        )
    )
    parser.add_argument(
        "--endpoint",
        default=DEFAULT_ENDPOINT,
        help=f"publisher endpoint (default: {DEFAULT_ENDPOINT})",
    )
    parser.add_argument(
        "--topic",
        default=DEFAULT_TOPIC,
        help=f"subscription topic (default: {DEFAULT_TOPIC})",
    )
    parser.add_argument(
        "--include-partial",
        action="store_true",
        help="also run an FFT on the final partial batch",
    )
    return parser.parse_args()


def dominant_frequencies(
    frames: np.ndarray,
    sample_rate_hz: float,
) -> np.ndarray:
    if frames.shape[0] < 2:
        return np.full(frames.shape[1], np.nan)

    window = np.hanning(frames.shape[0])[:, np.newaxis]
    centered = frames - np.mean(frames, axis=0, keepdims=True)
    spectrum = np.abs(np.fft.rfft(centered * window, axis=0))
    frequencies = np.fft.rfftfreq(frames.shape[0], d=1.0 / sample_rate_hz)

    # Ignore the DC bin when reporting an oscillatory peak.
    if spectrum.shape[0] > 1:
        peak_bins = np.argmax(spectrum[1:, :], axis=0) + 1
    else:
        peak_bins = np.zeros(frames.shape[1], dtype=int)
    return frequencies[peak_bins]


def run(args: argparse.Namespace) -> int:
    context = zmq.Context()
    socket = context.socket(zmq.SUB)
    socket.setsockopt(zmq.LINGER, 0)
    topic = args.topic.encode("utf-8")
    socket.setsockopt(zmq.SUBSCRIBE, topic)
    socket.connect(args.endpoint)

    expected_sequences: dict[str, int] = {}
    print(f"Connected to {args.endpoint}; subscribed to {args.topic!r}")
    print("Start or arm VI_AutoAcq. Press Ctrl+C to exit.")

    try:
        while True:
            metadata, frames = decode_message(
                socket.recv_multipart(), topic
            )
            message_type = str(metadata["message_type"])
            session_id = str(metadata["session_id"])

            if message_type == "session_start":
                expected_sequences[session_id] = 0
                print(
                    f"\nSession {session_id} started: "
                    f"{metadata['channel_count']} channels at "
                    f"{metadata['sample_rate_hz']} Hz; "
                    f"log={metadata['output_file']}"
                )
                continue

            if message_type == "session_end":
                print(
                    f"Session {session_id} ended: "
                    f"reason={metadata['reason']}, "
                    f"frames_logged={metadata['frames_logged']}, "
                    f"published={metadata['batches_published']}, "
                    f"dropped={metadata['batches_dropped']}"
                )
                expected_sequences.pop(session_id, None)
                continue

            sequence = int(metadata["sequence"])
            expected = expected_sequences.get(session_id, sequence)
            if sequence != expected:
                print(
                    f"WARNING: session {session_id} expected batch "
                    f"{expected}, received {sequence}",
                    file=sys.stderr,
                )
            expected_sequences[session_id] = sequence + 1

            partial = bool(metadata["partial"])
            if partial and not args.include_partial:
                print(
                    f"Batch {sequence}: skipped partial "
                    f"{frames.shape[0]}-frame batch"
                )
                continue

            peaks = dominant_frequencies(
                frames, float(metadata["sample_rate_hz"])
            )
            start_channel = int(metadata["start_channel"])
            summary = ", ".join(
                f"ch{start_channel + index}={frequency:.3f} Hz"
                for index, frequency in enumerate(peaks)
            )
            print(
                f"Batch {sequence}, frames "
                f"{metadata['first_frame_index']}.."
                f"{int(metadata['first_frame_index']) + frames.shape[0] - 1}: "
                f"{summary}"
            )
    except KeyboardInterrupt:
        print("\nSubscriber stopped.")
        return 0
    finally:
        socket.close()
        context.term()


def main() -> int:
    args = parse_arguments()
    try:
        return run(args)
    except (KeyError, TypeError, ValueError, json.JSONDecodeError) as error:
        print(f"protocol error: {error}", file=sys.stderr)
        return 2
    except zmq.ZMQError as error:
        print(f"ZeroMQ error: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
