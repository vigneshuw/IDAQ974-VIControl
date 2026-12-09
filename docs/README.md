# VI_AutoAcq Code Reference

## Purpose

`VI_AutoAcq` is a C++20 application for Windows and Linux that streams scaled analog-input
samples from an Advantech iDAQ-841 in an iDAQ-974 chassis.

The `vi_daq` static library owns acquisition and SSD logging. Add the project
with CMake `add_subdirectory`, link your executable with
`target_link_libraries(your_app PRIVATE vi_daq)`, and include `idaq_interface.h`.

| Standalone executable arguments | Acquisition control | PFP1 |
|---|---|---|
| (none) | PFP0 rising starts, falling stops | Input, output driver disabled |
| `--pfp1-clock` | Same PFP0 gate | AI clock output |
| `--software` | Edge PC starts and stops via DAQNavi over Ethernet | Input |
| `--software --pfp1-clock` | Same software control | AI clock output |

For library callers, select `IdaqConfig::acquisitionMode` as
`AcquisitionMode::Pfp0Gate` (default) or `AcquisitionMode::Manual`.
Set `exportSampleClockOnPfp1` to enable the physical clock output.
The older two-pin trigger mode remains available to existing callers.
Use `startStreaming()` to arm the gate or start a software session. In gate
mode call `waitForSessionEnd()` before `stopStreaming()` finalizes the file.
In software mode call `stopStreaming()` to end recording. The standalone
program uses a 50 ms PFP debounce setting. Keep PFP0 low while arming.
The first hardware checks are a full high/low gate cycle and a measured
100 µs clock period with the 10 kHz configuration.

See [Acquisition modes](acquisition_modes.md) for wiring, trigger sequencing,
state transitions, re-arming, and troubleshooting.

See [Generating the Doxygen reference](doxygen.md) for the generated
`IdaqInterface` class and API documentation.

See [ZeroMQ streaming](zeromq_streaming.md) for the 100 ms wire protocol,
publisher threading model, console FFT subscriber, and real-time arc dashboard.

## Source layout

| Path | Purpose |
|---|---|
| `main.cpp` | Selects the mode and runs the manual or repeating triggered workflow. |
| `src/acquisition_mode.h` | Defines the mode shared by DAQ and publisher APIs. |
| `src/idaq_interface.h` | Declares configuration, states, and the public DAQ interface. |
| `src/idaq_interface.cpp` | Implements DAQNavi setup, triggers, callbacks, logging, and cleanup. |
| `src/zmq_data_streamer.h` | Declares asynchronous batching and publisher configuration. |
| `src/zmq_data_streamer.cpp` | Owns the ZeroMQ worker, bounded queue, and wire protocol. |
| `src/windows/bdaqctrl.h` | Bundled Advantech DAQNavi header for Windows. Linux uses the installed SDK header. |
| `profile/VI_daq_profile.xml` | Navigator-exported baseline configuration for the iDAQ-841. |
| `tests/parse_daq_data.py` | Parses the raw binary files and optionally creates CSV files. |
| `tests/zmq_fft_subscriber.py` | Receives live batches and calculates channel FFT peaks. |
| `tests/zmq_fft_plotter.py` | Displays voltage diagnostics, V–I portraits, and effective resistance. |
| `tests/vi_dashboard.py` | Implements dashboard configuration, calibration, buffering, and signal analysis. |
| `tests/vi_monitor_config.json` | Maps electrode channels and defines sensor/plot settings. |
| `tests/zmq_stream_protocol.py` | Validates and decodes the shared ZeroMQ wire format. |
| `tests/zmq_data_streamer_test.cpp` | Tests fragmented input, full batches, and the final partial batch. |
| `docs/acquisition_modes.md` | Operator and developer guide for both acquisition modes. |
| `docs/zeromq_streaming.md` | Live-stream protocol and integration guide. |
| `docs/Doxyfile.in` | CMake-configured Doxygen input for the generated API reference. |
| `docs/doxygen.md` | Instructions for generating and maintaining the API reference. |

## Generated class reference

The source comments in `src/idaq_interface.h` are the authoritative API
documentation for `IdaqInterface`, `IdaqConfig`, and the lifecycle enums.
Doxygen combines them with these Markdown guides to create a browsable HTML
reference. Follow [Generating the Doxygen reference](doxygen.md) to build it.

## File logging and live streaming

Every sample is written to the binary session file before it is offered to the
ZeroMQ publisher. The file is therefore the authoritative record. ZeroMQ uses
a bounded asynchronous queue, so an absent or slow analysis process can cause
live batches to be dropped but cannot block the DAQ callback or disable file
logging.

The default publisher binds `tcp://127.0.0.1:5555` and sends non-overlapping
100 ms batches under the topic `vi_daq.samples.v1`. See
[ZeroMQ streaming](zeromq_streaming.md) for configuration and decoding.

## Selecting the acquisition mode

The mode is selected in `main.cpp` before constructing `IdaqInterface`.

Manual mode:

```cpp
config.acquisitionMode = AcquisitionMode::Manual;
```

PF0/PF1 mode:

```cpp
config.acquisitionMode = AcquisitionMode::Pf0StartPf1Stop;
```

The remaining application defaults are:

```text
serverName                 = IDAQ974Bid00
deviceDescription          = iDAQ-841,BID#1
startChannel               = 0
channelCount               = 8
sectionLength              = 1024
clockRate                  = 10000 samples/s/channel
outputPath                 = daq_data.bin
triggeredOutputDirectory   = data
triggeredOutputPrefix      = vi_daq
streaming.enabled          = true
streaming.endpoint         = tcp://127.0.0.1:5555
streaming.topic            = vi_daq.samples.v1
streaming.batchDuration    = 100 ms
```

Relative output paths are resolved from the process working directory.

## Runtime configuration

### `AcquisitionMode`

| Value | Operation |
|---|---|
| `Manual` | SDK `Start()` begins sampling immediately; the application later calls `Stop()`. |
| `Pf0StartPf1Stop` | SDK `Start()` arms the acquisition; PF0 starts it and PF1 stops it. |

### `IdaqState`

| Value | Meaning |
|---|---|
| `Idle` | No acquisition is prepared or active. |
| `Armed` | Triggered mode is waiting for PF0. |
| `Acquiring` | Data is being acquired and written. |
| `HardwareStopped` | PF1 stopped the hardware; file/session cleanup remains. |
| `Failed` | A DAQ, data-loss, or file operation failed. |

### `SessionEndReason`

| Value | Meaning |
|---|---|
| `HardwareStopped` | `waitForSessionEnd()` observed normal PF1 completion. |
| `Failed` | The wait ended because the session failed or the method was used in Manual mode. |

### `IdaqConfig`

The DAQNavi profile is loaded first. Values explicitly applied from this
structure then override their corresponding profile properties.

| Field | Type | Default | Operation |
|---|---|---:|---|
| `serverName` | `std::wstring` | Empty | Managed-edge name passed to `Login()`. Empty skips remote login. |
| `deviceDescription` | `std::wstring` | Empty | Device description passed to `DeviceInformation`. |
| `profilePath` | `std::wstring` | Empty | XML file passed to `LoadProfile()`. |
| `moduleIndex` | `int` | `0` | DAQNavi module index. |
| `acquisitionMode` | `AcquisitionMode` | `Manual` | Selects software or PF0/PF1 control. |
| `outputPath` | `std::filesystem::path` | `daq_data.bin` | Fixed Manual-mode file. Existing content is truncated. |
| `triggeredOutputDirectory` | `std::filesystem::path` | `.` | Directory created/used for triggered files. |
| `triggeredOutputPrefix` | `std::string` | `vi_daq` | Prefix used before the arm-time timestamp. |
| `startTriggerSource` | `SignalDrop` | `SigPFP0` | Trigger 0 source in PF0/PF1 mode. |
| `stopTriggerSource` | `SignalDrop` | `SigPFP1` | Trigger 1 source in PF0/PF1 mode. |
| `startTriggerEdge` | `ActiveSignal` | `RisingEdge` | Edge that starts acquisition. |
| `stopTriggerEdge` | `ActiveSignal` | `RisingEdge` | Edge that stops acquisition. |
| `startTriggerDelayCount` | `int` | `0` | Sample delay after the start trigger. |
| `stopTriggerDelayCount` | `int` | `0` | Sample delay after the stop trigger. |
| `pfpNoiseFilterBlockTimeSeconds` | `double` | `0.010` | Shared PFP0/PFP1 hardware debounce time in seconds. |
| `startChannel` | `int` | `0` | First physical AI channel. |
| `channelCount` | `int` | `8` | Consecutive channels in each frame. |
| `sectionLength` | `int` | `4096` | Samples/channel in a driver section and callback-buffer sizing input. |
| `clockRate` | `double` | `10000.0` | Samples/second/channel. |
| `streaming` | `ZmqStreamerConfig` | Disabled | Local PUB endpoint, topic, batch duration, and queue limits. |

### Profile precedence

`configureController()` loads `VI_daq_profile.xml`, then overrides:

- Start channel and channel count
- Conversion clock rate
- Record section count (`0`, continuous streaming)
- Record section length
- Trigger sources, actions, edges, delays, and PFP debounce time

Manual mode sets available trigger sources to `SignalNone`, allowing immediate
software control even if the profile is saved with PF0/PF1. Triggered mode
applies PF0 `DelayToStart` and PF1 `DelayToStop`.

Triggered mode also calls
`DeviceCtrl::setSignalNoiseFilterBlockTime()` after profile loading. The
configured `0.010` seconds rejects PFP pulses shorter than approximately 10 ms
and accepts the application's 200 ms pulses with substantial margin. The
iDAQ chassis exposes one shared PFP debounce duration, so the setting applies
to both PFP0 and PFP1.

Channel ranges, connection types, and filters that are not reapplied remain
controlled by the profile.

## Application functions

### `executableDirectory`

```cpp
std::filesystem::path executableDirectory();
```

Arguments: none.

Returns: the directory containing the executable, or the process working
directory if Windows cannot resolve the executable path.

Operation: uses `GetModuleFileNameW` so the profile can be found beside the
executable rather than relying on the working directory.

### `printSessionStatistics`

```cpp
void printSessionStatistics(const IdaqInterface& daq);
```

| Argument | Operation |
|---|---|
| `daq` | Supplies frame, value, overrun, and cache-overflow counts to print. |

### `acquisitionFailureExitCode`

```cpp
int acquisitionFailureExitCode(const IdaqInterface& daq);
```

Returns `2` after an overrun/cache overflow and `1` for other failures.

### `main`

```cpp
int main();
```

Arguments: none.

| Return code | Meaning |
|---:|---|
| `0` | Manual mode completed normally. Triggered mode normally keeps running. |
| `1` | Setup, DAQ, read, write, wait-use, or cleanup failure. |
| `2` | An overrun or cache overflow caused data loss. |

Manual mode runs one session. Triggered mode repeatedly calls
`startStreaming()`, waits for PF1, finalizes the file, reports statistics, and
arms another session.

## `IdaqInterface` public API

### Constructor

```cpp
explicit IdaqInterface(IdaqConfig config);
```

| Argument | Operation |
|---|---|
| `config` | Moved into the object and reused for every session. |

The constructor does not access hardware.

### Destructor

```cpp
~IdaqInterface();
```

Calls `stopStreaming()`, `disposeController()`, and the publisher shutdown.
This closes the file, drains queued live messages, removes callbacks, releases
the controller, logs out, and disposes SDK resources.

### `startStreaming`

```cpp
bool startStreaming();
```

Arguments: none; uses the stored `IdaqConfig`.

Returns `true` when Manual mode started or triggered mode armed successfully.
Returns `false` after validation, runtime, connection, profile, configuration,
preparation, or file errors.

Operation:

1. Requires `Idle`.
2. Validates configuration and resets per-session statistics.
3. Initializes or reuses the controller.
4. Starts or reuses the configured ZeroMQ publisher.
5. Calls `Prepare()` and opens the mode-specific file.
6. Begins a publisher session.
7. Publishes `Acquiring` or `Armed`.
8. Calls SDK `Start()`.

### `stopStreaming`

```cpp
bool stopStreaming();
```

Arguments: none.

Returns `true` when cleanup succeeds and the session did not fail.

- Manual/active session: issues SDK `Stop()`.
- After issuing `Stop()`, waits up to five seconds for the stopped callback to
  drain any final samples before closing the output file.
- If that callback does not arrive, marks the session failed and releases the
  acquisition while the file is still open, preventing a late write to a
  closed file.
- PF1-completed session: skips a duplicate `Stop()`.
- All non-idle sessions: flushes the file, finalizes the live batch, and
  releases the prepared acquisition.
- The controller remains connected for the next triggered session.
- The publisher remains bound for the next triggered session.

### `isStreaming`

```cpp
bool isStreaming() const noexcept;
```

Returns `true` when state is `Armed` or `Acquiring`.

### Statistics and errors

```cpp
std::uint64_t valuesLogged() const noexcept;
std::uint64_t framesLogged() const noexcept;
std::uint64_t partialFrameValuesDiscarded() const noexcept;
std::uint64_t overrunCount() const noexcept;
std::uint64_t cacheOverflowCount() const noexcept;
std::string lastError() const;
ZmqStreamStats streamStats() const noexcept;
std::string lastStreamingError() const;
bool isStreamingPublisherRunning() const noexcept;
```

Arguments: none.

- `valuesLogged()` counts individual channel values.
- `framesLogged()` divides values by `channelCount`.
- `partialFrameValuesDiscarded()` reports a short final scan omitted so every
  logged and published frame retains all configured channels.
- Overrun/cache counts indicate data loss.
- `lastError()` returns a mutex-protected copy of the latest error.
- `streamStats()` reports lifetime publisher batching and loss counters.
- `lastStreamingError()` reports the publisher independently of DAQ errors.
- `isStreamingPublisherRunning()` tests whether the PUB worker remains healthy.

### `state`

```cpp
IdaqState state() const noexcept;
```

Returns the locally tracked lifecycle state without querying the hardware.

### `currentOutputPath`

```cpp
std::filesystem::path currentOutputPath() const;
```

Returns a mutex-protected copy of the path used by the current or most recently
completed session.

### `waitForSessionEnd`

```cpp
SessionEndReason waitForSessionEnd();
```

Arguments: none.

Triggered mode blocks on a condition variable until PF1 produces
`HardwareStopped` or an error produces `Failed`. Manual-mode use returns
`Failed` immediately and records an explanatory error.

## Callbacks

All callbacks use `BDAQCALL` and receive:

| Argument | Meaning |
|---|---|
| `sender` | SDK controller that emitted the event. |
| `args` | `BfdAiEventArgs`; `Count` is channel values, not frames. |
| `userParam` | `IdaqInterface*` supplied during registration. |

### `onDataReady`

Transitions triggered mode from `Armed` to `Acquiring`, then calls
`drainSamples()` for `args->Count`.

### `onStopped`

Drains tail values reported in `args->Count`, records that callback processing
is complete, and wakes cleanup waiters in both modes. In triggered mode it also
publishes `HardwareStopped` for `waitForSessionEnd()`.

It deliberately does not close files or release/dispose the SDK controller
because callbacks may execute on a driver-managed thread.

### `onOverrun` and `onCacheOverflow`

Increment their counters, mark the session failed, and wake a triggered-mode
waiter. The application stops instead of continuing to produce a known
incomplete file.

## Internal function reference

| Function | Arguments | Return | Operation |
|---|---|---|---|
| `initializeController()` | None | `bool` | Validates the DLL, creates the controller, registers callbacks, and performs one-time configuration. |
| `configureController()` | None | `bool` | Logs in, selects the device, loads the profile, validates channels, and applies scan/record settings. |
| `configureTriggers()` | None | `bool` | Applies `SignalNone` for Manual mode or the shared PFP debounce plus PF0/PF1 start/stop settings for triggered mode. |
| `openSessionFile()` | None | `bool` | Opens the fixed Manual file or a unique triggered file and stores its path. |
| `makeTriggeredOutputPath()` | None | `path` | Produces an arm-time name with millisecond precision and a collision suffix. |
| `drainSamples(controller, count)` | Controller and channel-value count | `bool` | Calls `GetData()`, writes scaled doubles, then queues the same values for live publication. |
| `markSessionFailed(message, streamReason)` | Error message and live-session reason | `void` | Stores the error, sets `Failed`, records the stream outcome, and notifies the condition variable. |
| `releaseAcquisition()` | None | `void` | Calls `Release()` but preserves controller/login/handlers for fast re-arm. |
| `disposeController()` | None | `void` | Removes handlers, releases, logs out, disposes, and clears flags. |
| `check(code, operation)` | SDK result and operation name | `bool` | Converts failing DAQNavi results into readable `lastError()` text. |
| `setError(message)` | Error message | `void` | Replaces `lastError_` under `errorMutex_`. |
| `closeOutputFile()` | None | `void` | Waits for callback writing, flushes, closes, and marks flush failure. |
| `describeError(code)` | SDK error code | `string` | Formats hexadecimal and DAQNavi enum text. |

## Synchronization and ownership

| Member | Purpose |
|---|---|
| `state_` | Atomic acquisition state. |
| `sessionMutex_` | Protects `currentOutputPath_` and condition-variable waiting. |
| `sessionCondition_` | Wakes the triggered main loop after PF1/failure and wakes manual cleanup after the stopped callback. |
| `stoppedCallbackComplete_` | Confirms that final stopped-callback samples have been drained before file closure. |
| `errorMutex_` | Protects `lastError_`. |
| `callbackMutex_` | Serializes data draining with file closure and SDK release. |
| `fileMutex_` | Protects `outputFile_`. |
| `dataStreamer_` | Owns live batching, its queue, and the publisher worker. |
| `prepared_` | Records whether SDK `Release()` is needed. |
| `loggedIn_` | Records whether SDK `Logout()` is needed. |
| `handlersRegistered_` | Records whether callbacks must be removed. |

When both callback and file locks are required, the order is always:

```text
callbackMutex_ -> fileMutex_
```

`sessionMutex_` and `errorMutex_` are not held while calling the DAQ SDK.
The publisher queue is entered only after `fileMutex_` has been released.

## Output files

Manual mode uses the configured fixed filename and truncates it on start.

Triggered mode creates one file per PF0/PF1 session:

```text
data\vi_daq_20260729_143052_137.bin
data\vi_daq_20260729_143052_137_001.bin
```

The timestamp is local arm time, not the exact PF0 hardware time.

### Binary layout

DAQNavi scaled `double` values are written directly in frame-major,
channel-interleaved order:

```text
frame 0: ch0, ch1, ch2, ch3, ch4, ch5, ch6, ch7
frame 1: ch0, ch1, ch2, ch3, ch4, ch5, ch6, ch7
```

For eight channels:

```text
frame size = 8 channels * 8 bytes = 64 bytes
frame count = file size / 64
```

The file contains no header, channel count, sample rate, start time, or error
markers.

DAQ callback boundaries and stop edges can occur between channel scans. The
logger carries such values into the next callback and writes only complete
frames. At session end, a remaining short tail is counted and discarded, so a
completed eight-channel file is always divisible by 64 bytes.

## Parsing collected data

Summary:

```powershell
python tests\parse_daq_data.py data\vi_daq_20260729_143052_137.bin `
    --channels 8 `
    --sample-rate 10000 `
    --summary-only
```

CSV:

```powershell
python tests\parse_daq_data.py data\vi_daq_20260729_143052_137.bin `
    --channels 8 `
    --sample-rate 10000 `
    --output tests\vi_daq_20260729_143052_137.csv
```

The parser reconstructs `time_s` as `frame_index / sample_rate`; this is not a
hardware timestamp.

The parser also supports files made by older logger versions. It warns and
ignores only an incomplete final channel frame. Pass `--strict-frames` to
reject such a legacy file instead.

## Build and runtime

### Linux

On a new Ubuntu x86-64 workstation, copy the source project, including
`profile/`, and run the following from `IDAQ974-VIControl` in a terminal:

```bash
./install-ubuntu-deps.sh
```

This installs the C++20 toolchain, CMake, Ninja, cppzmq, ZeroMQ, JSON headers,
and build prerequisites for the vendor driver. Install the proprietary
[Advantech DAQNavi Linux SDK and driver](https://www.advantech.com/en-eu/support/details/driver?id=1-LXHFQJ)
separately. Use the 64-bit installer for the target system and check its
release notes for kernel compatibility. For the 20261016 package the command
is `sudo ./DAQ_Linux_20261016_64bit.run silent install usbidaq edgeclient`.
With Secure Boot enabled, the kernel must trust the signatures on
`biokernbase` and `bioidaq` before they can load. CMake uses the SDK header
in `/opt/advantech/inc` and the library in `/opt/advantech/libs`.

In CLion, open this directory and reload the Debug CMake profile with Ninja.
System packages are discovered automatically. The equivalent terminal build is:

```bash
cmake -S . -B cmake-build-debug -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build cmake-build-debug --parallel
ctest --test-dir cmake-build-debug --output-on-failure
```

The C++ smoke test uses a local ZeroMQ connection and can run before driver
enrollment or hardware setup. When the DAQ drivers, Ethernet client service,
and chassis are ready, start the acquisition program with `./cmake-build-debug/VI_AutoAcq`.
It reads the profile beside the executable and writes relative output filenames
in the directory from which you launch it.

### Windows

Configure with the vcpkg toolchain and the Visual Studio x64 triplet.

```powershell
cmake -S . -B cmake-build-debug -G Ninja `
  -DCMAKE_TOOLCHAIN_FILE=C:/path/to/vcpkg/scripts/buildsystems/vcpkg.cmake `
  -DVCPKG_TARGET_TRIPLET=x64-windows
cmake --build cmake-build-debug --parallel
ctest --test-dir cmake-build-debug --output-on-failure
```

Runtime requirements:

- Windows
- Advantech DAQNavi runtime with matching architecture
- `biodaq.dll` in the Windows DLL search path
- vcpkg packages `zeromq`, `cppzmq`, and `nlohmann-json` at build time
- Reachable iDAQ-974 managed edge
- iDAQ-841 description/BID matching Navigator

The source profile should be saved through Navigator. The build copies it into
the executable's `profile` directory.
