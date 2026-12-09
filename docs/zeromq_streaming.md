# ZeroMQ Streaming

## Purpose

`ZmqDataStreamer` publishes the same interleaved analog values stored in the
binary log so a separate local process can run FFT, STFT, visualization, or
quality analysis with low latency.

The two output paths have deliberately different guarantees:

- The binary file is authoritative. A file failure fails the DAQ session.
- ZeroMQ PUB/SUB is best-effort. A slow or absent subscriber never blocks the
  DAQ callback and never prevents successfully retrieved values from being
  logged.

Streaming works in both manual and PF0-start/PF1-stop acquisition modes.

## Dependencies and build

The `vcpkg.json` manifest declares `zeromq`, `cppzmq`, and `nlohmann-json`.
Configure CMake with a vcpkg toolchain. The current CLion profile uses the
64-bit Visual Studio toolset, and vcpkg copies required runtime DLLs beside the
application:

```powershell
cmake -S . -B cmake-build-debug `
  -DCMAKE_TOOLCHAIN_FILE=C:/path/to/vcpkg/scripts/buildsystems/vcpkg.cmake `
  -DVCPKG_TARGET_TRIPLET=x64-windows
cmake --build cmake-build-debug
```

The Advantech `biodaq.dll` is still loaded dynamically and must match the
application architecture.

## Configuration

ZeroMQ settings are grouped under `IdaqConfig::streaming`:

```cpp
config.streaming.enabled = true;
config.streaming.endpoint = "tcp://127.0.0.1:5555";
config.streaming.topic = "vi_daq.samples.v1";
config.streaming.batchDuration = std::chrono::milliseconds(100);
config.streaming.maxQueuedBatches = 20;
config.streaming.sendHighWaterMark = 20;
```

The C++ application owns the endpoint and calls `bind`. Analysis applications
call `connect`. Loopback TCP restricts normal access to the same computer.

When streaming is enabled, failure to bind the endpoint prevents DAQ session
startup. This usually means another process already owns the port. Once a
session is running, publisher errors and queue overflow are reported through
streaming counters but file logging continues.

## Threading and data flow

```mermaid
flowchart LR
    DAQ["DAQ driver callback"] --> GET["GetData"]
    GET --> FILE["Write binary file"]
    FILE --> ACC["Copy into batch accumulator"]
    ACC --> QUEUE["Bounded message queue"]
    QUEUE --> WORKER["ZeroMQ worker thread"]
    WORKER --> PYTHON["Python SUB application"]
```

The callback thread never calls ZeroMQ. `enqueueSamples()` only copies values
and moves completed batches into a bounded queue. The worker thread exclusively
owns the ZeroMQ context and PUB socket.

The default queue holds 20 data batches, approximately two seconds. If it is
full, the oldest unpublished data batch is discarded so the subscriber remains
near-real-time. Session control messages are not discarded. Sequence numbers
allow the subscriber to detect missing batches.

The publisher remains bound between repeated PF0/PF1 sessions. Each session has
its own identifier, sequence numbering, accumulator, and metadata.

## Batch formation

The number of frames in a normal batch is:

```text
round(sample_rate_hz * batch_duration_ms / 1000)
```

For the current configuration:

```text
10,000 frames/s * 0.100 s = 1,000 frames
1,000 frames * 8 channels = 8,000 double values
8,000 values * 8 bytes = 64,000 payload bytes
```

DAQ callback boundaries do not need to match message boundaries. For example,
a 1,024-frame callback produces one 1,000-frame message and carries 24 frames
into the next batch.

At manual stop or PF1, all remaining complete frames are sent with
`partial: true`. The acquisition interface assembles callback fragments before
logging or publication. Values left in an incomplete final multi-channel frame
are counted and omitted from both destinations so file and wire layouts remain
synchronized.

Messages are contiguous and non-overlapping. An STFT consumer should retain
samples across messages to implement its desired overlapping window.

## Wire protocol

Every publication is a three-frame ZeroMQ multipart message:

1. UTF-8 topic: `vi_daq.samples.v1`
2. UTF-8 JSON metadata
3. Binary payload, empty for control messages

The payload contains little-endian IEEE-754 `float64` values in frame-major,
channel-interleaved order:

```text
frame 0: ch0, ch1, ... ch7
frame 1: ch0, ch1, ... ch7
```

### Data metadata

```json
{
  "schema": "vi_daq.samples",
  "version": 1,
  "message_type": "data",
  "session_id": "20260729T153012.123Z-000001",
  "sequence": 0,
  "first_frame_index": 0,
  "frame_count": 1000,
  "channel_count": 8,
  "start_channel": 0,
  "sample_rate_hz": 10000.0,
  "sample_format": "float64",
  "byte_order": "little",
  "layout": "frame_major_interleaved",
  "partial": false,
  "batch_start_time_s": 0.0,
  "acquisition_mode": "manual",
  "output_file": "daq_data.bin",
  "session_start_utc_ns": 1785360612123000000,
  "publish_utc_ns": 1785360612228000000
}
```

`first_frame_index / sample_rate_hz` reconstructs the batch position within a
session. Timestamps are software timestamps and are not hardware-accurate PF0
timestamps.

### Control metadata

`session_start` announces the batch size and session settings. `session_end`
reports the end reason, frames logged, formed/published/dropped batch counts,
send errors, and incomplete trailing values. Control messages have an empty
third frame.

PUB/SUB has a slow-joiner behavior: a subscriber that connects after
publication starts can miss early messages, including `session_start`. Every
data message therefore repeats all fields required to decode its payload.

## Python FFT tools

### Console FFT subscriber

Install the console analysis dependencies:

```powershell
python -m pip install pyzmq numpy
```

Start the console subscriber:

```powershell
python test/zmq_fft_subscriber.py
```

The subscriber validates the schema and payload size, reshapes each payload,
reports sequence gaps, applies a Hann window, and prints the dominant frequency
for every channel. By default it skips partial final batches; pass
`--include-partial` to analyze them.

The essential decoding operation is:

```python
samples = np.frombuffer(payload, dtype="<f8")
frames = samples.reshape(metadata["frame_count"],
                         metadata["channel_count"])
```

### Real-time arc dashboard

Install the GUI analysis dependencies from the project root:

```powershell
python -m pip install -r test/requirements-zmq-fft-gui.txt
```

The DAQ publisher may already be streaming when the viewer is started:

```powershell
python test/zmq_fft_plotter.py
```

The dashboard interprets the eight synchronized inputs as four electrode
voltage/current pairs:

| Electrode | Voltage channel | Current channel |
|---|---:|---:|
| 1 | CH0 | CH4 |
| 2 | CH1 | CH5 |
| 3 | CH2 | CH6 |
| 4 | CH3 | CH7 |

`test/vi_monitor_config.json` supplies the channel map and sensor calibration.
The supplied configuration converts the DAQ input voltages with:

```text
arc voltage (V) = DAQ input (V) * 8
arc current (A) = DAQ input (V) * 75
```

These conversions correspond to the 0–10 V/0–80 VDC voltage sensors and the
0–4 V/0–300 A current sensors. Calibration never clips samples. Values outside
the expected sensor ranges remain visible and produce a `RANGE` indication.

The upper four plots follow the electrode selected by the radio buttons:

- The newest 0.5 seconds of arc voltage.
- A rolling one-second voltage PSD with peak hold.
- A 20-second voltage spectrogram using a 2,048-sample Hann window and 50%
  overlap.
- Sixty seconds of rolling mean, AC RMS, and peak-to-peak voltage.

The frequency selector changes both the PSD and spectrogram range. At the
configured 10 kS/s rate the maximum useful selection is the 5 kHz Nyquist
frequency.

The lower row always shows four V–I phase portraits. Each portrait contains
the newest one second, plots current on X and voltage on Y, colors samples by
age, and marks the newest point. Display rendering is limited to 2,000
uniformly selected points per electrode; resistance calculations still use
every retained sample.

#### Median effective arc resistance

The text beneath each portrait reports the median of instantaneous calibrated
`V/I` over its one-second window:

```text
R_sample = voltage_V / current_A
displayed_mΩ = median(R_sample) * 1000
```

A resistance sample is accepted only when it is finite, current is at least
5 A, and both voltage and current are inside the expected 0–80 V and 0–300 A
ranges. At least 100 accepted samples are required. This prevents near-zero
arc-off current and invalid sensor values from creating misleading resistance.

During the first second, the annotation includes the available duration, for
example `Median V/I (0.4 s): 247.1 mΩ`. When there is not enough valid arc-on
data it shows `Median V/I: N/A (arc off or insufficient data)`. Overrange
samples are excluded from the statistic and add `RANGE` to the annotation.

Common options are:

```powershell
python test/zmq_fft_plotter.py `
  --config test/vi_monitor_config.json `
  --window-seconds 1.0 `
  --update-ms 100 `
  --max-frequency-hz 1000 `
  --initial-electrode 3
```

Use `--endpoint` and `--topic` when the publisher configuration differs from
the defaults. `--initial-channel 0` through `3` remains available as an alias
for choosing the corresponding electrode voltage channel. Supplying
conflicting channel and electrode selections is an error.

The viewer does not depend on receiving `session_start`. A data message
contains enough metadata to initialize a subscriber that joins an active
session. The first data message is treated as a late join, not as a sequence
gap. A later sequence discontinuity clears the waveform, PSD peak hold,
spectrogram, metrics, portraits, and resistance calculations because samples
on opposite sides of missing data must not be combined. A new session or
changed layout performs the same reset.

At `session_end`, every plot and resistance value remains frozen. The same
viewer automatically resets when the next manual or PF0/PF1-triggered session
begins. Closing the dashboard disconnects only the Python subscriber and does
not stop the DAQ.

The live plot is best-effort and may show sequence gaps if the publisher or
viewer cannot keep up. The C++ binary file is still the authoritative record:
logging continues whether the viewer is running, stopped, or missing batches.

Run the Python component tests with:

```powershell
python -m unittest discover -s test -p "test_*.py"
```

## Counters and failure behavior

`IdaqInterface::streamStats()` returns lifetime publisher counters:

- `valuesAccepted`: values copied after successful file writes.
- `batchesFormed`: full and partial data messages created.
- `batchesPublished`: data messages accepted by the PUB socket.
- `batchesDropped`: messages discarded by the application queue or send path.
- `sendErrors`: non-blocking send failures and publisher exceptions.
- `incompleteFrameValues`: publisher safety counter for values not forming a
  complete channel frame; normally zero because `IdaqInterface` filters final
  scan fragments before publication.

ZeroMQ PUB cannot prove that a SUB application processed a message.
`batchesPublished` means the local PUB socket accepted it. The subscriber must
use `session_id` and `sequence` to detect observable gaps.

DAQ overruns, cache overflows, read failures, and file failures still fail the
session. Runtime ZeroMQ failures leave the binary logging path operational.

## Troubleshooting

- **Cannot bind endpoint:** ensure no other publisher owns port 5555, or select
  a different loopback port in both applications.
- **CMake cannot find cppzmq:** configure with the vcpkg toolchain and the same
  Visual Studio x64 triplet used by the application.
- **Subscriber receives nothing:** confirm the endpoint and topic match
  exactly and check publisher health in application output. Either Python
  subscriber may be started before or during an active DAQ session.
- **Plot window does not open:** install the packages from
  `test/requirements-zmq-fft-gui.txt` and confirm the Python installation
  includes Tk support.
- **Sequence gaps:** the subscriber or publisher queue could not keep up.
  Reduce analysis cost, increase the queue cautiously, or move FFT work off the
  receive thread.
- **Payload reshape failure:** verify schema version, `frame_count`,
  `channel_count`, and the required little-endian `float64` type.
- **PSD frequency resolution is too coarse:** increase `--window-seconds`;
  this trades faster time response for finer frequency spacing.
- **Dashboard reports an incompatible layout:** it requires eight published
  channels starting at CH0 so all four voltage/current pairs are present.
- **Resistance remains N/A:** confirm calibrated current exceeds 5 A for at
  least 100 samples and that voltage/current remain within their configured
  sensor ranges.
