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
 * @brief Public configuration and lifecycle API for VI_AutoAcq.
 *
 * IdaqInterface owns the DAQNavi controller, separates the persistent
 * controller lifetime from individual acquisition sessions, and writes raw
 * double-precision channel values to a binary file. The application selects
 * either immediate manual acquisition or PF0-start/PF1-stop acquisition
 * through IdaqConfig::acquisitionMode.
 */

/**
 * @brief Describes the current lifecycle state of one acquisition session.
 */
enum class IdaqState {
    Idle,             ///< No acquisition is prepared or running.
    Armed,            ///< Waiting for the PF0 start edge.
    Acquiring,        ///< Samples are being acquired and written.
    HardwareStopped,  ///< PF1 stopped acquisition; cleanup is still pending.
    Failed            ///< A DAQ or file operation failed.
};

/**
 * @brief Reports why waitForSessionEnd() returned.
 */
enum class SessionEndReason {
    HardwareStopped,  ///< The PF1 stop trigger completed the session.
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
    std::wstring serverName;
    std::wstring deviceDescription;
    std::wstring profilePath;
    int moduleIndex{0};

    // Acquisition mode chosen by the application.
    AcquisitionMode acquisitionMode{AcquisitionMode::Pfp0Gate};
    bool exportSampleClockOnPfp1{false};

    // Manual mode writes to this fixed path and truncates an existing file.
    std::filesystem::path outputPath{"daq_data.bin"};

    // Triggered mode creates a new timestamped file for every PF0/PF1 cycle.
    std::filesystem::path triggeredOutputDirectory{"."};
    std::string triggeredOutputPrefix{"vi_daq"};

    // Hardware-trigger routing and edge selection.
    Automation::BDaq::SignalDrop startTriggerSource{
        Automation::BDaq::SigPFP0};
    Automation::BDaq::SignalDrop stopTriggerSource{
        Automation::BDaq::SigPFP1};
    Automation::BDaq::ActiveSignal startTriggerEdge{
        Automation::BDaq::RisingEdge};
    Automation::BDaq::ActiveSignal stopTriggerEdge{
        Automation::BDaq::RisingEdge};
    int startTriggerDelayCount{0};
    int stopTriggerDelayCount{0};

    // Shared hardware debounce time for the iDAQ chassis PFP inputs. DAQNavi
    // expresses this value in seconds; 10 ms safely accepts a 200 ms pulse.
    double pfpNoiseFilterBlockTimeSeconds{0.010};

    // Analog-input scan and driver-buffer settings.
    int startChannel{0};
    int channelCount{8};
    int sectionLength{4096};
    double clockRate{10000.0};

    // Optional local PUB stream; binary file logging always remains enabled.
    ZmqStreamerConfig streaming;
    std::size_t averageWindowScans{0}; ///< Zero disables the live scan averages.
};

/**
 * @brief Owns one iDAQ connection and one acquisition session at a time.
 *
 * @details The object keeps the DAQNavi controller logged in while individual
 * sessions are prepared, started, finalized, and released. Manual sessions
 * start immediately and use a fixed output path. Triggered sessions arm on
 * startStreaming(), begin on PF0, end on PF1, and use a unique timestamped
 * path. Successfully logged values can also be copied to an asynchronous
 * ZeroMQ publisher. Driver callbacks perform bounded sample draining and
 * publish lifecycle state; application-thread functions own file finalization
 * and DAQ cleanup.
 */
class IdaqInterface {
public:
    /**
     * @brief Stores the configuration used for all sessions.
     * @param config Connection, sampling, output, and trigger settings.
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
     * Manual mode begins sampling immediately. Pf0StartPf1Stop mode waits for
     * PF0 after the controller has been started.
     *
     * @return true when the optional publisher and DAQ controller were
     *         started or armed successfully.
     */
    bool startStreaming();

    /** Check DAQNavi login and apply the configuration while acquisition is idle. */
    bool initializeIdle();

    /** Most recent full window of logged scans, if available this session. */
    [[nodiscard]] std::optional<DaqScanAverage> latestScanAverage() const;

    /**
     * @brief Stops if necessary, flushes the file, and releases the session.
     *
     * A PF1-stopped session is not stopped a second time. The controller login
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
     * @brief Waits for PF1 or a session failure in triggered mode.
     *
     * Calling this in Manual mode returns Failed immediately and records an
     * explanatory error instead of blocking forever.
     *
     * @return HardwareStopped after PF1, or Failed after an error/misuse.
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
     * @brief Drains tail samples and reports completion after PF1 or Stop().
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
