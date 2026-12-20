# IDAQ974-VIControl

C++20 library for recording voltage and current inputs from an Advantech iDAQ-841 in an Ethernet-connected iDAQ-974 chassis. CMake builds the static target `vi_daq` (`libvi_daq.a`) and the standalone recorder `VI_AutoAcq`. The library can record on its own or export a sample clock to another device. The application that links it owns cycle coordination and any camera settings.

## Documentation

| Guide | Use it for |
|---|---|
| [Library integration](docs/LIBRARY_INTEGRATION.md) | Link from another CMake project, record one session, and manage resource lifetimes |
| [Public API](docs/doxygen.md) | Generate Doxygen HTML or read the annotated public headers |
| [Acquisition modes](docs/acquisition_modes.md) | Software control, PFP0 gating, legacy triggers, and PFP1 clock export |
| [Recording format](docs/RECORDING_FORMAT.md) | Interpret, validate, and export the raw binary file |
| [Hardware verification](docs/HARDWARE_VERIFICATION.md) | Install the vendor SDK, check the Linux services, and verify capture and clock timing |
| [ZeroMQ streaming](docs/zeromq_streaming.md) | Optional live publication, wire format, and Python subscribers |
| [Functional specification](docs/ImplementationSpec/FUNCTIONAL_SPEC.md) | Requirements, Smart Melting integration, and bench acceptance status |

## Build on Ubuntu

From this directory, run `./install-ubuntu-deps.sh` to install the build tools and apt dependencies. Install the proprietary DAQNavi SDK and driver separately. CMake finds the SDK header and shared library under `/opt/advantech` by default. [DAQNavi installation and verification](docs/HARDWARE_VERIFICATION.md#install-the-advantech-sdk)

```sh
cmake -S . -B cmake-build-debug -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build cmake-build-debug --parallel
ctest --test-dir cmake-build-debug --output-on-failure
```

CTest runs a ZeroMQ loopback test without DAQ hardware. For CLion, open this directory as a CMake project and use the Debug profile. The build copies the Navigator profile next to the executable under `profile/`.

### First capture

Run `./cmake-build-debug/VI_AutoAcq --software`. Press Enter at the start prompt, enter a new absolute filename on a writable SSD, then press Enter to stop the capture. The default device identifiers are in [main.cpp](main.cpp). With no arguments, the tool arms the PFP0 gate and uses the working directory's `data/` folder. Add `--pfp1-clock` when the bench test calls for the sample-clock output.

### Windows

Use a Visual Studio x64 C++20 toolchain, CMake 3.20 or later, the [vcpkg manifest](vcpkg.json), and the matching DAQNavi runtime. Configure with `-DCMAKE_TOOLCHAIN_FILE=C:/path/to/vcpkg/scripts/buildsystems/vcpkg.cmake` and `-DVCPKG_TARGET_TRIPLET=x64-windows`. Put `biodaq.dll` on the application's DLL search path. The deployment and verification instructions here target the Linux Edge PC.

## Project layout

- `src/` holds the library API and implementation.
- `profile/` holds the Navigator profile used by the standalone recorder.
- `tests/` holds the loopback test, binary parser, and optional Python analysis tools.
- `docs/` holds the maintained guides and Doxygen configuration.
