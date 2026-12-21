// SPDX-License-Identifier: GPL-2.0-or-later
// gow3: helpers of the background pipeline cache warm-up (vk_pipeline_serialization.cpp).

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <utility>
#include <vector>

namespace Vulkan {

inline bool UseOnDemandPipelines(bool binary_cache, bool supported, bool capture_only) {
    return binary_cache && supported && !capture_only;
}

/// Warm-up threads: one on four cores or fewer, otherwise all but two, at most six.
inline unsigned WarmupThreadCount(unsigned cores) {
    return cores <= 4 ? 1u : std::min(cores - 2, 6u);
}

/// GOW3_PARALLEL_WARMUP: unset, empty or "0" keeps the serial warm-up. "1", "true", "yes", "on"
/// and "auto" use WarmupThreadCount; 2..6 sets that many threads explicitly.
inline unsigned ParallelWarmupThreads(const char* setting, unsigned cores) {
    if (!setting || !*setting || setting[0] == '0') {
        return 0;
    }
    if ((setting[0] == '1' && setting[1] == '\0') || std::strcmp(setting, "true") == 0 ||
        std::strcmp(setting, "yes") == 0 || std::strcmp(setting, "on") == 0 ||
        std::strcmp(setting, "auto") == 0) {
        return WarmupThreadCount(std::max(1u, cores));
    }
    char* end = nullptr;
    const unsigned long value = std::strtoul(setting, &end, 10);
    if (end == setting || *end != '\0' || value == 0) {
        return 0;
    }
    return static_cast<unsigned>(std::min<unsigned long>(value, 6u));
}

/// Items made on worker threads, handed to the GPU thread a few at a time so that a frame
/// never pays for the whole cache at once.
template <typename T>
class WarmupInbox {
public:
    void Push(T item) {
        std::scoped_lock lock{mutex};
        items.push_back(std::move(item));
    }

    /// At most `max` items, oldest first.
    std::vector<T> Take(std::size_t max) {
        std::scoped_lock lock{mutex};
        const std::size_t count = std::min(max, items.size());
        std::vector<T> out;
        out.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            out.push_back(std::move(items.front()));
            items.pop_front();
        }
        return out;
    }

    bool Empty() {
        std::scoped_lock lock{mutex};
        return items.empty();
    }

private:
    std::mutex mutex;
    std::deque<T> items;
};

/// The first pipeline ready for a key is kept: a warm-up pipeline that arrives after the
/// game compiled the same one (or the reverse) is dropped. True when `value` was stored.
template <typename Map, typename Key, typename Value>
bool PublishFirst(Map& map, const Key& key, Value&& value) {
    return map.try_emplace(key, std::forward<Value>(value)).second;
}

} // namespace Vulkan
