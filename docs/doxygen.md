# Generating the Doxygen Reference

## What the generated reference explains

Doxygen turns the comments in `lib/idaq_interface.h` and
`lib/idaq_interface.cpp` into a browsable class reference. The generated pages
cover:

- `IdaqInterface` ownership and lifecycle.
- `IdaqConfig` connection, sampling, file, and trigger settings.
- `AcquisitionMode`, `IdaqState`, and `SessionEndReason`.
- Every public operation, including its arguments, return value, and behavior.
- Private setup, callback, synchronization, file, and cleanup functions that a
  maintainer needs to understand.
- `ZmqDataStreamer`, its batching configuration, session metadata, and
  publisher counters.
- The manual and PF0/PF1 guides in this documentation directory.

The generated reference complements
[Acquisition modes](acquisition_modes.md): the class pages describe the C++ API,
while the acquisition guide describes wiring and operator sequencing.

## Generate the HTML

Doxygen must be installed and available on `PATH` when CMake configures the
project. From `DaqSystem/VI_AutoAcq`, configure and generate the reference:

```powershell
cmake -S . -B cmake-build-debug
cmake --build cmake-build-debug --target doxygen-docs
```

Open:

```text
cmake-build-debug/doxygen/html/index.html
```

The exact directory follows the selected CMake build directory. Generated HTML
and warning logs are build artifacts; the maintained sources are the comments,
Markdown files, and `docs/Doxyfile.in`.

If the `doxygen-docs` target is unavailable, install Doxygen and run the CMake
configure command again. The C++ application can still be built normally
without Doxygen.

## Class lifecycle at a glance

`IdaqInterface` keeps the DAQNavi controller available across sessions but
prepares and releases acquisition resources for each output file:

1. `startStreaming()` validates configuration, initializes or reuses the
   controller, prepares acquisition, opens a file, and starts or arms the DAQ.
2. Driver callbacks drain pending values and publish state changes. They never
   dispose the controller because they can run on a driver-managed thread.
3. In triggered mode, `waitForSessionEnd()` waits for PF1 or a reported failure.
4. `stopStreaming()` synchronizes with callbacks, closes the file, releases the
   prepared acquisition, and returns the session to `Idle`.
5. The destructor stops any remaining session and disposes the persistent
   controller.

Use `state()` and `isStreaming()` for non-blocking status checks,
`currentOutputPath()` to report the active or most recently completed file, and
`lastError()` after an operation reports failure.

## Maintaining the comments

Keep the header comments synchronized with behavior whenever the API changes:

- Add `@brief` to every public type and function.
- Add `@param` for every argument and `@return` when a function returns a value.
- Explain state transitions, ownership, profile-versus-code precedence, callback
  restrictions, and lock ordering where they matter.
- Avoid comments that only repeat the C++ statement.

Build `doxygen-docs` after changes and inspect
`doxygen-warnings.log` in the CMake build directory. Warnings are intentionally
reported without failing the documentation build so SDK-related declarations
can be reviewed separately.
