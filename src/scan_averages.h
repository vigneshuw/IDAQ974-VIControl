#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

struct DaqScanAverage {
    std::vector<double> channels;
    std::uint64_t sequence = 0;
    std::chrono::steady_clock::time_point receivedAt;
};

// One producer gets complete, interleaved scans. Readers only lock when a
// complete window is exchanged. Storage is allocated before sampling starts.
class DaqScanAverages {
public:
    void reset(std::size_t channels, std::size_t scansPerWindow) {
        std::lock_guard lock(mutex_);
        sums_.assign(channels, 0.0);
        latest_.channels.assign(channels, 0.0);
        latest_.sequence = 0;
        scansPerWindow_ = scansPerWindow;
        scans_ = 0;
    }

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
