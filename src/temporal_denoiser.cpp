#include <opal/temporal_denoiser.h>
#if defined(OPAL_OPTIX)
#include <windows.h>
#include "diagnostics.h"
#include "vulkan/vulkan_state.h"
#include <vulkan/vulkan_win32.h>
#include <cuda.h>
#include <optix.h>
#include <optix_function_table_definition.h>
#include <optix_stubs.h>
#include <cstdlib>
#include <cstdio>
#include <cstring>

namespace opal {
namespace {
void check(CUresult result) {
    if (result != CUDA_SUCCESS) {
        const char *name = nullptr;
        cuGetErrorName(result, &name);
        throw std::runtime_error(name ? name : "CUDA failure");
    }
}
void check(OptixResult result) {
    if (result != OPTIX_SUCCESS)
        throw std::runtime_error("OptiX result " + std::to_string(int(result)));
}
struct CurrentContext {
    explicit CurrentContext(CUcontext context) { check(cuCtxPushCurrent(context)); }
    ~CurrentContext() { CUcontext old; cuCtxPopCurrent(&old); }
};
}

struct TemporalDenoiser::State {
    VkDevice device{};
    VkBuffer buffer{};
    VkDeviceMemory memory{};
    CUdevice cudaDevice{};
    CUcontext context{};
    CUexternalMemory external{};
    CUdeviceptr mapped{}, workspace{}, scratch{}, guides[2]{};
    OptixDeviceContext optix{};
    OptixDenoiser filter{};
    OptixDenoiserSizes sizes{};
    unsigned width{}, height{}, index{};
    size_t plane{};
    bool failed = false, valid = false;

    ~State() {
        if (device) vkDeviceWaitIdle(device);
        if (context && cuCtxPushCurrent(context) == CUDA_SUCCESS) {
            if (filter) optixDenoiserDestroy(filter);
            if (optix) optixDeviceContextDestroy(optix);
            for (auto ptr : {mapped, workspace, scratch, guides[0], guides[1]})
                if (ptr) cuMemFree(ptr);
            if (external) cuDestroyExternalMemory(external);
            CUcontext old;
            cuCtxPopCurrent(&old);
            cuDevicePrimaryCtxRelease(cudaDevice);
        }
        if (buffer) vkDestroyBuffer(device, buffer, nullptr);
        if (memory) vkFreeMemory(device, memory, nullptr);
    }

    void init(vulkan::DeviceState &gpu, unsigned w, unsigned h) {
        device = gpu.device;
        width = w;
        height = h;
        plane = size_t(w) * h * 8;
        auto getHandle = reinterpret_cast<PFN_vkGetMemoryWin32HandleKHR>(
            vkGetDeviceProcAddr(device, "vkGetMemoryWin32HandleKHR"));
        static const auto driver = LoadLibraryExW(L"nvcuda.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!getHandle || !driver)
            throw std::runtime_error("Vulkan CUDA interop unavailable");
        check(cuInit(0));
        VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        props.pNext = &id;
        vkGetPhysicalDeviceProperties2(gpu.physicalDeviceInfo.device, &props);
        int count = 0;
        check(cuDeviceGetCount(&count));
        for (int i = 0; i < count; ++i) {
            CUuuid uuid{};
            check(cuDeviceGet(&cudaDevice, i));
            check(cuDeviceGetUuid(&uuid, cudaDevice));
            if (std::memcmp(uuid.bytes, id.deviceUUID, VK_UUID_SIZE) == 0) {
                check(cuDevicePrimaryCtxRetain(&context, cudaDevice));
                break;
            }
        }
        if (!context) throw std::runtime_error("No matching CUDA device");
        CurrentContext current(context);
        static const auto loaded = optixInit();
        check(loaded);
        check(optixDeviceContextCreate(context, nullptr, &optix));
        OptixDenoiserOptions options{};
        options.guideAlbedo = 1;
        check(optixDenoiserCreate(optix, OPTIX_DENOISER_MODEL_KIND_TEMPORAL_AOV, &options, &filter));
        check(optixDenoiserComputeMemoryResources(filter, w, h, &sizes));
        check(cuMemAlloc(&workspace, sizes.stateSizeInBytes));
        check(cuMemAlloc(&scratch, sizes.withoutOverlapScratchSizeInBytes));
        for (auto &guide : guides)
            check(cuMemAlloc(&guide, size_t(w) * h * sizes.internalGuideLayerPixelSizeInBytes));
        check(optixDenoiserSetup(filter, nullptr, w, h, workspace, sizes.stateSizeInBytes,
                                 scratch, sizes.withoutOverlapScratchSizeInBytes));

        const auto type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
        VkExternalMemoryBufferCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
        ext.handleTypes = type;
        VkBufferCreateInfo desc{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        desc.pNext = &ext;
        desc.size = plane * 4;
        desc.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VULKAN_GUARD(vkCreateBuffer(device, &desc, nullptr, &buffer), "OptiX shared buffer");
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(device, buffer, &req);
        VkExportMemoryAllocateInfo share{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
        share.handleTypes = type;
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        alloc.pNext = &share;
        alloc.allocationSize = req.size;
        alloc.memoryTypeIndex = vulkan::findMemoryType(gpu.physicalDeviceInfo.device,
            req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VULKAN_GUARD(vkAllocateMemory(device, &alloc, nullptr, &memory), "OptiX shared memory");
        VULKAN_GUARD(vkBindBufferMemory(device, buffer, memory, 0), "OptiX buffer binding");
        VkMemoryGetWin32HandleInfoKHR info{VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR};
        info.memory = memory;
        info.handleType = type;
        HANDLE handle = nullptr;
        VULKAN_GUARD(getHandle(device, &info, &handle), "OptiX buffer export");
        CUDA_EXTERNAL_MEMORY_HANDLE_DESC importDesc{};
        importDesc.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32;
        importDesc.handle.win32.handle = handle;
        importDesc.size = req.size;
        const auto result = cuImportExternalMemory(&external, &importDesc);
        CloseHandle(handle);
        check(result);
        CUDA_EXTERNAL_MEMORY_BUFFER_DESC mapping{};
        mapping.size = desc.size;
        check(cuExternalMemoryGetMappedBuffer(&mapped, external, &mapping));
    }

    void invoke(bool reset) {
        CurrentContext current(context);
        const auto image = [&](unsigned i, OptixPixelFormat format) {
            return OptixImage2D{mapped + plane * i, width, height, width * 8, 8, format};
        };
        const auto stride = unsigned(sizes.internalGuideLayerPixelSizeInBytes);
        const auto internal = [&](unsigned i) {
            return OptixImage2D{guides[i], width, height, width * stride, stride,
                                OPTIX_PIXEL_FORMAT_INTERNAL_GUIDE_LAYER};
        };
        OptixDenoiserGuideLayer guide{};
        guide.albedo = image(1, OPTIX_PIXEL_FORMAT_HALF3);
        guide.flow = image(2, OPTIX_PIXEL_FORMAT_HALF2);
        guide.previousOutputInternalGuideLayer = internal(index);
        guide.outputInternalGuideLayer = internal(1 - index);
        OptixDenoiserLayer layer{};
        layer.input = image(0, OPTIX_PIXEL_FORMAT_HALF4);
        layer.output = image(3, OPTIX_PIXEL_FORMAT_HALF4);
        layer.previousOutput = reset ? layer.input : layer.output;
        if (reset) {
            check(cuMemsetD8(guides[index], 0, size_t(width) * height * stride));
            check(cuMemsetD8(guide.flow.data, 0, plane));
        }
        OptixDenoiserParams params{};
        params.temporalModeUsePreviousLayers = !reset;
        check(optixDenoiserInvoke(filter, nullptr, &params, workspace, sizes.stateSizeInBytes,
                                  &guide, &layer, 1, 0, 0, scratch, sizes.withoutOverlapScratchSizeInBytes));
        check(cuStreamSynchronize(nullptr));
        index = 1 - index;
        valid = true;
    }
};

bool TemporalDenoiser::dispatch(CommandBuffer &commands, const RayDenoiseFrame &f) {
    auto &gpu = vulkan::deviceState(Device::globalInstance);
    auto &cb = vulkan::commandBufferState(&commands);
    if (!f.cinematic || gpu.physicalDeviceInfo.properties.vendorID != 0x10de ||
        std::getenv("OPAL_DISABLE_OPTIX") || !cb.recording || cb.rendering || cb.imageAcquired)
        return false;
    const auto w = unsigned(f.color->width), h = unsigned(f.color->height);
    for (const auto &t : {f.color, f.albedoRoughness, f.motion, f.scratch[0]})
        if (t->width != int(w) || t->height != int(h) || t->format != TextureFormat::Rgba16F)
            return false;
    if (!state || state->width != w || state->height != h) {
        state = std::make_unique<State>();
        try {
            state->init(gpu, w, h);
        } catch (const std::exception &error) {
            std::fprintf(stderr, "OptiX initialization failed: %s\n", error.what());
            state->failed = true;
        }
    }
    if (state->failed) return false;
    const auto cmd = cb.commandBuffer;
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {w, h, 1};
    for (const auto &t : {f.color, f.albedoRoughness, f.motion}) {
        auto &src = vulkan::textureState(t.get());
        vulkan::transitionTexture(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        vkCmdCopyImageToBuffer(cmd, src.image, src.layout, state->buffer, 1, &copy);
        copy.bufferOffset += state->plane;
    }
    const auto queue = gpu.physicalDeviceInfo.queueFamilies.graphicsQueueFamilyIndex;
    VkBufferMemoryBarrier barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    barrier.srcQueueFamilyIndex = queue;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.buffer = state->buffer;
    barrier.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                         0, 0, nullptr, 1, &barrier, 0, nullptr);
    VULKAN_GUARD(vkEndCommandBuffer(cmd), "End OptiX input recording");
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmd;
    VULKAN_GUARD(vkQueueSubmit(gpu.graphicsQueue, 1, &submit, VK_NULL_HANDLE), "Submit OptiX inputs");
    VULKAN_GUARD(vkQueueWaitIdle(gpu.graphicsQueue), "Wait for OptiX inputs");
    try {
        state->invoke(!state->valid || !f.historyValid);
    } catch (const std::exception &error) {
        std::fprintf(stderr, "OptiX invocation failed: %s\n", error.what());
        state->failed = true;
    }
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VULKAN_GUARD(vkBeginCommandBuffer(cmd, &begin), "Resume after OptiX");
    cb.boundPipeline = VK_NULL_HANDLE;
    cb.boundPipelineLayout = VK_NULL_HANDLE;
    cb.activePipeline = nullptr;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
    barrier.dstQueueFamilyIndex = queue;
    barrier.srcAccessMask = 0;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 1, &barrier, 0, nullptr);
    if (state->failed) return false;
    auto &dst = vulkan::textureState(f.scratch[0].get());
    vulkan::transitionTexture(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(cmd, state->buffer, dst.image, dst.layout, 1, &copy);
    return true;
}
}
#else
namespace opal {
struct TemporalDenoiser::State {};
bool TemporalDenoiser::dispatch(CommandBuffer &, const RayDenoiseFrame &) { return false; }
}
#endif
opal::TemporalDenoiser::TemporalDenoiser() = default;
opal::TemporalDenoiser::~TemporalDenoiser() = default;
