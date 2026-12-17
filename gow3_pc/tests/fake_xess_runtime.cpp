// SPDX-License-Identifier: GPL-2.0-or-later
//
// Synthetic XeSS runtime for the loader test: exports the XeSS 2.x/3.x Vulkan entry points the
// port resolves, without Intel code or a Vulkan device. Built as libxess-3.9.9.dll.

#include "xess/xess_vk.h"

#define XESS_TEST_EXPORT extern "C" __declspec(dllexport)

XESS_TEST_EXPORT xess_result_t xessGetVersion(xess_version_t* version) {
    if (!version) {
        return XESS_RESULT_ERROR_INVALID_ARGUMENT;
    }
    version->major = 3;
    version->minor = 9;
    version->patch = 9;
    return XESS_RESULT_SUCCESS;
}

XESS_TEST_EXPORT xess_result_t xessVKGetRequiredInstanceExtensions(
    uint32_t* count, const char* const** names, uint32_t* min_api_version) {
    *count = 0;
    *names = nullptr;
    *min_api_version = VK_API_VERSION_1_3;
    return XESS_RESULT_SUCCESS;
}

XESS_TEST_EXPORT xess_result_t xessVKGetRequiredDeviceExtensions(
    VkInstance, VkPhysicalDevice, uint32_t* count, const char* const** names) {
    *count = 0;
    *names = nullptr;
    return XESS_RESULT_SUCCESS;
}

XESS_TEST_EXPORT xess_result_t xessVKGetRequiredDeviceFeatures(
    VkInstance, VkPhysicalDevice, void** chain) {
    (void)chain;
    return XESS_RESULT_SUCCESS;
}

XESS_TEST_EXPORT xess_result_t xessVKCreateContext(
    VkInstance, VkPhysicalDevice, VkDevice, xess_context_handle_t* context) {
    *context = reinterpret_cast<xess_context_handle_t>(0x1234);
    return XESS_RESULT_SUCCESS;
}

XESS_TEST_EXPORT xess_result_t xessVKInit(
    xess_context_handle_t, const xess_vk_init_params_t*) {
    return XESS_RESULT_SUCCESS;
}

XESS_TEST_EXPORT xess_result_t xessVKExecute(
    xess_context_handle_t, VkCommandBuffer, const xess_vk_execute_params_t*) {
    return XESS_RESULT_SUCCESS;
}

XESS_TEST_EXPORT xess_result_t xessDestroyContext(xess_context_handle_t) {
    return XESS_RESULT_SUCCESS;
}
