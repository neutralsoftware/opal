#pragma once
#include <opal/opal.h>
#include <array>

namespace opal {
struct RayDenoiseFrame {
    std::shared_ptr<Texture> color, bright, normalDepth, albedoRoughness;
    std::shared_ptr<Texture> moments, samples, motion, guide, previousGuide;
    std::array<std::shared_ptr<Texture>, 2> scratch;
    float bloomThreshold;
    bool cinematic, historyValid;
};

inline void denoiseRays(CommandBuffer &commands, const std::shared_ptr<Pipeline> &pipeline,
                        const RayDenoiseFrame &f, bool nativeTemporal = false) {
    const std::array steps = f.cinematic ? std::array{0, 1, 2, 4} : std::array{1, 2, 4, 0};
    const int count = f.cinematic && !nativeTemporal ? 4 : 3;
    for (int pass = nativeTemporal ? 1 : 0; pass < count; ++pass) {
        const bool temporal = steps[pass] == 0;
        const auto &input = pass == 0 ? f.color : f.scratch[(pass - 1) % 2];
        const auto &output = pass + 1 == count ? f.color : f.scratch[pass % 2];
        commands.bindPipeline(pipeline);
        pipeline->bindTexture("inputTexture", input, 0);
        pipeline->bindTexture("outputTexture", output, 1);
        pipeline->bindTexture("brightTexture", f.bright, 2);
        pipeline->bindTexture("guideTexture", f.normalDepth, 3);
        pipeline->bindTexture("albedoRoughnessTexture", f.albedoRoughness, 4);
        pipeline->bindTexture("momentsTexture", temporal ? f.samples : f.moments, 5);
        pipeline->bindTexture("historyTexture", temporal ? f.scratch[1] : f.samples, 6);
        pipeline->bindTexture("motionTexture", f.motion, 7);
        pipeline->bindTexture("currentGuideTexture", f.guide, 8);
        pipeline->bindTexture("previousGuideTexture", f.previousGuide, 9);
        pipeline->setUniform1i("parameters.historyValid", f.historyValid);
        pipeline->setUniform1i("parameters.spatialOnly", !nativeTemporal && !temporal);
        pipeline->setUniform1i("parameters.stepWidth", steps[pass]);
        pipeline->setUniform1f("parameters.bloomThreshold", f.bloomThreshold);
        commands.dispatch(f.color->width, f.color->height, 1);
        commands.computeBarrier();
    }
}
}
