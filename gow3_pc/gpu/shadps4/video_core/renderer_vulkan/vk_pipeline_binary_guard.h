// SPDX-License-Identifier: GPL-2.0-or-later
// gow3: bounds for the opt-in VK_KHR_pipeline_binary disk cache.
//
// The driver keeps the binary of every pipeline created from a stored binary in memory
// (about 2 MB per pipeline on NVIDIA in Uncharted 2: 15.5 GB instead of 7.0 GB with
// GOW3_PIPELINE_BINARIES=1). This port already destroys VkPipelineBinaryKHR handles after
// creation and releases captured pipeline data, so the retained memory is the driver's own.
// These limits bound what can be stored and therefore how much the driver can retain:
// drivers with small binaries (AMD, ~4.5 KB a pipeline) keep every cached pipeline, while a
// driver whose binary does not fit is left to its own shader cache.
//
// The idea of a size guard follows Mevlock's pipeline-binary guard in Supermedo/uncharted_pc
// (commits c840796 and 7f8863e, GPL-2.0-or-later), adapted to this port's per-pipeline store,
// size limits in KiB/MiB and GOW3_PIPELINE_BINARY_MAX_KB / _MAX_MB environment variables.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>

namespace Vulkan::PipelineBinaryCache {

struct GuardLimits {
    std::uint64_t max_file_bytes;
    std::uint64_t max_store_bytes;
};

inline constexpr std::uint64_t DefaultMaxBinaryFileBytes = 256ull * 1024ull;
inline constexpr std::uint64_t DefaultMaxBinaryStoreBytes = 256ull * 1024ull * 1024ull;
inline constexpr std::uint64_t MinBinaryFileKiB = 1;
inline constexpr std::uint64_t MaxBinaryFileKiB = 64ull * 1024ull;
inline constexpr std::uint64_t MinBinaryStoreMiB = 1;
inline constexpr std::uint64_t MaxBinaryStoreMiB = 4ull * 1024ull;
inline constexpr std::uint64_t KiB = 1024ull;
inline constexpr std::uint64_t MiB = 1024ull * 1024ull;

/// A positive decimal limit in `unit` bytes; empty, malformed, zero or negative input keeps
/// `fallback_bytes`, a value above `max_value` is clamped to it.
inline std::uint64_t ParseBinaryLimit(const char* text, std::uint64_t fallback_bytes,
                                      std::uint64_t min_value, std::uint64_t max_value,
                                      std::uint64_t unit) {
    if (!text || !*text || *text == '-') {
        return fallback_bytes;
    }
    char* end = nullptr;
    const unsigned long long value = std::strtoull(text, &end, 10);
    if (end == text || *end != '\0' || value < min_value) {
        return fallback_bytes;
    }
    return std::min<std::uint64_t>(value, max_value) * unit;
}

inline GuardLimits GuardLimitsFromText(const char* max_file_kb, const char* max_store_mb) {
    GuardLimits limits{DefaultMaxBinaryFileBytes, DefaultMaxBinaryStoreBytes};
    limits.max_file_bytes = ParseBinaryLimit(max_file_kb, DefaultMaxBinaryFileBytes,
                                             MinBinaryFileKiB, MaxBinaryFileKiB, KiB);
    limits.max_store_bytes = ParseBinaryLimit(max_store_mb, DefaultMaxBinaryStoreBytes,
                                              MinBinaryStoreMiB, MaxBinaryStoreMiB, MiB);
    // A store limit below one pipeline's limit would refuse every binary; keep at least one.
    if (limits.max_store_bytes < limits.max_file_bytes) {
        limits.max_store_bytes = limits.max_file_bytes;
    }
    return limits;
}

inline GuardLimits GuardLimitsFromEnvironment() {
    return GuardLimitsFromText(std::getenv("GOW3_PIPELINE_BINARY_MAX_KB"),
                               std::getenv("GOW3_PIPELINE_BINARY_MAX_MB"));
}

/// Whether a captured pipeline binary file is small enough to keep at all.
inline bool BinaryFitsFileLimit(const GuardLimits& limits, std::uint64_t file_bytes) {
    return file_bytes > 0 && file_bytes <= limits.max_file_bytes;
}

/// Whether `bytes` more stored data fit in the store's total bound (no overflow).
inline bool BinaryFitsStoreLimit(const GuardLimits& limits, std::uint64_t stored_bytes,
                                 std::uint64_t bytes) {
    return stored_bytes <= limits.max_store_bytes &&
           bytes <= limits.max_store_bytes - stored_bytes;
}

} // namespace Vulkan::PipelineBinaryCache
