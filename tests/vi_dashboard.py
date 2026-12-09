"""Configuration and signal processing for the VI_AutoAcq arc dashboard."""

from __future__ import annotations

import json
import math
from collections import deque
from dataclasses import dataclass
from pathlib import Path

import numpy as np


@dataclass(frozen=True)
class SensorCalibration:
    """Convert a DAQ input voltage into one engineering quantity."""

    scale: float
    offset: float
    unit: str
    raw_min: float
    raw_max: float

    def apply(self, values: np.ndarray) -> np.ndarray:
        """Return calibrated values without clipping diagnostic overrange data."""
        return np.asarray(values, dtype=np.float64) * self.scale + self.offset

    @property
    def engineering_bounds(self) -> tuple[float, float]:
        """Return ordered expected limits after applying the calibration."""
        endpoints = (
            self.raw_min * self.scale + self.offset,
            self.raw_max * self.scale + self.offset,
        )
        return min(endpoints), max(endpoints)


@dataclass(frozen=True)
class ElectrodeConfig:
    """Map one electrode's synchronized voltage and current channels."""

    number: int
    name: str
    voltage_channel: int
    current_channel: int
    voltage: SensorCalibration
    current: SensorCalibration


@dataclass(frozen=True)
class PlotConfig:
    """Bounded history and spectral settings for the dashboard."""

    waveform_seconds: float
    psd_window_seconds: float
    spectrogram_history_seconds: float
    spectrogram_nfft: int
    spectrogram_overlap: float
    metrics_window_seconds: float
    metrics_history_seconds: float
    portrait_seconds: float
    portrait_max_points: int
    frequency_presets_hz: tuple[float, ...]
    default_frequency_hz: float

    @property
    def spectrogram_hop(self) -> int:
        """Return the integer sample hop between spectrogram columns."""
        return max(
            1,
            int(round(self.spectrogram_nfft * (1.0 - self.spectrogram_overlap))),
        )

    def raw_history_seconds(self, fft_window_seconds: float) -> float:
        """Return the largest duration needed by raw-sample plots."""
        return max(
            self.waveform_seconds,
            self.psd_window_seconds,
            self.metrics_window_seconds,
            self.portrait_seconds,
            fft_window_seconds,
        )


@dataclass(frozen=True)
class MonitorConfig:
    """Complete electrode, resistance, and plot configuration."""

    electrodes: tuple[ElectrodeConfig, ...]
    minimum_current_a: float
    minimum_resistance_samples: int
    plots: PlotConfig


def _finite_number(value: object, field: str) -> float:
    parsed = float(value)
    if not math.isfinite(parsed):
        raise ValueError(f"{field} must be finite")
    return parsed


def _positive_number(value: object, field: str) -> float:
    parsed = _finite_number(value, field)
    if parsed <= 0.0:
        raise ValueError(f"{field} must be positive")
    return parsed


def _sensor_from_dict(
    data: dict[str, object],
    field: str,
) -> SensorCalibration:
    calibration = SensorCalibration(
        scale=_finite_number(data["scale"], f"{field}.scale"),
        offset=_finite_number(data["offset"], f"{field}.offset"),
        unit=str(data["unit"]),
        raw_min=_finite_number(data["raw_min"], f"{field}.raw_min"),
        raw_max=_finite_number(data["raw_max"], f"{field}.raw_max"),
    )
    if calibration.scale == 0.0:
        raise ValueError(f"{field}.scale must not be zero")
    if calibration.raw_min >= calibration.raw_max:
        raise ValueError(f"{field} raw_min must be less than raw_max")
    if not calibration.unit.strip():
        raise ValueError(f"{field}.unit must not be empty")
    return calibration


def load_monitor_config(path: str | Path) -> MonitorConfig:
    """Load and validate the electrode-monitor JSON configuration."""
    config_path = Path(path)
    try:
        document = json.loads(config_path.read_text(encoding="utf-8"))
    except OSError as error:
        raise ValueError(f"cannot read monitor config {config_path}: {error}") from error
    except json.JSONDecodeError as error:
        raise ValueError(f"invalid monitor config JSON: {error}") from error

    try:
        electrode_documents = document["electrodes"]
        plot_document = document["plots"]
        electrodes = tuple(
            ElectrodeConfig(
                number=int(item["number"]),
                name=str(item["name"]),
                voltage_channel=int(item["voltage_channel"]),
                current_channel=int(item["current_channel"]),
                voltage=_sensor_from_dict(
                    item["voltage"],
                    f"electrodes[{index}].voltage",
                ),
                current=_sensor_from_dict(
                    item["current"],
                    f"electrodes[{index}].current",
                ),
            )
            for index, item in enumerate(electrode_documents)
        )
        plots = PlotConfig(
            waveform_seconds=_positive_number(
                plot_document["waveform_seconds"],
                "plots.waveform_seconds",
            ),
            psd_window_seconds=_positive_number(
                plot_document["psd_window_seconds"],
                "plots.psd_window_seconds",
            ),
            spectrogram_history_seconds=_positive_number(
                plot_document["spectrogram_history_seconds"],
                "plots.spectrogram_history_seconds",
            ),
            spectrogram_nfft=int(plot_document["spectrogram_nfft"]),
            spectrogram_overlap=_finite_number(
                plot_document["spectrogram_overlap"],
                "plots.spectrogram_overlap",
            ),
            metrics_window_seconds=_positive_number(
                plot_document["metrics_window_seconds"],
                "plots.metrics_window_seconds",
            ),
            metrics_history_seconds=_positive_number(
                plot_document["metrics_history_seconds"],
                "plots.metrics_history_seconds",
            ),
            portrait_seconds=_positive_number(
                plot_document["portrait_seconds"],
                "plots.portrait_seconds",
            ),
            portrait_max_points=int(plot_document["portrait_max_points"]),
            frequency_presets_hz=tuple(
                _positive_number(value, "plots.frequency_presets_hz")
                for value in plot_document["frequency_presets_hz"]
            ),
            default_frequency_hz=_positive_number(
                plot_document["default_frequency_hz"],
                "plots.default_frequency_hz",
            ),
        )
        config = MonitorConfig(
            electrodes=electrodes,
            minimum_current_a=_positive_number(
                document["minimum_current_a"],
                "minimum_current_a",
            ),
            minimum_resistance_samples=int(
                document["minimum_resistance_samples"]
            ),
            plots=plots,
        )
    except (KeyError, TypeError, ValueError) as error:
        raise ValueError(f"invalid monitor configuration: {error}") from error

    validate_monitor_config(config)
    return config


def validate_monitor_config(config: MonitorConfig) -> None:
    """Reject ambiguous channel maps and invalid processing settings."""
    if len(config.electrodes) != 4:
        raise ValueError("monitor configuration must define four electrodes")
    if {item.number for item in config.electrodes} != {1, 2, 3, 4}:
        raise ValueError("electrode numbers must be exactly 1, 2, 3, and 4")
    if any(not item.name.strip() for item in config.electrodes):
        raise ValueError("electrode names must not be empty")

    channels = [
        channel
        for item in config.electrodes
        for channel in (item.voltage_channel, item.current_channel)
    ]
    if len(set(channels)) != 8 or set(channels) != set(range(8)):
        raise ValueError("electrode channel mapping must use CH0 through CH7 once")
    if config.minimum_resistance_samples <= 0:
        raise ValueError("minimum_resistance_samples must be positive")

    plots = config.plots
    if plots.spectrogram_nfft < 3:
        raise ValueError("spectrogram_nfft must be at least 3")
    if not 0.0 <= plots.spectrogram_overlap < 1.0:
        raise ValueError("spectrogram_overlap must be in [0, 1)")
    if plots.portrait_max_points <= 0:
        raise ValueError("portrait_max_points must be positive")
    if not plots.frequency_presets_hz:
        raise ValueError("frequency_presets_hz must not be empty")
    if tuple(sorted(set(plots.frequency_presets_hz))) != (
        plots.frequency_presets_hz
    ):
        raise ValueError("frequency_presets_hz must be unique and increasing")


def validate_stream_layout(
    config: MonitorConfig,
    start_channel: int,
    channel_count: int,
) -> None:
    """Require the fixed eight-channel layout used by the electrode mapping."""
    if start_channel != 0 or channel_count != 8:
        raise ValueError(
            "arc dashboard requires eight channels starting at CH0; "
            f"publisher reported start={start_channel}, count={channel_count}"
        )
    configured = {
        channel
        for electrode in config.electrodes
        for channel in (
            electrode.voltage_channel,
            electrode.current_channel,
        )
    }
    available = set(range(start_channel, start_channel + channel_count))
    if not configured.issubset(available):
        raise ValueError("publisher does not contain every configured channel")


def calibrate_frames(
    raw_frames: np.ndarray,
    config: MonitorConfig,
    start_channel: int = 0,
) -> tuple[np.ndarray, np.ndarray]:
    """Return calibrated voltage and current arrays in electrode order."""
    frames = np.asarray(raw_frames, dtype=np.float64)
    if frames.ndim != 2:
        raise ValueError("raw frames must be two-dimensional")

    voltage_columns: list[np.ndarray] = []
    current_columns: list[np.ndarray] = []
    for electrode in sorted(config.electrodes, key=lambda item: item.number):
        voltage_index = electrode.voltage_channel - start_channel
        current_index = electrode.current_channel - start_channel
        if (
            voltage_index < 0
            or current_index < 0
            or voltage_index >= frames.shape[1]
            or current_index >= frames.shape[1]
        ):
            raise ValueError(
                f"{electrode.name} channels are outside the received frame"
            )
        voltage_columns.append(
            electrode.voltage.apply(frames[:, voltage_index])
        )
        current_columns.append(
            electrode.current.apply(frames[:, current_index])
        )

    return np.column_stack(voltage_columns), np.column_stack(current_columns)


@dataclass(frozen=True)
class Spectrum:
    """One-sided frequency bins and peak amplitudes."""

    frequencies_hz: np.ndarray
    peak_amplitudes: np.ndarray


@dataclass(frozen=True)
class PowerSpectrum:
    """One-sided power spectral density in linear and decibel units."""

    frequencies_hz: np.ndarray
    density: np.ndarray
    density_db: np.ndarray


def calculate_spectrum(
    samples: np.ndarray,
    sample_rate_hz: float,
) -> Spectrum:
    """Calculate a Hann-corrected one-sided peak-amplitude spectrum."""
    values = np.asarray(samples, dtype=np.float64)
    if values.ndim != 1:
        raise ValueError("FFT samples must be one-dimensional")
    if sample_rate_hz <= 0.0:
        raise ValueError("sample_rate_hz must be positive")
    if values.size < 3:
        return Spectrum(np.empty(0), np.empty(0))

    window = np.hanning(values.size)
    centered = values - np.mean(values)
    transformed = np.fft.rfft(centered * window)
    amplitudes = 2.0 * np.abs(transformed) / float(np.sum(window))
    amplitudes[0] *= 0.5
    if values.size % 2 == 0:
        amplitudes[-1] *= 0.5
    frequencies = np.fft.rfftfreq(values.size, d=1.0 / sample_rate_hz)
    return Spectrum(frequencies, amplitudes)


def calculate_psd(
    samples: np.ndarray,
    sample_rate_hz: float,
) -> PowerSpectrum:
    """Estimate a one-sided Hann-windowed power spectral density."""
    values = np.asarray(samples, dtype=np.float64)
    if values.ndim != 1:
        raise ValueError("PSD samples must be one-dimensional")
    if sample_rate_hz <= 0.0:
        raise ValueError("sample_rate_hz must be positive")
    if values.size < 3:
        empty = np.empty(0)
        return PowerSpectrum(empty, empty, empty)

    window = np.hanning(values.size)
    centered = values - np.mean(values)
    transformed = np.fft.rfft(centered * window)
    density = np.abs(transformed) ** 2 / (
        sample_rate_hz * float(np.sum(window**2))
    )
    if density.size > 1:
        upper = -1 if values.size % 2 == 0 else None
        density[1:upper] *= 2.0
    floor = np.finfo(np.float64).tiny
    density_db = 10.0 * np.log10(np.maximum(density, floor))
    frequencies = np.fft.rfftfreq(values.size, d=1.0 / sample_rate_hz)
    return PowerSpectrum(frequencies, density, density_db)


class RollingSampleBuffer:
    """Retain the newest bounded duration of synchronized raw frames."""

    def __init__(self, history_seconds: float) -> None:
        if history_seconds <= 0.0:
            raise ValueError("history_seconds must be positive")
        self.history_seconds = history_seconds
        self.sample_rate_hz = 0.0
        self.channel_count = 0
        self.capacity_frames = 0
        self.frame_count = 0
        self._batches: deque[np.ndarray] = deque()

    def configure(self, sample_rate_hz: float, channel_count: int) -> None:
        """Set the input layout and clear samples from the previous layout."""
        if sample_rate_hz <= 0.0:
            raise ValueError("sample_rate_hz must be positive")
        if channel_count <= 0:
            raise ValueError("channel_count must be positive")
        self.sample_rate_hz = sample_rate_hz
        self.channel_count = channel_count
        self.capacity_frames = max(
            3,
            int(round(sample_rate_hz * self.history_seconds)),
        )
        self.clear()

    def clear(self) -> None:
        """Discard samples without changing the configured input layout."""
        self._batches.clear()
        self.frame_count = 0

    def append(self, frames: np.ndarray) -> None:
        """Append frames and remove data older than the configured history."""
        values = np.asarray(frames, dtype=np.float64)
        if values.ndim != 2 or values.shape[1] != self.channel_count:
            raise ValueError("sample batch does not match configured channels")
        if values.shape[0] == 0:
            return
        self._batches.append(values.copy())
        self.frame_count += values.shape[0]

        excess = self.frame_count - self.capacity_frames
        while excess > 0:
            oldest = self._batches[0]
            if excess >= oldest.shape[0]:
                self._batches.popleft()
                self.frame_count -= oldest.shape[0]
                excess = self.frame_count - self.capacity_frames
            else:
                self._batches[0] = oldest[excess:, :].copy()
                self.frame_count -= excess
                excess = 0

    def frames(self, seconds: float | None = None) -> np.ndarray:
        """Return all retained frames or only the newest requested duration."""
        if not self._batches:
            return np.empty((0, self.channel_count), dtype=np.float64)
        combined = np.concatenate(tuple(self._batches), axis=0)
        if seconds is None:
            return combined
        if seconds <= 0.0:
            raise ValueError("requested history must be positive")
        requested = max(1, int(round(seconds * self.sample_rate_hz)))
        return combined[-requested:, :]

    def channel_samples(
        self,
        channel_index: int,
        seconds: float | None = None,
    ) -> np.ndarray:
        """Return retained samples for one zero-based payload column."""
        if channel_index < 0 or channel_index >= self.channel_count:
            raise IndexError("channel index is outside the configured layout")
        return self.frames(seconds)[:, channel_index]


@dataclass(frozen=True)
class SessionUpdate:
    """Describe continuity changes caused by one publisher message."""

    session_changed: bool = False
    layout_changed: bool = False
    sequence_gap: bool = False
    late_join: bool = False


class StreamSession:
    """Track stream continuity and own the bounded raw-sample history."""

    def __init__(self, history_seconds: float) -> None:
        self.buffer = RollingSampleBuffer(history_seconds)
        self.session_id: str | None = None
        self.last_sequence: int | None = None
        self.start_channel = 0
        self.sample_rate_hz = 0.0
        self.channel_count = 0
        self.sequence_gaps = 0
        self._session_announced = False

    def _prepare_layout(
        self,
        metadata: dict[str, object],
    ) -> tuple[bool, bool]:
        session_id = str(metadata["session_id"])
        sample_rate_hz = float(metadata["sample_rate_hz"])
        channel_count = int(metadata["channel_count"])
        start_channel = int(metadata["start_channel"])
        session_changed = session_id != self.session_id
        layout_changed = (
            sample_rate_hz != self.sample_rate_hz
            or channel_count != self.channel_count
            or start_channel != self.start_channel
        )

        if session_changed:
            self.session_id = session_id
            self.last_sequence = None
            self._session_announced = False
        if session_changed or layout_changed:
            self.sample_rate_hz = sample_rate_hz
            self.channel_count = channel_count
            self.start_channel = start_channel
            self.buffer.configure(sample_rate_hz, channel_count)
            self.last_sequence = None
        return session_changed, layout_changed

    def announce(self, metadata: dict[str, object]) -> SessionUpdate:
        """Apply a session-start message without requiring it for decoding."""
        session_changed, layout_changed = self._prepare_layout(metadata)
        self._session_announced = True
        return SessionUpdate(
            session_changed=session_changed,
            layout_changed=layout_changed,
        )

    def ingest(
        self,
        metadata: dict[str, object],
        frames: np.ndarray,
    ) -> SessionUpdate:
        """Validate sequence continuity and append one data message."""
        session_changed, layout_changed = self._prepare_layout(metadata)
        late_join = session_changed and not self._session_announced
        sequence = int(metadata["sequence"])
        sequence_gap = (
            self.last_sequence is not None
            and sequence != self.last_sequence + 1
        )
        if sequence_gap:
            # Never calculate across samples that are not contiguous in time.
            self.sequence_gaps += 1
            self.buffer.clear()
        self.last_sequence = sequence
        self.buffer.append(frames)
        return SessionUpdate(
            session_changed=session_changed,
            layout_changed=layout_changed,
            sequence_gap=sequence_gap,
            late_join=late_join,
        )


class SpectrogramHistory:
    """Incrementally retain bounded STFT power for all four electrodes."""

    def __init__(
        self,
        sample_rate_hz: float,
        electrode_count: int,
        nfft: int,
        hop: int,
        history_seconds: float,
    ) -> None:
        self.sample_rate_hz = sample_rate_hz
        self.electrode_count = electrode_count
        self.nfft = nfft
        self.hop = hop
        self.history_seconds = history_seconds
        self.frequencies_hz = np.fft.rfftfreq(
            nfft,
            d=1.0 / sample_rate_hz,
        )
        self._pending = np.empty((0, electrode_count))
        self._pending_first_index = 0
        self._times: deque[float] = deque()
        self._columns: deque[np.ndarray] = deque()

    def clear(self) -> None:
        """Clear STFT overlap state and all displayed columns."""
        self._pending = np.empty((0, self.electrode_count))
        self._pending_first_index = 0
        self._times.clear()
        self._columns.clear()

    def append(
        self,
        voltage_frames: np.ndarray,
        first_frame_index: int,
    ) -> None:
        """Append calibrated frames and form every available STFT column."""
        frames = np.asarray(voltage_frames, dtype=np.float64)
        if frames.ndim != 2 or frames.shape[1] != self.electrode_count:
            raise ValueError("spectrogram frames have an unexpected layout")
        if frames.shape[0] == 0:
            return

        if self._pending.shape[0] == 0:
            self._pending_first_index = first_frame_index
        self._pending = np.concatenate((self._pending, frames), axis=0)
        window = np.hanning(self.nfft)[:, np.newaxis]
        normalization = self.sample_rate_hz * float(
            np.sum(window[:, 0] ** 2)
        )

        while self._pending.shape[0] >= self.nfft:
            segment = self._pending[: self.nfft, :]
            centered = segment - np.mean(segment, axis=0, keepdims=True)
            transformed = np.fft.rfft(centered * window, axis=0)
            density = np.abs(transformed) ** 2 / normalization
            if density.shape[0] > 1:
                upper = -1 if self.nfft % 2 == 0 else None
                density[1:upper, :] *= 2.0
            density_db = 10.0 * np.log10(
                np.maximum(density, np.finfo(np.float64).tiny)
            )
            center_index = self._pending_first_index + self.nfft / 2.0
            self._times.append(center_index / self.sample_rate_hz)
            self._columns.append(density_db)

            self._pending = self._pending[self.hop :, :]
            self._pending_first_index += self.hop

        if self._times:
            cutoff = self._times[-1] - self.history_seconds
            while self._times and self._times[0] < cutoff:
                self._times.popleft()
                self._columns.popleft()

    def electrode_matrix(
        self,
        electrode_index: int,
    ) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
        """Return frequency, relative time, and dB power for one electrode."""
        if electrode_index < 0 or electrode_index >= self.electrode_count:
            raise IndexError("electrode index is outside the spectrogram")
        if not self._columns:
            return (
                self.frequencies_hz,
                np.empty(0),
                np.empty((self.frequencies_hz.size, 0)),
            )
        times = np.asarray(self._times)
        relative_times = times - times[-1]
        columns = np.stack(tuple(self._columns), axis=1)
        return (
            self.frequencies_hz,
            relative_times,
            columns[:, :, electrode_index],
        )


class MetricHistory:
    """Retain rolling voltage statistics for every electrode."""

    def __init__(self, history_seconds: float) -> None:
        self.history_seconds = history_seconds
        self._times: deque[float] = deque()
        self._means: deque[np.ndarray] = deque()
        self._rms: deque[np.ndarray] = deque()
        self._peak_to_peak: deque[np.ndarray] = deque()

    def clear(self) -> None:
        """Clear every recorded stability metric."""
        self._times.clear()
        self._means.clear()
        self._rms.clear()
        self._peak_to_peak.clear()

    def append(self, time_s: float, voltage_window: np.ndarray) -> None:
        """Calculate and append one metric point for all electrodes."""
        values = np.asarray(voltage_window, dtype=np.float64)
        if values.ndim != 2 or values.shape[0] == 0:
            return
        means = np.mean(values, axis=0)
        ac_rms = np.sqrt(np.mean((values - means) ** 2, axis=0))
        peak_to_peak = np.ptp(values, axis=0)
        self._times.append(time_s)
        self._means.append(means)
        self._rms.append(ac_rms)
        self._peak_to_peak.append(peak_to_peak)

        cutoff = time_s - self.history_seconds
        while self._times and self._times[0] < cutoff:
            self._times.popleft()
            self._means.popleft()
            self._rms.popleft()
            self._peak_to_peak.popleft()

    def electrode_series(
        self,
        electrode_index: int,
    ) -> tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
        """Return relative time, mean, AC RMS, and peak-to-peak arrays."""
        if not self._times:
            empty = np.empty(0)
            return empty, empty, empty, empty
        times = np.asarray(self._times)
        return (
            times - times[-1],
            np.stack(tuple(self._means))[:, electrode_index],
            np.stack(tuple(self._rms))[:, electrode_index],
            np.stack(tuple(self._peak_to_peak))[:, electrode_index],
        )


@dataclass(frozen=True)
class ResistanceResult:
    """One rolling effective-resistance result and its validity details."""

    median_milliohms: float | None
    valid_samples: int
    duration_seconds: float
    out_of_range: bool


def calculate_effective_resistance(
    voltage: np.ndarray,
    current: np.ndarray,
    sample_rate_hz: float,
    electrode: ElectrodeConfig,
    minimum_current_a: float,
    minimum_samples: int,
) -> ResistanceResult:
    """Return the median instantaneous V/I over valid arc-on samples."""
    voltage_values = np.asarray(voltage, dtype=np.float64)
    current_values = np.asarray(current, dtype=np.float64)
    if voltage_values.shape != current_values.shape:
        raise ValueError("voltage and current must have the same shape")
    if voltage_values.ndim != 1:
        raise ValueError("resistance samples must be one-dimensional")
    if sample_rate_hz <= 0.0:
        raise ValueError("sample_rate_hz must be positive")

    voltage_min, voltage_max = electrode.voltage.engineering_bounds
    current_min, current_max = electrode.current.engineering_bounds
    finite = np.isfinite(voltage_values) & np.isfinite(current_values)
    in_range = (
        (voltage_values >= voltage_min)
        & (voltage_values <= voltage_max)
        & (current_values >= current_min)
        & (current_values <= current_max)
    )
    valid = finite & in_range & (current_values >= minimum_current_a)
    valid_count = int(np.count_nonzero(valid))
    out_of_range = bool(np.any(finite & ~in_range))
    median = None
    if valid_count >= minimum_samples:
        median = float(np.median(voltage_values[valid] / current_values[valid]))
        median *= 1000.0
    return ResistanceResult(
        median_milliohms=median,
        valid_samples=valid_count,
        duration_seconds=voltage_values.size / sample_rate_hz,
        out_of_range=out_of_range,
    )


def uniform_sample_indices(sample_count: int, maximum: int) -> np.ndarray:
    """Return uniformly spaced indices while always retaining the newest point."""
    if sample_count <= 0:
        return np.empty(0, dtype=np.int64)
    if maximum <= 0:
        raise ValueError("maximum must be positive")
    if sample_count <= maximum:
        return np.arange(sample_count, dtype=np.int64)
    return np.linspace(0, sample_count - 1, maximum, dtype=np.int64)


def format_resistance(result: ResistanceResult) -> str:
    """Build the concise annotation shown below a V-I portrait."""
    suffix = " | RANGE" if result.out_of_range else ""
    if result.median_milliohms is None:
        return f"Median V/I: N/A (arc off or insufficient data){suffix}"
    duration = min(result.duration_seconds, 1.0)
    return (
        f"Median V/I ({duration:.1f} s): "
        f"{result.median_milliohms:.1f} m\u03a9{suffix}"
    )
