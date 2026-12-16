#include "idaq_interface.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <iomanip>
#include <limits>
#include <sstream>
#include <system_error>
#include <utility>

/**
 * @file idaq_interface.cpp
 * @brief Implements DAQNavi acquisition, file logging, and live publication.
 */

using namespace Automation::BDaq;

namespace {

// A missing driver callback must not leave application shutdown blocked
// forever. On timeout, the acquisition is released before the file is closed
// so no later callback can write into a closed session.
constexpr auto StoppedCallbackTimeout = std::chrono::seconds(5);

// The iDAQ-900 chassis specification permits PFP debounce times from 40 ns to
// 84 ms. Keep validation here so an incorrect unit (for example, 10 instead
// of 0.010 seconds) is rejected before the DAQ is armed.
constexpr double MinimumPfpNoiseFilterSeconds = 40e-9;
constexpr double MaximumPfpNoiseFilterSeconds = 84e-3;

} // namespace

IdaqInterface::IdaqInterface(IdaqConfig config)
    : config_(std::move(config)),
      dataStreamer_(config_.streaming) {}

IdaqInterface::~IdaqInterface() {
    // Stop first so callbacks finish while both the file and publisher still
    // exist. Dispose SDK resources next, then drain the publisher worker.
    stopStreaming();
    disposeController();
    dataStreamer_.stop();
}

bool IdaqInterface::initializeIdle() {
    if (state_.load() != IdaqState::Idle) {
        setError("DAQ initialization requires an idle session.");
        return false;
    }
    return initializeController();
}

std::optional<DaqScanAverage> IdaqInterface::latestScanAverage() const {
    return scanAverages_.latest();
}

bool IdaqInterface::startStreaming() {
    if (state_.load() != IdaqState::Idle) {
        setError("A DAQ acquisition session is already active.");
        return false;
    }

    if (config_.exportSampleClockOnPfp1 &&
        config_.acquisitionMode == AcquisitionMode::Pf0StartPf1Stop) {
        setError("PFP1 cannot be both the legacy stop input and a clock output.");
        return false;
    }
    if (config_.deviceDescription.empty()) {
        setError("The DAQ device description is empty.");
        return false;
    }
    if (config_.channelCount <= 0 || config_.sectionLength <= 0 ||
        config_.startChannel < 0 || config_.clockRate <= 0.0 ||
        config_.startTriggerDelayCount < 0 ||
        config_.stopTriggerDelayCount < 0) {
        setError(
            "Invalid channel, section length, clock-rate, or trigger-delay "
            "configuration.");
        return false;
    }
    if (config_.channelCount >
        std::numeric_limits<int>::max() / config_.sectionLength) {
        setError("The requested acquisition buffer is too large.");
        return false;
    }
    if (config_.acquisitionMode != AcquisitionMode::Manual &&
        config_.triggeredOutputPrefix.empty()) {
        setError("The triggered output filename prefix is empty.");
        return false;
    }
    if (config_.acquisitionMode != AcquisitionMode::Manual &&
        (!std::isfinite(config_.pfpNoiseFilterBlockTimeSeconds) ||
         config_.pfpNoiseFilterBlockTimeSeconds <
             MinimumPfpNoiseFilterSeconds ||
         config_.pfpNoiseFilterBlockTimeSeconds >
             MaximumPfpNoiseFilterSeconds)) {
        setError(
            "The PFP noise-filter block time must be between 40 ns and "
            "84 ms, expressed in seconds.");
        return false;
    }

    {
        std::lock_guard lock(errorMutex_);
        lastError_.clear();
        lastErrorWasConnectionFailure_ = false;
    }
    acquisitionFailed_.store(false);
    stoppedCallbackComplete_.store(false);
    streamEndReason_.store(ZmqSessionEndReason::Completed);
    if (config_.averageWindowScans)
        scanAverages_.reset(static_cast<std::size_t>(config_.channelCount),
                            config_.averageWindowScans);
    valuesLogged_.store(0);
    partialFrameValuesDiscarded_.store(0);
    overruns_.store(0);
    cacheOverflows_.store(0);
    sampleBuffer_.assign(
        static_cast<std::size_t>(config_.channelCount) *
            static_cast<std::size_t>(config_.sectionLength),
        0.0);
    frameAssemblyBuffer_.clear();
    frameAssemblyBuffer_.reserve(
        sampleBuffer_.size() +
        static_cast<std::size_t>(config_.channelCount - 1));

    if (!initializeController()) {
        state_.store(IdaqState::Failed);
        return false;
    }

    // Bind once and retain the publisher across triggered sessions, mirroring
    // the persistent DAQ controller lifetime.
    if (!dataStreamer_.start()) {
        setError(
            "Cannot start the ZeroMQ publisher: " +
            dataStreamer_.lastError());
        state_.store(IdaqState::Failed);
        return false;
    }

    if (!check(controller_->Prepare(), "WaveformAiCtrl::Prepare")) {
        state_.store(IdaqState::Failed);
        releaseAcquisition();
        return false;
    }
    prepared_ = true;

    if (!configurePfpPins() || !openSessionFile()) {
        state_.store(IdaqState::Failed);
        releaseAcquisition();
        return false;
    }

    if (!dataStreamer_.beginSession({
            currentOutputPath(),
            config_.acquisitionMode,
            config_.startChannel,
            config_.channelCount,
            config_.clockRate})) {
        setError(
            "Cannot begin the ZeroMQ session: " +
            dataStreamer_.lastError());
        state_.store(IdaqState::Failed);
        const std::filesystem::path failedPath = currentOutputPath();
        closeOutputFile();
        releaseAcquisition();

        if (config_.acquisitionMode != AcquisitionMode::Manual &&
            valuesLogged_.load() == 0 && !failedPath.empty()) {
            std::error_code removeError;
            std::filesystem::remove(failedPath, removeError);
        }
        return false;
    }

    // Publish the expected state before Start because the driver may invoke a
    // callback immediately after the controller is started.
    state_.store(
        config_.acquisitionMode == AcquisitionMode::Manual
            ? IdaqState::Acquiring
            : IdaqState::Armed);

    if (!check(controller_->Start(), "WaveformAiCtrl::Start")) {
        state_.store(IdaqState::Failed);
        streamEndReason_.store(ZmqSessionEndReason::StartFailure);
        const std::filesystem::path failedPath = currentOutputPath();
        closeOutputFile();
        dataStreamer_.endSession(
            ZmqSessionEndReason::StartFailure, framesLogged());
        releaseAcquisition();

        // Only remove a file created for a triggered session that never
        // acquired data. Existing user files are never selected in this mode.
        if (config_.acquisitionMode != AcquisitionMode::Manual &&
            valuesLogged_.load() == 0 && !failedPath.empty()) {
            std::error_code removeError;
            std::filesystem::remove(failedPath, removeError);
        }
        return false;
    }

    return true;
}

bool IdaqInterface::stopStreaming() {
    const IdaqState current = state_.load();
    if (current == IdaqState::Idle) {
        return !acquisitionFailed_.load();
    }

    bool success = true;
    const bool hardwareAlreadyStopped =
        current == IdaqState::HardwareStopped;
    const bool shouldIssueStop =
        controller_ != nullptr && prepared_ && !hardwareAlreadyStopped;

    // PF1 has already stopped the acquisition before HardwareStopped is
    // published, so sending Stop again is unnecessary and may be rejected.
    if (shouldIssueStop) {
        success = check(controller_->Stop(), "WaveformAiCtrl::Stop");
        if (!success) {
            streamEndReason_.store(ZmqSessionEndReason::DaqFailure);
        } else {
            // Stop() can return before the driver's stopped callback runs.
            // That callback may contain the final samples, so keep the file
            // and publisher session open until it has finished draining them.
            std::unique_lock sessionLock(sessionMutex_);
            const bool callbackCompleted = sessionCondition_.wait_for(
                sessionLock,
                StoppedCallbackTimeout,
                [this] { return stoppedCallbackComplete_.load(); });
            sessionLock.unlock();

            if (!callbackCompleted) {
                success = false;
                if (!acquisitionFailed_.load()) {
                    markSessionFailed(
                        "Timed out waiting for the DAQ stopped callback; "
                        "the acquisition was released before closing the "
                        "output file.");
                }
            }
        }
    }

    if (shouldIssueStop && !stoppedCallbackComplete_.load()) {
        // A failed Stop or missing callback cannot prove that callback work is
        // finished. Release while the file is still open to quiesce the SDK
        // before normal file and publisher cleanup continues.
        releaseAcquisition();
    }

    closeOutputFile();
    // closeOutputFile synchronizes with the callback mutex, so the publisher
    // accumulator now contains every value successfully written this session.
    dataStreamer_.endSession(
        streamEndReason_.load(), framesLogged());
    releaseAcquisition();
    state_.store(IdaqState::Idle);

    return success && !acquisitionFailed_.load();
}

bool IdaqInterface::isStreaming() const noexcept {
    const IdaqState current = state_.load();
    return current == IdaqState::Armed || current == IdaqState::Acquiring;
}

std::uint64_t IdaqInterface::valuesLogged() const noexcept {
    return valuesLogged_.load();
}

std::uint64_t IdaqInterface::framesLogged() const noexcept {
    if (config_.channelCount <= 0) {
        return 0;
    }
    return valuesLogged_.load() /
           static_cast<std::uint64_t>(config_.channelCount);
}

std::uint64_t IdaqInterface::partialFrameValuesDiscarded() const noexcept {
    return partialFrameValuesDiscarded_.load();
}

std::uint64_t IdaqInterface::overrunCount() const noexcept {
    return overruns_.load();
}

std::uint64_t IdaqInterface::cacheOverflowCount() const noexcept {
    return cacheOverflows_.load();
}

std::string IdaqInterface::lastError() const {
    std::lock_guard lock(errorMutex_);
    return lastError_;
}

bool IdaqInterface::lastErrorWasConnectionFailure() const {
    std::lock_guard lock(errorMutex_);
    return lastErrorWasConnectionFailure_;
}

IdaqState IdaqInterface::state() const noexcept {
    return state_.load();
}

std::filesystem::path IdaqInterface::currentOutputPath() const {
    std::lock_guard lock(sessionMutex_);
    return currentOutputPath_;
}

SessionEndReason IdaqInterface::waitForSessionEnd() {
    if (config_.acquisitionMode == AcquisitionMode::Manual) {
        setError(
            "waitForSessionEnd is only valid in hardware-triggered mode.");
        return SessionEndReason::Failed;
    }

    std::unique_lock lock(sessionMutex_);
    // Callbacks never perform cleanup. They only publish a terminal state and
    // wake this application thread, which safely finalizes SDK/file resources.
    sessionCondition_.wait(lock, [this] {
        const IdaqState current = state_.load();
        return current == IdaqState::HardwareStopped ||
               current == IdaqState::Failed;
    });

    return state_.load() == IdaqState::HardwareStopped
               ? SessionEndReason::HardwareStopped
               : SessionEndReason::Failed;
}

ZmqStreamStats IdaqInterface::streamStats() const noexcept {
    return dataStreamer_.stats();
}

std::string IdaqInterface::lastStreamingError() const {
    return dataStreamer_.lastError();
}

bool IdaqInterface::isStreamingPublisherRunning() const noexcept {
    return dataStreamer_.isRunning();
}

void BDAQCALL IdaqInterface::onDataReady(
    void* sender,
    BfdAiEventArgs* args,
    void* userParam) {
    if (sender == nullptr || args == nullptr || userParam == nullptr) {
        return;
    }

    auto* self = static_cast<IdaqInterface*>(userParam);

    // The SDK does not expose a separate "PF0 occurred" event. The first
    // available data is therefore the software-visible transition to active
    // acquisition.
    if (self->config_.acquisitionMode !=
        AcquisitionMode::Manual) {
        IdaqState expected = IdaqState::Armed;
        self->state_.compare_exchange_strong(
            expected, IdaqState::Acquiring);
    }

    self->drainSamples(
        static_cast<WaveformAiCtrl*>(sender), args->Count);
}

void BDAQCALL IdaqInterface::onOverrun(
    void*,
    BfdAiEventArgs*,
    void* userParam) {
    if (userParam == nullptr) {
        return;
    }

    auto* self = static_cast<IdaqInterface*>(userParam);
    self->overruns_.fetch_add(1);
    self->markSessionFailed(
        "The DAQ reported an acquisition overrun; sample data was lost.");
}

void BDAQCALL IdaqInterface::onCacheOverflow(
    void*,
    BfdAiEventArgs*,
    void* userParam) {
    if (userParam == nullptr) {
        return;
    }

    auto* self = static_cast<IdaqInterface*>(userParam);
    self->cacheOverflows_.fetch_add(1);
    self->markSessionFailed(
        "The DAQ reported a cache overflow; sample data was lost.");
}

void BDAQCALL IdaqInterface::onStopped(
    void* sender,
    BfdAiEventArgs* args,
    void* userParam) {
    if (sender == nullptr || args == nullptr || userParam == nullptr) {
        return;
    }

    auto* self = static_cast<IdaqInterface*>(userParam);

    // SDK callbacks may execute on a driver-managed thread. Drain the final
    // values here, but never release or dispose the controller from a callback.
    const bool drainSucceeded =
        args->Count <= 0 ||
        self->drainSamples(
            static_cast<WaveformAiCtrl*>(sender), args->Count);

    // Signal both acquisition modes only after final sample handling is done.
    // In Manual mode this prevents stopStreaming() from closing the file while
    // a stopped callback is still pending on the driver thread.
    self->stoppedCallbackComplete_.store(true);

    if (self->config_.acquisitionMode !=
            AcquisitionMode::Manual &&
        drainSucceeded &&
        self->state_.load() != IdaqState::Failed) {
        self->state_.store(IdaqState::HardwareStopped);
    }

    self->sessionCondition_.notify_all();
}

bool IdaqInterface::initializeController() {
    if (controller_ != nullptr) {
        return true;
    }

    // 1. Validate the runtime before creating any SDK-owned objects.
#ifdef _WIN32
    HMODULE library = LoadLibraryW(L"biodaq.dll");
    if (library == nullptr) {
        setError(
            "Cannot load biodaq.dll. Install the Advantech DAQNavi driver and "
            "make sure its architecture matches this application.");
        return false;
    }
    const bool hasInitializer =
        GetProcAddress(library, "AdxDaqNaviLibInitialize") != nullptr;
    FreeLibrary(library);
    if (!hasInitializer) {
        setError("biodaq.dll does not export AdxDaqNaviLibInitialize.");
        return false;
    }
#endif

    // 2. Create the waveform controller.
    controller_ = WaveformAiCtrl::Create();
    if (controller_ == nullptr) {
        setError("WaveformAiCtrl::Create failed.");
        return false;
    }

    // 3. Register callbacks before starting any acquisition.
    controller_->addDataReadyHandler(&IdaqInterface::onDataReady, this);
    controller_->addOverrunHandler(&IdaqInterface::onOverrun, this);
    controller_->addCacheOverflowHandler(
        &IdaqInterface::onCacheOverflow, this);
    controller_->addStoppedHandler(&IdaqInterface::onStopped, this);
    handlersRegistered_ = true;

    // Steps 4-7 login, select, load the profile, and apply runtime overrides.
    if (!configureController()) {
        disposeController();
        return false;
    }

    return true;
}

bool IdaqInterface::configureController() {
    // 4. Login is required for the Ethernet-connected iDAQ-974.
    if (!config_.serverName.empty()) {
        if (!check(
                controller_->Login(config_.serverName.c_str()),
                "WaveformAiCtrl::Login", true)) {
            return false;
        }
        loggedIn_ = true;
    }

    // 5. Select the iDAQ module with write access so all properties can change.
    const DeviceInformation device(
        config_.deviceDescription.c_str(),
        ModeWrite,
        config_.moduleIndex);
    if (!check(
            controller_->setSelectedDevice(device),
            "WaveformAiCtrl::setSelectedDevice", true)) {
        return false;
    }

    // 6. Load the Navigator profile as the baseline device configuration.
    if (!config_.profilePath.empty() &&
        !check(
            controller_->LoadProfile(config_.profilePath.c_str()),
            "WaveformAiCtrl::LoadProfile")) {
        return false;
    }

    AiFeatures* features = controller_->getFeatures();
    if (features != nullptr) {
        const int maximumChannels = features->getChannelCountMax();
        if (config_.startChannel + config_.channelCount > maximumChannels) {
            std::ostringstream message;
            message << "Requested channels " << config_.startChannel << '-'
                    << (config_.startChannel + config_.channelCount - 1)
                    << ", but the selected device exposes "
                    << maximumChannels << " analog-input channels.";
            setError(message.str());
            return false;
        }
    }

    Conversion* conversion = controller_->getConversion();
    Record* record = controller_->getRecord();
    if (conversion == nullptr || record == nullptr) {
        setError("The selected device does not expose waveform-AI settings.");
        return false;
    }

    // 7. Application values intentionally override their profile equivalents.
    if (!check(
            conversion->setChannelStart(config_.startChannel),
            "Conversion::setChannelStart") ||
        !check(
            conversion->setChannelCount(config_.channelCount),
            "Conversion::setChannelCount") ||
        (config_.exportSampleClockOnPfp1 &&
         !check(conversion->setClockSource(SigInternalClock), "Conversion::setClockSource")) ||
        !check(
            conversion->setClockRate(config_.clockRate),
            "Conversion::setClockRate") ||
        !check(record->setSectionCount(0), "Record::setSectionCount") ||
        !check(
            record->setSectionLength(config_.sectionLength),
            "Record::setSectionLength")) {
        return false;
    }

    return configureTriggers();
}

bool IdaqInterface::configurePfpPins() {
    if (config_.acquisitionMode == AcquisitionMode::Manual) {
        auto* conversion = controller_->getConversion();
        auto* record = controller_->getRecord();
        if (!conversion || !record || !controller_->getTrigger() || !controller_->getTrigger1() ||
            controller_->getTrigger()->getSource() != SignalNone ||
            controller_->getTrigger1()->getSource() != SignalNone ||
            conversion->getClockSource() != SigInternalClock ||
            conversion->getChannelStart() != config_.startChannel ||
            conversion->getChannelCount() != config_.channelCount ||
            conversion->getClockRate() != config_.clockRate ||
            record->getSectionLength() != config_.sectionLength ||
            record->getSectionCount() != 0 || record->getCycles() != 1) {
            setError("Prepared AI settings differ from the software-start acquisition profile.");
            return false;
        }
        if (!config_.exportSampleClockOnPfp1) return true;
    }
    auto* device = controller_->getDevice();
    auto* pins = device ? device->getProgrammableSignals() : nullptr;
    if (!pins || pins->getLength() == 0) {
        setError("DAQNavi did not expose the chassis programmable pins.");
        return false;
    }
    std::vector<SignalDirection> directions(pins->getLength());
    if (!check(device->getProgrammableSignalsDirection(pins->getLength(), directions.data()),
               "DeviceCtrl::getProgrammableSignalsDirection")) {
        return false;
    }
    int pfp1 = -1;
    for (int i = 0; i < pins->getLength(); ++i) {
        if (pins->getItem(i) == SigPFP1) pfp1 = i;
    }
    if (pfp1 < 0) {
        setError("DAQNavi did not expose PFP1.");
        return false;
    }
    // Prepare programs the iDAQ-841's trigger presets (start=PFP0, stop=PFP1).
    // Override the stop junction after each Prepare, before Start can arm it.
    if (config_.acquisitionMode == AcquisitionMode::Pfp0Gate) {
        if (!check(device->setRtEndpointXSource(SigTrgStrJunction, SigPFP0),
                   "Route PFP0 to the start-trigger junction") ||
            !check(device->setRtEndpointXSource(SigTrgStpJunction, SigPFP0),
                   "Route PFP0 to the stop-trigger junction")) {
            return false;
        }
        if (device->getRtEndpointXSource(SigTrgStpJunction) != SigPFP0 ||
            device->getRtEndpointXSource(SigTrgStrJunction) != SigPFP0) {
            setError("DAQNavi did not confirm PFP0 for both trigger junctions.");
            return false;
        }
    }
    if (!config_.exportSampleClockOnPfp1) return true;

    auto* sources = device->getRtEndpointXSupportedSources(SigPFP1);
    for (int i = 0; sources && i < sources->getLength(); ++i) {
        const auto source = sources->getItem(i);
        if (source != SigConvClkJunction && source != SigAiConvClock) continue;
        if (!check(device->setRtEndpointXSource(SigPFP1, source), "Route AI clock to PFP1")) {
            return false;
        }
        if (device->getRtEndpointXSource(SigPFP1) != source) {
            setError("DAQNavi did not confirm the PFP1 clock route.");
            return false;
        }
        directions[pfp1] = SigOutput;
        if (!check(device->setProgrammableSignalsDirection(pins->getLength(), directions.data()),
                   "Enable PFP1 clock output") ||
            !check(device->getProgrammableSignalsDirection(pins->getLength(), directions.data()),
                   "Read PFP1 clock direction")) return false;
        if (directions[pfp1] != SigOutput || device->getRtEndpointXSource(SigPFP1) != source) {
            setError("DAQNavi did not confirm PFP1 as the AI clock output.");
            return false;
        }
        return true;
    }
    setError("DAQNavi did not advertise an acquisition clock route to PFP1.");
    return false;
}

bool IdaqInterface::configureTriggers() {
    AiFeatures* features = controller_->getFeatures();
    const int triggerCount =
        features != nullptr ? features->getTriggerCount() : 0;

    // The profile supplies a useful Navigator baseline, but the selected C++
    // mode is authoritative so one profile can support both application paths.
    if (config_.acquisitionMode == AcquisitionMode::Manual) {
        if (triggerCount > 0) {
            Trigger* trigger = controller_->getTrigger();
            if (trigger != nullptr &&
                !check(
                    trigger->setSource(SignalNone),
                    "Trigger::setSource(SignalNone)")) {
                return false;
            }
        }
        if (triggerCount > 1) {
            Trigger* trigger1 = controller_->getTrigger1();
            if (trigger1 != nullptr &&
                !check(
                    trigger1->setSource(SignalNone),
                    "Trigger1::setSource(SignalNone)")) {
                return false;
            }
        }
        return true;
    }

    if (features == nullptr || triggerCount < 2) {
        setError(
            "Hardware-triggered mode requires a device with two AI triggers.");
        return false;
    }

    Trigger* trigger = controller_->getTrigger();
    Trigger* trigger1 = controller_->getTrigger1();
    if (trigger == nullptr || trigger1 == nullptr) {
        setError(
            "The selected device did not expose both AI trigger objects.");
        return false;
    }

    // PFP0 and PFP1 share one chassis-level debounce duration. getDevice()
    // returns an SDK-owned controller; this class must not dispose it. Apply
    // the filter after LoadProfile so the C++ trigger mode remains the final
    // authority over the profile's programmable-signal settings.
    DeviceCtrl* deviceController = controller_->getDevice();
    if (deviceController == nullptr) {
        setError(
            "The selected DAQ did not expose a device controller for the "
            "PFP noise filter.");
        return false;
    }
    if (!check(
            deviceController->setSignalNoiseFilterBlockTime(
                config_.pfpNoiseFilterBlockTimeSeconds),
            "DeviceCtrl::setSignalNoiseFilterBlockTime")) {
        return false;
    }

    const bool gate = config_.acquisitionMode == AcquisitionMode::Pfp0Gate;
    if (!check(
            trigger->setAction(DelayToStart),
            "Trigger::setAction(DelayToStart)") ||
        !check(
            trigger->setSource(gate ? SigPFP0 : config_.startTriggerSource),
            "Trigger::setSource(PF0)") ||
        !check(
            trigger->setDelayCount(config_.startTriggerDelayCount),
            "Trigger::setDelayCount") ||
        !check(
            trigger->setEdge(gate ? RisingEdge : config_.startTriggerEdge),
            "Trigger::setEdge") ||
        !check(
            trigger1->setAction(DelayToStop),
            "Trigger1::setAction(DelayToStop)") ||
        !check(
            trigger1->setSource(gate ? SigPFP1 : config_.stopTriggerSource),
            "Trigger1::setSource(stop pin)") ||
        !check(
            trigger1->setDelayCount(config_.stopTriggerDelayCount),
            "Trigger1::setDelayCount") ||
        !check(
            trigger1->setEdge(gate ? FallingEdge : config_.stopTriggerEdge),
            "Trigger1::setEdge")) {
        return false;
    }

    return true;
}

bool IdaqInterface::openSessionFile() {
    std::filesystem::path selectedPath;

    if (config_.acquisitionMode == AcquisitionMode::Manual) {
        selectedPath = config_.outputPath;
    } else {
        std::error_code directoryError;
        std::filesystem::create_directories(
            config_.triggeredOutputDirectory, directoryError);
        if (directoryError) {
            setError(
                "Cannot create triggered output directory " +
                config_.triggeredOutputDirectory.string() + ": " +
                directoryError.message());
            return false;
        }

        // The timestamp records when this session is armed, not the exact PF0
        // edge, because the edge is handled entirely inside the DAQ hardware.
        selectedPath = makeTriggeredOutputPath();
    }

    if (selectedPath.empty()) {
        setError("The selected DAQ output path is empty.");
        return false;
    }

    {
        std::lock_guard lock(sessionMutex_);
        currentOutputPath_ = selectedPath;
    }

    outputFile_.open(
        selectedPath,
        std::ios::binary | std::ios::out | std::ios::trunc);
    if (!outputFile_.is_open()) {
        setError("Cannot open output file: " + selectedPath.string());
        return false;
    }

    return true;
}

std::filesystem::path IdaqInterface::makeTriggeredOutputPath() const {
    using namespace std::chrono;

    const system_clock::time_point now = system_clock::now();
    const std::time_t time = system_clock::to_time_t(now);
    std::tm localTime{};
#ifdef _WIN32
    localtime_s(&localTime, &time);
#else
    localtime_r(&time, &localTime);
#endif

    const auto millisecondsPart =
        duration_cast<milliseconds>(now.time_since_epoch()) % seconds(1);

    std::ostringstream baseName;
    baseName << config_.triggeredOutputPrefix << '_'
             << std::put_time(&localTime, "%Y%m%d_%H%M%S") << '_'
             << std::setw(3) << std::setfill('0')
             << millisecondsPart.count();

    std::filesystem::path candidate =
        config_.triggeredOutputDirectory / (baseName.str() + ".bin");
    std::error_code existsError;
    if (!std::filesystem::exists(candidate, existsError)) {
        return candidate;
    }

    for (unsigned int suffix = 1;; ++suffix) {
        std::ostringstream filename;
        filename << baseName.str() << '_' << std::setw(3)
                 << std::setfill('0') << suffix << ".bin";
        candidate = config_.triggeredOutputDirectory / filename.str();

        existsError.clear();
        if (!std::filesystem::exists(candidate, existsError)) {
            return candidate;
        }
    }
}

bool IdaqInterface::drainSamples(
    WaveformAiCtrl* controller,
    Int32 count) {
    if (controller == nullptr || count <= 0) {
        return controller != nullptr;
    }

    std::lock_guard callbackLock(callbackMutex_);

    Int32 remaining = count;
    while (remaining > 0) {
        const Int32 request = std::min<Int32>(
            static_cast<Int32>(sampleBuffer_.size()), remaining);
        Int32 returned = 0;
        double startTime = 0.0;

        const ErrorCode result = controller->GetData(
            request,
            sampleBuffer_.data(),
            0,
            &returned,
            &startTime);
        if (BioFailed(result)) {
            markSessionFailed(
                "WaveformAiCtrl::GetData failed: " +
                describeError(result));
            return false;
        }
        if (returned <= 0) {
            markSessionFailed(
                "WaveformAiCtrl::GetData returned no values while data was "
                "reported as available.");
            return false;
        }

        frameAssemblyBuffer_.insert(
            frameAssemblyBuffer_.end(),
            sampleBuffer_.begin(),
            sampleBuffer_.begin() + returned);

        // Callback and GetData boundaries are not guaranteed to coincide with
        // an eight-channel scan. Retain the short tail for the next read and
        // commit only complete synchronized frames to both destinations.
        const std::size_t channelCount =
            static_cast<std::size_t>(config_.channelCount);
        const std::size_t completeValueCount =
            frameAssemblyBuffer_.size() -
            (frameAssemblyBuffer_.size() % channelCount);

        if (completeValueCount == 0) {
            remaining -= returned;
            continue;
        }

        {
            std::lock_guard fileLock(fileMutex_);
            if (!outputFile_.is_open()) {
                markSessionFailed(
                    "DAQ samples arrived while the output file was closed.",
                    ZmqSessionEndReason::LoggingFailure);
                return false;
            }

            outputFile_.write(
                reinterpret_cast<const char*>(frameAssemblyBuffer_.data()),
                static_cast<std::streamsize>(completeValueCount) *
                    static_cast<std::streamsize>(sizeof(double)));
            if (!outputFile_) {
                markSessionFailed(
                    "Writing DAQ samples to the output file failed.",
                    ZmqSessionEndReason::LoggingFailure);
                return false;
            }
        }

        valuesLogged_.fetch_add(
            static_cast<std::uint64_t>(completeValueCount));
        // File logging is authoritative. Publication happens only after the
        // same values are safely written, and enqueueSamples never performs
        // network I/O or blocks waiting for the analysis application.
        const auto completeScans = std::span<const double>(
            frameAssemblyBuffer_.data(), completeValueCount);
        if (config_.averageWindowScans)
            scanAverages_.append(completeScans);
        dataStreamer_.enqueueSamples(completeScans);

        frameAssemblyBuffer_.erase(
            frameAssemblyBuffer_.begin(),
            frameAssemblyBuffer_.begin() +
                static_cast<std::ptrdiff_t>(completeValueCount));
        remaining -= returned;
    }

    return true;
}

void IdaqInterface::markSessionFailed(
    std::string message,
    ZmqSessionEndReason streamReason) {
    acquisitionFailed_.store(true);
    streamEndReason_.store(streamReason);
    setError(std::move(message));
    state_.store(IdaqState::Failed);
    sessionCondition_.notify_all();
}

void IdaqInterface::releaseAcquisition() {
    if (controller_ == nullptr || !prepared_) {
        return;
    }

    // Keep the controller logged in and configured between triggered sessions
    // so only Release/Prepare is needed before the next ARMED state.
    std::lock_guard callbackLock(callbackMutex_);
    controller_->Release();
    prepared_ = false;
}

void IdaqInterface::disposeController() {
    if (controller_ == nullptr) {
        return;
    }

    std::lock_guard callbackLock(callbackMutex_);

    // Unsubscribe before Release/Logout so no new driver callback can observe
    // partially disposed application state.
    if (handlersRegistered_) {
        controller_->removeDataReadyHandler(
            &IdaqInterface::onDataReady, this);
        controller_->removeOverrunHandler(&IdaqInterface::onOverrun, this);
        controller_->removeCacheOverflowHandler(
            &IdaqInterface::onCacheOverflow, this);
        controller_->removeStoppedHandler(&IdaqInterface::onStopped, this);
        handlersRegistered_ = false;
    }

    if (prepared_) {
        controller_->Release();
        prepared_ = false;
    }
    if (loggedIn_) {
        controller_->Logout();
        loggedIn_ = false;
    }

    controller_->Dispose();
    controller_ = nullptr;
}

bool IdaqInterface::check(ErrorCode code, const char* operation, bool connectionOperation) {
    if (!BioFailed(code)) {
        return true;
    }

    const bool connectionFailure = connectionOperation || code == ErrorDeviceNotOpened ||
        code == ErrorDeviceNotExist || code == ErrorDeviceIoTimeOut ||
        code == ErrorDeviceCommunicationFailed || code == ErrorEdgeNotFound;
    setError(std::string(operation) + " failed: " + describeError(code), connectionFailure);
    return false;
}

void IdaqInterface::setError(std::string message, bool connectionFailure) {
    std::lock_guard lock(errorMutex_);
    lastError_ = std::move(message);
    lastErrorWasConnectionFailure_ = connectionFailure;
}

void IdaqInterface::closeOutputFile() {
    bool flushFailed = false;
    {
        // callbackMutex prevents a concurrent GetData/write operation. Take
        // fileMutex second to preserve the class-wide lock order.
        std::lock_guard callbackLock(callbackMutex_);
        std::lock_guard fileLock(fileMutex_);

        // An arbitrary manual stop or PF1 edge can occur partway through one
        // channel scan. Such a tail has no complete synchronized frame and is
        // intentionally omitted rather than producing a malformed file.
        const std::size_t incompleteValueCount =
            config_.channelCount > 0
                ? frameAssemblyBuffer_.size() %
                      static_cast<std::size_t>(config_.channelCount)
                : frameAssemblyBuffer_.size();
        partialFrameValuesDiscarded_.fetch_add(
            static_cast<std::uint64_t>(incompleteValueCount));
        frameAssemblyBuffer_.clear();

        if (outputFile_.is_open()) {
            outputFile_.flush();
            flushFailed = !outputFile_;
            outputFile_.close();
        }
    }

    if (flushFailed) {
        markSessionFailed(
            "Flushing the DAQ output file failed.",
            ZmqSessionEndReason::LoggingFailure);
    }
}

std::string IdaqInterface::describeError(ErrorCode code) {
    wchar_t description[256]{};
    const ErrorCode conversionResult =
        AdxEnumToString(L"ErrorCode", static_cast<Int32>(code), 256, description);

    std::ostringstream message;
    message << "0x" << std::hex << std::uppercase
            << static_cast<std::uint32_t>(code);

    if (!BioFailed(conversionResult) && description[0] != L'\0') {
        const std::wstring wideDescription(description);
        message << " [";
        for (const wchar_t character : wideDescription) {
            message << (character >= 0 && character <= 127
                            ? static_cast<char>(character)
                            : '?');
        }
        message << ']';
    }

    return message.str();
}
