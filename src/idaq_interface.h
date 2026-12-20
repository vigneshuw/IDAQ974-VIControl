#ifndef VI_AUTOACQ_IDAQ_INTERFACE_H
#define VI_AUTOACQ_IDAQ_INTERFACE_H

#if defined(__MINGW32__)
// Advantech's Windows header uses the MSVC-specific __int64 keyword.
#define __int64 long long
#endif

#include "acquisition_mode.h"
#ifdef _WIN32
#include "windows/bdaqctrl.h"
#else
#include <bdaqctrl.h>
#endif
#include "zmq_data_streamer.h"
#include "scan_averages.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

/**
 * @file idaq_interface.h
 * @brief Public configuration, recording, and session status API for vi_daq.
 */

/**
 * @brief Describes the current lifecycle state of one acquisition session.
 */
enum class IdaqState {
    Idle,             ///< No acquisition is prepared or running.
    Armed,            ///< Waiting for the configured hardware start edge.
    Acquiring,        ///< Samples are being acquired and written.
    HardwareStopped,  ///< The hardware stop edge completed capture; cleanup is pending.
    Failed            ///< A DAQ or file operation failed.
};

/**
 * @brief Reports why waitForSessionEnd() returned.
 */
enum class SessionEndReason {
    HardwareStopped,  ///< The hardware stop trigger completed capture.
    Failed            ///< A DAQ, buffer, or file error ended the wait.
};

/**
 * @brief Configuration for the iDAQ connection and acquisition.
 *
 * The DAQNavi profile is loaded first. Channel, clock, record, and trigger
 * values in this structure are then applied as intentional runtime overrides.
 */
struct IdaqConfig {
    // Connection and DAQNavi profile.
    std::wstring serverName; ///< DAQNavi server name for Ethernet login.
    std::wstring deviceDescription; ///< DAQNavi analog-input device identifier.
    std::wstring profilePath; ///< Navigator profile path. Empty skips profile load.
    int moduleIndex{0}; ///< DAQNavi module index.

    // Acquisition mode chosen by the application.
    AcquisitionMode acquisitionMode{AcquisitionMode::Pfp0Gate}; ///< Session start and stop policy.
    bool exportSampleClockOnPfp1{false}; ///< Configure PFP1 as an AI clock output when enabled.

    // Manual mode writes to this fixed path and truncates an existing file.
    std::filesystem::path outputPath{"daq_data.bin"}; ///< Output file in software mode.

    // Hardware-triggered modes create a timestamped file when armed.
    std::filesystem::path triggeredOutputDirectory{"."}; ///< Output directory in hardware modes.
    std::string triggeredOutputPrefix{"vi_daq"}; ///< Prefix for timestamped filenames.

    // Source and edge fields apply to legacy mode. Both modes use the delays.
    Automation::BDaq::SignalDrop startTriggerSource{
        Automation::BDaq::SigPFP0}; ///< Legacy start source.
    Automation::BDaq::SignalDrop stopTriggerSource{
        Automation::BDaq::SigPFP1}; ///< Legacy stop source.
    Automation::BDaq::ActiveSignal startTriggerEdge{
        Automation::BDaq::RisingEdge}; ///< Legacy start edge.
    Automation::BDaq::ActiveSignal stopTriggerEdge{
        Automation::BDaq::RisingEdge}; ///< Legacy stop edge.
    int startTriggerDelayCount{0}; ///< Scans to delay hardware start.
    int stopTriggerDelayCount{0}; ///< Scans to delay hardware stop.

    // Shared hardware debounce time for the iDAQ chassis PFP inputs. DAQNavi
    // expresses this value in seconds; 10 ms safely accepts a 200 ms pulse.
    double pfpNoiseFilterBlockTimeSeconds{0.010}; ///< Shared PFP filter time in seconds.

    // Analog-input scan and driver-buffer settings.
    int startChannel{0}; ///< First physical channel.
    int channelCount{8}; ///< Number of values per complete scan.
    int sectionLength{4096}; ///< Scans per SDK record section.
    double clockRate{10000.0}; ///< Requested scans per second.

    // Optional local PUB stream; binary file logging always remains enabled.
    ZmqStreamerConfig streaming; ///< Optional publisher settings.
    std::size_t averageWindowScans{0}; ///< Zero disables the live scan averages.
};

/**
 * @brief Owns one iDAQ connection and one acquisition session at a time.
 *
 * @details Owns the SDK controller, callback registrations, output file,
 * and optional publisher. Configuration is stored by value. SDK resources
 * are released by the instance. Returned strings, paths, and telemetry
 * snapshots are caller-owned values.
 *
 * Serialize lifecycle operations and keep the instance alive for every call.
 * Status and telemetry can be read during acquisition. Call stopStreaming()
 * to check finalization before destroying the instance.
 *
 * @code{.cpp}
 * config.acquisitionMode = AcquisitionMode::Manual;
 * IdaqInterface daq(config);  // config includes a device and a new output path
 * if (!daq.startStreaming()) throw std::runtime_error(daq.lastError());
 * // Keep the session running until your application requests stop.
 * if (!daq.stopStreaming()) throw std::runtime_error(daq.lastError());
 * @endcode
 */
class IdaqInterface {
public:
    /**
     * @brief Stores the configuration used for all sessions.
     * @param config Settings copied or moved into the instance.
     * @throws std::bad_alloc If required allocations fail.
     */
    explicit IdaqInterface(IdaqConfig config);

    /**
     * @brief Stops an active session and releases all DAQ resources.
     */
    ~IdaqInterface();

    IdaqInterface(const IdaqInterface&) = delete;
    IdaqInterface& operator=(const IdaqInterface&) = delete;

    /**
     * @brief Starts a manual acquisition or arms a triggered session.
     *
     * @pre The instance is idle. Manual mode opens outputPath with truncation.
     * @return true when the SDK accepts start or arm. On false, inspect lastError().
     * @throws std::bad_alloc If required allocations fail.
     */
    bool startStreaming();

    /**
     * @brief Applies the baseline DAQNavi configuration without starting capture.
     * @return true when initialization succeeds or a configured handle is reused.
     *         On false, inspect lastError().
     */
    bool initializeIdle();

    /**
     * @brief Reads the latest complete window of logged-scan averages.
     * @return An owned snapshot, or std::nullopt if disabled or no window is complete.
     * @throws std::bad_alloc If allocating the copy fails.
     */
    [[nodiscard]] std::optional<DaqScanAverage> latestScanAverage() const;

    /**
     * @brief Stops if necessary, flushes the file, and releases the session.
     *
     * A hardware-stopped session goes directly to finalization. The controller login
     * remains active so triggered mode can arm the next session quickly. When
     * Stop() is issued, this function waits for the driver's stopped callback
     * to drain any final samples before it closes the output file.
     *
     * @return true when cleanup completed without an acquisition error.
     */
    bool stopStreaming();

    /**
     * @brief Tests whether a session is armed or acquiring.
     * @return true for Armed or Acquiring; false for all other states.
     */
    [[nodiscard]] bool isStreaming() const noexcept;

    /** @return Number of interleaved channel values written this session. */
    [[nodiscard]] std::uint64_t valuesLogged() const noexcept;

    /** @return Number of complete multi-channel frames written this session. */
    [[nodiscard]] std::uint64_t framesLogged() const noexcept;

    /** @return Final values discarded because they did not complete a frame. */
    [[nodiscard]] std::uint64_t partialFrameValuesDiscarded() const noexcept;

    /** @return Number of driver overrun events in this session. */
    [[nodiscard]] std::uint64_t overrunCount() const noexcept;

    /** @return Number of driver cache-overflow events in this session. */
    [[nodiscard]] std::uint64_t cacheOverflowCount() const noexcept;

    /** @return A copy of the most recent error description. */
    [[nodiscard]] std::string lastError() const;

    /** @return Whether the last failure was in device login, selection, or communication. */
    [[nodiscard]] bool lastErrorWasConnectionFailure() const;

    /** @return The current acquisition lifecycle state. */
    [[nodiscard]] IdaqState state() const noexcept;

    /** @return The fixed or generated path used by the current/last session. */
    [[nodiscard]] std::filesystem::path currentOutputPath() const;

    /**
     * @brief Waits for completion or failure in a hardware-triggered session.
     * @pre A hardware session has been successfully armed. The wait is unbounded.
     * @return HardwareStopped after the hardware stop, or Failed after an error.
     *         Manual mode returns Failed and sets lastError().
     */
    [[nodiscard]] SessionEndReason waitForSessionEnd();

    /** @return Lifetime counters from the asynchronous ZeroMQ publisher. */
    [[nodiscard]] ZmqStreamStats streamStats() const noexcept;

    /** @return The most recent ZeroMQ setup, queue, or send error. */
    [[nodiscard]] std::string lastStreamingError() const;

    /** @return true when the enabled ZeroMQ PUB worker is bound and healthy. */
    [[nodiscard]] bool isStreamingPublisherRunning() const noexcept;

private:
    using ErrorCode = Automation::BDaq::ErrorCode;
    using BfdAiEventArgs = Automation::BDaq::BfdAiEventArgs;
    using Int32 = Automation::BDaq::int32;
    using WaveformAiCtrl = Automation::BDaq::WaveformAiCtrl;

    /**
     * @brief Reads and logs newly available samples.
     * @param sender WaveformAiCtrl that owns the pending driver data.
     * @param args Event details; Count is channel values, not frames.
     * @param userParam IdaqInterface instance registered with the SDK.
     */
    static void BDAQCALL onDataReady(
        void* sender,
        BfdAiEventArgs* args,
        void* userParam);

    /**
     * @brief Marks the current session failed after driver data loss.
     * @param sender Unused SDK controller pointer.
     * @param args Unused event details.
     * @param userParam IdaqInterface instance registered with the SDK.
     */
    static void BDAQCALL onOverrun(
        void* sender,
        BfdAiEventArgs* args,
        void* userParam);

    /**
     * @brief Marks the session failed after the driver cache overflows.
     * @param sender Unused SDK controller pointer.
     * @param args Unused event details.
     * @param userParam IdaqInterface instance registered with the SDK.
     */
    static void BDAQCALL onCacheOverflow(
        void* sender,
        BfdAiEventArgs* args,
        void* userParam);

    /**
     * @brief Drains tail samples and reports completion after a hardware stop or Stop().
     * @param sender WaveformAiCtrl that owns any final driver data.
     * @param args Event details; Count may contain unwritten tail values.
     * @param userParam IdaqInterface instance registered with the SDK.
     */
    static void BDAQCALL onStopped(
        void* sender,
        BfdAiEventArgs* args,
        void* userParam);

    /**
     * @brief Creates, connects, configures, and subscribes the DAQ controller.
     *
     * An existing controller is reused between triggered sessions.
     */
    bool initializeController();

    /**
     * @brief Loads general scan settings and runtime overrides.
     * @return true if all requested DAQ properties were accepted.
     */
    bool configureController();

    /**
     * @brief Applies Manual or PF0/PF1 behavior after profile loading.
     * @return true when the selected mode is supported and configured.
     */
    bool configureTriggers();
    bool configurePfpPins();

    /**
     * @brief Chooses and opens the output file for the next session.
     * @return true when the destination is writable and the file is open.
     */
    bool openSessionFile();

    /**
     * @brief Reads pending SDK values and appends them to the binary file.
     * @param controller SDK controller that owns the pending buffer.
     * @param count Number of channel values to consume, not frame count.
     * @return true when every available value was read and written.
     */
    bool drainSamples(WaveformAiCtrl* controller, Int32 count);

    /**
     * @brief Stores an error, enters Failed, and wakes a waiting thread.
     * @param message Human-readable DAQ or file error.
     * @param streamReason Reason reported in the ZeroMQ session_end message.
     */
    void markSessionFailed(
        std::string message,
        ZmqSessionEndReason streamReason =
            ZmqSessionEndReason::DaqFailure);

    /**
     * @brief Releases only the prepared acquisition for quick re-arming.
     */
    void releaseAcquisition();

    /** @brief Removes handlers, logs out, and disposes the controller. */
    void disposeController();

    /** @return A unique arm-time filename for a triggered session. */
    std::filesystem::path makeTriggeredOutputPath() const;

    bool check(ErrorCode code, const char* operation, bool connectionOperation = false);
    void setError(std::string message, bool connectionFailure = false);
    void closeOutputFile();
    static std::string describeError(ErrorCode code);

    IdaqConfig config_;
    ZmqDataStreamer dataStreamer_;
    DaqScanAverages scanAverages_;
    WaveformAiCtrl* controller_{nullptr};
    std::vector<double> sampleBuffer_;
    // Driver callbacks may end between channel scans. Values are assembled
    // here so the file and ZeroMQ stream receive complete frames only.
    std::vector<double> frameAssemblyBuffer_;
    std::ofstream outputFile_;

    std::atomic<IdaqState> state_{IdaqState::Idle};

    mutable std::mutex sessionMutex_;
    std::condition_variable sessionCondition_;
    std::filesystem::path currentOutputPath_;

    mutable std::mutex errorMutex_;

    // Lock ordering when more than one lock is required:
    // callbackMutex_ -> fileMutex_. sessionMutex_ and errorMutex_ are not held
    // while calling the DAQ SDK. The publisher is called only after
    // fileMutex_ is released.
    std::mutex callbackMutex_;
    std::mutex fileMutex_;
    std::string lastError_;
    bool lastErrorWasConnectionFailure_ = false;

    std::atomic<bool> acquisitionFailed_{false};
    // Set only after onStopped() has finished draining its final sample count.
    // stopStreaming() waits on this flag before closing the session file.
    std::atomic<bool> stoppedCallbackComplete_{false};
    std::atomic<ZmqSessionEndReason> streamEndReason_{
        ZmqSessionEndReason::Completed};
    std::atomic<std::uint64_t> valuesLogged_{0};
    std::atomic<std::uint64_t> partialFrameValuesDiscarded_{0};
    std::atomic<std::uint64_t> overruns_{0};
    std::atomic<std::uint64_t> cacheOverflows_{0};

    bool handlersRegistered_{false};
    bool loggedIn_{false};
    bool prepared_{false};
};

#endif // VI_AUTOACQ_IDAQ_INTERFACE_H
