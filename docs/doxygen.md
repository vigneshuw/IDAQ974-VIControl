# Public API reference

The maintained reference lives with the declarations in [idaq_interface.h](../src/idaq_interface.h), [acquisition_mode.h](../src/acquisition_mode.h), [scan_averages.h](../src/scan_averages.h), and [zmq_data_streamer.h](../src/zmq_data_streamer.h). Start with [Library integration](LIBRARY_INTEGRATION.md) for build, usage, and lifecycle examples.

Install Doxygen if you want browsable HTML. Configure and build from the project root:

```sh
cmake -S . -B cmake-build-debug -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build cmake-build-debug --target doxygen-docs
```

Open `cmake-build-debug/doxygen/html/index.html`. The HTML and warning log follow the chosen CMake build directory. If CMake configured before Doxygen was installed, reconfigure to create the target.

The generated class pages cover the public interfaces and their contracts. Keep usage walkthroughs in the guides. Keep brief descriptions, parameters, return values, relevant exception behavior, preconditions, and ownership rules beside the declarations.
