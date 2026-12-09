#!/usr/bin/env python3
"""Display the live VI_AutoAcq voltage, spectrum, and V-I dashboard."""

from __future__ import annotations

import argparse
import sys
from collections.abc import Sequence
from pathlib import Path

import matplotlib.pyplot as plt
import numpy as np
import zmq
from matplotlib.cm import ScalarMappable
from matplotlib.colors import Normalize
from matplotlib.widgets import RadioButtons

from vi_dashboard import (
    MetricHistory,
    MonitorConfig,
    RollingSampleBuffer,
    SpectrogramHistory,
    Spectrum,
    StreamSession,
    calculate_effective_resistance,
    calculate_psd,
    calculate_spectrum,
    calibrate_frames,
    format_resistance,
    load_monitor_config,
    uniform_sample_indices,
    validate_stream_layout,
)
from zmq_stream_protocol import (
    DEFAULT_ENDPOINT,
    DEFAULT_TOPIC,
    decode_message,
)


DEFAULT_CONFIG_PATH = Path(__file__).with_name("vi_monitor_config.json")


def positive_float(value: str) -> float:
    """Parse a strictly positive floating-point command-line value."""
    parsed = float(value)
    if parsed <= 0.0:
        raise argparse.ArgumentTypeError("value must be greater than zero")
    return parsed


def positive_int(value: str) -> int:
    """Parse a strictly positive integer command-line value."""
    parsed = int(value)
    if parsed <= 0:
        raise argparse.ArgumentTypeError("value must be greater than zero")
    return parsed


def parse_arguments(
    argv: Sequence[str] | None = None,
) -> argparse.Namespace:
    """Parse and validate dashboard command-line options."""
    parser = argparse.ArgumentParser(
        description=(
            "Display live voltage diagnostics and four synchronized V-I "
            "portraits from VI_AutoAcq."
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
        "--config",
        default=str(DEFAULT_CONFIG_PATH),
        help=f"monitor JSON configuration (default: {DEFAULT_CONFIG_PATH})",
    )
    parser.add_argument(
        "--window-seconds",
        type=positive_float,
        default=None,
        help="override the configured rolling PSD window",
    )
    parser.add_argument(
        "--update-ms",
        type=positive_int,
        default=100,
        help="GUI and socket polling interval in milliseconds (default: 100)",
    )
    parser.add_argument(
        "--max-frequency-hz",
        type=positive_float,
        default=None,
        help="initial PSD/spectrogram frequency limit",
    )
    parser.add_argument(
        "--initial-electrode",
        type=int,
        choices=(1, 2, 3, 4),
        default=None,
        help="electrode selected for the four upper plots (default: 1)",
    )
    parser.add_argument(
        "--initial-channel",
        type=int,
        default=None,
        help="compatible alias using voltage channel CH0 through CH3",
    )
    return parser.parse_args(argv)


def resolve_initial_electrode(args: argparse.Namespace) -> int:
    """Resolve electrode/channel aliases and reject conflicting selections."""
    from_electrode = args.initial_electrode
    from_channel = None
    if args.initial_channel is not None:
        if args.initial_channel not in range(4):
            raise ValueError("--initial-channel must be CH0 through CH3")
        from_channel = args.initial_channel + 1
    if (
        from_electrode is not None
        and from_channel is not None
        and from_electrode != from_channel
    ):
        raise ValueError(
            "--initial-electrode and --initial-channel select different electrodes"
        )
    return from_electrode or from_channel or 1


def _tail_rows(
    values: np.ndarray,
    seconds: float,
    sample_rate_hz: float,
) -> np.ndarray:
    count = max(1, int(round(seconds * sample_rate_hz)))
    return values[-count:, :]


def _expanded_limits(
    expected_min: float,
    expected_max: float,
    values: np.ndarray,
) -> tuple[float, float]:
    """Include finite overrange samples and add five percent headroom."""
    finite = np.asarray(values)[np.isfinite(values)]
    lower = min(expected_min, float(np.min(finite))) if finite.size else expected_min
    upper = max(expected_max, float(np.max(finite))) if finite.size else expected_max
    span = max(upper - lower, 1.0)
    return lower - 0.05 * span, upper + 0.05 * span


class FftPlotterApplication:
    """Own the subscriber, bounded analysis state, and eight-panel GUI."""

    def __init__(
        self,
        args: argparse.Namespace,
        config: MonitorConfig,
    ) -> None:
        self.args = args
        self.config = config
        self.electrodes = tuple(
            sorted(config.electrodes, key=lambda item: item.number)
        )
        self.selected_electrode = resolve_initial_electrode(args) - 1
        self.psd_window_seconds = (
            args.window_seconds
            if args.window_seconds is not None
            else config.plots.psd_window_seconds
        )
        self.frequency_max_hz = (
            args.max_frequency_hz
            if args.max_frequency_hz is not None
            else config.plots.default_frequency_hz
        )
        history_seconds = config.plots.raw_history_seconds(
            self.psd_window_seconds
        )
        self.session = StreamSession(history_seconds)
        self.metrics = MetricHistory(config.plots.metrics_history_seconds)
        self.spectrogram: SpectrogramHistory | None = None
        self._psd_peak_holds: dict[int, tuple[np.ndarray, np.ndarray]] = {}
        self.last_error: str | None = None
        self._closed = False

        self.topic = args.topic.encode("utf-8")
        self.context = zmq.Context()
        self.socket = self.context.socket(zmq.SUB)
        try:
            self.socket.setsockopt(zmq.LINGER, 0)
            self.socket.setsockopt(zmq.SUBSCRIBE, self.topic)
            self.socket.connect(args.endpoint)
        except Exception:
            self.socket.close()
            self.context.term()
            raise

        self._create_figure()
        self._set_status(
            f"Waiting for samples from {args.endpoint} on {args.topic!r}"
        )
        self.timer = self.figure.canvas.new_timer(interval=args.update_ms)
        self.timer.add_callback(self._poll_socket)
        self.figure.canvas.mpl_connect("close_event", self._on_close)

    def _create_figure(self) -> None:
        """Create fixed axes and mutable artists once at application startup."""
        self.figure = plt.figure(figsize=(18, 11))
        self.figure.suptitle("Arc Voltage and V-I Engineering Dashboard")
        grid = self.figure.add_gridspec(
            3,
            4,
            left=0.13,
            right=0.96,
            top=0.93,
            bottom=0.13,
            hspace=0.48,
            wspace=0.38,
            height_ratios=(1.0, 1.0, 1.08),
        )
        self.waveform_axes = self.figure.add_subplot(grid[0, 0:2])
        self.psd_axes = self.figure.add_subplot(grid[0, 2:4])
        self.spectrogram_axes = self.figure.add_subplot(grid[1, 0:2])
        self.metrics_axes = self.figure.add_subplot(grid[1, 2:4])
        self.portrait_axes = [
            self.figure.add_subplot(grid[2, index]) for index in range(4)
        ]

        (self.waveform_line,) = self.waveform_axes.plot([], [], linewidth=1.0)
        self.waveform_mean = self.waveform_axes.axhline(
            0.0,
            color="tab:orange",
            linestyle="--",
            linewidth=1.0,
        )
        self.waveform_axes.set_xlabel("Time relative to newest sample (s)")
        self.waveform_axes.set_ylabel("Arc voltage (V)")
        self.waveform_axes.grid(True, alpha=0.3)

        (self.psd_line,) = self.psd_axes.plot(
            [],
            [],
            label="Current PSD",
            linewidth=1.1,
        )
        (self.psd_peak_line,) = self.psd_axes.plot(
            [],
            [],
            label="Peak hold",
            linewidth=0.9,
            alpha=0.75,
        )
        self.psd_axes.set_xlabel("Frequency (Hz)")
        self.psd_axes.set_ylabel("PSD (dB/V^2/Hz)")
        self.psd_axes.grid(True, alpha=0.3)
        self.psd_axes.legend(loc="best", fontsize=8)

        self.spectrogram_image = self.spectrogram_axes.imshow(
            np.full((2, 2), np.nan),
            origin="lower",
            aspect="auto",
            interpolation="nearest",
            extent=(-self.config.plots.spectrogram_history_seconds, 0, 0, 1),
            cmap="magma",
        )
        self.spectrogram_axes.set_xlabel("Time relative to newest column (s)")
        self.spectrogram_axes.set_ylabel("Frequency (Hz)")
        self.spectrogram_colorbar = self.figure.colorbar(
            self.spectrogram_image,
            ax=self.spectrogram_axes,
            pad=0.015,
        )
        self.spectrogram_colorbar.set_label("PSD (dB/V^2/Hz)")

        (self.metric_mean_line,) = self.metrics_axes.plot(
            [],
            [],
            label="Mean",
        )
        (self.metric_rms_line,) = self.metrics_axes.plot(
            [],
            [],
            label="AC RMS",
        )
        (self.metric_ptp_line,) = self.metrics_axes.plot(
            [],
            [],
            label="Peak-to-peak",
        )
        self.metrics_axes.set_xlabel("Time relative to newest metric (s)")
        self.metrics_axes.set_ylabel("Voltage metric (V)")
        self.metrics_axes.grid(True, alpha=0.3)
        self.metrics_axes.legend(loc="best", fontsize=8)

        self.portrait_scatters = []
        self.portrait_latest = []
        self.resistance_texts = []
        portrait_norm = Normalize(
            -self.config.plots.portrait_seconds,
            0.0,
        )
        for index, (axes, electrode) in enumerate(
            zip(self.portrait_axes, self.electrodes)
        ):
            scatter = axes.scatter(
                [],
                [],
                c=[],
                s=5,
                cmap="viridis",
                norm=portrait_norm,
            )
            (latest,) = axes.plot([], [], "kx", markersize=7, markeredgewidth=2)
            resistance = axes.text(
                0.5,
                -0.28,
                "Median V/I: N/A (waiting for data)",
                transform=axes.transAxes,
                ha="center",
                va="top",
                fontsize=8,
            )
            axes.set_title(electrode.name)
            axes.set_xlabel("Arc current (A)")
            if index == 0:
                axes.set_ylabel("Arc voltage (V)")
            axes.grid(True, alpha=0.25)
            voltage_bounds = electrode.voltage.engineering_bounds
            current_bounds = electrode.current.engineering_bounds
            axes.set_xlim(*_expanded_limits(*current_bounds, np.empty(0)))
            axes.set_ylim(*_expanded_limits(*voltage_bounds, np.empty(0)))
            self.portrait_scatters.append(scatter)
            self.portrait_latest.append(latest)
            self.resistance_texts.append(resistance)

        portrait_mappable = ScalarMappable(norm=portrait_norm, cmap="viridis")
        portrait_mappable.set_array([])
        portrait_colorbar = self.figure.colorbar(
            portrait_mappable,
            ax=self.portrait_axes,
            pad=0.01,
            fraction=0.02,
        )
        portrait_colorbar.set_label("Sample age (s)")

        self.electrode_radio_axes = self.figure.add_axes((0.012, 0.72, 0.09, 0.17))
        self.electrode_radio_axes.set_title("Upper plots")
        self.electrode_radio = RadioButtons(
            self.electrode_radio_axes,
            [f"E{item.number}" for item in self.electrodes],
            active=self.selected_electrode,
        )
        self.electrode_radio.on_clicked(self._on_electrode_selected)

        frequencies = sorted(
            set(
                self.config.plots.frequency_presets_hz
                + (float(self.frequency_max_hz),)
            )
        )
        self.frequency_options = tuple(frequencies)
        frequency_labels = [f"{value:g} Hz" for value in frequencies]
        frequency_active = frequencies.index(float(self.frequency_max_hz))
        self.frequency_radio_axes = self.figure.add_axes((0.012, 0.43, 0.09, 0.2))
        self.frequency_radio_axes.set_title("Frequency")
        self.frequency_radio = RadioButtons(
            self.frequency_radio_axes,
            frequency_labels,
            active=frequency_active,
        )
        self.frequency_radio.on_clicked(self._on_frequency_selected)

        self.status_text = self.figure.text(0.13, 0.035, "", fontsize=9)
        self.error_text = self.figure.text(
            0.13,
            0.012,
            "",
            fontsize=9,
            color="firebrick",
        )

    def _set_status(self, message: str) -> None:
        self.status_text.set_text(message)

    def _set_error(self, message: str) -> None:
        self.last_error = message
        self.error_text.set_text(f"Last error: {message}")

    def _on_electrode_selected(self, label: str) -> None:
        self.selected_electrode = int(label.removeprefix("E")) - 1
        self._refresh_all_plots()
        self.figure.canvas.draw_idle()

    def _on_frequency_selected(self, label: str) -> None:
        self.frequency_max_hz = float(label.split()[0])
        self._refresh_all_plots()
        self.figure.canvas.draw_idle()

    def _ensure_analysis_state(self) -> None:
        """Create per-layout processors after the sample rate becomes known."""
        validate_stream_layout(
            self.config,
            self.session.start_channel,
            self.session.channel_count,
        )
        if (
            self.config.plots.spectrogram_nfft
            > self.session.buffer.capacity_frames
        ):
            raise ValueError(
                "spectrogram_nfft exceeds the retained raw-sample history"
            )
        self.spectrogram = SpectrogramHistory(
            sample_rate_hz=self.session.sample_rate_hz,
            electrode_count=4,
            nfft=self.config.plots.spectrogram_nfft,
            hop=self.config.plots.spectrogram_hop,
            history_seconds=self.config.plots.spectrogram_history_seconds,
        )
        self.metrics.clear()
        self._psd_peak_holds.clear()

    def _reset_analysis_state(self) -> None:
        if self.session.sample_rate_hz > 0.0:
            self._ensure_analysis_state()
        else:
            self.spectrogram = None
            self.metrics.clear()
            self._psd_peak_holds.clear()

    def _handle_message(
        self,
        metadata: dict[str, object],
        frames: np.ndarray,
    ) -> bool:
        message_type = str(metadata["message_type"])
        if message_type == "session_start":
            validate_stream_layout(
                self.config,
                int(metadata["start_channel"]),
                int(metadata["channel_count"]),
            )
            update = self.session.announce(metadata)
            if update.session_changed or update.layout_changed:
                self._reset_analysis_state()
            self._set_status(
                f"Session {self.session.session_id} announced; "
                "waiting for sample data"
            )
            return True

        if message_type == "session_end":
            session_id = str(metadata["session_id"])
            if session_id == self.session.session_id:
                self._set_status(
                    f"Session {session_id} ended: "
                    f"{metadata.get('reason', 'unknown')}; "
                    f"gaps {self.session.sequence_gaps}"
                )
            return False
        if message_type != "data":
            raise ValueError(f"unsupported message_type: {message_type!r}")

        validate_stream_layout(
            self.config,
            int(metadata["start_channel"]),
            int(metadata["channel_count"]),
        )
        update = self.session.ingest(metadata, frames)
        if (
            update.session_changed
            or update.layout_changed
            or update.sequence_gap
            or self.spectrogram is None
        ):
            self._reset_analysis_state()

        voltage_batch, _ = calibrate_frames(
            frames,
            self.config,
            self.session.start_channel,
        )
        if self.spectrogram is not None:
            self.spectrogram.append(
                voltage_batch,
                int(metadata["first_frame_index"]),
            )

        raw_metric_window = self.session.buffer.frames(
            self.config.plots.metrics_window_seconds
        )
        voltage_metric_window, _ = calibrate_frames(
            raw_metric_window,
            self.config,
            self.session.start_channel,
        )
        end_time_s = (
            int(metadata["first_frame_index"]) + frames.shape[0]
        ) / self.session.sample_rate_hz
        self.metrics.append(end_time_s, voltage_metric_window)

        notes: list[str] = []
        if update.late_join:
            notes.append(f"late join at batch {metadata['sequence']}")
        if update.sequence_gap:
            notes.append("sequence gap: all analysis histories reset")
        if bool(metadata.get("partial", False)):
            notes.append("partial final batch")
        message = (
            f"Session {self.session.session_id}; batch {metadata['sequence']}; "
            f"raw buffer {self.session.buffer.frame_count} frames; "
            f"gaps {self.session.sequence_gaps}"
        )
        if notes:
            message += "; " + "; ".join(notes)
        self._set_status(message)
        return True

    def _poll_socket(self) -> None:
        """Drain ready publications without blocking the Matplotlib event loop."""
        redraw = False
        while not self._closed:
            try:
                parts = self.socket.recv_multipart(flags=zmq.NOBLOCK)
            except zmq.Again:
                break
            except zmq.ZMQError as error:
                self._set_error(f"ZeroMQ receive failed: {error}")
                break
            try:
                metadata, frames = decode_message(parts, self.topic)
                redraw |= self._handle_message(metadata, frames)
            except (KeyError, TypeError, ValueError) as error:
                # A malformed or incompatible message must not freeze the GUI.
                self._set_error(f"protocol/configuration error: {error}")

        if redraw:
            self._refresh_all_plots()
        self.figure.canvas.draw_idle()

    def _calibrated_history(self) -> tuple[np.ndarray, np.ndarray]:
        raw = self.session.buffer.frames()
        if raw.shape[0] == 0:
            return np.empty((0, 4)), np.empty((0, 4))
        return calibrate_frames(
            raw,
            self.config,
            self.session.start_channel,
        )

    def _refresh_all_plots(self) -> None:
        voltage, current = self._calibrated_history()
        self._refresh_waveform(voltage)
        self._refresh_psd(voltage)
        self._refresh_spectrogram()
        self._refresh_metrics()
        self._refresh_portraits(voltage, current)

    def _refresh_waveform(self, voltage: np.ndarray) -> None:
        electrode = self.electrodes[self.selected_electrode]
        if voltage.shape[0] == 0:
            self.waveform_line.set_data([], [])
            self.waveform_mean.set_ydata([np.nan, np.nan])
            self.waveform_axes.set_title(f"{electrode.name} voltage - waiting")
            return
        values = _tail_rows(
            voltage,
            self.config.plots.waveform_seconds,
            self.session.sample_rate_hz,
        )[:, self.selected_electrode]
        time_s = (
            np.arange(values.size, dtype=np.float64) - (values.size - 1)
        ) / self.session.sample_rate_hz
        mean = float(np.mean(values))
        self.waveform_line.set_data(time_s, values)
        self.waveform_mean.set_ydata([mean, mean])
        self.waveform_axes.set_xlim(
            -self.config.plots.waveform_seconds,
            0.0,
        )
        self.waveform_axes.set_ylim(
            *_expanded_limits(*electrode.voltage.engineering_bounds, values)
        )
        self.waveform_axes.set_title(
            f"{electrode.name} voltage - latest {values[-1]:.2f} V, "
            f"mean {mean:.2f} V"
        )

    def _refresh_psd(self, voltage: np.ndarray) -> None:
        electrode = self.electrodes[self.selected_electrode]
        if voltage.shape[0] == 0:
            self.psd_line.set_data([], [])
            self.psd_peak_line.set_data([], [])
            self.psd_axes.set_title(f"{electrode.name} PSD - waiting")
            return
        values = _tail_rows(
            voltage,
            self.psd_window_seconds,
            self.session.sample_rate_hz,
        )[:, self.selected_electrode]
        spectrum = calculate_psd(values, self.session.sample_rate_hz)
        if spectrum.frequencies_hz.size == 0:
            return

        display_max = min(
            self.frequency_max_hz,
            self.session.sample_rate_hz / 2.0,
        )
        visible = spectrum.frequencies_hz <= display_max
        frequencies = spectrum.frequencies_hz[visible]
        density_db = spectrum.density_db[visible]
        self.psd_line.set_data(frequencies, density_db)

        previous = self._psd_peak_holds.get(self.selected_electrode)
        if (
            previous is None
            or previous[0].shape != frequencies.shape
            or not np.array_equal(previous[0], frequencies)
        ):
            peak_hold = density_db.copy()
        else:
            peak_hold = np.maximum(previous[1], density_db)
        self._psd_peak_holds[self.selected_electrode] = (
            frequencies.copy(),
            peak_hold,
        )
        self.psd_peak_line.set_data(frequencies, peak_hold)
        self.psd_axes.set_xlim(0.0, display_max)

        combined = np.concatenate((density_db, peak_hold))
        finite = combined[np.isfinite(combined)]
        if finite.size:
            lower = float(np.percentile(finite, 2))
            upper = float(np.percentile(finite, 99))
            if upper <= lower:
                upper = lower + 1.0
            self.psd_axes.set_ylim(lower - 3.0, upper + 3.0)

        non_dc = frequencies > 0.0
        if np.any(non_dc):
            indices = np.flatnonzero(non_dc)
            peak_index = indices[int(np.argmax(density_db[non_dc]))]
            peak = f"{frequencies[peak_index]:.2f} Hz"
        else:
            peak = "N/A"
        duration = values.size / self.session.sample_rate_hz
        self.psd_axes.set_title(
            f"{electrode.name} voltage PSD - peak {peak} - "
            f"{duration:.2f} s"
        )

    def _refresh_spectrogram(self) -> None:
        electrode = self.electrodes[self.selected_electrode]
        display_max = min(
            self.frequency_max_hz,
            self.session.sample_rate_hz / 2.0
            if self.session.sample_rate_hz > 0.0
            else self.frequency_max_hz,
        )
        if self.spectrogram is None:
            self.spectrogram_axes.set_title(
                f"{electrode.name} spectrogram - waiting"
            )
            return
        frequencies, times, matrix = self.spectrogram.electrode_matrix(
            self.selected_electrode
        )
        visible = frequencies <= display_max
        displayed = matrix[visible, :]
        displayed_frequencies = frequencies[visible]
        if displayed.shape[1] == 0 or displayed_frequencies.size == 0:
            self.spectrogram_image.set_data(np.full((2, 2), np.nan))
            self.spectrogram_axes.set_title(
                f"{electrode.name} spectrogram - collecting "
                f"{self.config.plots.spectrogram_nfft} samples"
            )
            return

        left = (
            times[0]
            if times.size > 1
            else -self.config.plots.spectrogram_hop
            / self.session.sample_rate_hz
        )
        right = times[-1] if times[-1] > left else 0.0
        self.spectrogram_image.set_data(displayed)
        self.spectrogram_image.set_extent(
            (left, right, displayed_frequencies[0], displayed_frequencies[-1])
        )
        finite = displayed[np.isfinite(displayed)]
        if finite.size:
            upper = float(np.percentile(finite, 99))
            lower = max(float(np.percentile(finite, 5)), upper - 80.0)
            if upper <= lower:
                upper = lower + 1.0
            self.spectrogram_image.set_clim(lower, upper)
        self.spectrogram_axes.set_xlim(
            -self.config.plots.spectrogram_history_seconds,
            0.0,
        )
        self.spectrogram_axes.set_ylim(0.0, display_max)
        self.spectrogram_axes.set_title(
            f"{electrode.name} voltage spectrogram"
        )

    def _refresh_metrics(self) -> None:
        electrode = self.electrodes[self.selected_electrode]
        times, means, rms, peak_to_peak = self.metrics.electrode_series(
            self.selected_electrode
        )
        self.metric_mean_line.set_data(times, means)
        self.metric_rms_line.set_data(times, rms)
        self.metric_ptp_line.set_data(times, peak_to_peak)
        self.metrics_axes.set_xlim(
            -self.config.plots.metrics_history_seconds,
            0.0,
        )
        if times.size:
            combined = np.concatenate((means, rms, peak_to_peak))
            lower, upper = _expanded_limits(
                *electrode.voltage.engineering_bounds,
                combined,
            )
            self.metrics_axes.set_ylim(lower, upper)
        self.metrics_axes.set_title(
            f"{electrode.name} rolling 1 s voltage stability"
        )

    def _refresh_portraits(
        self,
        voltage: np.ndarray,
        current: np.ndarray,
    ) -> None:
        if voltage.shape[0] == 0:
            for index, (scatter, latest, resistance) in enumerate(zip(
                self.portrait_scatters,
                self.portrait_latest,
                self.resistance_texts,
            )):
                scatter.set_offsets(np.empty((0, 2)))
                scatter.set_array(np.empty(0))
                latest.set_data([], [])
                resistance.set_text("Median V/I: N/A (waiting for data)")
                resistance.set_color("black")
                electrode = self.electrodes[index]
                self.portrait_axes[index].set_title(
                    electrode.name,
                    color="black",
                )
                self.portrait_axes[index].set_xlim(
                    *_expanded_limits(
                        *electrode.current.engineering_bounds,
                        np.empty(0),
                    )
                )
                self.portrait_axes[index].set_ylim(
                    *_expanded_limits(
                        *electrode.voltage.engineering_bounds,
                        np.empty(0),
                    )
                )
            return

        voltage_window = _tail_rows(
            voltage,
            self.config.plots.portrait_seconds,
            self.session.sample_rate_hz,
        )
        current_window = _tail_rows(
            current,
            self.config.plots.portrait_seconds,
            self.session.sample_rate_hz,
        )
        sample_count = voltage_window.shape[0]
        ages = (
            np.arange(sample_count, dtype=np.float64) - (sample_count - 1)
        ) / self.session.sample_rate_hz
        display_indices = uniform_sample_indices(
            sample_count,
            self.config.plots.portrait_max_points,
        )

        for index, electrode in enumerate(self.electrodes):
            voltage_values = voltage_window[:, index]
            current_values = current_window[:, index]
            scatter = self.portrait_scatters[index]
            scatter.set_offsets(
                np.column_stack(
                    (
                        current_values[display_indices],
                        voltage_values[display_indices],
                    )
                )
            )
            scatter.set_array(ages[display_indices])
            self.portrait_latest[index].set_data(
                [current_values[-1]],
                [voltage_values[-1]],
            )

            result = calculate_effective_resistance(
                voltage_values,
                current_values,
                self.session.sample_rate_hz,
                electrode,
                self.config.minimum_current_a,
                self.config.minimum_resistance_samples,
            )
            self.resistance_texts[index].set_text(format_resistance(result))
            self.resistance_texts[index].set_color(
                "firebrick" if result.out_of_range else "black"
            )
            self.portrait_axes[index].set_title(
                electrode.name,
                color="firebrick" if result.out_of_range else "black",
            )
            self.portrait_axes[index].set_xlim(
                *_expanded_limits(
                    *electrode.current.engineering_bounds,
                    current_values,
                )
            )
            self.portrait_axes[index].set_ylim(
                *_expanded_limits(
                    *electrode.voltage.engineering_bounds,
                    voltage_values,
                )
            )

    def _on_close(self, _event: object) -> None:
        self.shutdown()

    def shutdown(self) -> None:
        """Release the timer and ZeroMQ resources exactly once."""
        if self._closed:
            return
        self._closed = True
        self.timer.stop()
        self.socket.close()
        self.context.term()

    def run(self) -> None:
        """Start the GUI timer and block until the plot window closes."""
        self.timer.start()
        try:
            plt.show()
        finally:
            self.shutdown()


def main(argv: Sequence[str] | None = None) -> int:
    """Load configuration, run the dashboard, and return an exit status."""
    args = parse_arguments(argv)
    try:
        config = load_monitor_config(args.config)
        FftPlotterApplication(args, config).run()
        return 0
    except (ValueError, zmq.ZMQError) as error:
        print(f"arc dashboard failed: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
