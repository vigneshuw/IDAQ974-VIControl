# iDAQ-974 V/I Library — Functional Specification

**Project** · Smart Melting / Self-Driving Lab (UW–Madison)  
**Component** · `vi_daq`, the C++ voltage and current acquisition and recording library  
**Host** · Edge PC (HP Z2 Mini G1i, Ubuntu), source root `~/SmartMelting/Firmware/IDAQ974-VIControl`  
**Status** · Linux build, driver setup, and live Case 2 acquisition verified. Case 1 gate acceptance and exact Case 2 clock timing remain pending.

## 1. Purpose and scope

`vi_daq` acquires voltage and current signals from the Advantech iDAQ-841 in an Ethernet-connected iDAQ-974 chassis. It records complete multichannel scans as binary data on the Edge PC SSD. The standalone `VI_AutoAcq` executable exercises the same library that AcquisitionController links alongside `c350`.

- **v1** · Software start and stop over Ethernet, PFP0 rising/falling gate, optional PFP1 sample-clock output, binary recording, and session diagnostics.
- **Case 2 integration** · AcquisitionController coordinates melt cycles and writes shared run metadata. Exact frame-to-scan timing remains an acceptance item.
- **Deferred** · Adaptive control and live analysis. ZeroMQ publishing is available as an optional data feed and defaults to off.

## 2. Hardware and host baseline

| Item | Baseline | Verification |
|---|---|---|
| Chassis and input module | Ethernet iDAQ-974, iDAQ-841 with eight analog inputs | Project hardware configuration |
| SDK identifiers | `IDAQ974Bid00` and `iDAQ-841,BID#1` | Standalone defaults. Match to the bench hardware. |
| Sampling | Channels 0–7 at 10,000 scans/s, or 10 kS/s per channel | Requested configuration. Measure on hardware. |
| PFP0 | Programmable timing input used for the gate | Routing implemented. Edge behavior requires bench verification. |
| PFP1 | Optional AI clock output. The disabled setting skips output configuration. | Routing implemented. Frequency and pulse count require bench verification. |
| Linux | Ubuntu 26.04.1 x86-64, kernel `7.0.0-44-generic`, DAQNavi package `20261016_64bit` | Signed `biokernbase` and `bioidaq` loaded. Both DAQNavi services running. |

The PLC signal must be conditioned for the iDAQ PFP input. The C350 Case 1 wiring uses a 24 V PLC output and a level shifter on the DAQ branch. See the hardware setup references before connecting either clock or gate wiring. [Acquisition and wiring notes](../acquisition_modes.md) · [C350 functional specification](../../../C350CameraControl/docs/ImplementationSpec/FUNCTIONAL_SPEC.md)

## 3. Synchronization model

### 3.1 Case 1 — Shared PLC gate, independent clocks

Arm the DAQ, arm the camera, then issue the PLC gate. PFP0 rising starts the DAQ in hardware and PFP0 falling requests hardware stop. The camera handles the same PLC interval through its own gate path. Each device uses its own clock.

The DAQ reconstructs relative sample time as `scan_index / sample_rate_hz`. The filename records host arm time. The binary file contains neither a measured PFP0 edge timestamp nor absolute per-scan timestamps. Use a reference visible to both devices to measure start offset and drift if image-to-scan alignment is required.

### 3.2 Case 2 — DAQ sample clock on camera Line0

AcquisitionController receives cycle start and end through Moxa. It arms the camera with the DAQ clock stopped, starts the DAQ over Ethernet, and routes PFP1 to camera Line0 through the appropriate interface. At cycle end it stops the DAQ, then drains and finalizes the camera with the DAQ's complete scan count.

At a verified 10,000 rising edges/s and camera divisor 100, the target is 100 frames/s. Acceptance requires one PFP1 edge per recorded scan, the first frame trigger at pulse 100, and counter reset across runs. Exposure delay is a separate measurement. See the C350 Case 2 specification for the camera-side recording and count checks. [C350 Case 2](../../../C350CameraControl/docs/ImplementationSpec/FUNCTIONAL_SPEC.md#12-case-2--daq-sample-clock-on-line0)

## 4. Architecture

| Component | Responsibility |
|---|---|
| `VI_AutoAcq` | Load standalone defaults, select acquisition mode, and report session results |
| `IdaqInterface` | Own the DAQNavi controller, configure and arm acquisition, drain samples, and finalize binary output |
| DAQNavi callbacks | Read available samples, assemble complete scans, and write them to the binary file |
| `ZmqDataStreamer` | Queue logged scans when enabled and publish them from a separate worker |

The current VI recorder writes from the DAQNavi callback path. Throughput testing must therefore include driver overrun and cache-overflow checks with the intended SSD. The application thread owns session lifecycle calls. Keep controller release and disposal on that thread.

## 5. Functional requirements

| ID | Requirement |
|---|---|
| DAQ-1 | Connect via DAQNavi to the selected Ethernet chassis and AI module. Load the profile before applying runtime overrides. Report setup and SDK errors to the caller. |
| DAQ-2 | In software mode, disable hardware triggers. Start and stop through `startStreaming()` and `stopStreaming()` over the DAQNavi connection. |
| DAQ-3 | In gate mode, use PFP0 as the source for both trigger junctions after each `Prepare()`. Use rising start and falling stop, with zero additional scan delay by default. Fail arming if the routes cannot be confirmed. |
| DAQ-4 | Software acquisition preserves pin directions when clock export is disabled. With export enabled, preserve PFP0 and set only PFP1 to the AI clock output. Verify its route and direction before starting. |
| DAQ-5 | Assemble complete scans across SDK read boundaries. Append scans in channel order and report the number of final incomplete values discarded. |
| DAQ-6 | On hardware stop, wait for the final callback to drain before reporting `HardwareStopped`. On software stop, wait up to five seconds for that callback and release acquisition before closing the file if the callback fails to complete. |
| DAQ-7 | Report complete scans, logged channel values, incomplete final values, overruns, cache overflows, and the last error. Treat known acquisition or file failures as a failed session. |
| DAQ-8 | Keep binary recording usable with ZeroMQ disabled. When enabled, enqueue successfully written scans and handle subscriber pressure in the publisher worker. Publisher setup failures are reported during session startup. |

### 5.1 Acquisition modes and defaults

| Mode | Standalone arguments | Start | Stop |
|---|---|---|---|
| `Pfp0Gate` (default) | None | PFP0 rising | PFP0 falling |
| `Manual` | `--software` | Edge PC command | Edge PC command |
| `Pf0StartPf1Stop` | Library configuration | PFP0 rising by default | PFP1 rising by default |

Add `--pfp1-clock` to either standalone mode to request clock output. The legacy two-pin mode reserves PFP1 for stopping and rejects clock export. Arm with PFP0 low and apply the rising edge after the program reports `ARMED`. The standalone hardware modes request a 50 ms filter. The library configuration defaults to 10 ms. Treat the filter as part of the timing configuration and use a gate pulse comfortably longer than it.

## 6. Public API and session lifecycle

| API | Role |
|---|---|
| `IdaqConfig` | Device, profile, sampling, trigger, output path, and publisher settings |
| `startStreaming()` | Prepare hardware, open the file, then start software acquisition or arm a hardware session |
| `waitForSessionEnd()` | Wait in hardware-triggered mode for `HardwareStopped` or `Failed` |
| `initializeIdle()` | Connect and apply the baseline without preparing a session or opening a file |
| `latestScanAverage()` | Copy the last complete logged-scan average when enabled |
| `stopStreaming()` | Stop when needed, finalize output, release the acquisition, and return to `Idle` |
| `state()`, `currentOutputPath()`, `lastError()` | Report session status and diagnostics |
| `framesLogged()`, `valuesLogged()`, `partialFrameValuesDiscarded()`, `overrunCount()`, `cacheOverflowCount()` | Report recording and loss counts |

Software sessions go from `Idle` to `Acquiring`, then return to `Idle` after cleanup. Hardware sessions go from `Idle` to `Armed`, transition to `Acquiring` on the first data-ready callback, and reach `HardwareStopped` after the stop callback drains. Call `stopStreaming()` to finalize before re-arming. Keep lifecycle calls serialized. A cancellable hardware wait is an integration item.

## 7. On-disk format

- **Format** · Headerless little-endian IEEE 754 binary64 values in scan-major order. Each scan contains one value for each configured channel in increasing channel order. Eight channels require **64 bytes per scan** and about **0.64 MB/s** at 10,000 scans/s.
- **Values** · DAQNavi-scaled analog input voltages. Apply engineering calibration downstream. The current mapping pairs CH0–CH3 (electrode voltage) with CH4–CH7 (electrode current).
- **Paths** · Software mode uses the supplied `outputPath` and truncates an existing file at that path. Hardware mode creates a timestamped file under `triggeredOutputDirectory`, which is `data/` in the standalone tool. Arming opens the file, so an unused arm can leave an empty file.
- **Readback** · Use `tests/parse_daq_data.py` with the recording's channel count and sample rate. `--strict-frames` rejects an incomplete trailing scan.

## 8. Build and deployment

Build `vi_daq` as a C++20 static CMake target and link it into `VI_AutoAcq` or another CMake consumer. Install the Ubuntu build packages with `install-ubuntu-deps.sh` and install the Advantech DAQNavi SDK and driver separately. The CLI build copies the profile into `profile/` beside the executable. On the Edge PC, both DAQNavi services and the required driver modules must be running before hardware tests. [Linux setup and dependency instructions](../../README.md#build-on-ubuntu)

## 9. Conventions shared with the C350 library

AcquisitionController owns the shared `run_id`, SSD run directory, and `run.json`. Use `vi.bin` for the VI data and `camera/` for the camera files. See the controller recording guide for the current manifest and alignment workflow. Keep the clock settings, channel order, loss counts, and completion status with the recording. The standalone recorder currently writes the binary file and reports counts through the API and CLI. [C350 shared conventions](../../../C350CameraControl/docs/ImplementationSpec/FUNCTIONAL_SPEC.md#9-conventions-shared-with-the-daq-library)

## 10. Implementation plan and verification

| Phase | Acceptance check | Status |
|---|---|---|
| Linux foundation | Clean CLion Debug build from system packages and DAQNavi. Static library links into a separate CMake consumer. ZeroMQ test passes. | Verified |
| Driver and service setup | Both kernel modules load with Secure Boot enabled. Both DAQNavi services run. | Verified |
| Software acquisition | Run `VI_AutoAcq --software`. Record about 10 s to a new absolute SSD filename. Verify the file is `framesLogged() × 64` bytes at eight channels, with roughly 100,000 scans and zero overruns or cache overflows. | Software capture verified with AcquisitionController. Standalone procedure remains a bench check. |
| PFP0 gate | Use a known high interval, verify start and finalization on the respective edges, then repeat after re-arm and verify two valid files. | Pending bench test |
| PFP1 timing | With `--pfp1-clock`, measure the expected 100 µs period at 10 kHz. Check clock idle/stop behavior and compare rising-edge counts with recorded scans. Record the pin state with clock export disabled and after a prior clock-export run. | Pending bench test |
| Combined recording | Check gate alignment for Case 1 or camera frame count and counter phase for Case 2. Exercise both writers on the intended SSD and check both streams for loss. | Case 2 paired arc-off recording verified through the PLC HMI. Exact frame-to-scan timing and Case 1 gate alignment remain open. See the [commissioning results](../../../AcquisitionController/docs/CASE2_COMMISSIONING.md). |

## 11. Open items

- Confirm that the installed Ethernet firmware and driver retain the PFP0 start and stop routing through `Start()` across repeated arms.
- Measure PFP0 filter latency and PFP1 edge count and phase on the actual hardware before assigning camera frames to scan indices.
- Add caller-selected output paths for hardware-gated cycles, a cancellable wait, and the metadata handoff required by the shared run directory.
