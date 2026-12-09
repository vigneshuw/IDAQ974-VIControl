#include "zmq_data_streamer.h"

#include <nlohmann/json.hpp>
#include <zmq.hpp>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <iomanip>
#include <limits>
#include <mutex>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

/**
 * @file zmq_data_streamer.cpp
 * @brief Implements asynchronous batching and the ZeroMQ PUB wire protocol.
 */

// Payloads are sent directly from vector<double> memory. Reject a platform
// whose native representation would violate the documented wire protocol.
static_assert(
    std::endian::native == std::endian::little,
    "The ZeroMQ payload protocol requires little-endian doubles.");

namespace {

using Json = nlohmann::json;

enum class MessageType {
    SessionStart,  // Announces settings; a late subscriber may miss it.
    Data,          // Carries JSON metadata and an interleaved double payload.
    SessionEnd     // Reports final logging and publisher counters.
};

const char* acquisitionModeName(AcquisitionMode mode) {
    if (mode == AcquisitionMode::Pfp0Gate) return "pfp0_gate";
    return mode == AcquisitionMode::Manual ? "manual" : "pf0_start_pf1_stop";
}

const char* endReasonName(ZmqSessionEndReason reason) {
    switch (reason) {
    case ZmqSessionEndReason::Completed:
        return "completed";
    case ZmqSessionEndReason::DaqFailure:
        return "daq_failure";
    case ZmqSessionEndReason::LoggingFailure:
        return "logging_failure";
    case ZmqSessionEndReason::StartFailure:
        return "start_failure";
    }
    return "unknown";
}

std::int64_t utcNanosecondsNow() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string makeSessionId(std::uint64_t sequence) {
    using namespace std::chrono;

    const system_clock::time_point now = system_clock::now();
    const std::time_t time = system_clock::to_time_t(now);
    std::tm utcTime{};
#ifdef _WIN32
    gmtime_s(&utcTime, &time);
#else
    gmtime_r(&time, &utcTime);
#endif

    const auto millisecondsPart =
        duration_cast<milliseconds>(now.time_since_epoch()) % seconds(1);

    std::ostringstream id;
    id << std::put_time(&utcTime, "%Y%m%dT%H%M%S") << '.'
       << std::setw(3) << std::setfill('0') << millisecondsPart.count()
       << "Z-" << std::setw(6) << std::setfill('0') << sequence;
    return id.str();
}

} // namespace

struct ZmqDataStreamer::Impl {
    // Messages retain this shared record after activeSession is reset. That
    // lets the worker publish an accurate session_end after all preceding data
    // has either been sent or dropped.

    /*ZmqDataStreamer
        |
        +-- unique_ptr<Impl>
            |
            +-- configuration
            +-- worker thread
            +-- sample accumulator
            +-- outbound queue
            +-- ZeroMQ implementation
     */

    struct SessionRecord {
        std::string id;
        ZmqSessionInfo info;
        std::uint64_t framesPerBatch{0}; // 10,000 x 0.100 = 1,000
        std::uint64_t valuesPerBatch{0}; // 1,000 x 8 = 8,000
        std::int64_t startUtcNs{0};

        std::atomic<std::uint64_t> valuesAccepted{0};
        std::atomic<std::uint64_t> batchesFormed{0};
        std::atomic<std::uint64_t> batchesPublished{0};
        std::atomic<std::uint64_t> batchesDropped{0};
        std::atomic<std::uint64_t> sendErrors{0};
        std::atomic<std::uint64_t> incompleteFrameValues{0};

        // These fields are changed only by the producer while mutex is held.
        std::uint64_t nextBatchSequence{0};
        std::uint64_t nextFrameIndex{0};
    };

    struct OutboundMessage {
        MessageType type{MessageType::Data};
        std::shared_ptr<SessionRecord> session;
        std::uint64_t sequence{0};
        std::uint64_t firstFrameIndex{0};
        std::uint64_t frameCount{0};
        bool partial{false};
        ZmqSessionEndReason endReason{ZmqSessionEndReason::Completed};
        std::uint64_t framesLogged{0};
        std::vector<double> payload;
    };

    explicit Impl(ZmqStreamerConfig value)
        : config(std::move(value)) {}

    ZmqStreamerConfig config;

    // mutex protects queue, accumulator, activeSession, the worker lifecycle
    // flags, and producer-only session numbering. Statistics remain atomic
    // because the application may query them while the worker is publishing.
    mutable std::mutex mutex;
    std::condition_variable queueCondition;
    std::condition_variable startupCondition;
    std::deque<OutboundMessage> queue;
    std::vector<double> accumulator;
    std::shared_ptr<SessionRecord> activeSession;
    std::thread worker;
    std::size_t queuedDataBatches{0};
    std::uint64_t nextSessionSequence{1};
    bool sessionActive{false};
    bool stopRequested{false};
    bool startupComplete{false};
    bool startupSucceeded{false};

    std::atomic<bool> running{false};
    std::atomic<std::uint64_t> valuesAccepted{0};
    std::atomic<std::uint64_t> batchesFormed{0};
    std::atomic<std::uint64_t> batchesPublished{0};
    std::atomic<std::uint64_t> batchesDropped{0};
    std::atomic<std::uint64_t> sendErrors{0};
    std::atomic<std::uint64_t> incompleteFrameValues{0};

    mutable std::mutex errorMutex;
    std::string lastError;

    void setError(std::string message) {
        std::lock_guard lock(errorMutex);
        lastError = std::move(message);
    }

    void countDropped(const std::shared_ptr<SessionRecord>& session) {
        batchesDropped.fetch_add(1);
        if (session) {
            session->batchesDropped.fetch_add(1);
        }
    }

    void countSendError(const std::shared_ptr<SessionRecord>& session) {
        sendErrors.fetch_add(1);
        if (session) {
            session->sendErrors.fetch_add(1);
        }
    }

    /**
     * @brief Adds a message while preserving bounded, near-real-time behavior.
     *
     * The caller must hold mutex. Control messages are retained, while the
     * oldest queued data is discarded when the configured data limit is
     * reached. Keeping the newest batches is more useful to a live analyzer
     * and prevents the DAQ callback from waiting for a subscriber.
     */
    void enqueueLocked(OutboundMessage message) {
        if (message.type == MessageType::Data) {
            if (!running.load()) {
                countDropped(message.session);
                return;
            }

            while (queuedDataBatches >= config.maxQueuedBatches) {
                const auto oldestData = std::find_if(
                    queue.begin(), queue.end(), [](const OutboundMessage& item) {
                        return item.type == MessageType::Data;
                    });
                if (oldestData == queue.end()) {
                    break;
                }

                countDropped(oldestData->session);
                queue.erase(oldestData);
                --queuedDataBatches;
            }

            ++queuedDataBatches;
        } else if (!running.load()) {
            // A control message has no value once the worker has failed.
            return;
        }

        queue.push_back(std::move(message));
        queueCondition.notify_one();
    }

    /**
     * @brief Builds fields repeated on every message.
     *
     * Data messages are intentionally self-describing because PUB/SUB has a
     * slow-joiner window in which a subscriber can miss session_start.
     */
    Json commonMetadata(
        const std::shared_ptr<SessionRecord>& session,
        const char* messageType) const {
        return {
            {"schema", "vi_daq.samples"},
            {"version", 1},
            {"message_type", messageType},
            {"session_id", session->id},
            {"channel_count", session->info.channelCount},
            {"start_channel", session->info.startChannel},
            {"sample_rate_hz", session->info.sampleRateHz},
            {"sample_format", "float64"},
            {"byte_order", "little"},
            {"layout", "frame_major_interleaved"},
            {"acquisition_mode",
             acquisitionModeName(session->info.acquisitionMode)},
            {"output_file", session->info.outputPath.string()},
            {"session_start_utc_ns", session->startUtcNs}
        };
    }

    Json metadataFor(const OutboundMessage& message) const {
        switch (message.type) {
        case MessageType::SessionStart: {
            Json metadata =
                commonMetadata(message.session, "session_start");
            metadata["batch_duration_ms"] =
                config.batchDuration.count();
            metadata["frames_per_batch"] =
                message.session->framesPerBatch;
            return metadata;
        }
        case MessageType::Data: {
            Json metadata = commonMetadata(message.session, "data");
            metadata["sequence"] = message.sequence;
            metadata["first_frame_index"] = message.firstFrameIndex;
            metadata["frame_count"] = message.frameCount;
            metadata["partial"] = message.partial;
            metadata["batch_start_time_s"] =
                static_cast<double>(message.firstFrameIndex) /
                message.session->info.sampleRateHz;
            metadata["publish_utc_ns"] = utcNanosecondsNow();
            return metadata;
        }
        case MessageType::SessionEnd: {
            // Build the final counters on the worker thread at send time.
            // Queue pressure from a later session may have dropped an earlier
            // session's data after its end marker was originally queued.
            Json metadata =
                commonMetadata(message.session, "session_end");
            metadata["reason"] = endReasonName(message.endReason);
            metadata["frames_logged"] = message.framesLogged;
            metadata["values_accepted"] =
                message.session->valuesAccepted.load();
            metadata["batches_formed"] =
                message.session->batchesFormed.load();
            metadata["batches_published"] =
                message.session->batchesPublished.load();
            metadata["batches_dropped"] =
                message.session->batchesDropped.load();
            metadata["send_errors"] =
                message.session->sendErrors.load();
            metadata["incomplete_frame_values"] =
                message.session->incompleteFrameValues.load();
            return metadata;
        }
        }
        return {};
    }

    /**
     * @brief Sends topic, JSON metadata, and payload as one multipart message.
     *
     * dontwait is mandatory here: network backpressure must be converted into
     * a dropped-batch counter, never propagated to the DAQ callback.
     */
    bool sendMessage(
        zmq::socket_t& socket,
        const OutboundMessage& message) {
        const std::string metadata = metadataFor(message).dump();
        const zmq::send_flags more =
            zmq::send_flags::dontwait | zmq::send_flags::sndmore;

        if (!socket.send(zmq::buffer(config.topic), more) ||
            !socket.send(zmq::buffer(metadata), more)) {
            return false;
        }

        if (message.payload.empty()) {
            // Control messages keep the same three-frame shape as data so the
            // subscriber can use one receive/validation path.
            zmq::message_t emptyPayload;
            return socket.send(
                       emptyPayload,
                       zmq::send_flags::dontwait)
                .has_value();
        }

        return socket.send(
                   zmq::buffer(
                       message.payload.data(),
                       message.payload.size() * sizeof(double)),
                   zmq::send_flags::dontwait)
            .has_value();
    }

    /** @brief Accounts for unsent data after a fatal worker failure. */
    void markQueuedDataDropped() {
        std::lock_guard lock(mutex);
        for (const OutboundMessage& message : queue) {
            if (message.type == MessageType::Data) {
                countDropped(message.session);
            }
        }
        queue.clear();
        queuedDataBatches = 0;
    }

    /**
     * @brief Owns the ZeroMQ context/socket and drains the outbound queue.
     *
     * ZeroMQ sockets are not shared across threads. start() waits on
     * startupCondition until this function has either bound the endpoint or
     * published a setup error.
     */
    void workerMain() {
        try {
            zmq::context_t context(1);
            zmq::socket_t socket(context, zmq::socket_type::pub);
            socket.set(zmq::sockopt::sndhwm, config.sendHighWaterMark);
            socket.set(zmq::sockopt::linger, 0);
            socket.bind(config.endpoint);

            {
                std::lock_guard lock(mutex);
                // Publish success only after bind completes so DAQ startup
                // cannot silently proceed without the requested live stream.
                running.store(true);
                startupSucceeded = true;
                startupComplete = true;
            }
            startupCondition.notify_all();

            for (;;) {
                OutboundMessage message;
                {
                    std::unique_lock lock(mutex);
                    queueCondition.wait(lock, [this] {
                        return stopRequested || !queue.empty();
                    });

                    if (queue.empty()) {
                        if (stopRequested) {
                            // A stop request exits only after all messages that
                            // were already queued have been processed.
                            break;
                        }
                        continue;
                    }

                    message = std::move(queue.front());
                    queue.pop_front();
                    if (message.type == MessageType::Data) {
                        --queuedDataBatches;
                    }
                }

                try {
                    if (sendMessage(socket, message)) {
                        if (message.type == MessageType::Data) {
                            batchesPublished.fetch_add(1);
                            message.session->batchesPublished.fetch_add(1);
                        }
                    } else {
                        countSendError(message.session);
                        if (message.type == MessageType::Data) {
                            countDropped(message.session);
                        }
                    }
                } catch (const zmq::error_t& error) {
                    // A fatal socket error ends only the live path. The DAQ
                    // owner continues file logging and reports this error
                    // through lastStreamingError().
                    countSendError(message.session);
                    if (message.type == MessageType::Data) {
                        countDropped(message.session);
                    }
                    setError(
                        std::string("ZeroMQ send failed: ") + error.what());
                    running.store(false);
                    markQueuedDataDropped();
                    return;
                } catch (const std::exception& error) {
                    countSendError(message.session);
                    if (message.type == MessageType::Data) {
                        countDropped(message.session);
                    }
                    setError(
                        std::string("ZeroMQ message encoding failed: ") +
                        error.what());
                    running.store(false);
                    markQueuedDataDropped();
                    return;
                }
            }

            socket.close();
            context.close();
            running.store(false);
        } catch (const zmq::error_t& error) {
            {
                std::lock_guard lock(mutex);
                startupSucceeded = false;
                startupComplete = true;
                running.store(false);
            }
            setError(
                std::string("ZeroMQ publisher setup failed for ") +
                config.endpoint + ": " + error.what());
            startupCondition.notify_all();
        } catch (const std::exception& error) {
            {
                std::lock_guard lock(mutex);
                startupSucceeded = false;
                startupComplete = true;
                running.store(false);
            }
            setError(
                std::string("ZeroMQ publisher worker failed: ") +
                error.what());
            startupCondition.notify_all();
        }
    }

    /**
     * @brief Moves one complete batch from the accumulator to the queue.
     * @param partial true when finalizing the remaining complete frames.
     *
     * The caller must hold mutex. A partial batch excludes trailing values
     * that cannot form a complete multi-channel frame.
     */
    void formBatchLocked(bool partial) {
        if (!activeSession) {
            return;
        }

        const std::size_t valueCount = partial
            ? accumulator.size() -
                  accumulator.size() %
                      static_cast<std::size_t>(
                          activeSession->info.channelCount)
            : static_cast<std::size_t>(activeSession->valuesPerBatch);
        if (valueCount == 0) {
            return;
        }

        OutboundMessage message;
        message.type = MessageType::Data;
        message.session = activeSession;
        message.sequence = activeSession->nextBatchSequence++;
        message.firstFrameIndex = activeSession->nextFrameIndex;
        message.frameCount =
            valueCount /
            static_cast<std::size_t>(activeSession->info.channelCount);
        message.partial = partial;
        message.payload.assign(
            accumulator.begin(),
            accumulator.begin() + static_cast<std::ptrdiff_t>(valueCount));

        accumulator.erase(
            accumulator.begin(),
            accumulator.begin() + static_cast<std::ptrdiff_t>(valueCount));

        activeSession->nextFrameIndex += message.frameCount;
        activeSession->batchesFormed.fetch_add(1);
        batchesFormed.fetch_add(1);
        enqueueLocked(std::move(message));
    }
};

ZmqDataStreamer::ZmqDataStreamer(ZmqStreamerConfig config)
    : impl_(std::make_unique<Impl>(std::move(config))) {}

ZmqDataStreamer::~ZmqDataStreamer() {
    stop();
}

bool ZmqDataStreamer::start() {
    if (!impl_->config.enabled) {
        return true;
    }

    if (impl_->config.endpoint.empty() || impl_->config.topic.empty() ||
        impl_->config.batchDuration.count() <= 0 ||
        impl_->config.maxQueuedBatches == 0 ||
        impl_->config.sendHighWaterMark <= 0) {
        impl_->setError(
            "Invalid ZeroMQ endpoint, topic, batch duration, or queue "
            "configuration.");
        return false;
    }

    {
        std::lock_guard lock(impl_->errorMutex);
        impl_->lastError.clear();
    }

    std::unique_lock lock(impl_->mutex);
    if (impl_->running.load()) {
        return true;
    }

    if (impl_->worker.joinable()) {
        // A previous setup/runtime failure can leave a completed joinable
        // thread. Join outside mutex because the worker may need that mutex
        // while finishing.
        lock.unlock();
        impl_->worker.join();
        lock.lock();
    }

    impl_->stopRequested = false;
    impl_->startupComplete = false;
    impl_->startupSucceeded = false;
    impl_->worker = std::thread(&Impl::workerMain, impl_.get());
    // Make endpoint binding part of start()'s result instead of reporting an
    // asynchronous error after the DAQ has already begun acquiring.
    impl_->startupCondition.wait(lock, [this] {
        return impl_->startupComplete;
    });
    const bool succeeded = impl_->startupSucceeded;
    lock.unlock();

    if (!succeeded && impl_->worker.joinable()) {
        impl_->worker.join();
    }
    return succeeded;
}

bool ZmqDataStreamer::beginSession(const ZmqSessionInfo& session) {
    if (!impl_->config.enabled) {
        return true;
    }

    if (!impl_->running.load()) {
        impl_->setError("The ZeroMQ publisher is not running.");
        return false;
    }
    if (session.channelCount <= 0 || !std::isfinite(session.sampleRateHz) ||
        session.sampleRateHz <= 0.0) {
        impl_->setError(
            "Invalid channel count or sample rate for ZeroMQ batching.");
        return false;
    }

    // Batch duration is independent of DAQNavi callback/section size. The
    // accumulator combines or splits callbacks to reach this frame count.
    const long double requestedFrames =
        static_cast<long double>(session.sampleRateHz) *
        static_cast<long double>(impl_->config.batchDuration.count()) /
        1000.0L;
    if (requestedFrames < 0.5L ||
        requestedFrames >
            static_cast<long double>(
                std::numeric_limits<long long>::max())) {
        impl_->setError(
            "The ZeroMQ batch duration produces an invalid frame count.");
        return false;
    }

    const std::uint64_t framesPerBatch =
        static_cast<std::uint64_t>(std::llround(requestedFrames));
    if (framesPerBatch >
        std::numeric_limits<std::uint64_t>::max() /
            static_cast<std::uint64_t>(session.channelCount)) {
        impl_->setError("The ZeroMQ batch value count is too large.");
        return false;
    }

    std::lock_guard lock(impl_->mutex);
    if (impl_->sessionActive) {
        impl_->setError("A ZeroMQ streaming session is already active.");
        return false;
    }

    auto record = std::make_shared<Impl::SessionRecord>();
    record->id = makeSessionId(impl_->nextSessionSequence++);
    record->info = session;
    record->framesPerBatch = framesPerBatch;
    record->valuesPerBatch =
        framesPerBatch * static_cast<std::uint64_t>(session.channelCount);
    // This is a software session timestamp, not the exact hardware PF0 edge.
    record->startUtcNs = utcNanosecondsNow();

    impl_->accumulator.clear();
    impl_->accumulator.reserve(
        static_cast<std::size_t>(record->valuesPerBatch));
    impl_->activeSession = record;
    impl_->sessionActive = true;

    Impl::OutboundMessage startMessage;
    startMessage.type = MessageType::SessionStart;
    startMessage.session = std::move(record);
    impl_->enqueueLocked(std::move(startMessage));
    return true;
}

void ZmqDataStreamer::enqueueSamples(
    std::span<const double> values) noexcept {
    if (!impl_->config.enabled || values.empty()) {
        return;
    }

    try {
        // This lock protects only memory bookkeeping. The ZeroMQ socket lives
        // on workerMain and is never touched by the driver-managed callback.
        std::lock_guard lock(impl_->mutex);
        if (!impl_->sessionActive || !impl_->activeSession) {
            return;
        }

        impl_->accumulator.insert(
            impl_->accumulator.end(), values.begin(), values.end());
        impl_->valuesAccepted.fetch_add(values.size());
        impl_->activeSession->valuesAccepted.fetch_add(values.size());

        while (impl_->accumulator.size() >=
               impl_->activeSession->valuesPerBatch) {
            impl_->formBatchLocked(false);
        }
    } catch (const std::exception& error) {
        // Do not allow allocation or queue errors to cross the DAQ callback
        // boundary; file logging has already succeeded for these values.
        impl_->sendErrors.fetch_add(1);
        impl_->setError(
            std::string("Queueing ZeroMQ samples failed: ") + error.what());
    } catch (...) {
        impl_->sendErrors.fetch_add(1);
        impl_->setError("Queueing ZeroMQ samples failed.");
    }
}

void ZmqDataStreamer::endSession(
    ZmqSessionEndReason reason,
    std::uint64_t framesLogged) noexcept {
    if (!impl_->config.enabled) {
        return;
    }

    try {
        std::lock_guard lock(impl_->mutex);
        if (!impl_->sessionActive || !impl_->activeSession) {
            return;
        }

        impl_->formBatchLocked(true);

        // The wire format always contains complete frames. Count and omit any
        // malformed tail supplied by a caller; IdaqInterface normally filters
        // such fragments before they reach the publisher.
        const std::uint64_t incompleteValues = impl_->accumulator.size();
        if (incompleteValues != 0) {
            impl_->incompleteFrameValues.fetch_add(incompleteValues);
            impl_->activeSession->incompleteFrameValues.fetch_add(
                incompleteValues);
        }
        impl_->accumulator.clear();

        Impl::OutboundMessage endMessage;
        endMessage.type = MessageType::SessionEnd;
        endMessage.session = impl_->activeSession;
        endMessage.endReason = reason;
        endMessage.framesLogged = framesLogged;
        impl_->enqueueLocked(std::move(endMessage));

        impl_->sessionActive = false;
        // Queued messages retain SessionRecord through shared_ptr until the
        // worker has finished publishing this session.
        impl_->activeSession.reset();
    } catch (const std::exception& error) {
        impl_->setError(
            std::string("Finalizing the ZeroMQ session failed: ") +
            error.what());
    } catch (...) {
        impl_->setError("Finalizing the ZeroMQ session failed.");
    }
}

void ZmqDataStreamer::stop() noexcept {
    if (!impl_ || !impl_->config.enabled) {
        return;
    }

    try {
        {
            std::lock_guard lock(impl_->mutex);
            impl_->stopRequested = true;
        }
        impl_->queueCondition.notify_all();
        // workerMain drains the existing queue before returning. Zero linger
        // prevents socket teardown from waiting for subscriber acknowledgments.
        if (impl_->worker.joinable()) {
            impl_->worker.join();
        }
        impl_->running.store(false);
    } catch (const std::exception& error) {
        impl_->setError(
            std::string("Stopping the ZeroMQ publisher failed: ") +
            error.what());
    } catch (...) {
        impl_->setError("Stopping the ZeroMQ publisher failed.");
    }
}

bool ZmqDataStreamer::isRunning() const noexcept {
    return impl_->config.enabled && impl_->running.load();
}

ZmqStreamStats ZmqDataStreamer::stats() const noexcept {
    return {
        impl_->valuesAccepted.load(),
        impl_->batchesFormed.load(),
        impl_->batchesPublished.load(),
        impl_->batchesDropped.load(),
        impl_->sendErrors.load(),
        impl_->incompleteFrameValues.load()
    };
}

std::string ZmqDataStreamer::lastError() const {
    std::lock_guard lock(impl_->errorMutex);
    return impl_->lastError;
}
