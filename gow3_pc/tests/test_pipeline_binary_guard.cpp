// SPDX-License-Identifier: GPL-2.0-or-later
// Bounds of the opt-in pipeline binary store (vk_pipeline_binary_guard.h); no GPU needed.
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include "video_core/renderer_vulkan/vk_pipeline_binary_guard.h"

using namespace Vulkan::PipelineBinaryCache;

namespace {
void SetEnv(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    if (*value) {
        setenv(name, value, 1);
    } else {
        unsetenv(name);
    }
#endif
}

void TestLimits() {
    const GuardLimits defaults = GuardLimitsFromText(nullptr, nullptr);
    assert(defaults.max_file_bytes == 256 * KiB);
    assert(defaults.max_store_bytes == 256 * MiB);
    const GuardLimits specified = GuardLimitsFromText("128", "1");
    assert(specified.max_file_bytes == 128 * KiB);
    assert(specified.max_store_bytes == 1 * MiB);
    // Empty, zero, malformed and negative values keep the defaults.
    for (const char* bad : {"", "0", "abc", "12x", "-1", " "}) {
        const GuardLimits limits = GuardLimitsFromText(bad, bad);
        assert(limits.max_file_bytes == defaults.max_file_bytes);
        assert(limits.max_store_bytes == defaults.max_store_bytes);
    }
    // Huge values are clamped instead of overflowing.
    const GuardLimits clamped = GuardLimitsFromText("999999999999999999999", "999999999999999999999");
    assert(clamped.max_file_bytes == MaxBinaryFileKiB * KiB);
    assert(clamped.max_store_bytes == MaxBinaryStoreMiB * MiB);
    // A store limit below one pipeline's limit is raised to one pipeline.
    const GuardLimits raised = GuardLimitsFromText("2048", "1");
    assert(raised.max_file_bytes == 2 * MiB && raised.max_store_bytes == 2 * MiB);
}

void TestEnvironment() {
    SetEnv("GOW3_PIPELINE_BINARY_MAX_KB", "");
    SetEnv("GOW3_PIPELINE_BINARY_MAX_MB", "");
    GuardLimits limits = GuardLimitsFromEnvironment();
    assert(limits.max_file_bytes == 256 * KiB && limits.max_store_bytes == 256 * MiB);
    SetEnv("GOW3_PIPELINE_BINARY_MAX_KB", "512");
    SetEnv("GOW3_PIPELINE_BINARY_MAX_MB", "1024");
    limits = GuardLimitsFromEnvironment();
    assert(limits.max_file_bytes == 512 * KiB && limits.max_store_bytes == 1024 * MiB);
    SetEnv("GOW3_PIPELINE_BINARY_MAX_KB", "");
    SetEnv("GOW3_PIPELINE_BINARY_MAX_MB", "");
}

void TestFitChecks() {
    const GuardLimits limits = GuardLimitsFromText("64", "1");
    assert(BinaryFitsFileLimit(limits, 1));
    assert(BinaryFitsFileLimit(limits, 64 * KiB));
    assert(!BinaryFitsFileLimit(limits, 0));
    assert(!BinaryFitsFileLimit(limits, 64 * KiB + 1));
    assert(BinaryFitsStoreLimit(limits, 0, 1 * MiB));
    assert(BinaryFitsStoreLimit(limits, 1 * MiB - 1, 1));
    assert(!BinaryFitsStoreLimit(limits, 1 * MiB, 1));
    assert(!BinaryFitsStoreLimit(limits, 1 * MiB + 1, 0));
    // No wraparound for values near the integer limit.
    const GuardLimits huge{static_cast<std::uint64_t>(-1), static_cast<std::uint64_t>(-1)};
    assert(!BinaryFitsStoreLimit(huge, static_cast<std::uint64_t>(-1), 1));
    assert(BinaryFitsStoreLimit(huge, 0, static_cast<std::uint64_t>(-1)));
}
} // namespace

int main() {
#ifdef _WIN32
    _set_error_mode(_OUT_TO_STDERR);
#endif
    TestLimits();
    TestEnvironment();
    TestFitChecks();
    std::puts("pipeline-binary-guard-test: passed");
    return 0;
}
