#ifndef VI_AUTOACQ_ZMQ_DATA_STREAMER_H
#define VI_AUTOACQ_ZMQ_DATA_STREAMER_H

#include "acquisition_mode.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>

/**
 * @file zmq_data_streamer.h
 * @brief Asynchronous ZeroMQ publication of interleaved DAQ samples.
 */

/**
 * @brief Configuration for the local ZeroMQ publisher.
 */
struct ZmqStreamerConfig {
    bool enabled{false};  ///< Enables publishing without changing file logging.
    std::string endpoint{"tcp://127.0.0.1:5555"};  ///< PUB bind endpoint.
    std::string topic{"vi_daq.samples.v1"};  ///< Subscription topic.
    std::chrono::milliseconds batchDuration{100};  ///< Target batch duration.
    std::size_t maxQueuedBatches{20};  ///< Bounded application queue size.
    int sendHighWaterMark{20};  ///< ZeroMQ outbound high-water mark.
};

/**
 * @brief DAQ properties that identify and decode one streamed session.
 */
struct ZmqSessionInfo {
    std::filesystem::path outputPath;  ///< Authoritative binary log path.
    AcquisitionMode acquisitionMode;  ///< Software or hardware trigger mode.
    int startChannel{0};  ///< Physical number of the first channel.
    int channelCount{0};  ///< Interleaved values in each sample frame.
    double sampleRateHz{0.0};  ///< Sample frames per second, per channel.
};

/**
 * @brief Reason recorded in the final session control message.
 */
enum class ZmqSessionEndReason {
    Completed,       ///< Acquisition and file logging completed normally.
    DaqFailure,      ///< DAQ read, overrun, or cache failure.
    LoggingFailure,  ///< Binary file write or flush failure.
    StartFailure     ///< The prepared DAQ session could not start.
};

/**
 * @brief Lifetime counters for the publisher.
 *
 * These counters accumulate while the publisher object exists. Per-session
 * counters are also included in each session_end control message.
 */
struct ZmqStreamStats {
    std::uint64_t valuesAccepted{0}; ///< Channel values copied into the accumulator.
    std::uint64_t batchesFormed{0}; ///< Data messages formed from the accumulator.
    std::uint64_t batchesPublished{0}; ///< Data messages accepted by the local PUB socket.
    std::uint64_t batchesDropped{0}; ///< Data messages discarded by the queue or send path.
    std::uint64_t sendErrors{0}; ///< Publisher send failures and exceptions.
    std::uint64_t incompleteFrameValues{0}; ///< Trailing values discarded by the publisher.
};

/**
 * @brief Converts DAQ callback chunks into bounded, asynchronous PUB messages.
 *
 * enqueueSamples() only copies values into an accumulator and queue. A
 * dedicated worker owns the ZeroMQ context and socket, ensuring that a slow or
 * absent subscriber never blocks the driver-managed DAQ callback thread.
 */
class ZmqDataStreamer {
public:
    /**
     * @brief Stores publisher settings without opening an endpoint.
     * @param config Endpoint, batching, and queue settings.
     */
    explicit ZmqDataStreamer(ZmqStreamerConfig config);

    /** @brief Drains queued messages and stops the publisher worker. */
    ~ZmqDataStreamer();

    ZmqDataStreamer(const ZmqDataStreamer&) = delete;
    ZmqDataStreamer& operator=(const ZmqDataStreamer&) = delete;

    /**
     * @brief Starts the worker and binds the PUB endpoint.
     * @return true when disabled, already running, or successfully bound.
     */
    bool start();

    /**
     * @brief Resets batching state and queues a session_start message.
     * @param session Output, mode, channel, and sample-rate metadata copied
     *        by the publisher. Keep it valid for this call.
     * @return true when disabled or a valid running session was created.
     */
    bool beginSession(const ZmqSessionInfo& session);

    /**
     * @brief Adds interleaved values without performing network I/O.
     * @param values Borrowed interleaved channel values. Keep the span valid
     *        for this call. The publisher copies accepted values and supports
     *        partial batches and scans across calls.
     *
     * This function never throws. A full queue drops its oldest data batch so
     * the DAQ callback can continue and the subscriber remains near real-time.
     */
    void enqueueSamples(std::span<const double> values) noexcept;

    /**
     * @brief Queues the final partial batch and session_end message.
     * @param reason Acquisition outcome reported to subscribers.
     * @param framesLogged Complete frames stored in the binary file.
     */
    void endSession(
        ZmqSessionEndReason reason,
        std::uint64_t framesLogged) noexcept;

    /**
     * @brief Drains queued messages and joins the publisher worker.
     *
     * The socket uses zero linger, so shutdown never waits for subscribers.
     */
    void stop() noexcept;

    /** @return true when the configured PUB worker is bound and healthy. */
    [[nodiscard]] bool isRunning() const noexcept;

    /** @return A thread-safe snapshot of lifetime publisher counters. */
    [[nodiscard]] ZmqStreamStats stats() const noexcept;

    /** @return A copy of the most recent publisher or configuration error. */
    [[nodiscard]] std::string lastError() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

#endif // VI_AUTOACQ_ZMQ_DATA_STREAMER_H
