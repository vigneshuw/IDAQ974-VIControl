#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

/** @brief Owned snapshot of one complete averaging window. */
struct DaqScanAverage {
    std::vector<double> channels; ///< Per-channel means in logged scan order.
    std::uint64_t sequence = 0; ///< One-based window number for a session.
    std::chrono::steady_clock::time_point receivedAt; ///< Host time of append processing.
};

/**
 * @brief Accumulates complete non-overlapping windows for one producer.
 * @details The producer serializes reset() and append(). Concurrent readers may
 * call latest() while the object remains alive.
 */
class DaqScanAverages {
public:
    /**
     * @brief Resets the accumulator and invalidates the previous snapshot.
     * @param channels Positive channel count in each interleaved scan.
     * @param scansPerWindow Positive number of scans per average.
     * @throws std::bad_alloc If allocating channel storage fails.
     */
    void reset(std::size_t channels, std::size_t scansPerWindow) {
        std::lock_guard lock(mutex_);
        sums_.assign(channels, 0.0);
        latest_.channels.assign(channels, 0.0);
        latest_.sequence = 0;
        scansPerWindow_ = scansPerWindow;
        scans_ = 0;
    }

    /**
     * @brief Adds complete scans and publishes each completed window.
     * @param values Borrowed interleaved values used only for this call.
     * @pre reset() has supplied positive dimensions. The span length is a
     * multiple of the configured channel count.
     */
    void append(std::span<const double> values) {
        const auto receivedAt = std::chrono::steady_clock::now();
        const auto channels = sums_.size();
        for (std::size_t offset = 0; offset < values.size(); offset += channels) {
            for (std::size_t ch = 0; ch < channels; ++ch)
                sums_[ch] += values[offset + ch];
            if (++scans_ == scansPerWindow_) {
                std::lock_guard lock(mutex_);
                for (std::size_t ch = 0; ch < channels; ++ch)
                    latest_.channels[ch] = sums_[ch] / static_cast<double>(scansPerWindow_);
                ++latest_.sequence;
                latest_.receivedAt = receivedAt;
                std::fill(sums_.begin(), sums_.end(), 0.0);
                scans_ = 0;
            }
        }
    }

    /**
     * @return An owned copy of the most recent complete window, if available.
     * @throws std::bad_alloc If allocating the copy fails.
     */
    std::optional<DaqScanAverage> latest() const {
        std::lock_guard lock(mutex_);
        return latest_.sequence ? std::optional(latest_) : std::nullopt;
    }

private:
    mutable std::mutex mutex_;
    std::vector<double> sums_;
    DaqScanAverage latest_;
    std::size_t scans_ = 0;
    std::size_t scansPerWindow_ = 0;
};
