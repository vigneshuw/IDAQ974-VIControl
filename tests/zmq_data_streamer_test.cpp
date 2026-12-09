#include "../src/zmq_data_streamer.h"

#include <nlohmann/json.hpp>
#include <zmq.hpp>

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

/**
 * @file zmq_data_streamer_test.cpp
 * @brief End-to-end smoke test for batching and the multipart wire protocol.
 *
 * The test uses a local PUB/SUB pair and synthetic interleaved values; no
 * Advantech hardware or DAQNavi runtime is required.
 */

namespace {

using Json = nlohmann::json;

/** @brief Decoded representation of the three ZeroMQ message frames. */
struct ReceivedMessage {
    std::string topic;
    Json metadata;
    std::vector<double> values;
};

/**
 * @brief Receives and decodes one topic/metadata/payload multipart message.
 * @throws std::runtime_error on timeout or malformed double payload length.
 */
ReceivedMessage receiveMessage(zmq::socket_t& subscriber) {
    zmq::message_t topic;
    zmq::message_t metadata;
    zmq::message_t payload;

    if (!subscriber.recv(topic) ||
        !subscriber.recv(metadata) ||
        !subscriber.recv(payload)) {
        throw std::runtime_error("Timed out waiting for a multipart message.");
    }

    ReceivedMessage result;
    result.topic.assign(
        static_cast<const char*>(topic.data()), topic.size());
    result.metadata = Json::parse(
        static_cast<const char*>(metadata.data()),
        static_cast<const char*>(metadata.data()) + metadata.size());

    if (payload.size() % sizeof(double) != 0) {
        throw std::runtime_error("Payload is not a whole number of doubles.");
    }
    result.values.resize(payload.size() / sizeof(double));
    if (!result.values.empty()) {
        std::memcpy(
            result.values.data(), payload.data(), payload.size());
    }
    return result;
}

/** @brief Converts a failed test invariant into the test's error path. */
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

} // namespace

int main() {
    try {
        ZmqStreamerConfig config;
        config.enabled = true;
        config.endpoint = "tcp://127.0.0.1:5567";
        config.batchDuration = std::chrono::milliseconds(100);
        config.maxQueuedBatches = 4;
        config.sendHighWaterMark = 4;

        ZmqDataStreamer streamer(config);
        if (!streamer.start()) {
            throw std::runtime_error(streamer.lastError());
        }

        zmq::context_t context(1);
        zmq::socket_t subscriber(context, zmq::socket_type::sub);
        subscriber.set(zmq::sockopt::linger, 0);
        subscriber.set(zmq::sockopt::rcvtimeo, 3000);
        subscriber.set(zmq::sockopt::subscribe, config.topic);
        subscriber.connect(config.endpoint);

        // Allow the PUB/SUB subscription handshake to complete before the
        // session_start control message is queued.
        std::this_thread::sleep_for(std::chrono::milliseconds(250));

        ZmqSessionInfo session{
            "synthetic.bin",
            AcquisitionMode::Manual,
            0,
            2,
            1000.0
        };
        if (!streamer.beginSession(session)) {
            throw std::runtime_error(streamer.lastError());
        }

        // At 1 kHz and 100 ms, two channels produce 200 values per full batch.
        // Supplying 204 values in uneven chunks verifies that callback
        // boundaries do not affect batching and leaves a two-frame tail.
        std::vector<double> input(204);
        for (std::size_t index = 0; index < input.size(); ++index) {
            input[index] = static_cast<double>(index) + 0.25;
        }

        streamer.enqueueSamples(std::span<const double>(input.data(), 73));
        streamer.enqueueSamples(
            std::span<const double>(input.data() + 73, input.size() - 73));
        streamer.endSession(ZmqSessionEndReason::Completed, 102);

        std::vector<double> receivedValues;
        bool receivedStart = false;
        bool receivedEnd = false;
        std::uint64_t expectedSequence = 0;

        // Consume through session_end so its counters reflect all preceding
        // data messages, including any queue/send losses.
        while (!receivedEnd) {
            ReceivedMessage message = receiveMessage(subscriber);
            require(
                message.topic == config.topic,
                "Received an unexpected subscription topic.");
            require(
                message.metadata.at("schema") == "vi_daq.samples",
                "Received an unexpected schema.");

            const std::string type =
                message.metadata.at("message_type").get<std::string>();
            if (type == "session_start") {
                receivedStart = true;
                require(
                    message.values.empty(),
                    "session_start must have an empty payload.");
                continue;
            }
            if (type == "session_end") {
                receivedEnd = true;
                require(
                    message.values.empty(),
                    "session_end must have an empty payload.");
                require(
                    message.metadata.at("frames_logged") == 102,
                    "session_end reported the wrong logged frame count.");
                continue;
            }

            require(type == "data", "Received an unknown message type.");
            require(
                message.metadata.at("sequence") == expectedSequence,
                "Data batch sequence is not contiguous.");
            require(
                message.metadata.at("channel_count") == 2,
                "Data metadata has the wrong channel count.");

            if (expectedSequence == 0) {
                require(
                    message.metadata.at("frame_count") == 100,
                    "Full batch has the wrong frame count.");
                require(
                    !message.metadata.at("partial").get<bool>(),
                    "Full batch was marked partial.");
            } else {
                require(
                    message.metadata.at("frame_count") == 2,
                    "Final batch has the wrong frame count.");
                require(
                    message.metadata.at("partial").get<bool>(),
                    "Final batch was not marked partial.");
            }

            receivedValues.insert(
                receivedValues.end(),
                message.values.begin(),
                message.values.end());
            ++expectedSequence;
        }

        streamer.stop();
        subscriber.close();
        context.close();

        // Reassemble both payloads to verify ordering and byte-for-byte value
        // preservation across the full and partial batches.
        require(receivedStart, "Did not receive session_start.");
        require(expectedSequence == 2, "Did not receive both data batches.");
        require(
            receivedValues.size() == input.size(),
            "Streamed value count differs from input.");
        for (std::size_t index = 0; index < input.size(); ++index) {
            require(
                std::abs(receivedValues[index] - input[index]) < 1e-12,
                "Streamed values differ from input.");
        }

        const ZmqStreamStats stats = streamer.stats();
        require(stats.valuesAccepted == 204, "Wrong accepted-value count.");
        require(stats.batchesFormed == 2, "Wrong formed-batch count.");
        require(stats.batchesPublished == 2, "Wrong published-batch count.");
        require(stats.batchesDropped == 0, "A test batch was dropped.");
        require(stats.incompleteFrameValues == 0, "Unexpected frame tail.");

        std::cout << "ZeroMQ batching smoke test passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "ZeroMQ batching smoke test failed: "
                  << error.what() << '\n';
        return 1;
    }
}
