// SPDX-License-Identifier: GPL-2.0-or-later
// gow3: AMD FidelityFX SDK 2.4.0 Vulkan provider wrapper (public FFX signed API).
#include "video_core/renderer_vulkan/ffx_official.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include <vulkan/vulkan.h>

#include "ffx_api.h"
#include "vk/ffx_api_vk.h"
#include "ffx_upscale.h"
#include "ffx_framegeneration.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan::FfxOfficial {

namespace {

#ifdef _WIN32

std::wstring Widen(const char* text) {
    if (!text || !text[0]) {
        return {};
    }
    const int size = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
    if (size <= 1) {
        return {};
    }
    std::wstring out(size_t(size - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text, -1, out.data(), size);
    return out;
}

std::wstring ExeDirectoryW() {
    std::wstring buffer(32768, L'\0');
    const DWORD length =
        GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size()) {
        return {};
    }
    buffer.resize(length);
    const size_t slash = buffer.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring{} : buffer.substr(0, slash + 1);
}

std::wstring DllPathW(const wchar_t* name, const char* env) {
    if (const char* override_path = std::getenv(env); override_path && override_path[0]) {
        return Widen(override_path);
    }
    return ExeDirectoryW() + name;
}

bool ExistsW(const std::wstring& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

// ---- optional adapter-identity shim for the on-demand FSR 4 Lite path ---------------------
//
// AMD's signed Vulkan provider picks its 4.1.2 network from the Windows kernel driver's
// family/revision and the Vulkan physical-device vendor. The public FFX API has no model
// selector. For the selectable "FSR 4.1.2 Lite" option we interpose only on
// the provider module's import table in memory while that module is loaded in Lite mode:
// it presents a Strix Point (family 0x96, revision 0x01) adapter with FP8 extensions hidden,
// so the provider accepts its own shipped INT8 Lite network. The signed file on disk is never
// modified. Normal FSR 3/4 operation runs with the shim disabled.

bool g_force_lite = false;
FARPROC(WINAPI* g_real_gpa)(HMODULE, LPCSTR) = nullptr;
PFN_vkEnumerateDeviceExtensionProperties g_real_enum = nullptr;
PFN_vkGetPhysicalDeviceProperties g_real_props = nullptr;
PFN_vkGetPhysicalDeviceProperties2 g_real_props2 = nullptr;

struct KmtAdapter {
    UINT handle;
    LUID luid;
    ULONG sources;
    BOOL precise;
};
struct KmtEnum {
    ULONG count;
    KmtAdapter adapters[16];
};
struct KmtQuery {
    UINT adapter;
    UINT type;
    void* data;
    UINT size;
};

LONG APIENTRY SpoofKmtEnum(KmtEnum* enumeration) {
    if (!enumeration) {
        return static_cast<LONG>(0xc000000d);
    }
    std::memset(enumeration, 0, sizeof(*enumeration));
    enumeration->count = 1;
    enumeration->adapters[0].handle = 0x40000040u;
    enumeration->adapters[0].sources = 1;
    return 0;
}

LONG APIENTRY SpoofKmtQuery(KmtQuery* query) {
    if (!query || query->type != 0 || !query->data || query->size < 0x38) {
        return static_cast<LONG>(0xc000000d);
    }
    std::memset(query->data, 0, query->size);
    // AMD's private UM driver data read by the provider: family at +0x30, revision at +0x34.
    auto* words = static_cast<uint32_t*>(query->data);
    words[0x30 / 4] = 0x96;
    words[0x34 / 4] = 0x01;
    return 0;
}

FARPROC WINAPI SpoofGetProcAddress(HMODULE module, LPCSTR name) {
    if (g_force_lite && name && reinterpret_cast<uintptr_t>(name) > 0xffff) {
        if (std::strcmp(name, "D3DKMTEnumAdapters") == 0) {
            return reinterpret_cast<FARPROC>(&SpoofKmtEnum);
        }
        if (std::strcmp(name, "D3DKMTQueryAdapterInfo") == 0) {
            return reinterpret_cast<FARPROC>(&SpoofKmtQuery);
        }
    }
    return g_real_gpa(module, name);
}

bool HiddenExtension(const char* name) {
    return g_force_lite &&
           (std::strcmp(name, "VK_KHR_cooperative_matrix") == 0 ||
            std::strcmp(name, "VK_EXT_shader_float8") == 0);
}

VkResult VKAPI_CALL SpoofEnumerateDeviceExtensionProperties(
    VkPhysicalDevice physical, const char* layer, uint32_t* count,
    VkExtensionProperties* out) {
    if (!g_force_lite || layer != nullptr || !count) {
        return g_real_enum(physical, layer, count, out);
    }
    uint32_t all = 0;
    VkResult result = g_real_enum(physical, layer, &all, nullptr);
    if (result != VK_SUCCESS) {
        return result;
    }
    std::vector<VkExtensionProperties> extensions(all);
    result = g_real_enum(physical, layer, &all, extensions.data());
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
        return result;
    }
    extensions.resize(all);
    extensions.erase(std::remove_if(extensions.begin(), extensions.end(),
                                    [](const VkExtensionProperties& extension) {
                                        return HiddenExtension(extension.extensionName);
                                    }),
                     extensions.end());
    if (!out) {
        *count = static_cast<uint32_t>(extensions.size());
        return VK_SUCCESS;
    }
    const uint32_t capacity = *count;
    const uint32_t written = std::min<uint32_t>(capacity, uint32_t(extensions.size()));
    std::copy_n(extensions.begin(), written, out);
    *count = written;
    return written < extensions.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

void VKAPI_CALL SpoofProperties(VkPhysicalDevice physical, VkPhysicalDeviceProperties* out) {
    g_real_props(physical, out);
    if (g_force_lite && out) {
        out->vendorID = 0x1002;
        out->deviceID = 0x150e;
    }
}

void VKAPI_CALL SpoofProperties2(VkPhysicalDevice physical,
                                 VkPhysicalDeviceProperties2* out) {
    g_real_props2(physical, out);
    if (g_force_lite && out) {
        out->properties.vendorID = 0x1002;
        out->properties.deviceID = 0x150e;
    }
}

void* PatchImport(void* module, const char* dll, const char* name, void* replacement) {
    auto* base = static_cast<uint8_t*>(module);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (!dos || dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return nullptr;
    }
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        return nullptr;
    }
    const IMAGE_DATA_DIRECTORY directory =
        nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!directory.VirtualAddress) {
        return nullptr;
    }
    for (auto* descriptor =
             reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + directory.VirtualAddress);
         descriptor->Name; ++descriptor) {
        const char* imported_dll = reinterpret_cast<const char*>(base + descriptor->Name);
        if (_stricmp(imported_dll, dll) != 0) {
            continue;
        }
        auto* lookup = reinterpret_cast<IMAGE_THUNK_DATA64*>(
            base + (descriptor->OriginalFirstThunk ? descriptor->OriginalFirstThunk
                                                   : descriptor->FirstThunk));
        auto* iat = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + descriptor->FirstThunk);
        for (; lookup->u1.AddressOfData; ++lookup, ++iat) {
            if (IMAGE_SNAP_BY_ORDINAL64(lookup->u1.Ordinal)) {
                continue;
            }
            const auto* import =
                reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + lookup->u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char*>(import->Name), name) != 0) {
                continue;
            }
            DWORD old_protect = 0;
            if (!VirtualProtect(&iat->u1.Function, sizeof(void*), PAGE_READWRITE,
                                &old_protect)) {
                return nullptr;
            }
            void* previous = reinterpret_cast<void*>(iat->u1.Function);
            iat->u1.Function = reinterpret_cast<ULONGLONG>(replacement);
            VirtualProtect(&iat->u1.Function, sizeof(void*), old_protect, &old_protect);
            return previous;
        }
    }
    return nullptr;
}

bool InstallIdentityShim(HMODULE module, std::string* problem) {
    auto* base = reinterpret_cast<void*>(module);
    void* gpa = PatchImport(base, "KERNEL32.dll", "GetProcAddress",
                            reinterpret_cast<void*>(&SpoofGetProcAddress));
    if (!gpa) {
        if (problem) {
            *problem = "official FSR 4 provider has no GetProcAddress import";
        }
        return false;
    }
    g_real_gpa = reinterpret_cast<decltype(g_real_gpa)>(gpa);
    void* enumerate = PatchImport(
        base, "vulkan-1.dll", "vkEnumerateDeviceExtensionProperties",
        reinterpret_cast<void*>(&SpoofEnumerateDeviceExtensionProperties));
    void* properties = PatchImport(base, "vulkan-1.dll", "vkGetPhysicalDeviceProperties",
                                   reinterpret_cast<void*>(&SpoofProperties));
    void* properties2 = PatchImport(base, "vulkan-1.dll", "vkGetPhysicalDeviceProperties2",
                                    reinterpret_cast<void*>(&SpoofProperties2));
    if (!enumerate || !properties || !properties2) {
        if (problem) {
            *problem = "official FSR 4 provider has an unexpected Vulkan import table";
        }
        return false;
    }
    g_real_enum = reinterpret_cast<decltype(g_real_enum)>(enumerate);
    g_real_props = reinterpret_cast<decltype(g_real_props)>(properties);
    g_real_props2 = reinterpret_cast<decltype(g_real_props2)>(properties2);
    return true;
}

#else

bool g_force_lite = false;
bool InstallIdentityShim(void*, std::string* problem) {
    if (problem) {
        *problem = "the official AMD Vulkan effect DLL is available on Windows only";
    }
    return false;
}

#endif

std::string ErrorCodeText(const char* what, ffxReturnCode_t code) {
    return std::string{what} + " failed (code " + std::to_string(code) + ")";
}

struct UpscaleModule {
    HMODULE module = nullptr;
    bool loaded_force_lite = false;
    bool shim_attempted = false;
    bool shim_ok = false;
    std::string shim_error;
    int active_contexts = 0;
    bool versions_queried = false;
    std::vector<Version> versions;

    PfnFfxCreateContext create = nullptr;
    PfnFfxDestroyContext destroy = nullptr;
    PfnFfxConfigure configure = nullptr;
    PfnFfxQuery query = nullptr;
    PfnFfxDispatch dispatch = nullptr;
};

UpscaleModule g_upscaler;
// DittoSR (MIT, https://github.com/Vancete/DittoSR) ships as a separate lightweight FFX
// provider DLL. It has its own module state so the official AMD and DittoSR providers can
// both be loaded and switched live without disturbing each other's contexts.
UpscaleModule g_ditto;

void ResetUpscaleModuleAfterUnload() {
    g_upscaler = UpscaleModule{};
    g_force_lite = false;
}

bool UnloadUpscaleModule(std::string* problem) {
#ifdef _WIN32
    if (!g_upscaler.module) {
        return true;
    }
    if (g_upscaler.active_contexts > 0) {
        if (problem) {
            *problem = "official FSR provider is still in use";
        }
        return false;
    }
    HMODULE module = g_upscaler.module;
    g_upscaler = UpscaleModule{};
    g_force_lite = false;
    FreeLibrary(module);
    HMODULE still_loaded = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       L"amd_fidelityfx_upscaler_vk.dll", &still_loaded);
    if (still_loaded) {
        if (problem) {
            *problem = "official FSR provider could not be reloaded for the requested model";
        }
        return false;
    }
    return true;
#else
    if (problem) {
        *problem = "the official AMD Vulkan upscaler DLL is available on Windows only";
    }
    return false;
#endif
}

bool EnsureUpscaleModule(bool force_lite, std::string* problem) {
#ifdef _WIN32
    if (g_upscaler.module && g_upscaler.loaded_force_lite != force_lite) {
        if (!UnloadUpscaleModule(problem)) {
            return false;
        }
    }
    if (!g_upscaler.module) {
        const std::wstring path = DllPathW(L"amd_fidelityfx_upscaler_vk.dll",
                                           "GOW3_FFX_UPSCALER_VK");
        if (!ExistsW(path)) {
            if (problem) {
                *problem = "amd_fidelityfx_upscaler_vk.dll is not installed";
            }
            return false;
        }
        HMODULE module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!module) {
            if (problem) {
                *problem = "amd_fidelityfx_upscaler_vk.dll could not be loaded (error " +
                           std::to_string(GetLastError()) + ")";
            }
            return false;
        }
        auto query = reinterpret_cast<PfnFfxQuery>(GetProcAddress(module, "ffxQuery"));
        auto create = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(module, "ffxCreateContext"));
        auto destroy = reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(module, "ffxDestroyContext"));
        auto configure = reinterpret_cast<PfnFfxConfigure>(GetProcAddress(module, "ffxConfigure"));
        auto dispatch = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(module, "ffxDispatch"));
        if (!query || !create || !destroy || !configure || !dispatch) {
            FreeLibrary(module);
            if (problem) {
                *problem = "amd_fidelityfx_upscaler_vk.dll does not export the FFX API";
            }
            return false;
        }
        g_upscaler.module = module;
        g_upscaler.query = query;
        g_upscaler.create = create;
        g_upscaler.destroy = destroy;
        g_upscaler.configure = configure;
        g_upscaler.dispatch = dispatch;
        g_upscaler.loaded_force_lite = force_lite;
        g_upscaler.shim_attempted = false;
        g_upscaler.shim_ok = false;
        g_upscaler.shim_error.clear();
        g_upscaler.versions_queried = false;
        g_upscaler.versions.clear();
    }
    if (!g_upscaler.shim_attempted) {
        g_upscaler.shim_attempted = true;
        g_upscaler.shim_ok = InstallIdentityShim(g_upscaler.module, &g_upscaler.shim_error);
    }
    if (force_lite && !g_upscaler.shim_ok) {
        if (problem) {
            *problem = g_upscaler.shim_error.empty()
                           ? "official FSR 4 Lite on-demand model selection is unavailable"
                           : g_upscaler.shim_error;
        }
        return false;
    }
    g_force_lite = force_lite;
    return true;
#else
    (void)force_lite;
    if (problem) {
        *problem = "the official AMD Vulkan upscaler DLL is available on Windows only";
    }
    return false;
#endif
}

bool EnsureDittoModule(std::string* problem) {
#ifdef _WIN32
    if (g_ditto.module) {
        return true;
    }
    const std::wstring path = DllPathW(L"dittosr_vk.dll", "GOW3_DITTOSR_VK");
    if (!ExistsW(path)) {
        if (problem) {
            *problem = "dittosr_vk.dll is not installed";
        }
        return false;
    }
    HMODULE module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!module) {
        if (problem) {
            *problem = "dittosr_vk.dll could not be loaded (error " +
                       std::to_string(GetLastError()) + ")";
        }
        return false;
    }
    auto query = reinterpret_cast<PfnFfxQuery>(GetProcAddress(module, "ffxQuery"));
    auto create = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(module, "ffxCreateContext"));
    auto destroy = reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(module, "ffxDestroyContext"));
    auto configure = reinterpret_cast<PfnFfxConfigure>(GetProcAddress(module, "ffxConfigure"));
    auto dispatch = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(module, "ffxDispatch"));
    if (!query || !create || !destroy || !configure || !dispatch) {
        FreeLibrary(module);
        if (problem) {
            *problem = "dittosr_vk.dll does not export the FFX API";
        }
        return false;
    }
    g_ditto.module = module;
    g_ditto.query = query;
    g_ditto.create = create;
    g_ditto.destroy = destroy;
    g_ditto.configure = configure;
    g_ditto.dispatch = dispatch;
    g_ditto.versions_queried = false;
    g_ditto.versions.clear();
    return true;
#else
    (void)problem;
    return false;
#endif
}

std::vector<Version> QueryVersions(UpscaleModule& state, bool force_lite, u64 create_type,
                                   const Instance& instance, std::string* problem) {
    if (&state == &g_ditto) {
        if (!EnsureDittoModule(problem)) {
            return {};
        }
    } else if (!EnsureUpscaleModule(force_lite, problem)) {
        return {};
    }
    if (state.versions_queried) {
        return state.versions;
    }
    VkDeviceContext device{};
    device.vkDevice = static_cast<VkDevice>(instance.GetDevice());
    device.vkPhysicalDevice = static_cast<VkPhysicalDevice>(instance.GetPhysicalDevice());
    device.vkDeviceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;
    ffxQueryDescGetVersions query{};
    query.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    query.createDescType = create_type;
    query.device = &device;
    u64 count = 0;
    query.outputCount = &count;
    ffxReturnCode_t result = state.query(nullptr, &query.header);
    if (result != FFX_API_RETURN_OK || count == 0 || count > 64) {
        if (problem) {
            *problem = ErrorCodeText("official provider version query", result);
        }
        state.versions_queried = true;
        state.versions.clear();
        return {};
    }
    std::vector<u64> ids(size_t(count), 0);
    std::vector<const char*> names(size_t(count), nullptr);
    query.versionIds = ids.data();
    query.versionNames = names.data();
    result = state.query(nullptr, &query.header);
    if (result != FFX_API_RETURN_OK) {
        if (problem) {
            *problem = ErrorCodeText("official provider version list", result);
        }
        state.versions_queried = true;
        state.versions.clear();
        return {};
    }
    state.versions.clear();
    state.versions.reserve(ids.size());
    for (size_t i = 0; i < ids.size(); ++i) {
        if (names[i] && names[i][0]) {
            state.versions.push_back({ids[i], names[i]});
        }
    }
    state.versions_queried = true;
    return state.versions;
}

std::array<int, 3> ParseVersion(const std::string& name) {
    std::array<int, 3> parts{0, 0, 0};
    int index = 0;
    const char* p = name.c_str();
    while (*p && index < 3) {
        while (*p && (*p < '0' || *p > '9')) {
            ++p;
        }
        if (!*p) {
            break;
        }
        int value = 0;
        while (*p >= '0' && *p <= '9') {
            value = value * 10 + (*p - '0');
            ++p;
        }
        parts[size_t(index++)] = value;
    }
    return parts;
}

bool SelectVersion(const std::vector<Version>& versions, int wanted_major, Version* out) {
    bool found = false;
    Version best{};
    std::array<int, 3> best_parts{-1, -1, -1};
    for (const Version& version : versions) {
        const auto parts = ParseVersion(version.name);
        if (parts[0] != wanted_major) {
            continue;
        }
        if (!found || parts > best_parts) {
            best = version;
            best_parts = parts;
            found = true;
        }
    }
    if (found && out) {
        *out = best;
    }
    return found;
}

FfxApiResource MakeResource(const Image& image, FfxApiResourceState state,
                            FfxApiResourceUsage usage) {
    FfxApiResource resource{};
    resource.resource = reinterpret_cast<void*>(static_cast<VkImage>(image.image));
    resource.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
    resource.description.format =
        ffxApiGetSurfaceFormatVK(static_cast<VkFormat>(image.format));
    resource.description.width = image.width;
    resource.description.height = image.height;
    resource.description.depth = 1;
    resource.description.mipCount = 1;
    resource.description.flags = FFX_API_RESOURCE_FLAGS_NONE;
    resource.description.usage = usage;
    resource.state = state;
    return resource;
}

FfxApiResource MakeDepthResource(const Image& image) {
    const FfxApiResourceUsage usage =
        static_cast<FfxApiResourceUsage>(FFX_API_RESOURCE_USAGE_DEPTHTARGET |
                                         (ffxApiIsStencilFormat(static_cast<VkFormat>(image.format))
                                              ? FFX_API_RESOURCE_USAGE_STENCILTARGET
                                              : 0));
    return MakeResource(image, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ, usage);
}

FfxApiResource EmptyResource(FfxApiResourceState state) {
    FfxApiResource resource{};
    resource.state = state;
    return resource;
}

void Transition(vk::CommandBuffer cmdbuf, vk::Image image, vk::ImageAspectFlags aspect,
                vk::ImageLayout old_layout, vk::ImageLayout new_layout,
                vk::PipelineStageFlags2 src_stage, vk::AccessFlags2 src_access,
                vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access) {
    const vk::ImageMemoryBarrier2 barrier{
        .srcStageMask = src_stage,
        .srcAccessMask = src_access,
        .dstStageMask = dst_stage,
        .dstAccessMask = dst_access,
        .oldLayout = old_layout,
        .newLayout = new_layout,
        .image = image,
        .subresourceRange = {aspect, 0, 1, 0, 1},
    };
    cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
}

constexpr auto kAllStages = vk::PipelineStageFlagBits2::eAllCommands;
constexpr auto kCompute = vk::PipelineStageFlagBits2::eComputeShader;
constexpr auto kReadAccess = vk::AccessFlagBits2::eShaderRead |
                             vk::AccessFlagBits2::eShaderSampledRead |
                             vk::AccessFlagBits2::eShaderStorageRead;
constexpr auto kWriteAccess = vk::AccessFlagBits2::eMemoryRead |
                              vk::AccessFlagBits2::eMemoryWrite |
                              vk::AccessFlagBits2::eShaderWrite;
constexpr auto kGenericWrite = vk::AccessFlagBits2::eMemoryWrite |
                               vk::AccessFlagBits2::eShaderWrite |
                               vk::AccessFlagBits2::eColorAttachmentWrite |
                               vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
                               vk::AccessFlagBits2::eTransferWrite;

void ToRead(vk::CommandBuffer cmdbuf, vk::Image image, vk::ImageAspectFlags aspect) {
    Transition(cmdbuf, image, aspect, vk::ImageLayout::eGeneral,
               vk::ImageLayout::eShaderReadOnlyOptimal, kAllStages, kGenericWrite, kCompute,
               kReadAccess);
}

void FromRead(vk::CommandBuffer cmdbuf, vk::Image image, vk::ImageAspectFlags aspect) {
    Transition(cmdbuf, image, aspect, vk::ImageLayout::eShaderReadOnlyOptimal,
               vk::ImageLayout::eGeneral, kCompute,
               vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderSampledRead |
                   vk::AccessFlagBits2::eShaderStorageRead,
               kAllStages, kWriteAccess);
}

void MakeVisible(vk::CommandBuffer cmdbuf, vk::Image image, vk::ImageAspectFlags aspect) {
    Transition(cmdbuf, image, aspect, vk::ImageLayout::eGeneral, vk::ImageLayout::eGeneral,
               kAllStages, kGenericWrite, kCompute, kReadAccess);
}

} // namespace

bool Installed(bool framegen) {
#ifdef _WIN32
    return ExistsW(DllPathW(framegen ? L"amd_fidelityfx_framegeneration_vk.dll"
                                     : L"amd_fidelityfx_upscaler_vk.dll",
                            framegen ? "GOW3_FFX_FRAMEGEN_VK" : "GOW3_FFX_UPSCALER_VK"));
#else
    (void)framegen;
    return false;
#endif
}

std::string InstallHint(bool framegen) {
    return framegen
               ? "The bundled AMD FidelityFX SDK 2.4.0 Frame Generation Vulkan runtime "
                 "(amd_fidelityfx_framegeneration_vk.dll) is missing from this install; reinstall "
                 "the package or place the file next to gow3-probe.exe"
               : "The bundled AMD FidelityFX SDK 2.4.0 Upscaler Vulkan runtime "
                 "(amd_fidelityfx_upscaler_vk.dll) is missing from this install; reinstall the "
                 "package or place the file next to gow3-probe.exe";
}

std::vector<Version> QueryUpscaleVersions(const Instance& instance, bool force_lite,
                                          std::string* problem) {
    std::string local_problem;
    const std::vector<Version> versions =
        QueryVersions(g_upscaler, force_lite, FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE,
                      instance, &local_problem);
    if (problem) {
        *problem = local_problem;
    }
    return versions;
}

std::vector<Version> QueryDittoVersions(const Instance& instance, std::string* problem) {
    return QueryVersions(g_ditto, false, FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, instance,
                         problem);
}

bool HasMajor(const std::vector<Version>& versions, int major) {
    return std::any_of(versions.begin(), versions.end(), [major](const Version& version) {
        return ParseVersion(version.name)[0] == major;
    });
}

// ---- official upscaler -----------------------------------------------------------------------

struct Upscaler::Impl {
    const Instance& instance;
    Scheduler& scheduler;
    Role role;
    UpscaleModule* module = &g_upscaler;
    ffxContext context = nullptr;
    bool fatal = false;
    std::string problem;
    u64 context_key = 0;
    bool have_key = false;

    Impl(const Instance& instance_, Scheduler& scheduler_, Role role_)
        : instance{instance_}, scheduler{scheduler_}, role{role_} {}

    ~Impl() {
        Destroy(false);
    }

    UpscaleModule& Module() {
        return module ? *module : g_upscaler;
    }

    bool ForceLite() const {
        return role == Role::Fsr4Lite;
    }

    int WantedMajor() const {
        return role == Role::Fsr4 || role == Role::Fsr4Lite ? 4 : 3;
    }

    bool IsDitto() const {
        return role == Role::Ditto;
    }

    bool IsFsr3Like() const {
        return role == Role::Fsr3 || role == Role::Ditto;
    }

    void Destroy(bool recording) {
        if (!context) {
            return;
        }
        if (recording) {
            scheduler.WaitSubmitted();
        } else {
            scheduler.Finish();
        }
        UpscaleModule& mod = Module();
        if (mod.module && mod.destroy) {
            g_force_lite = ForceLite();
            mod.destroy(&context, nullptr);
        }
        context = nullptr;
        if (mod.active_contexts > 0) {
            --mod.active_contexts;
        }
        have_key = false;
    }

    void Fail(std::string text, bool permanent) {
        if (problem != text) {
            std::printf("Upscaler: FSR official provider: %s\n", text.c_str());
        }
        problem = std::move(text);
        fatal |= permanent;
    }

    u64 MakeKey(const Frame& frame) const {
        u64 key = 0x9e3779b97f4a7c15ull;
        const auto mix = [&key](u64 value) {
            key ^= value + 0x9e3779b97f4a7c15ull + (key << 6) + (key >> 2);
        };
        mix(static_cast<u64>(role));
        mix(static_cast<u64>(frame.hdr));
        mix(static_cast<u64>(frame.non_linear_srgb));
        mix(static_cast<u64>(frame.auto_exposure));
        mix(frame.render_width);
        mix(frame.render_height);
        mix(frame.output.width);
        mix(frame.output.height);
        return key;
    }

    bool EnsureContext(const Frame& frame) {
        if (context) {
            return true;
        }
        if (fatal) {
            return false;
        }
        if (IsDitto()) {
            module = &g_ditto;
            if (!EnsureDittoModule(&problem)) {
                fatal = false;
                return false;
            }
        } else {
            module = &g_upscaler;
            if (!EnsureUpscaleModule(ForceLite(), &problem)) {
                fatal = !Installed(false);
                return false;
            }
        }
        const std::vector<Version> versions = QueryVersions(
            Module(), ForceLite(), FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, instance, &problem);
        Version selected{};
        if (!SelectVersion(versions, WantedMajor(), &selected)) {
            Fail(std::string{IsDitto() ? "DittoSR provider" : IsFsr3Like() ? "FSR 3.1.6"
                                                                           : "FSR 4.1.2"} +
                     (IsDitto() ? " did not report a compatible FSR 3.1 version"
                                : " is not offered by AMD's official provider for this GPU"),
                 true);
            return false;
        }
        VkDeviceContext device{};
        device.vkDevice = static_cast<VkDevice>(instance.GetDevice());
        device.vkPhysicalDevice = static_cast<VkPhysicalDevice>(instance.GetPhysicalDevice());
        device.vkDeviceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;

        ffxCreateBackendVKDesc backend{};
        backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
        backend.deviceContext = device;

        // DittoSR (an MIT-licensed third-party lightweight FFX upscaler provider) is built
        // against the older FFX API (SDK 1/2.x): it expects the legacy Vulkan backend descriptor
        // id 0x3 and flat device fields rather than SDK 2.4's backend sub-id / VkDeviceContext.
        // Detect it by its provider name and supply that compatible descriptor; AMD's signed
        // provider keeps using the current SDK 2.4 descriptor above.
        const bool dittosr_provider = IsDitto() || selected.name.rfind("DittoSR", 0) == 0;
        ffxCreateBackendVKDesc_DEPRECATED legacy_backend{};
        legacy_backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK_DEPRECATED;
        legacy_backend.vkDevice = device.vkDevice;
        legacy_backend.vkPhysicalDevice = device.vkPhysicalDevice;
        legacy_backend.vkDeviceProcAddr = device.vkDeviceProcAddr;

        ffxOverrideVersion override_version{};
        override_version.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
        override_version.versionId = selected.id;

        ffxCreateContextDescUpscaleVersion api_version{};
        api_version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
        api_version.version = FFX_UPSCALER_VERSION;

        ffxCreateContextDescUpscale desc{};
        desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        desc.maxRenderSize = {frame.render_width, frame.render_height};
        desc.maxUpscaleSize = {frame.output.width, frame.output.height};
        desc.flags = 0;
        if (frame.hdr) {
            desc.flags |= FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE;
        }
        if (IsFsr3Like()) {
            if (frame.hdr) {
                desc.flags |= FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
            }
        } else {
            if (frame.auto_exposure) {
                desc.flags |= FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
            }
            if (!frame.hdr && frame.non_linear_srgb) {
                desc.flags |= FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE;
            }
        }
        desc.header.pNext = &api_version.header;
        api_version.header.pNext = &override_version.header;
        if (dittosr_provider) {
            override_version.header.pNext = &legacy_backend.header;
            legacy_backend.header.pNext = nullptr;
        } else {
            override_version.header.pNext = &backend.header;
            backend.header.pNext = nullptr;
        }

        g_force_lite = ForceLite();
        const ffxReturnCode_t result = Module().create(&context, &desc.header, nullptr);
        if (result != FFX_API_RETURN_OK || !context) {
            context = nullptr;
            Fail(ErrorCodeText("official upscale context creation", result), true);
            return false;
        }
        ++Module().active_contexts;
        have_key = true;
        context_key = MakeKey(frame);
        if (dittosr_provider) {
            std::printf("Upscaler: DittoSR provider %s\n", selected.name.c_str());
        } else {
            std::printf("Upscaler: official AMD FidelityFX SDK %s%s\n", selected.name.c_str(),
                        ForceLite() ? " Lite" : "");
        }
        std::fflush(stdout);
        return true;
    }

    bool Record(const Frame& frame) {
        if (fatal) {
            return false;
        }
        const bool valid = frame.cmdbuf && frame.color.image && frame.depth.image &&
                           frame.motion.image && frame.output.image && frame.render_width &&
                           frame.render_height && frame.output.width && frame.output.height;
        if (!valid) {
            Fail("official upscale dispatch: missing frame inputs", false);
            return false;
        }
        const u64 key = MakeKey(frame);
        if (have_key && context_key != key) {
            Destroy(true);
        }
        if (!EnsureContext(frame)) {
            return false;
        }

        const auto depth_format = static_cast<VkFormat>(frame.depth.format);
        const bool stencil = ffxApiIsStencilFormat(depth_format);
        const bool reactive_valid = frame.reactive.image != VK_NULL_HANDLE;
        ToRead(frame.cmdbuf, frame.color.image, vk::ImageAspectFlagBits::eColor);
        ToRead(frame.cmdbuf, frame.depth.image, vk::ImageAspectFlagBits::eDepth);
        ToRead(frame.cmdbuf, frame.motion.image, vk::ImageAspectFlagBits::eColor);
        if (reactive_valid) {
            ToRead(frame.cmdbuf, frame.reactive.image, vk::ImageAspectFlagBits::eColor);
        }
        MakeVisible(frame.cmdbuf, frame.output.image, vk::ImageAspectFlagBits::eColor);
        (void)stencil;

        ffxDispatchDescUpscale dispatch{};
        dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
        dispatch.commandList =
            reinterpret_cast<void*>(static_cast<VkCommandBuffer>(frame.cmdbuf));
        dispatch.color = MakeResource(
            frame.color, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ,
            FFX_API_RESOURCE_USAGE_READ_ONLY);
        dispatch.depth = MakeDepthResource(frame.depth);
        dispatch.motionVectors = MakeResource(
            frame.motion, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ,
            FFX_API_RESOURCE_USAGE_READ_ONLY);
        dispatch.exposure =
            EmptyResource(FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        dispatch.reactive = reactive_valid
                                ? MakeResource(
                                      frame.reactive, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ,
                                      FFX_API_RESOURCE_USAGE_READ_ONLY)
                                : EmptyResource(FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        dispatch.transparencyAndComposition =
            EmptyResource(FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
        dispatch.output = MakeResource(frame.output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS,
                                       FFX_API_RESOURCE_USAGE_UAV);
        dispatch.jitterOffset = {frame.jitter[0], frame.jitter[1]};
        // This port's motion texture is already in render pixels (1.0 scale).
        dispatch.motionVectorScale = {1.0f, 1.0f};
        dispatch.renderSize = {frame.render_width, frame.render_height};
        dispatch.upscaleSize = {frame.output.width, frame.output.height};
        dispatch.enableSharpening = frame.sharpen && frame.sharpness > 0.0f;
        dispatch.sharpness = frame.sharpness;
        dispatch.frameTimeDelta = frame.frame_ms;
        dispatch.preExposure = 1.0f;
        dispatch.reset = frame.reset;
        dispatch.cameraNear = frame.near_plane;
        dispatch.cameraFar = frame.far_plane;
        dispatch.cameraFovAngleVertical = frame.vertical_fov;
        dispatch.viewSpaceToMetersFactor = 1.0f;
        dispatch.flags = 0;
        if (!IsFsr3Like() && !frame.hdr && frame.non_linear_srgb) {
            dispatch.flags |= FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;
        }

        g_force_lite = ForceLite();
        const ffxReturnCode_t result = Module().dispatch(&context, &dispatch.header);
        FromRead(frame.cmdbuf, frame.color.image, vk::ImageAspectFlagBits::eColor);
        FromRead(frame.cmdbuf, frame.depth.image, vk::ImageAspectFlagBits::eDepth);
        FromRead(frame.cmdbuf, frame.motion.image, vk::ImageAspectFlagBits::eColor);
        if (reactive_valid) {
            FromRead(frame.cmdbuf, frame.reactive.image, vk::ImageAspectFlagBits::eColor);
        }
        if (result != FFX_API_RETURN_OK) {
            Fail(ErrorCodeText("official upscale dispatch", result), false);
            return false;
        }
        problem.clear();
        return true;
    }
};

Upscaler::Upscaler(const Instance& instance, Scheduler& scheduler, Role role)
    : impl{std::make_unique<Impl>(instance, scheduler, role)} {}

Upscaler::~Upscaler() = default;

bool Upscaler::Record(const Frame& frame) {
    return impl->Record(frame);
}

const char* Upscaler::Problem() const noexcept {
    return impl->problem.empty() ? nullptr : impl->problem.c_str();
}

bool Upscaler::Fatal() const noexcept {
    return impl->fatal;
}

bool Upscaler::HasContext() const noexcept {
    return impl->context != nullptr;
}

// ---- official frame generation ---------------------------------------------------------------

namespace {

struct FrameGenModule {
    HMODULE module = nullptr;
    bool versions_queried = false;
    std::vector<Version> versions;
    int active_contexts = 0;
    PfnFfxCreateContext create = nullptr;
    PfnFfxDestroyContext destroy = nullptr;
    PfnFfxConfigure configure = nullptr;
    PfnFfxQuery query = nullptr;
    PfnFfxDispatch dispatch = nullptr;
};

FrameGenModule g_framegen;

bool EnsureFrameGenModule(std::string* problem) {
#ifdef _WIN32
    if (g_framegen.module) {
        return true;
    }
    const std::wstring path =
        DllPathW(L"amd_fidelityfx_framegeneration_vk.dll", "GOW3_FFX_FRAMEGEN_VK");
    if (!ExistsW(path)) {
        if (problem) {
            *problem = "amd_fidelityfx_framegeneration_vk.dll is not installed";
        }
        return false;
    }
    HMODULE module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!module) {
        if (problem) {
            *problem = "amd_fidelityfx_framegeneration_vk.dll could not be loaded (error " +
                       std::to_string(GetLastError()) + ")";
        }
        return false;
    }
    auto query = reinterpret_cast<PfnFfxQuery>(GetProcAddress(module, "ffxQuery"));
    auto create = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(module, "ffxCreateContext"));
    auto destroy = reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(module, "ffxDestroyContext"));
    auto configure = reinterpret_cast<PfnFfxConfigure>(GetProcAddress(module, "ffxConfigure"));
    auto dispatch = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(module, "ffxDispatch"));
    if (!query || !create || !destroy || !configure || !dispatch) {
        FreeLibrary(module);
        if (problem) {
            *problem = "amd_fidelityfx_framegeneration_vk.dll does not export the FFX API";
        }
        return false;
    }
    g_framegen.module = module;
    g_framegen.query = query;
    g_framegen.create = create;
    g_framegen.destroy = destroy;
    g_framegen.configure = configure;
    g_framegen.dispatch = dispatch;
    g_framegen.versions_queried = false;
    g_framegen.versions.clear();
    return true;
#else
    if (problem) {
        *problem = "the official AMD Vulkan frame-generation DLL is available on Windows only";
    }
    return false;
#endif
}

std::vector<Version> FrameGenVersions(const Instance& instance, std::string* problem) {
    if (!EnsureFrameGenModule(problem)) {
        return {};
    }
    if (g_framegen.versions_queried) {
        return g_framegen.versions;
    }
    VkDeviceContext device{};
    device.vkDevice = static_cast<VkDevice>(instance.GetDevice());
    device.vkPhysicalDevice = static_cast<VkPhysicalDevice>(instance.GetPhysicalDevice());
    device.vkDeviceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;
    ffxQueryDescGetVersions query{};
    query.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    query.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    query.device = &device;
    u64 count = 0;
    query.outputCount = &count;
    ffxReturnCode_t result = g_framegen.query(nullptr, &query.header);
    if (result != FFX_API_RETURN_OK || count == 0 || count > 64) {
        if (problem) {
            *problem = ErrorCodeText("official frame generation version query", result);
        }
        g_framegen.versions_queried = true;
        g_framegen.versions.clear();
        return {};
    }
    std::vector<u64> ids(size_t(count), 0);
    std::vector<const char*> names(size_t(count), nullptr);
    query.versionIds = ids.data();
    query.versionNames = names.data();
    result = g_framegen.query(nullptr, &query.header);
    if (result != FFX_API_RETURN_OK) {
        if (problem) {
            *problem = ErrorCodeText("official frame generation version list", result);
        }
        g_framegen.versions_queried = true;
        g_framegen.versions.clear();
        return {};
    }
    g_framegen.versions.clear();
    for (size_t i = 0; i < ids.size(); ++i) {
        if (names[i] && names[i][0]) {
            g_framegen.versions.push_back({ids[i], names[i]});
        }
    }
    g_framegen.versions_queried = true;
    return g_framegen.versions;
}

} // namespace

std::vector<Version> QueryFrameGenVersions(const Instance& instance, std::string* problem) {
    return FrameGenVersions(instance, problem);
}

struct FrameGen::Impl {
    using ProviderVersion = FfxOfficial::Version;
    const Instance& instance;
    Scheduler& scheduler;
    Version requested;
    ffxContext context = nullptr;
    std::string problem;
    bool fatal = false;
    u64 context_key = 0;
    bool have_key = false;

    Impl(const Instance& instance_, Scheduler& scheduler_, Version version_)
        : instance{instance_}, scheduler{scheduler_}, requested{version_} {}

    ~Impl() {
        Release();
    }

    void Release() {
        if (context) {
            scheduler.Finish();
            if (g_framegen.module && g_framegen.destroy) {
                g_framegen.destroy(&context, nullptr);
            }
            context = nullptr;
            if (g_framegen.active_contexts > 0) {
                --g_framegen.active_contexts;
            }
        }
        have_key = false;
        problem.clear();
    }

    void Destroy(bool recording) {
        if (!context) {
            return;
        }
        if (recording) {
            scheduler.WaitSubmitted();
        } else {
            scheduler.Finish();
        }
        if (g_framegen.module && g_framegen.destroy) {
            g_framegen.destroy(&context, nullptr);
        }
        context = nullptr;
        if (g_framegen.active_contexts > 0) {
            --g_framegen.active_contexts;
        }
        have_key = false;
    }

    void Fail(std::string text, bool permanent) {
        if (problem != text) {
            std::printf("Upscaler: FSR Frame Generation official provider: %s\n", text.c_str());
        }
        problem = std::move(text);
        fatal |= permanent;
    }

    u64 MakeKey(const Frame& frame) const {
        u64 key = 0xc2b2ae3d27d4eb4full;
        const auto mix = [&key](u64 value) {
            key ^= value + 0x9e3779b97f4a7c15ull + (key << 6) + (key >> 2);
        };
        mix(static_cast<u64>(requested));
        mix(frame.hdr);
        mix(frame.color.width);
        mix(frame.color.height);
        mix(frame.render_width);
        mix(frame.render_height);
        mix(static_cast<u64>(frame.color.format));
        return key;
    }

    bool EnsureContext(const Frame& frame) {
        if (context) {
            return true;
        }
        if (fatal) {
            return false;
        }
        const std::vector<ProviderVersion> versions = FrameGenVersions(instance, &problem);
        ProviderVersion selected{};
        bool found = false;
        if (requested == Version::Fsr3) {
            found = SelectVersion(versions, 3, &selected);
        } else if (requested == Version::Fsr4) {
            found = SelectVersion(versions, 4, &selected);
        } else {
            found = SelectVersion(versions, 4, &selected) ||
                    SelectVersion(versions, 3, &selected);
        }
        if (!found) {
            Fail(requested == Version::Fsr4
                     ? "FSR Frame Generation 4.0.2 is not offered for this GPU"
                     : "FSR Frame Generation 3.1.6 is not offered for this GPU",
                 true);
            return false;
        }
        VkDeviceContext device{};
        device.vkDevice = static_cast<VkDevice>(instance.GetDevice());
        device.vkPhysicalDevice = static_cast<VkPhysicalDevice>(instance.GetPhysicalDevice());
        device.vkDeviceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;

        ffxCreateBackendVKDesc backend{};
        backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
        backend.deviceContext = device;

        ffxOverrideVersion override_version{};
        override_version.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
        override_version.versionId = selected.id;

        ffxCreateContextDescFrameGenerationVersion api_version{};
        api_version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
        api_version.version = FFX_FRAMEGENERATION_VERSION;

        ffxCreateContextDescFrameGeneration desc{};
        desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
        desc.flags = frame.hdr ? FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE : 0;
        desc.displaySize = {frame.color.width, frame.color.height};
        desc.maxRenderSize = {frame.render_width, frame.render_height};
        desc.backBufferFormat =
            ffxApiGetSurfaceFormatVK(static_cast<VkFormat>(frame.color.format));
        desc.header.pNext = &api_version.header;
        api_version.header.pNext = &override_version.header;
        override_version.header.pNext = &backend.header;
        backend.header.pNext = nullptr;

        const ffxReturnCode_t result = g_framegen.create(&context, &desc.header, nullptr);
        if (result != FFX_API_RETURN_OK || !context) {
            context = nullptr;
            Fail(ErrorCodeText("official frame generation context creation", result), true);
            return false;
        }
        ++g_framegen.active_contexts;
        have_key = true;
        context_key = MakeKey(frame);
        std::printf("Upscaler: official AMD FSR Frame Generation %s%s\n", selected.name.c_str(),
                    frame.hdr ? " (HDR)" : " (SDR)");
        std::fflush(stdout);
        return true;
    }

    bool Record(const Frame& frame) {
        if (fatal) {
            return false;
        }
        const bool valid = frame.cmdbuf && frame.color.image && frame.depth.image &&
                           frame.motion.image && frame.output.image && frame.display_width &&
                           frame.display_height && frame.render_width && frame.render_height;
        if (!valid) {
            Fail("invalid frame generation inputs", false);
            return false;
        }
        const u64 key = MakeKey(frame);
        if (have_key && key != context_key) {
            Destroy(true);
        }
        if (!EnsureContext(frame)) {
            return false;
        }

        const bool has_hudless = frame.hudless.image != VK_NULL_HANDLE;
        ToRead(frame.cmdbuf, frame.color.image, vk::ImageAspectFlagBits::eColor);
        if (has_hudless) {
            ToRead(frame.cmdbuf, frame.hudless.image, vk::ImageAspectFlagBits::eColor);
        }
        ToRead(frame.cmdbuf, frame.depth.image, vk::ImageAspectFlagBits::eDepth);
        ToRead(frame.cmdbuf, frame.motion.image, vk::ImageAspectFlagBits::eColor);
        MakeVisible(frame.cmdbuf, frame.output.image, vk::ImageAspectFlagBits::eColor);

        FfxApiResource hudless_resource = has_hudless
                                              ? MakeResource(
                                                    frame.hudless,
                                                    FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ,
                                                    FFX_API_RESOURCE_USAGE_READ_ONLY)
                                              : FfxApiResource{};
        if (!has_hudless) {
            hudless_resource.state = FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ;
        }

        ffxConfigureDescFrameGeneration config{};
        config.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        config.swapChain = nullptr;
        config.presentCallback = nullptr;
        config.presentCallbackUserContext = nullptr;
        config.frameGenerationCallback = nullptr;
        config.frameGenerationCallbackUserContext = nullptr;
        config.frameGenerationEnabled = true;
        config.allowAsyncWorkloads = false;
        config.HUDLessColor = hudless_resource;
        config.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
        config.onlyPresentGenerated = false;
        config.generationRect = {0, 0, int32_t(frame.display_width),
                                 int32_t(frame.display_height)};
        config.frameID = frame.frame_id;

        ffxReturnCode_t result = g_framegen.configure(&context, &config.header);
        bool ok = result == FFX_API_RETURN_OK;

        const auto depth_format = static_cast<VkFormat>(frame.depth.format);
        const bool stencil = ffxApiIsStencilFormat(depth_format);
        FfxApiResource depth_resource = MakeDepthResource(frame.depth);
        (void)stencil;
        FfxApiResource motion_resource = MakeResource(
            frame.motion, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ,
            FFX_API_RESOURCE_USAGE_READ_ONLY);
        FfxApiResource color_resource = MakeResource(
            frame.color, FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ,
            FFX_API_RESOURCE_USAGE_READ_ONLY);
        FfxApiResource output_resource = MakeResource(
            frame.output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS, FFX_API_RESOURCE_USAGE_UAV);

        if (ok) {
            ffxDispatchDescFrameGenerationPrepareV2 prepare{};
            prepare.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
            prepare.frameID = frame.frame_id;
            prepare.flags = 0;
            prepare.commandList =
                reinterpret_cast<void*>(static_cast<VkCommandBuffer>(frame.cmdbuf));
            prepare.renderSize = {frame.render_width, frame.render_height};
            prepare.jitterOffset = {frame.jitter[0], frame.jitter[1]};
            prepare.motionVectorScale = {1.0f, 1.0f};
            prepare.frameTimeDelta = frame.frame_ms;
            prepare.reset = frame.reset;
            prepare.cameraNear = frame.near_plane;
            prepare.cameraFar = frame.far_plane;
            prepare.cameraFovAngleVertical = frame.vertical_fov;
            prepare.viewSpaceToMetersFactor = 1.0f;
            prepare.depth = depth_resource;
            prepare.motionVectors = motion_resource;
            for (int i = 0; i < 3; ++i) {
                prepare.cameraPosition[i] = frame.camera_position[size_t(i)];
                prepare.cameraUp[i] = frame.camera_up[size_t(i)];
                prepare.cameraRight[i] = frame.camera_right[size_t(i)];
                prepare.cameraForward[i] = frame.camera_forward[size_t(i)];
            }
            result = g_framegen.dispatch(&context, &prepare.header);
            ok = result == FFX_API_RETURN_OK;
        }
        if (ok) {
            ffxDispatchDescFrameGeneration generate{};
            generate.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
            generate.commandList =
                reinterpret_cast<void*>(static_cast<VkCommandBuffer>(frame.cmdbuf));
            generate.presentColor = color_resource;
            generate.outputs[0] = output_resource;
            generate.numGeneratedFrames = 1;
            generate.reset = frame.reset;
            generate.backbufferTransferFunction =
                frame.hdr ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ
                          : FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
            generate.minMaxLuminance[0] = 0.0f;
            generate.minMaxLuminance[1] = frame.max_luminance;
            generate.generationRect = {0, 0, int32_t(frame.display_width),
                                       int32_t(frame.display_height)};
            generate.frameID = frame.frame_id;
            result = g_framegen.dispatch(&context, &generate.header);
            ok = result == FFX_API_RETURN_OK;
        }
        FromRead(frame.cmdbuf, frame.color.image, vk::ImageAspectFlagBits::eColor);
        if (has_hudless) {
            FromRead(frame.cmdbuf, frame.hudless.image, vk::ImageAspectFlagBits::eColor);
        }
        FromRead(frame.cmdbuf, frame.depth.image, vk::ImageAspectFlagBits::eDepth);
        FromRead(frame.cmdbuf, frame.motion.image, vk::ImageAspectFlagBits::eColor);
        if (!ok) {
            Fail(ErrorCodeText("official frame generation dispatch", result), false);
            return false;
        }
        problem.clear();
        return !frame.reset;
    }
};

FrameGen::FrameGen(const Instance& instance, Scheduler& scheduler, Version version)
    : impl{std::make_unique<Impl>(instance, scheduler, version)} {}

FrameGen::~FrameGen() = default;

bool FrameGen::Record(const Frame& frame) {
    return impl->Record(frame);
}

const char* FrameGen::Problem() const noexcept {
    return impl->problem.empty() ? nullptr : impl->problem.c_str();
}

bool FrameGen::Fatal() const noexcept {
    return impl->fatal;
}

bool FrameGen::HasContext() const noexcept {
    return impl->context != nullptr;
}

void FrameGen::Release() {
    impl->Release();
}

} // namespace Vulkan::FfxOfficial
