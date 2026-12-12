#include <opal/super_resolution.h>
#if defined(OPAL_DLSS) || defined(OPAL_FSR2)
#include "vulkan/vulkan_state.h"
#include <array>
#include <cstdlib>
#include <cstdio>
#include <string_view>
#include <vector>
#ifdef OPAL_DLSS
#include <nvsdk_ngx_helpers_vk.h>
#endif
#ifdef OPAL_FSR2
#include <ffx_fsr2.h>
#include <vk/ffx_fsr2_vk.h>
#endif

namespace opal {
static std::string_view upscalerPreference() {
    const char *value = std::getenv("OPAL_UPSCALER");
    return value ? value : "auto";
}

struct SuperResolution::State {
    VkDevice device{};
    std::array<uint32_t, 4> sizes{};
#ifdef OPAL_DLSS
    bool initialized = false;
    bool previousDlss = false;
    NVSDK_NGX_Parameter *params{};
    NVSDK_NGX_Handle *dlss{};
#endif
#ifdef OPAL_FSR2
    std::vector<uint8_t> scratch;
    FfxFsr2Context fsr{};
    bool ready = false;
    bool previousFsr = false;
#endif
    ~State() {
        vkDeviceWaitIdle(device);
#ifdef OPAL_DLSS
        if (dlss) NVSDK_NGX_VULKAN_ReleaseFeature(dlss);
        if (params) NVSDK_NGX_VULKAN_DestroyParameters(params);
        if (initialized) NVSDK_NGX_VULKAN_Shutdown1(device);
#endif
#ifdef OPAL_FSR2
        if (ready) ffxFsr2ContextDestroy(&fsr);
#endif
    }
};

bool SuperResolution::available() {
    if (!Device::globalInstance || upscalerPreference() == "off") return false;
#ifdef OPAL_FSR2
    return true;
#else
    return vulkan::deviceState(Device::globalInstance).physicalDeviceInfo.properties.vendorID == 0x10de;
#endif
}

Reconstruction SuperResolution::dispatch(CommandBuffer &commands, const ReconstructionFrame &f) {
    if (!available() || !f.color || !f.motion || !f.depth || !f.output)
        return Reconstruction::None;
    auto &gpu = vulkan::deviceState(Device::globalInstance);
    auto physical = gpu.physicalDeviceInfo.device;
    auto cmd = vulkan::commandBufferState(&commands).commandBuffer;
    auto &color = vulkan::textureState(f.color);
    auto &depth = vulkan::textureState(f.depth);
    auto &motion = vulkan::textureState(f.motion);
    auto &out = vulkan::textureState(f.output);
    const auto w = color.width, h = color.height;
    const std::array sizes{w, h, out.width, out.height};
    if (!w || !h || w >= out.width || h >= out.height ||
        depth.width != w || motion.width != w || depth.height != h || motion.height != h ||
        !(out.usage & VK_IMAGE_USAGE_STORAGE_BIT)) return Reconstruction::None;
    const bool create = !state || sizes != state->sizes;
    if (create) {
        state = std::make_unique<State>();
        state->device = gpu.device;
        state->sizes = sizes;
#ifdef OPAL_DLSS
        if (upscalerPreference() != "fsr2" && gpu.physicalDeviceInfo.properties.vendorID == 0x10de) {
            auto instance = vulkan::contextState(Device::globalInstance->context.get()).instance;
            NVSDK_NGX_FeatureCommonInfo info{};
            if (std::getenv("OPAL_NGX_LOG")) {
                info.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_VERBOSE;
                info.LoggingInfo.LoggingCallback = [](const char *message, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature) {
                    std::fprintf(stderr, "%s\n", message);
                };
            }
            const auto init = NVSDK_NGX_VULKAN_Init_with_ProjectID(
                OPAL_NGX_PROJECT_ID, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0", L".",
                instance, physical, gpu.device, vkGetInstanceProcAddr, vkGetDeviceProcAddr, &info);
            state->initialized = NVSDK_NGX_SUCCEED(init);
            if (!state->initialized)
                std::fprintf(stderr, "NGX initialization failed (%#x)\n", unsigned(init));
            int supported = 0;
            if (state->initialized && NVSDK_NGX_SUCCEED(NVSDK_NGX_VULKAN_GetCapabilityParameters(&state->params)) &&
                NVSDK_NGX_SUCCEED(state->params->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &supported)) && supported) {
                NVSDK_NGX_DLSS_Create_Params p{};
                p.Feature.InWidth = w;
                p.Feature.InHeight = h;
                p.Feature.InTargetWidth = out.width;
                p.Feature.InTargetHeight = out.height;
                float scale = float(w) / out.width;
                p.Feature.InPerfQualityValue = scale < .42f ? NVSDK_NGX_PerfQuality_Value_UltraPerformance :
                    scale < .55f ? NVSDK_NGX_PerfQuality_Value_MaxPerf :
                    scale < .63f ? NVSDK_NGX_PerfQuality_Value_Balanced : NVSDK_NGX_PerfQuality_Value_MaxQuality;
                p.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR |
                    NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_DepthInverted |
                    NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
                const auto result = NGX_VULKAN_CREATE_DLSS_EXT(cmd, 1, 1, &state->dlss, state->params, &p);
                if (NVSDK_NGX_FAILED(result)) {
                    std::fprintf(stderr, "DLSS creation failed (%#x)\n", unsigned(result));
                    state->dlss = nullptr;
                }
            } else if (state->initialized) {
                int reason = 0;
                if (state->params)
                    state->params->Get(NVSDK_NGX_Parameter_SuperSampling_FeatureInitResult, &reason);
                std::fprintf(stderr, "NGX reports DLSS unavailable (%#x)\n", unsigned(reason));
            }
        }
#endif
    }
    for (auto *t : {&color, &motion, &depth, &out})
        vulkan::transitionTexture(cmd, *t, VK_IMAGE_LAYOUT_GENERAL);
#ifdef OPAL_DLSS
    if (state->dlss) {
        auto resource = [](auto &t, bool write = false) {
            return NVSDK_NGX_Create_ImageView_Resource_VK(t.imageView, t.image,
                {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}, t.format, t.width, t.height, write);
        };
        auto c = resource(color), d = resource(depth), m = resource(motion), o = resource(out, true);
        NVSDK_NGX_VK_DLSS_Eval_Params p{};
        p.Feature.pInColor = &c;
        p.Feature.pInOutput = &o;
        p.pInDepth = &d;
        p.pInMotionVectors = &m;
        p.InRenderSubrectDimensions = {w, h};
        p.InJitterOffsetX = f.jitterX;
        p.InJitterOffsetY = f.jitterY;
        p.InMVScaleX = -float(w);
        p.InMVScaleY = -float(h);
        p.InReset = !state->previousDlss || f.reset;
        const auto evaluated = NGX_VULKAN_EVALUATE_DLSS_EXT(cmd, state->dlss, state->params, &p);
        state->previousDlss = NVSDK_NGX_SUCCEED(evaluated);
        if (!state->previousDlss && (create || !p.InReset))
            std::fprintf(stderr, "DLSS evaluation failed (%#x)\n", unsigned(evaluated));
        if (state->previousDlss) {
#ifdef OPAL_FSR2
            state->previousFsr = false;
#endif
            return Reconstruction::DLSS;
        }
    }
#endif
#ifdef OPAL_FSR2
    if (upscalerPreference() == "dlss") return Reconstruction::None;
    if (state->scratch.empty()) {
        state->scratch.resize(ffxFsr2GetScratchMemorySizeVK(physical));
        FfxFsr2ContextDescription desc{};
        desc.device = ffxGetDeviceVK(gpu.device);
        desc.maxRenderSize = {w, h};
        desc.displaySize = {out.width, out.height};
        desc.flags = FFX_FSR2_ENABLE_HIGH_DYNAMIC_RANGE | FFX_FSR2_ENABLE_AUTO_EXPOSURE |
                     FFX_FSR2_ENABLE_DEPTH_INVERTED;
        state->ready = ffxFsr2GetInterfaceVK(&desc.callbacks, state->scratch.data(),
            state->scratch.size(), physical, vkGetDeviceProcAddr) == FFX_OK &&
            ffxFsr2ContextCreate(&state->fsr, &desc) == FFX_OK;
    }
    if (state->ready) {
        for (auto *t : {&color, &motion, &depth})
            vulkan::transitionTexture(cmd, *t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        auto resource = [&](auto &t) {
            return ffxGetTextureResourceVK(&state->fsr, t.image, t.imageView,
                t.width, t.height, t.format, L"Opal", &t == &out ? FFX_RESOURCE_STATE_UNORDERED_ACCESS : FFX_RESOURCE_STATE_COMPUTE_READ);
        };
        FfxFsr2DispatchDescription p{};
        p.commandList = ffxGetCommandListVK(cmd);
        p.color = resource(color);
        p.depth = resource(depth);
        p.motionVectors = resource(motion);
        p.output = resource(out);
        p.motionVectorScale = {-float(w), -float(h)};
        p.jitterOffset = {f.jitterX, f.jitterY};
        p.renderSize = {w, h};
        p.frameTimeDelta = f.milliseconds;
        p.preExposure = 1.f;
        p.cameraNear = f.farPlane;
        p.cameraFar = f.nearPlane;
        p.cameraFovAngleVertical = f.verticalFov;
        p.reset = !state->previousFsr || f.reset;
        state->previousFsr = ffxFsr2ContextDispatch(&state->fsr, &p) == FFX_OK;
        if (state->previousFsr)
            return Reconstruction::FSR2;
    }
#endif
    return Reconstruction::None;
}
}
#else
namespace opal {
struct SuperResolution::State {};
bool SuperResolution::available() { return false; }
Reconstruction SuperResolution::dispatch(CommandBuffer &, const ReconstructionFrame &) {
    return Reconstruction::None;
}
}
#endif
opal::SuperResolution::SuperResolution() = default;
opal::SuperResolution::~SuperResolution() = default;
