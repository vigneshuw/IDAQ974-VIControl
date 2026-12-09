"""Shared decoder for the VI_AutoAcq ZeroMQ sample protocol."""

from __future__ import annotations

import json
from collections.abc import Sequence

import numpy as np


DEFAULT_ENDPOINT = "tcp://127.0.0.1:5555"
DEFAULT_TOPIC = "vi_daq.samples.v1"
SCHEMA_NAME = "vi_daq.samples"
SCHEMA_VERSION = 1


def decode_message(
    parts: Sequence[bytes],
    expected_topic: bytes,
) -> tuple[dict[str, object], np.ndarray]:
    """Validate and decode one three-frame publisher message.

    Args:
        parts: Topic, JSON metadata, and binary payload frames.
        expected_topic: Exact UTF-8 topic bytes used by the subscription.

    Returns:
        The decoded metadata and a frame-by-channel float64 sample array.
        Control messages return an empty two-dimensional sample array.

    Raises:
        ValueError: The message does not match protocol version 1.
        KeyError: Required data-message metadata is missing.
    """
    if len(parts) != 3:
        raise ValueError(f"expected 3 message frames, received {len(parts)}")
    if parts[0] != expected_topic:
        raise ValueError(f"unexpected topic: {parts[0]!r}")

    metadata = json.loads(parts[1].decode("utf-8"))
    if metadata.get("schema") != SCHEMA_NAME:
        raise ValueError(f"unexpected schema: {metadata.get('schema')!r}")
    if metadata.get("version") != SCHEMA_VERSION:
        raise ValueError(
            f"unsupported schema version: {metadata.get('version')!r}"
        )

    message_type = metadata.get("message_type")
    if message_type != "data":
        if parts[2]:
            raise ValueError(f"{message_type} control message has a payload")
        return metadata, np.empty((0, 0), dtype="<f8")

    channel_count = int(metadata["channel_count"])
    frame_count = int(metadata["frame_count"])
    if channel_count <= 0:
        raise ValueError("channel_count must be positive")
    if frame_count < 0:
        raise ValueError("frame_count must not be negative")

    expected_bytes = frame_count * channel_count * np.dtype("<f8").itemsize
    if len(parts[2]) != expected_bytes:
        raise ValueError(
            f"payload has {len(parts[2])} bytes; expected {expected_bytes}"
        )

    samples = np.frombuffer(parts[2], dtype="<f8")
    return metadata, samples.reshape(frame_count, channel_count)
