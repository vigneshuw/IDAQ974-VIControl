"""Unit tests for the live ZeroMQ FFT viewer's testable components."""

from __future__ import annotations

import json
import unittest
from pathlib import Path

import matplotlib
import numpy as np

matplotlib.use("Agg")
import matplotlib.pyplot as plt

from zmq_fft_plotter import (
    FftPlotterApplication,
    RollingSampleBuffer,
    StreamSession,
    calculate_spectrum,
    parse_arguments,
)
from vi_dashboard import (
    MetricHistory,
    SpectrogramHistory,
    calculate_effective_resistance,
    calculate_psd,
    calibrate_frames,
    format_resistance,
    load_monitor_config,
    uniform_sample_indices,
    validate_stream_layout,
)
from zmq_stream_protocol import DEFAULT_TOPIC, decode_message


CONFIG_PATH = Path(__file__).with_name("vi_monitor_config.json")


def data_metadata(
    *,
    session_id: str = "session-a",
    sequence: int = 0,
    frame_count: int = 2,
    channel_count: int = 2,
    start_channel: int = 0,
    sample_rate_hz: float = 1000.0,
) -> dict[str, object]:
    """Build the required protocol fields for a synthetic data message."""
    return {
        "schema": "vi_daq.samples",
        "version": 1,
        "message_type": "data",
        "session_id": session_id,
        "sequence": sequence,
        "first_frame_index": sequence * frame_count,
        "frame_count": frame_count,
        "channel_count": channel_count,
        "start_channel": start_channel,
        "sample_rate_hz": sample_rate_hz,
        "partial": False,
    }


class ProtocolDecoderTests(unittest.TestCase):
    def test_decodes_interleaved_little_endian_samples(self) -> None:
        metadata = data_metadata()
        samples = np.array(
            [[1.0, 2.0], [3.0, 4.0]],
            dtype="<f8",
        )
        decoded_metadata, decoded_samples = decode_message(
            [
                DEFAULT_TOPIC.encode(),
                json.dumps(metadata).encode(),
                samples.tobytes(),
            ],
            DEFAULT_TOPIC.encode(),
        )

        self.assertEqual(decoded_metadata["session_id"], "session-a")
        np.testing.assert_array_equal(decoded_samples, samples)

    def test_rejects_incorrect_payload_size(self) -> None:
        metadata = data_metadata()
        with self.assertRaisesRegex(ValueError, "payload has"):
            decode_message(
                [
                    DEFAULT_TOPIC.encode(),
                    json.dumps(metadata).encode(),
                    b"\x00" * 8,
                ],
                DEFAULT_TOPIC.encode(),
            )

    def test_rejects_unsupported_schema_version(self) -> None:
        metadata = data_metadata()
        metadata["version"] = 2
        with self.assertRaisesRegex(ValueError, "unsupported schema version"):
            decode_message(
                [
                    DEFAULT_TOPIC.encode(),
                    json.dumps(metadata).encode(),
                    b"",
                ],
                DEFAULT_TOPIC.encode(),
            )


class SpectrumTests(unittest.TestCase):
    def test_reports_bin_centered_frequency_and_peak_amplitude(self) -> None:
        sample_rate_hz = 1000.0
        frame_count = 1000
        expected_frequency_hz = 125.0
        expected_amplitude = 2.5
        time_s = np.arange(frame_count) / sample_rate_hz
        samples = expected_amplitude * np.sin(
            2.0 * np.pi * expected_frequency_hz * time_s
        )

        spectrum = calculate_spectrum(samples, sample_rate_hz)
        peak_index = int(np.argmax(spectrum.peak_amplitudes[1:])) + 1

        self.assertAlmostEqual(
            spectrum.frequencies_hz[peak_index],
            expected_frequency_hz,
        )
        self.assertAlmostEqual(
            spectrum.peak_amplitudes[peak_index],
            expected_amplitude,
            delta=0.01,
        )

    def test_distinguishes_channel_frequencies(self) -> None:
        sample_rate_hz = 1000.0
        time_s = np.arange(1000) / sample_rate_hz
        channel_frequencies = (40.0, 175.0)

        for frequency_hz in channel_frequencies:
            with self.subTest(frequency_hz=frequency_hz):
                spectrum = calculate_spectrum(
                    np.sin(2.0 * np.pi * frequency_hz * time_s),
                    sample_rate_hz,
                )
                peak_index = (
                    int(np.argmax(spectrum.peak_amplitudes[1:])) + 1
                )
                self.assertAlmostEqual(
                    spectrum.frequencies_hz[peak_index],
                    frequency_hz,
                )

    def test_psd_detects_a_known_frequency(self) -> None:
        sample_rate_hz = 1000.0
        time_s = np.arange(1000) / sample_rate_hz
        samples = np.sin(2.0 * np.pi * 80.0 * time_s)

        spectrum = calculate_psd(samples, sample_rate_hz)
        peak_index = int(np.argmax(spectrum.density[1:])) + 1

        self.assertAlmostEqual(spectrum.frequencies_hz[peak_index], 80.0)


class ConfigurationAndCalibrationTests(unittest.TestCase):
    def setUp(self) -> None:
        self.config = load_monitor_config(CONFIG_PATH)

    def test_default_configuration_maps_all_eight_channels_once(self) -> None:
        validate_stream_layout(self.config, start_channel=0, channel_count=8)
        pairs = [
            (item.voltage_channel, item.current_channel)
            for item in self.config.electrodes
        ]
        self.assertEqual(pairs, [(0, 4), (1, 5), (2, 6), (3, 7)])

    def test_sensor_full_scale_conversions(self) -> None:
        raw = np.array(
            [[10.0, 10.0, 10.0, 10.0, 4.0, 4.0, 4.0, 4.0]]
        )
        voltage, current = calibrate_frames(raw, self.config)

        np.testing.assert_array_equal(voltage, np.full((1, 4), 80.0))
        np.testing.assert_array_equal(current, np.full((1, 4), 300.0))

    def test_calibration_does_not_clip_overrange_samples(self) -> None:
        raw = np.array(
            [[11.0, 0.0, 0.0, 0.0, 4.5, 0.0, 0.0, 0.0]]
        )
        voltage, current = calibrate_frames(raw, self.config)

        self.assertEqual(voltage[0, 0], 88.0)
        self.assertEqual(current[0, 0], 337.5)


class RollingBufferTests(unittest.TestCase):
    def test_retains_only_the_latest_window(self) -> None:
        buffer = RollingSampleBuffer(history_seconds=1.0)
        buffer.configure(sample_rate_hz=10.0, channel_count=1)
        buffer.append(np.arange(6, dtype=float).reshape(-1, 1))
        buffer.append(np.arange(6, 12, dtype=float).reshape(-1, 1))

        self.assertEqual(buffer.frame_count, 10)
        np.testing.assert_array_equal(
            buffer.channel_samples(0),
            np.arange(2, 12, dtype=float),
        )


class StreamSessionTests(unittest.TestCase):
    def test_sequence_gap_resets_the_fft_window(self) -> None:
        session = StreamSession(history_seconds=1.0)
        frames = np.ones((2, 2))
        session.ingest(data_metadata(sequence=0), frames)
        session.ingest(data_metadata(sequence=1), frames * 2.0)

        update = session.ingest(data_metadata(sequence=3), frames * 3.0)

        self.assertTrue(update.sequence_gap)
        self.assertEqual(session.sequence_gaps, 1)
        self.assertEqual(session.buffer.frame_count, 2)
        np.testing.assert_array_equal(
            session.buffer.channel_samples(0),
            np.full(2, 3.0),
        )

    def test_new_session_resets_previous_samples(self) -> None:
        session = StreamSession(history_seconds=1.0)
        session.ingest(
            data_metadata(session_id="session-a"),
            np.ones((2, 2)),
        )

        update = session.ingest(
            data_metadata(session_id="session-b"),
            np.full((2, 2), 7.0),
        )

        self.assertTrue(update.session_changed)
        self.assertTrue(update.late_join)
        self.assertEqual(session.buffer.frame_count, 2)
        np.testing.assert_array_equal(
            session.buffer.channel_samples(1),
            np.full(2, 7.0),
        )

    def test_start_announcement_prevents_late_join_status(self) -> None:
        session = StreamSession(history_seconds=1.0)
        metadata = data_metadata()
        metadata["message_type"] = "session_start"
        session.announce(metadata)

        update = session.ingest(data_metadata(), np.ones((2, 2)))

        self.assertFalse(update.late_join)


class SpectrogramAndMetricTests(unittest.TestCase):
    def test_spectrogram_detects_known_electrode_frequency(self) -> None:
        sample_rate_hz = 1024.0
        time_s = np.arange(1024) / sample_rate_hz
        frames = np.zeros((1024, 4))
        frames[:, 2] = np.sin(2.0 * np.pi * 128.0 * time_s)
        history = SpectrogramHistory(
            sample_rate_hz=sample_rate_hz,
            electrode_count=4,
            nfft=256,
            hop=128,
            history_seconds=2.0,
        )

        history.append(frames, first_frame_index=0)
        frequencies, _times, matrix = history.electrode_matrix(2)
        mean_power = np.mean(matrix, axis=1)
        peak_index = int(np.argmax(mean_power[1:])) + 1

        self.assertAlmostEqual(frequencies[peak_index], 128.0)

    def test_metric_history_is_time_bounded(self) -> None:
        history = MetricHistory(history_seconds=1.0)
        for time_s in (0.0, 0.5, 1.0, 1.5):
            history.append(time_s, np.full((10, 4), time_s))

        relative_time, means, _rms, _peak_to_peak = (
            history.electrode_series(0)
        )

        np.testing.assert_array_equal(relative_time, [-1.0, -0.5, 0.0])
        np.testing.assert_array_equal(means, [0.5, 1.0, 1.5])


class EffectiveResistanceTests(unittest.TestCase):
    def setUp(self) -> None:
        self.config = load_monitor_config(CONFIG_PATH)
        self.electrode = self.config.electrodes[0]

    def calculate(
        self,
        voltage: np.ndarray,
        current: np.ndarray,
        sample_rate_hz: float = 1000.0,
    ):
        return calculate_effective_resistance(
            voltage,
            current,
            sample_rate_hz,
            self.electrode,
            self.config.minimum_current_a,
            self.config.minimum_resistance_samples,
        )

    def test_reports_median_in_milliohms(self) -> None:
        result = self.calculate(
            np.full(1000, 50.0),
            np.full(1000, 200.0),
        )

        self.assertEqual(result.valid_samples, 1000)
        self.assertAlmostEqual(result.median_milliohms, 250.0)
        self.assertEqual(
            format_resistance(result),
            "Median V/I (1.0 s): 250.0 m\u03a9",
        )

    def test_rejects_current_below_five_amperes(self) -> None:
        result = self.calculate(
            np.full(1000, 50.0),
            np.full(1000, 4.99),
        )

        self.assertIsNone(result.median_milliohms)
        self.assertEqual(result.valid_samples, 0)

    def test_rejects_nonfinite_and_out_of_range_samples(self) -> None:
        voltage = np.full(200, 40.0)
        current = np.full(200, 100.0)
        voltage[:100] = 81.0
        current[100] = np.nan

        result = self.calculate(voltage, current)

        self.assertTrue(result.out_of_range)
        self.assertIsNone(result.median_milliohms)
        self.assertEqual(result.valid_samples, 99)

    def test_labels_partial_duration(self) -> None:
        result = self.calculate(
            np.full(400, 40.0),
            np.full(400, 100.0),
        )

        self.assertEqual(
            format_resistance(result),
            "Median V/I (0.4 s): 400.0 m\u03a9",
        )


class PortraitSamplingTests(unittest.TestCase):
    def test_reduction_is_bounded_and_keeps_newest_point(self) -> None:
        indices = uniform_sample_indices(10_000, 2_000)

        self.assertEqual(indices.size, 2_000)
        self.assertEqual(indices[0], 0)
        self.assertEqual(indices[-1], 9_999)


class DashboardSmokeTests(unittest.TestCase):
    def test_constructs_four_portrait_axes_with_agg_backend(self) -> None:
        args = parse_arguments(
            [
                "--config",
                str(CONFIG_PATH),
                "--endpoint",
                "tcp://127.0.0.1:5599",
            ]
        )
        application = FftPlotterApplication(
            args,
            load_monitor_config(CONFIG_PATH),
        )
        try:
            self.assertEqual(len(application.portrait_axes), 4)
            self.assertEqual(len(application.resistance_texts), 4)
            application.figure.canvas.draw()
        finally:
            application.shutdown()
            plt.close(application.figure)


if __name__ == "__main__":
    unittest.main()
