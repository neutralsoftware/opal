//
// vulkan_device.cpp
// As part of the Opal project
// Created by Max Van den Eynde in 2026
// --------------------------------------------------
// Description: Vulkan device settings
// Copyright (c) 2026 Max Van den Eynde
//

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <set>
#include <tuple>
#include <unordered_map>
#include <vector>
#ifdef VULKAN

#include "diagnostics.h"
#include "opal/opal.h"
#include "vulkan_state.h"
#include <vulkan/vulkan_beta.h>
#include <vulkan/vulkan_core.h>

namespace opal::vulkan {

bool hasDeviceExtension(VkPhysicalDevice device, const char *name) {
    uint32_t extensionCount = 0;
    VULKAN_GUARD(vkEnumerateDeviceExtensionProperties(device, nullptr,
                                                      &extensionCount, nullptr),
                 "Failed to enumerate Vulkan device extensions");
    std::vector<VkExtensionProperties> extensions(extensionCount);
    VULKAN_GUARD(vkEnumerateDeviceExtensionProperties(
                     device, nullptr, &extensionCount, extensions.data()),
                 "Failed to enumerate Vulkan device extensions");
    return std::any_of(extensions.begin(), extensions.end(),
                       [&](const VkExtensionProperties &extension) {
                           return std::strcmp(extension.extensionName, name) ==
                                  0;
                       });
}

PhysicalDeviceInfo pickPhysicalDevice(VkInstance instance,
                                      VkSurfaceKHR surface) {
    uint32_t deviceCount = 0;
    vkEnumeratePhysicalDevices(instance, &deviceCount, nullptr);

    std::vector<VkPhysicalDevice> devices(deviceCount);
    vkEnumeratePhysicalDevices(instance, &deviceCount, devices.data());

    std::unordered_map<VkPhysicalDevice, uint32_t> deviceScores;
    std::vector<PhysicalDeviceInfo> suitableDevices;

    for (const auto &device : devices) {
        VkPhysicalDeviceProperties deviceProperties;
        vkGetPhysicalDeviceProperties(device, &deviceProperties);

        VkPhysicalDeviceVulkan13Features features13{};
        features13.sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        VkPhysicalDeviceVulkan12Features features12{};
        features12.sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;

#ifdef VK_KHR_portability_subset
        VkPhysicalDevicePortabilitySubsetFeaturesKHR portabilityFeatures{};
        portabilityFeatures.sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR;
        const bool hasPortabilitySubset = hasDeviceExtension(
            device, VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME);
        void *portabilityChain = &portabilityFeatures;
#else
        const bool hasPortabilitySubset = false;
        void *portabilityChain = nullptr;
#endif

        VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT divisorFeatures{};
        divisorFeatures.sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT;
        const bool hasVertexAttributeDivisor = hasDeviceExtension(
            device, VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME);

        VkPhysicalDeviceAccelerationStructureFeaturesKHR accelerationFeatures{};
        accelerationFeatures.sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
        VkPhysicalDeviceRayTracingPipelineFeaturesKHR rayTracingFeatures{};
        rayTracingFeatures.sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR;
        VkPhysicalDeviceRayQueryFeaturesKHR rayQueryFeatures{};
        rayQueryFeatures.sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR;
        accelerationFeatures.pNext = &rayTracingFeatures;
        rayTracingFeatures.pNext = &rayQueryFeatures;
        const bool hasRayTracing = supportsRayTracing(device);

        features12.pNext = &features13;
        features13.pNext =
            hasRayTracing          ? static_cast<void *>(&accelerationFeatures)
            : hasPortabilitySubset ? portabilityChain
            : hasVertexAttributeDivisor ? static_cast<void *>(&divisorFeatures)
                                        : nullptr;
        if (hasRayTracing) {
            rayQueryFeatures.pNext =
                hasPortabilitySubset ? portabilityChain
                : hasVertexAttributeDivisor
                    ? static_cast<void *>(&divisorFeatures)
                    : nullptr;
        }
#ifdef VK_KHR_portability_subset
        if (hasPortabilitySubset && hasVertexAttributeDivisor) {
            portabilityFeatures.pNext = &divisorFeatures;
        }
#endif

        VkPhysicalDeviceFeatures2 features{};
        features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        features.pNext = &features12;
        vkGetPhysicalDeviceFeatures2(device, &features);

        DeviceQueueFamilies queueFamilies = findQueueFamilies(device, surface);
        if (!queueFamilies.isComplete() ||
            deviceProperties.apiVersion < VK_API_VERSION_1_3 ||
            !features13.dynamicRendering || !features13.synchronization2 ||
            !hasDeviceExtension(device, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
            continue;
        }

        uint32_t formatCount = 0;
        uint32_t presentModeCount = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(device, surface, &formatCount,
                                             nullptr);
        vkGetPhysicalDeviceSurfacePresentModesKHR(device, surface,
                                                  &presentModeCount, nullptr);
        if (formatCount == 0 || presentModeCount == 0) {
            continue;
        }

        uint32_t score = 0;
        if (deviceProperties.deviceType ==
            VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
            score += 10000;
        }

        if (features.features.samplerAnisotropy) {
            score += 150;
        }
        if (features.features.tessellationShader) {
            score += 150;
        }
        if (features.features.multiDrawIndirect) {
            score += 300;
        }
        if (features.features.fragmentStoresAndAtomics) {
            score += 150;
        }
        if (features.features.vertexPipelineStoresAndAtomics) {
            score += 100;
        }

        if (features13.dynamicRendering) {
            score += 1000;
        }

        if (features13.synchronization2) {
            score += 1000;
        }

        if (features13.subgroupSizeControl) {
            score += 250;
        }

        PhysicalDeviceInfo info{};
        info.device = device;
        info.features = features;
        info.features12 = features12;
        info.features12.pNext = nullptr;
        info.features13 = features13;
        info.features13.pNext = nullptr;
#ifdef VK_KHR_portability_subset
        info.portabilityFeatures = portabilityFeatures;
        info.portabilityFeatures.pNext = nullptr;
#endif
        info.hasPortabilitySubset = hasPortabilitySubset;
        info.divisorFeatures = divisorFeatures;
        info.divisorFeatures.pNext = nullptr;
        info.hasVertexAttributeDivisor =
            hasVertexAttributeDivisor &&
            divisorFeatures.vertexAttributeInstanceRateDivisor;
        info.hasRayTracing = hasRayTracing && features12.bufferDeviceAddress &&
                             accelerationFeatures.accelerationStructure &&
                             rayTracingFeatures.rayTracingPipeline &&
                             rayQueryFeatures.rayQuery;
        info.accelerationStructureFeatures = accelerationFeatures;
        info.accelerationStructureFeatures.pNext = nullptr;
        info.rayTracingPipelineFeatures = rayTracingFeatures;
        info.rayTracingPipelineFeatures.pNext = nullptr;
        info.rayQueryFeatures = rayQueryFeatures;
        info.rayQueryFeatures.pNext = nullptr;
        info.features.pNext = nullptr;
        info.queueFamilies = queueFamilies;
        info.properties = deviceProperties;
        deviceScores[info.device] = score;
        suitableDevices.push_back(info);
    }

    if (suitableDevices.empty()) {
        return {};
    }
    std::tuple<PhysicalDeviceInfo, uint32_t> bestDevice{
        suitableDevices.front(), deviceScores[suitableDevices.front().device]};
    for (size_t i = 1; i < suitableDevices.size(); ++i) {
        const auto &deviceInfo = suitableDevices[i];
        uint32_t score = deviceScores[deviceInfo.device];

        if (std::get<1>(bestDevice) < score) {
            bestDevice = std::make_tuple(deviceInfo, score);
        }
    }

    PhysicalDeviceInfo &bestDeviceInfo = std::get<0>(bestDevice);

    return bestDeviceInfo;
}

DeviceQueueFamilies findQueueFamilies(VkPhysicalDevice device,
                                      VkSurfaceKHR surface) {
    uint32_t queueFamilyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(device, &queueFamilyCount,
                                             nullptr);

    std::vector<VkQueueFamilyProperties> queueFamilies(queueFamilyCount);

    vkGetPhysicalDeviceQueueFamilyProperties(device, &queueFamilyCount,
                                             queueFamilies.data());

    DeviceQueueFamilies result;

    for (uint32_t i = 0; i < queueFamilyCount; ++i) {
        VkBool32 presentSupport = VK_FALSE;

        vkGetPhysicalDeviceSurfaceSupportKHR(device, i, surface,
                                             &presentSupport);

        const bool graphicsSupport =
            queueFamilies[i].queueFlags & VK_QUEUE_GRAPHICS_BIT;

        const bool computeSupport =
            queueFamilies[i].queueFlags & VK_QUEUE_COMPUTE_BIT;

        if (graphicsSupport && computeSupport &&
            result.graphicsQueueFamilyIndex == UINT32_MAX) {
            result.graphicsQueueFamilyIndex = i;
            result.computeQueueFamilyIndex = i;
        }

        if (presentSupport && result.presentQueueFamilyIndex == UINT32_MAX) {
            result.presentQueueFamilyIndex = i;
        }
    }

    return result;
}

PhysicalDeviceInfo buildQueuesAndPhysicalDevice(VkInstance instance,
                                                VkSurfaceKHR surface) {
    PhysicalDeviceInfo physicalDeviceInfo =
        pickPhysicalDevice(instance, surface);

    if (physicalDeviceInfo.device == VK_NULL_HANDLE) {
        throw std::runtime_error(
            "Failed to find a suitable Vulkan physical device");
    }

    return physicalDeviceInfo;
}

bool supportsRayTracing(VkPhysicalDevice device) {
    uint32_t extensionCount = 0;
    vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount,
                                         nullptr);

    std::vector<VkExtensionProperties> extensions(extensionCount);
    vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount,
                                         extensions.data());

    bool hasAccelerationStructure = false;
    bool hasRayTracingPipeline = false;
    bool hasDeferredHostOperations = false;
    bool hasRayQuery = false;

    for (const auto &extension : extensions) {
        if (strcmp(extension.extensionName,
                   VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) == 0) {
            hasAccelerationStructure = true;
        }

        if (strcmp(extension.extensionName,
                   VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME) == 0) {
            hasRayTracingPipeline = true;
        }
        if (strcmp(extension.extensionName,
                   VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME) == 0) {
            hasDeferredHostOperations = true;
        }
        if (strcmp(extension.extensionName,
                   VK_KHR_RAY_QUERY_EXTENSION_NAME) == 0) {
            hasRayQuery = true;
        }
    }

    if (!hasAccelerationStructure || !hasRayTracingPipeline ||
        !hasDeferredHostOperations || !hasRayQuery)
        return false;

    VkPhysicalDeviceRayTracingPipelineFeaturesKHR rayTracingFeatures{};
    rayTracingFeatures.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR;
    rayTracingFeatures.pNext = nullptr;
    VkPhysicalDeviceAccelerationStructureFeaturesKHR accelStructFeatures{};
    accelStructFeatures.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
    VkPhysicalDeviceRayQueryFeaturesKHR rayQueryFeatures{};
    rayQueryFeatures.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR;
    accelStructFeatures.pNext = &rayTracingFeatures;
    rayTracingFeatures.pNext = &rayQueryFeatures;

    VkPhysicalDeviceFeatures2 features2{};
    features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    features2.pNext = &accelStructFeatures;
    vkGetPhysicalDeviceFeatures2(device, &features2);

    if (accelStructFeatures.accelerationStructure &&
        rayTracingFeatures.rayTracingPipeline && rayQueryFeatures.rayQuery) {
        return true;
    }
    return false;
}

VkDevice createLogicalDevice(const PhysicalDeviceInfo &physicalDeviceInfo) {
    float queuePriority = 1.0f;

    std::set<uint32_t> uniqueQueueFamilies = {
        physicalDeviceInfo.queueFamilies.graphicsQueueFamilyIndex,
        physicalDeviceInfo.queueFamilies.computeQueueFamilyIndex,
        physicalDeviceInfo.queueFamilies.presentQueueFamilyIndex};

    if (physicalDeviceInfo.queueFamilies.graphicsQueueFamilyIndex ==
        UINT32_MAX) {
        throw std::runtime_error(
            "No suitable graphics queue family found for the selected device");
    }
    if (physicalDeviceInfo.queueFamilies.computeQueueFamilyIndex ==
        UINT32_MAX) {
        throw std::runtime_error(
            "No suitable compute queue family found for the selected device");
    }
    if (physicalDeviceInfo.queueFamilies.presentQueueFamilyIndex ==
        UINT32_MAX) {
        throw std::runtime_error(
            "No suitable present queue family found for the selected device");
    }

    std::vector<VkDeviceQueueCreateInfo> queueCreateInfos;
    for (uint32_t queueFamily : uniqueQueueFamilies) {
        VkDeviceQueueCreateInfo queueCreateInfo{};
        queueCreateInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        queueCreateInfo.queueFamilyIndex = queueFamily;
        queueCreateInfo.queueCount = 1;
        queueCreateInfo.pQueuePriorities = &queuePriority;
        queueCreateInfos.push_back(queueCreateInfo);
    }

    std::vector<const char *> deviceExtensions = {
        VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    if (physicalDeviceInfo.hasRayTracing) {
        deviceExtensions.push_back(
            VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
        deviceExtensions.push_back(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME);
        deviceExtensions.push_back(
            VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
        deviceExtensions.push_back(VK_KHR_RAY_QUERY_EXTENSION_NAME);
    }
#ifdef OPAL_OPTIX
    if (hasDeviceExtension(physicalDeviceInfo.device, "VK_KHR_external_memory_win32"))
        deviceExtensions.push_back("VK_KHR_external_memory_win32");
#endif
#ifdef OPAL_DLSS
    for (auto extension : {VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
                           VK_NVX_BINARY_IMPORT_EXTENSION_NAME,
                           VK_NVX_IMAGE_VIEW_HANDLE_EXTENSION_NAME}) {
        if (hasDeviceExtension(physicalDeviceInfo.device, extension))
            deviceExtensions.push_back(extension);
    }
#endif
#ifdef VK_KHR_portability_subset
    if (hasDeviceExtension(physicalDeviceInfo.device,
                           VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME)) {
        deviceExtensions.push_back(VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME);
    }
#endif
    if (physicalDeviceInfo.hasVertexAttributeDivisor) {
        deviceExtensions.push_back(
            VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME);
    }

    VkPhysicalDeviceVulkan13Features features13{};
    features13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    features13.dynamicRendering = VK_TRUE;
    features13.synchronization2 = VK_TRUE;

    VkPhysicalDeviceVulkan12Features features12 = physicalDeviceInfo.features12;
    features12.pNext = &features13;
    if (physicalDeviceInfo.hasRayTracing) {
        features12.bufferDeviceAddress = VK_TRUE;
    }

    VkPhysicalDeviceAccelerationStructureFeaturesKHR accelerationFeatures{};
    accelerationFeatures.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
    VkPhysicalDeviceRayTracingPipelineFeaturesKHR rayTracingFeatures{};
    rayTracingFeatures.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR;
    VkPhysicalDeviceRayQueryFeaturesKHR rayQueryFeatures{};
    rayQueryFeatures.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR;
    if (physicalDeviceInfo.hasRayTracing) {
        accelerationFeatures.accelerationStructure = VK_TRUE;
        rayTracingFeatures.rayTracingPipeline = VK_TRUE;
        rayQueryFeatures.rayQuery = VK_TRUE;
        accelerationFeatures.pNext = &rayTracingFeatures;
        rayTracingFeatures.pNext = &rayQueryFeatures;
        features13.pNext = &accelerationFeatures;
    }
#ifdef VK_KHR_portability_subset
    VkPhysicalDevicePortabilitySubsetFeaturesKHR portabilityFeatures{};
    portabilityFeatures.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR;
    if (physicalDeviceInfo.hasPortabilitySubset) {
        portabilityFeatures.constantAlphaColorBlendFactors =
            physicalDeviceInfo.portabilityFeatures
                .constantAlphaColorBlendFactors;
        portabilityFeatures.events =
            physicalDeviceInfo.portabilityFeatures.events;
        portabilityFeatures.imageViewFormatReinterpretation =
            physicalDeviceInfo.portabilityFeatures
                .imageViewFormatReinterpretation;
        portabilityFeatures.imageViewFormatSwizzle =
            physicalDeviceInfo.portabilityFeatures.imageViewFormatSwizzle;
        portabilityFeatures.multisampleArrayImage =
            physicalDeviceInfo.portabilityFeatures.multisampleArrayImage;
        portabilityFeatures.mutableComparisonSamplers =
            physicalDeviceInfo.portabilityFeatures.mutableComparisonSamplers;
        portabilityFeatures.pointPolygons =
            physicalDeviceInfo.portabilityFeatures.pointPolygons;
        portabilityFeatures.samplerMipLodBias =
            physicalDeviceInfo.portabilityFeatures.samplerMipLodBias;
        portabilityFeatures.separateStencilMaskRef =
            physicalDeviceInfo.portabilityFeatures.separateStencilMaskRef;
        portabilityFeatures.shaderSampleRateInterpolationFunctions =
            physicalDeviceInfo.portabilityFeatures
                .shaderSampleRateInterpolationFunctions;
        portabilityFeatures.tessellationIsolines =
            physicalDeviceInfo.portabilityFeatures.tessellationIsolines;
        portabilityFeatures.tessellationPointMode =
            physicalDeviceInfo.portabilityFeatures.tessellationPointMode;
        portabilityFeatures.triangleFans =
            physicalDeviceInfo.portabilityFeatures.triangleFans;
        portabilityFeatures.vertexAttributeAccessBeyondStride =
            physicalDeviceInfo.portabilityFeatures
                .vertexAttributeAccessBeyondStride;
    }
    void *portabilityChain = &portabilityFeatures;
#else
    void *portabilityChain = nullptr;
#endif

    VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT divisorFeatures{};
    divisorFeatures.sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT;
    if (physicalDeviceInfo.hasVertexAttributeDivisor) {
        divisorFeatures.vertexAttributeInstanceRateDivisor = VK_TRUE;
    }

    void *optionalFeatures = physicalDeviceInfo.hasPortabilitySubset
                                 ? portabilityChain
                             : physicalDeviceInfo.hasVertexAttributeDivisor
                                 ? static_cast<void *>(&divisorFeatures)
                                 : nullptr;
    if (physicalDeviceInfo.hasRayTracing) {
        rayQueryFeatures.pNext = optionalFeatures;
    } else {
        features13.pNext = optionalFeatures;
    }
#ifdef VK_KHR_portability_subset
    if (physicalDeviceInfo.hasPortabilitySubset &&
        physicalDeviceInfo.hasVertexAttributeDivisor) {
        portabilityFeatures.pNext = &divisorFeatures;
    }
#endif

    VkPhysicalDeviceFeatures2 features2{};
    features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;

    features2.features = physicalDeviceInfo.features.features;

    features2.pNext = &features12;

    VkDeviceCreateInfo createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    createInfo.pNext = &features2;
    createInfo.flags = 0;
    createInfo.queueCreateInfoCount =
        static_cast<uint32_t>(queueCreateInfos.size());
    createInfo.pQueueCreateInfos = queueCreateInfos.data();
    createInfo.enabledExtensionCount =
        static_cast<uint32_t>(deviceExtensions.size());
    createInfo.ppEnabledExtensionNames = deviceExtensions.data();
    createInfo.pEnabledFeatures = nullptr;

    VkDevice device;
    VULKAN_GUARD(vkCreateDevice(physicalDeviceInfo.device, &createInfo, nullptr,
                                &device),
                 "Failed to create Vulkan logical device");
    return device;
}

bool loadRayTracingFunctions(DeviceState &deviceState) {
    if (!deviceState.physicalDeviceInfo.hasRayTracing ||
        deviceState.device == VK_NULL_HANDLE) {
        return false;
    }
    auto load = [&](const char *name) {
        return vkGetDeviceProcAddr(deviceState.device, name);
    };
    deviceState.createAccelerationStructure =
        reinterpret_cast<PFN_vkCreateAccelerationStructureKHR>(
            load("vkCreateAccelerationStructureKHR"));
    deviceState.destroyAccelerationStructure =
        reinterpret_cast<PFN_vkDestroyAccelerationStructureKHR>(
            load("vkDestroyAccelerationStructureKHR"));
    deviceState.getAccelerationStructureBuildSizes =
        reinterpret_cast<PFN_vkGetAccelerationStructureBuildSizesKHR>(
            load("vkGetAccelerationStructureBuildSizesKHR"));
    deviceState.buildAccelerationStructures =
        reinterpret_cast<PFN_vkCmdBuildAccelerationStructuresKHR>(
            load("vkCmdBuildAccelerationStructuresKHR"));
    deviceState.getAccelerationStructureDeviceAddress =
        reinterpret_cast<PFN_vkGetAccelerationStructureDeviceAddressKHR>(
            load("vkGetAccelerationStructureDeviceAddressKHR"));
    deviceState.createRayTracingPipelines =
        reinterpret_cast<PFN_vkCreateRayTracingPipelinesKHR>(
            load("vkCreateRayTracingPipelinesKHR"));
    deviceState.getRayTracingShaderGroupHandles =
        reinterpret_cast<PFN_vkGetRayTracingShaderGroupHandlesKHR>(
            load("vkGetRayTracingShaderGroupHandlesKHR"));
    deviceState.traceRays = reinterpret_cast<PFN_vkCmdTraceRaysKHR>(
        load("vkCmdTraceRaysKHR"));
    const bool loaded = deviceState.createAccelerationStructure != nullptr &&
                        deviceState.destroyAccelerationStructure != nullptr &&
                        deviceState.getAccelerationStructureBuildSizes != nullptr &&
                        deviceState.buildAccelerationStructures != nullptr &&
                        deviceState.getAccelerationStructureDeviceAddress != nullptr &&
                        deviceState.createRayTracingPipelines != nullptr &&
                        deviceState.getRayTracingShaderGroupHandles != nullptr &&
                        deviceState.traceRays != nullptr;
    if (!loaded) {
        deviceState.physicalDeviceInfo.hasRayTracing = false;
    }
    return loaded;
}

void createQueues(DeviceState &deviceState) {
    vkGetDeviceQueue(
        deviceState.device,
        deviceState.physicalDeviceInfo.queueFamilies.graphicsQueueFamilyIndex,
        0, &deviceState.graphicsQueue);

    vkGetDeviceQueue(
        deviceState.device,
        deviceState.physicalDeviceInfo.queueFamilies.computeQueueFamilyIndex, 0,
        &deviceState.computeQueue);

    vkGetDeviceQueue(
        deviceState.device,
        deviceState.physicalDeviceInfo.queueFamilies.presentQueueFamilyIndex, 0,
        &deviceState.presentQueue);
}

void createPools(DeviceState &deviceState) {
    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;

    poolInfo.queueFamilyIndex =
        deviceState.physicalDeviceInfo.queueFamilies.graphicsQueueFamilyIndex;
    VULKAN_GUARD(vkCreateCommandPool(deviceState.device, &poolInfo, nullptr,
                                     &deviceState.graphicsPool),
                 "Failed to create graphics command pool");

    poolInfo.queueFamilyIndex =
        deviceState.physicalDeviceInfo.queueFamilies.computeQueueFamilyIndex;
    VULKAN_GUARD(vkCreateCommandPool(deviceState.device, &poolInfo, nullptr,
                                     &deviceState.computePool),
                 "Failed to create compute command pool");
}

VkBufferUsageFlags bufferUsageToVk(BufferUsage usage,
                                   const DeviceState &deviceState) {
    switch (usage) {
    case BufferUsage::VertexBuffer:
        return VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
               VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
               VK_BUFFER_USAGE_TRANSFER_DST_BIT;

    case BufferUsage::IndexArray:
        return VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
               VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
               VK_BUFFER_USAGE_TRANSFER_DST_BIT;

    case BufferUsage::UniformBuffer:
        return VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
               VK_BUFFER_USAGE_TRANSFER_DST_BIT;

    case BufferUsage::ShaderRead:
        return VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
               VK_BUFFER_USAGE_TRANSFER_DST_BIT;

    case BufferUsage::ShaderReadWrite:
        return VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
               VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
               VK_BUFFER_USAGE_TRANSFER_DST_BIT;

    case BufferUsage::GeneralPurpose:
        return VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
               VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
               VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
               VK_BUFFER_USAGE_TRANSFER_DST_BIT;

    case BufferUsage::RayTracing: {
        if (!deviceState.physicalDeviceInfo.hasRayTracing) {
            throw std::runtime_error(
                "Ray-tracing buffers are unavailable on this Vulkan device");
        }
        VkBufferUsageFlags flags = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                   VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                   VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                   VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        flags |=
            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
            VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR;
        return flags;
    }

    default:
        throw std::runtime_error("Unsupported Vulkan buffer usage");
    }
}

void createBuffer(DeviceState &deviceState, VkDeviceSize size,
                  VkBufferUsageFlags usage, VkMemoryPropertyFlags properties,
                  VkBuffer &buffer, VkDeviceMemory &memory) {
    VkBufferCreateInfo bufferInfo{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                  .pNext = nullptr,
                                  .flags = 0,
                                  .size = size,
                                  .usage = usage,
                                  .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                                  .queueFamilyIndexCount = 0,
                                  .pQueueFamilyIndices = nullptr};

    VULKAN_GUARD(
        vkCreateBuffer(deviceState.device, &bufferInfo, nullptr, &buffer),
        "Failed to create Vulkan buffer");

    VkMemoryRequirements memoryRequirements{};
    vkGetBufferMemoryRequirements(deviceState.device, buffer,
                                  &memoryRequirements);

    VkMemoryAllocateFlagsInfo addressFlags{};
    addressFlags.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO;
    addressFlags.flags =
        (usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0
            ? VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT
            : 0;
    VkMemoryAllocateInfo allocationInfo{
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = addressFlags.flags != 0 ? &addressFlags : nullptr,
        .allocationSize = memoryRequirements.size,
        .memoryTypeIndex =
            findMemoryType(deviceState.physicalDeviceInfo.device,
                           memoryRequirements.memoryTypeBits, properties)};

    VkResult result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    const bool hostVisible = (properties & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
    const bool deviceRead = (usage & (VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT)) != 0;
    const bool readback = (usage & VK_BUFFER_USAGE_TRANSFER_DST_BIT) != 0 &&
                          (usage & (VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT)) == 0;
    if (hostVisible && deviceRead && !readback &&
        (properties & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) == 0) {
        VkPhysicalDeviceMemoryProperties available{};
        vkGetPhysicalDeviceMemoryProperties(deviceState.physicalDeviceInfo.device, &available);
        const auto wanted = properties | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        for (uint32_t i = 0; i < available.memoryTypeCount; ++i) {
            if ((memoryRequirements.memoryTypeBits & (1u << i)) == 0 ||
                (available.memoryTypes[i].propertyFlags & wanted) != wanted)
                continue;
            const auto heap = available.memoryHeaps[available.memoryTypes[i].heapIndex].size;
            if (heap < (VkDeviceSize(1) << 30))
                break;
            VkMemoryAllocateInfo preferred = allocationInfo;
            preferred.memoryTypeIndex = i;
            result = vkAllocateMemory(deviceState.device, &preferred, nullptr, &memory);
            break;
        }
    }
    if (result != VK_SUCCESS)
        result = vkAllocateMemory(deviceState.device, &allocationInfo, nullptr, &memory);

    if (result != VK_SUCCESS) {
        vkDestroyBuffer(deviceState.device, buffer, nullptr);
        buffer = VK_NULL_HANDLE;

        throw std::runtime_error("Failed to allocate Vulkan buffer memory");
    }

    VULKAN_GUARD(vkBindBufferMemory(deviceState.device, buffer, memory, 0),
                 "Failed to bind Vulkan buffer memory");
}

} // namespace opal::vulkan

#endif
