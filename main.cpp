#include "idaq_interface.h"

#include <chrono>
#include <filesystem>
#include <iostream>
#include <string_view>

/**
 * @file main.cpp
 * @brief Configures and runs manual or PF0/PF1 DAQ acquisition.
 *
 * File logging is always enabled. The optional ZeroMQ publisher mirrors
 * successfully logged values to a local analysis process without controlling
 * the DAQ lifecycle.
 */

namespace {

/**
 * @brief Locates runtime assets copied beside the executable.
 *
 * Resolving from the executable avoids depending on CLion's working directory
 * when locating the Navigator profile.
 */
std::filesystem::path executableDirectory() {
#ifdef _WIN32
    std::wstring executablePath(32768, L'\0');
    const DWORD length = GetModuleFileNameW(
        nullptr,
        executablePath.data(),
        static_cast<DWORD>(executablePath.size()));

    if (length == 0 || length == executablePath.size()) {
        return std::filesystem::current_path();
    }

    executablePath.resize(length);
    return std::filesystem::path(executablePath).parent_path();
#else
    std::error_code error;
    const auto executable = std::filesystem::read_symlink("/proc/self/exe", error);
    return error ? std::filesystem::current_path() : executable.parent_path();
#endif
}

/** @brief Prints DAQ session counters and lifetime publisher counters. */
void printSessionStatistics(const IdaqInterface& daq) {
    const ZmqStreamStats stream = daq.streamStats();
    std::cout
        << "Logged " << daq.framesLogged() << " frames ("
        << daq.valuesLogged() << " channel values).\n"
        << "Incomplete final-frame values discarded: "
        << daq.partialFrameValuesDiscarded() << '\n'
        << "DAQ overruns: " << daq.overrunCount()
        << ", cache overflows: " << daq.cacheOverflowCount() << '\n'
        << "ZeroMQ batches formed: " << stream.batchesFormed
        << ", published: " << stream.batchesPublished
        << ", dropped: " << stream.batchesDropped
        << ", send errors: " << stream.sendErrors << '\n';

    const std::string streamingError = daq.lastStreamingError();
    if (!streamingError.empty()) {
        std::cout << "Last ZeroMQ error: " << streamingError << '\n';
    }
}

/**
 * @brief Distinguishes confirmed DAQ data loss from other failures.
 * @return 2 after overrun/cache overflow, otherwise 1.
 */
int acquisitionFailureExitCode(const IdaqInterface& daq) {
    return daq.overrunCount() != 0 || daq.cacheOverflowCount() != 0 ? 2 : 1;
}

} // namespace

int main(int argc, char** argv) {
    IdaqConfig config;

    // Match these values to the names shown by Advantech Navigator.
    config.serverName = L"IDAQ974Bid00";
    config.deviceDescription = L"iDAQ-841,BID#1";
    config.profilePath =
        (executableDirectory() / "profile" / "VI_daq_profile.xml").wstring();

    config.startChannel = 0;
    config.channelCount = 8;
    config.sectionLength = 1024;
    config.clockRate = 10000.0;

    // Default to a hardware-gated session with the PFP1 output disabled.
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--software") config.acquisitionMode = AcquisitionMode::Manual;
        else if (arg == "--pfp1-clock") config.exportSampleClockOnPfp1 = true;
        else {
            std::cerr << "Usage: VI_AutoAcq [--software] [--pfp1-clock]\n";
            return arg == "--help" ? 0 : 1;
        }
    }

    // Both PFP inputs share this hardware debounce time. A 50 ms
    // filter rejects brief welding-environment glitches while leaving ample
    // margin for the 200 ms start and stop pulses.
    config.pfpNoiseFilterBlockTimeSeconds = 0.050;

    config.outputPath = "daq_data.bin";
    config.triggeredOutputDirectory = "data";
    config.triggeredOutputPrefix = "vi_daq";

    if (config.acquisitionMode == AcquisitionMode::Manual) {
        std::cout
                << "Starting manual iDAQ streaming...\n"
                << "Press Enter to start...";
        std::cin.get();

        // Get the filename
        std::string filename;
        std::cout << "Enter filename [vi_data.bin]:";
        std::getline(std::cin, filename);
        if (filename.empty()) {
            filename = "vi_data.bin";
        }
        // set the output path for data save
        config.outputPath = filename;
    }

    // File logging remains enabled in every mode. This optional PUB stream
    // sends non-overlapping 100 ms batches to a local analysis application.
    config.streaming.enabled = false;
    config.streaming.endpoint = "tcp://127.0.0.1:5555";
    config.streaming.topic = "vi_daq.samples.v1";
    config.streaming.batchDuration = std::chrono::milliseconds(100);
    config.streaming.maxQueuedBatches = 20;
    config.streaming.sendHighWaterMark = 20;

    IdaqInterface daq(config);

    if (config.acquisitionMode == AcquisitionMode::Manual) {
        // Manual mode owns exactly one session. Enter is the application-level
        // stop request; stopStreaming performs callback/file finalization.

        if (!daq.startStreaming()) {
            std::cerr
                << "Unable to start acquisition: " << daq.lastError()
                << '\n';
            return 1;
        }

        std::cout
            << "Streaming to " << daq.currentOutputPath().string() << ".\n"
            << "The file contains interleaved 64-bit floating-point samples "
               "in channel order.\n"
            << "Press Enter to stop.\n";
        std::cin.get();

        const bool stoppedCleanly = daq.stopStreaming();

        std::cout << "Manual streaming stopped.\n";
        printSessionStatistics(daq);

        if (!stoppedCleanly) {
            std::cerr
                << "Acquisition ended with an error: " << daq.lastError()
                << '\n';
            return acquisitionFailureExitCode(daq);
        }

        return 0;
    }

    std::uint64_t sessionNumber = 1;
    // Triggered mode keeps the controller and ZeroMQ endpoint alive while each
    // completed session receives a new file and publisher session ID.
    for (;;) {
        std::cout << "Arming triggered session " << sessionNumber << "...\n";
        if (!daq.startStreaming()) {
            std::cerr
                << "Unable to arm acquisition: " << daq.lastError() << '\n';
            return 1;
        }

        std::cout
            << "Output: " << daq.currentOutputPath().string() << '\n'
            << "ARMED: PFP0 rising starts; PFP0 falling stops this session.\n";

        const SessionEndReason reason = daq.waitForSessionEnd();
        const bool stoppedCleanly = daq.stopStreaming();

        std::cout
            << "Triggered session " << sessionNumber << " finalized: "
            << daq.currentOutputPath().string() << '\n';
        printSessionStatistics(daq);

        if (reason == SessionEndReason::Failed || !stoppedCleanly) {
            std::cerr
                << "Triggered acquisition ended with an error: "
                << daq.lastError() << '\n';
            return acquisitionFailureExitCode(daq);
        }

        ++sessionNumber;
    }
}
