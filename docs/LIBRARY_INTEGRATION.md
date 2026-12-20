# Integrating vi_daq

## Link the CMake target

Use the source target for a new C++20 caller:

```cmake
add_subdirectory(/path/to/IDAQ974-VIControl vi-daq-build)
target_link_libraries(my_recorder PRIVATE vi_daq)
```

The target exposes the library headers and, on Linux, the DAQNavi SDK include directory. It carries the link dependencies for DAQNavi, cppzmq/ZeroMQ, and Threads. The build also requires nlohmann JSON. Keep the vendor runtime available on the target host. A caller that imports `libvi_daq.a` needs matching headers, a compatible C++ toolchain, and those link dependencies explicitly. AcquisitionController shows the archive-import approach. [Controller CMake](../../AcquisitionController/CMakeLists.txt)

## Record one software-controlled session

This example takes a Navigator profile path and an unused destination file on a mounted SSD. Adjust the chassis and module identifiers to match the device.

```cpp
#include "idaq_interface.h"

#include <chrono>
#include <iostream>
#include <thread>

int main(int argc, char** argv) {
    if (argc != 3) {
        std::cerr << "Usage: my_recorder PROFILE NEW_OUTPUT_FILE\n";
        return 1;
    }

    IdaqConfig config;
    config.serverName = L"IDAQ974Bid00";
    config.deviceDescription = L"iDAQ-841,BID#1";
    config.profilePath = std::filesystem::path(argv[1]).wstring();
    config.outputPath = argv[2];
    config.acquisitionMode = AcquisitionMode::Manual;
    IdaqInterface daq(config);

    if (!daq.startStreaming()) {
        std::cerr << daq.lastError() << '\n';
        return 1;
    }

    std::this_thread::sleep_for(std::chrono::seconds(2));
    if (!daq.stopStreaming()) {
        std::cerr << daq.lastError() << '\n';
        return 1;
    }

    std::cout << daq.framesLogged() << " complete scans\n";
}
```

For a hardware-gated recording, use `Pfp0Gate`, set `triggeredOutputDirectory` and `triggeredOutputPrefix`, and let `startStreaming()` arm the device. After a confirmed arm, signal the external gate, call `waitForSessionEnd()`, then call `stopStreaming()` to close the file. The wait has no timeout or cancellation API. [Acquisition modes](acquisition_modes.md)

## Ownership, threads, and errors

- **Configuration.** `IdaqInterface` stores the configuration by value. A caller can release its copy after construction. Software mode uses the same output path on every start of that object and opens it with truncation. Use a new object when a new run needs a different fixed path.
- **Session and SDK.** One instance owns one DAQNavi controller, its callback registrations, one active file, and its optional publisher. It retains the SDK controller across completed sessions. When the object is destroyed, it stops and releases its acquisition, unregisters callbacks, closes the connection, and stops the publisher. Call `stopStreaming()` explicitly to check finalization errors.
- **Threading.** Serialize initialization, start, wait, stop, and destruction on the application owner thread. The SDK calls back on its own thread. Read status, counts, and copied telemetry while the instance remains alive. Final counts become stable after stop. Read the error string and its classification together from the lifecycle owner if you need both.
- **Preflight and errors.** `initializeIdle()` applies the connection and baseline acquisition settings without preparing, opening a file, or starting capture. It reuses a configured handle. Use a fresh instance when you need a fresh login check. SDK and file failures normally use `false` and `lastError()`. Ordinary C++ exceptions such as allocation failures can propagate from operations without a `noexcept` declaration.
- **Memory.** Public DAQ paths, error strings, and telemetry are returned by value. The caller owns those copies and never frees vendor buffers. Direct users of `ZmqDataStreamer::enqueueSamples()` pass a borrowed span that must stay valid for the call. The publisher copies accepted samples.

## Read live V/I averages

Set `averageWindowScans` to a nonzero number before constructing the DAQ. At 10,000 scans/s, 1,000 scans produce one mean per channel per 100 ms of nominal acquisition. Poll `latestScanAverage()` from your application. It returns an independent copy of the latest complete, non-overlapping window of logged scans. Intermediate windows can be replaced before a slow reader observes them.

`sequence` starts at 1 for each session and changes when a new average is published. `receivedAt` is a host steady-clock timestamp from sample processing. Use it to check freshness. It gives no hardware timing for camera alignment. The values use the original channel units and order. No result is available until a full window completes, and a partial final window is omitted.

## Coordinate with another device

For an external clock consumer, select software start and enable `exportSampleClockOnPfp1`. Arm the downstream device while its input clock is idle. Continue servicing it during DAQ shutdown, then give it the final `framesLogged()` count in **complete scans**. The caller owns the downstream pulse divisor, edge selection, exposure, clock input electrical interface, and frame acceptance policy. The library handles only DAQ acquisition and recording. [Clock verification](HARDWARE_VERIFICATION.md#check-pfp1-clock-output) · [C350 Case 2 example](../../C350CameraControl/docs/ImplementationSpec/FUNCTIONAL_SPEC.md#12-case-2--daq-sample-clock-on-line0)
