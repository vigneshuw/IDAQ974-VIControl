# Manual and PF0/PF1 Acquisition Modes

This guide explains how to operate, configure, and troubleshoot the two
`IdaqInterface` acquisition modes.

Both modes can simultaneously write the complete binary session file and
publish 100 ms batches to a local analysis process. Live publication does not
change PF0/PF1 behavior; see [ZeroMQ streaming](zeromq_streaming.md).

## Hardware trigger overview

In `Pf0StartPf1Stop` mode:

```text
PF0 rising edge -> start acquisition
PF1 rising edge -> stop acquisition
```

The trigger is edge-sensitive. The current external pulse width is 200 ms;
acquisition responds to the configured rising edge and does not wait for the
pulse to end. The signal must return low before another rising edge can be
detected.

Both PFP inputs use the chassis-level hardware debounce filter:

```cpp
config.pfpNoiseFilterBlockTimeSeconds = 0.010; // 10 ms
```

The filter rejects a transient whose duration is shorter than approximately
10 ms. A valid 200 ms pulse has a 20:1 duration margin. The filtered edge may
be recognized about 10 ms later than an unfiltered edge, so PF0 start and PF1
stop timing include that deterministic debounce latency. The iDAQ chassis uses
one shared block time for PFP0 and PFP1; it is not configured separately per
pin. Its supported range is 40 ns through 84 ms.

For the iDAQ-974 programmable function pin:

- Logic high: at least `3.5 V`
- Logic low: at most `1.5 V`
- Protected input range: `-0.5 V` to `+6.5 V`
- A regulated `5 V` pulse is appropriate.
- Do not connect a `24 V` PLC output directly. Use a suitable level converter
  or isolated interface.

Refer to the Advantech iDAQ-974 datasheet and iDAQ chassis manual before wiring
the trigger source.

## Selecting a mode

Change the assignment in `main.cpp`, then rebuild.

### Manual

```cpp
config.acquisitionMode = AcquisitionMode::Manual;
```

This mode:

1. Loads the profile.
2. Overrides available trigger sources with `SignalNone`.
3. Prepares the controller.
4. Opens `config.outputPath`.
5. Starts acquisition immediately.
6. Stops when the user presses Enter.

### PF0 start and PF1 stop

```cpp
config.acquisitionMode = AcquisitionMode::Pf0StartPf1Stop;
```

This mode:

1. Loads the profile.
2. Configures PF0 as `DelayToStart`, rising edge, delay zero.
3. Configures PF1 as `DelayToStop`, rising edge, delay zero.
4. Applies the shared 10 ms PFP hardware debounce filter.
5. Prepares and starts the controller, which arms the trigger hardware.
6. Prints `ARMED`.
7. Waits for PF0 to begin collecting data.
8. Waits for PF1 to stop collecting data.
9. Flushes and closes the timestamped file.
10. Releases the acquisition and re-arms another session.

## Profile and C++ precedence

The Navigator profile remains the baseline configuration. The application
loads it before applying these C++ values:

- Channel start and count
- Sample rate
- Continuous record settings
- Section length
- Trigger source, action, edge, and delay
- Shared PFP noise-filter block time

This order is intentional. Save PF0/PF1 in Navigator so the profile documents
the hardware design, but rely on `AcquisitionMode` for final runtime behavior.
The same profile can therefore be used in Manual mode.

Recommended Navigator values:

| Trigger | Source | Action | Edge | Delay |
|---|---|---|---|---:|
| Trigger 0 | PF0 | Delay to Start | Rising | 0 |
| Trigger 1 | PF1 | Delay to Stop | Rising | 0 |

The C++ application deliberately applies the PFP debounce after loading this
profile. For a 200 ms external pulse, the selected block time is 10 ms.

## Manual sequence

```mermaid
sequenceDiagram
    participant App
    participant DAQ
    App->>DAQ: Prepare and Start
    DAQ-->>App: Data-ready callbacks
    App->>DAQ: Stop after Enter
    DAQ-->>App: Stopped event
    App->>App: Flush and close fixed file
```

Console behavior:

```text
Starting manual iDAQ streaming...
Streaming to daq_data.bin.
Press Enter to stop.
```

The file is opened with truncation. Starting another manual session at the same
path replaces the previous file.

## Triggered sequence

```mermaid
sequenceDiagram
    participant App
    participant DAQ
    participant PulseSource
    App->>DAQ: Prepare and Start (arm)
    App-->>PulseSource: ARMED
    PulseSource->>DAQ: PF0 rising edge
    DAQ-->>App: Data-ready callbacks
    PulseSource->>DAQ: PF1 rising edge
    DAQ-->>App: Stopped event
    App->>App: Flush timestamped file
    App->>DAQ: Release, Prepare, and re-arm
```

Console behavior:

```text
Arming triggered session 1...
Output: data\vi_daq_20260729_143052_137.bin
ARMED: waiting for PF0. PF1 will stop this session.
...
Triggered session 1 finalized: data\vi_daq_20260729_143052_137.bin
...
Arming triggered session 2...
ARMED: waiting for PF0. PF1 will stop this session.
```

The pulse controller must wait for the new `ARMED` message before sending the
next PF0. Pulses received while the application is finalizing the prior file
and releasing/preparing the acquisition may be missed.

## State transitions

| State | Entered when | Leaves when |
|---|---|---|
| `Idle` | Object creation or completed cleanup | `startStreaming()` begins a session |
| `Armed` | Triggered controller successfully starts | First data arrives after PF0, PF1 stops, or an error occurs |
| `Acquiring` | Manual start or first triggered data | Application/PF1 stops or an error occurs |
| `HardwareStopped` | Triggered stopped callback finishes draining tail data | Main thread calls `stopStreaming()` |
| `Failed` | DAQ, buffer, output, or API-use failure | Main thread calls `stopStreaming()` |

`isStreaming()` is true in both `Armed` and `Acquiring`.

## Controller and session lifetimes

The controller lifetime covers the entire `IdaqInterface` object:

```text
Create -> Login -> Configure -> repeated sessions -> Logout -> Dispose
```

Each triggered session has a shorter lifetime:

```text
Prepare -> open file -> Start/arm -> PF0 -> data -> PF1 -> close -> Release
```

Keeping the controller connected avoids repeating Ethernet login and profile
configuration after every PF1. `Release()` still occurs between sessions so
the DAQ can be safely prepared again.

## Callback responsibilities

Callbacks may execute on an SDK-managed thread.

- `onDataReady()` drains and writes newly available values.
- `onStopped()` drains any final values and signals the main thread in both
  modes. Manual cleanup waits for this signal before closing the output file,
  because the SDK `Stop()` call may return before the callback runs.
- Overrun/cache callbacks mark the file as incomplete and signal failure.

Callbacks never close the file, call `Release()`, call `Logout()`, or dispose
the controller. Those operations remain on the application thread.

Lock order:

```text
callbackMutex_ -> fileMutex_
```

This prevents cleanup from closing a file while a callback is writing it.
If a stopped callback does not arrive within five seconds, the session fails
explicitly and the acquisition is released while the file is still open. This
bounded fallback avoids both an indefinite shutdown wait and a late callback
writing to an already closed file.

## Triggered filenames

The filename is generated immediately before the session is armed:

```text
<directory>\<prefix>_YYYYMMDD_HHMMSS_mmm.bin
```

Example:

```text
data\vi_daq_20260729_143052_137.bin
```

If that path exists:

```text
data\vi_daq_20260729_143052_137_001.bin
```

The timestamp represents application arm time. It is not the exact PF0 edge
time and is not embedded in the binary data.

## Binary data layout

Files contain little-endian 64-bit scaled floating-point values in interleaved
channel order:

```text
ch0 ch1 ch2 ch3 ch4 ch5 ch6 ch7
ch0 ch1 ch2 ch3 ch4 ch5 ch6 ch7
...
```

For eight channels, each complete frame is `64` bytes. A valid completed file
must have a size divisible by `64`.

Because a stop can occur between channels in the final scan, the logger holds
callback fragments until a complete eight-channel frame exists. Any remaining
short tail at session end is reported by
`partialFrameValuesDiscarded()` and omitted; it is never presented as a
synchronized frame.

The file does not contain:

- A header
- Channel count
- Sample rate
- Exact PF0/PF1 timestamps
- Data-loss markers

## Parsing a session

Print a summary:

```powershell
python test\parse_daq_data.py data\vi_daq_20260729_143052_137.bin `
    --channels 8 `
    --sample-rate 10000 `
    --summary-only
```

Create CSV:

```powershell
python test\parse_daq_data.py data\vi_daq_20260729_143052_137.bin `
    --channels 8 `
    --sample-rate 10000 `
    --output test\vi_daq_20260729_143052_137.csv
```

For compatibility, the parser warns and ignores an incomplete final scan in
files produced by older versions. Use `--strict-frames` when validation should
reject those files instead.

## Failure behavior

The application stops and returns a nonzero exit code after:

- DAQ connection, selection, profile, configuration, prepare, start, or stop
  failure
- `GetData()` failure
- Output directory or file failure
- Output flush failure
- Overrun
- Cache overflow

Overrun and cache overflow return exit code `2`; other errors return `1`.

The path and counters remain available after session cleanup so the final
console report identifies the affected file.

## Troubleshooting

### Manual mode waits for a trigger

- Confirm `config.acquisitionMode` is `Manual`.
- Confirm the application was rebuilt.
- Check the error text from trigger-source overrides.

Manual mode applies `SignalNone` after loading the profile.

### PF0 does not start acquisition

- Confirm the console shows `ARMED`.
- Confirm Trigger 0 is supported by the selected iDAQ-841.
- Confirm PF0 is the selected start source.
- Confirm the edge is rising.
- Measure that the signal reaches at least `3.5 V`.
- Confirm the signal shares the required reference/ground.

### PF1 does not stop acquisition

- Confirm the acquisition has started after PF0.
- Confirm Trigger 1 is PF1 with `DelayToStop`.
- Confirm PF1 returns low before its rising pulse.
- Confirm its delay count is zero.

### A later PF0 is missed

The DAQ is not armed while the preceding file is being finalized. Wait for the
next `ARMED` message before issuing PF0.

### File is empty

- Verify PF0 occurred after `ARMED`.
- Verify PF1 did not occur before acquisition started.
- Check `lastError()` and the console.
- Verify the output directory is writable.

### File size is not a multiple of 64

For the configured eight channels, this indicates an incomplete frame or
abnormal termination. Do not treat the trailing bytes as a full frame.

### Application reports data loss

An overrun or cache overflow means the file is incomplete. Reduce the sample
rate, section/callback workload, storage latency, or other system load before
repeating the test.
