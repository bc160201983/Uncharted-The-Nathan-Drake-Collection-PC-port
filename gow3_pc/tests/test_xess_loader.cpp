// SPDX-License-Identifier: GPL-2.0-or-later
//
// XeSS loader tests without Intel's runtime or a Vulkan device:
// - the missing default libxess.dll is reported, not a crash;
// - a synthetic libxess-3.9.9.dll (tests/fake_xess_runtime.cpp) is selected through
//   GOW3_XESS_DLL / xess_dll, checked for its xessGetVersion, and listed by InstalledDlls;
// - XeSS quality mapping follows the render/output scale.

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <process.h>
#include <string>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "video_core/renderer_vulkan/vk_xess.h"
#include "xess/xess_vk.h"

VULKAN_HPP_DEFAULT_DISPATCH_LOADER_DYNAMIC_STORAGE

namespace {

std::string ExecutableDirectory() {
    wchar_t path[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
    return std::filesystem::path{std::wstring{path, length}}.parent_path().string();
}

void SetEnv(const char* name, const char* value) {
    _putenv_s(name, value ? value : "");
}

int MissingRun() {
    // No real libxess.dll is expected in the build output; the configured version does not exist,
    // so the loader falls back to the missing default libxess.dll and reports it.
    SetEnv("GOW3_XESS_DLL", "libxess-2.0.1.dll");
    Vulkan::Xess* xess = Vulkan::Xess::Get();
    assert(!xess->Available());
    assert(xess->Problem().find("libxess.dll") != std::string::npos);
    std::printf("XeSS loader: missing runtime reported: %s\n", xess->Problem().c_str());
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::string{argv[1]} == "--missing") {
        return MissingRun();
    }
    // A real libxess.dll next to the test would make the missing-runtime child unpredictable.
    const auto out = std::filesystem::path{ExecutableDirectory()};
    if (std::filesystem::exists(out / "libxess.dll")) {
        std::printf("XeSS loader: skipped (libxess.dll is installed next to the test)\n");
        return 0;
    }
    const auto fake = out / "libxess-3.9.9.dll";
    assert(std::filesystem::is_regular_file(fake));

    // Child process: the default runtime is absent and the failure is reported cleanly.
    SetEnv("GOW3_XESS_DLL", "libxess-2.0.1.dll");
    const std::string self = argv[0];
    const char* child_args[] = {self.c_str(), "--missing", nullptr};
    const intptr_t child = _spawnv(_P_WAIT, self.c_str(), child_args);
    assert(child == 0);
    std::printf("XeSS loader: missing-runtime child passed\n");

    // Parent: load the synthetic versioned runtime selected through the environment.
    SetEnv("GOW3_XESS_DLL", "libxess-3.9.9.dll");
    Vulkan::Xess* xess = Vulkan::Xess::Get();
    assert(xess->LibraryFile() == "libxess-3.9.9.dll");
    assert(xess->LibraryVersion() == "3.9.9");
    assert(!xess->Available());  // no device/Initialize yet
    assert(xess->Problem().empty());

    const auto choices = Vulkan::Xess::InstalledDlls();
    assert(!choices.empty());
    assert(choices[0].file.empty() && choices[0].label == "Default (libxess.dll)");
    bool listed = false;
    for (const auto& choice : choices) {
        if (choice.file == "libxess-3.9.9.dll" && choice.label == "XeSS 3.9.9") {
            listed = true;
        }
        assert(choice.file != "libxess_fg.dll");
    }
    assert(listed);

    // InstalledDlls orders side-by-side runtimes by parsed version numbers, not file names:
    // 3.9.9 > 2.10.0 > 2.9.0 (lexicographic names would put 2.9.0 before 2.10.0).
    const auto older = out / "libxess-2.9.0.dll";
    const auto newer = out / "libxess-2.10.0.dll";
    for (const auto& path : {older, newer}) {
        FILE* file = std::fopen(path.string().c_str(), "wb");
        assert(file);
        std::fclose(file);
    }
    const auto sorted = Vulkan::Xess::InstalledDlls();
    int fake_at = -1, newer_at = -1, older_at = -1;
    for (int i = 0; i < int(sorted.size()); ++i) {
        if (sorted[i].file == "libxess-3.9.9.dll") fake_at = i;
        if (sorted[i].file == "libxess-2.10.0.dll") newer_at = i;
        if (sorted[i].file == "libxess-2.9.0.dll") older_at = i;
    }
    assert(fake_at > 0 && newer_at > fake_at && older_at > newer_at);
    std::filesystem::remove(older);
    std::filesystem::remove(newer);

    using Vulkan::Xess;
    assert(Xess::QualityForScale(1.0f) == XESS_QUALITY_SETTING_AA);
    assert(Xess::QualityForScale(1.5f) == XESS_QUALITY_SETTING_ULTRA_QUALITY);
    assert(Xess::QualityForScale(1.7f) == XESS_QUALITY_SETTING_QUALITY);
    assert(Xess::QualityForScale(2.0f) == XESS_QUALITY_SETTING_BALANCED);
    assert(Xess::QualityForScale(2.3f) == XESS_QUALITY_SETTING_PERFORMANCE);
    assert(Xess::QualityForScale(3.0f) == XESS_QUALITY_SETTING_ULTRA_PERFORMANCE);

    std::printf("XeSS loader tests PASS\n");
    return 0;
}
