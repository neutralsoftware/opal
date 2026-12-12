struct DenoiseParameters {
    int stepWidth;
    float bloomThreshold;
    int historyValid;
    int spatialOnly;
};

[[vk::binding(0, 2)]] Texture2D<float4> inputTexture;
[[vk::binding(1, 2)]] RWTexture2D<float4> outputTexture;
[[vk::binding(2, 2)]] RWTexture2D<float4> brightTexture;
[[vk::binding(3, 2)]] Texture2D<float4> guideTexture;
[[vk::binding(4, 2)]] Texture2D<float4> albedoRoughnessTexture;
[[vk::binding(5, 2)]] Texture2D<float4> momentsTexture;
[[vk::binding(6, 2)]] Texture2D<float4> historyTexture;
[[vk::binding(7, 2)]] Texture2D<float4> motionTexture;
[[vk::binding(8, 2)]] Texture2D<float4> currentGuideTexture;
[[vk::binding(9, 2)]] Texture2D<float4> previousGuideTexture;
[[vk::binding(0, 0)]] ConstantBuffer<DenoiseParameters> parameters;

[shader("compute")]
[numthreads(8, 8, 1)]
void computeMain(uint3 dispatchThreadID : SV_DispatchThreadID) {
    uint2 gid = dispatchThreadID.xy;
    uint width, height;
    outputTexture.GetDimensions(width, height);
    if (gid.x >= width || gid.y >= height)
        return;

    const int2 offsets[9] = {int2(0, 0), int2(1, 0), int2(-1, 0),
                             int2(0, 1), int2(0, -1), int2(1, 1),
                             int2(-1, 1), int2(1, -1), int2(-1, -1)};
    const float weights[9] = {0.28, 0.12, 0.12, 0.12, 0.12,
                                  0.06, 0.06, 0.06, 0.06};
    float3 center = inputTexture.Load(int3(gid, 0)).xyz;
    if (parameters.stepWidth == 0) {
        float4 motion = motionTexture.Load(int3(gid, 0));
        float2 previous = float2(gid) + 0.5 - motion.xy;
        float4 guide = currentGuideTexture.Load(int3(gid, 0));
        if (parameters.historyValid != 0 && motion.w > 0.0 && guide.z > 0.0 &&
            all(previous >= 0.0) && all(previous < float2(width, height))) {
            int3 coord = int3(int2(previous), 0);
            float4 prior = previousGuideTexture.Load(coord);
            if (prior.w == guide.w && abs(prior.z - guide.z) < max(0.01, guide.z * 0.025) &&
                length(prior.xy - guide.xy) < 0.06) {
                float3 mean = 0.0;
                float3 square = 0.0;
                for (int j = 0; j < 9; ++j) {
                    int2 q = clamp(int2(gid) + offsets[j], int2(0), int2(width - 1, height - 1));
                    float3 c = inputTexture.Load(int3(q, 0)).rgb;
                    mean += c;
                    square += c * c;
                }
                mean /= 9.0;
                float3 radius = 1.5 * sqrt(max(square / 9.0 - mean * mean, 0.0)) + 0.001;
                float3 old = clamp(historyTexture.Load(coord).rgb, mean - radius, mean + radius);
                float samples = max(momentsTexture.Load(int3(gid, 0)).w, 1.0);
                float confidence = exp(-12.0 * length(motion.xy / float2(width, height)));
                center = lerp(center, old, 0.85 * confidence * rsqrt(samples));
            }
        }
        outputTexture[gid] = float4(center, 1.0);
        return;
    }
    float4 centerGuide = guideTexture.Load(int3(gid, 0));
    float4 centerAlbedoRoughness = albedoRoughnessTexture.Load(int3(gid, 0));
    float4 centerMoments = momentsTexture.Load(int3(gid, 0));
    bool centerSurface = centerGuide.w > 0.0;
    float centerNormalLength = dot(centerGuide.xyz, centerGuide.xyz);
    float centerLuminance = dot(center, float3(0.2126, 0.7152, 0.0722));
    float temporalMean = max(centerMoments.x, 0.0);
    float historyLength = max(historyTexture.Load(int3(gid, 0)).w, 1.0);
    float standardDeviation = sqrt(max(centerMoments.z, 0.0) / historyLength);
    bool spatial = parameters.spatialOnly != 0;
    float objectId = currentGuideTexture.Load(int3(gid, 0)).w;
    if (spatial) {
        float sum = 0.0;
        float sum2 = 0.0;
        float count = 0.0;
        for (int k = 1; k < 9; ++k) {
            int2 q = clamp(int2(gid) + offsets[k] * parameters.stepWidth,
                           int2(0), int2(width - 1, height - 1));
            float4 g = currentGuideTexture.Load(int3(q, 0));
            if (g.w != objectId || abs(g.z - centerGuide.w) > max(0.02, centerGuide.w * 0.05))
                continue;
            float l = dot(inputTexture.Load(int3(q, 0)).rgb, float3(0.2126, 0.7152, 0.0722));
            sum += l;
            sum2 += l * l;
            count += 1.0;
        }
        temporalMean = centerLuminance;
        standardDeviation = 0.0;
        if (count >= 3.0) {
            temporalMean = sum / count;
            standardDeviation = sqrt(max(sum2 / count - temporalMean * temporalMean, 0.0));
        }
    }
    float deviationFloor = max(temporalMean * 0.05, 0.02);
    float luminanceDeviation = max(standardDeviation, deviationFloor);
    float luminanceMinimum = max(temporalMean - luminanceDeviation * 3.0, 0.0);
    if (spatial) luminanceMinimum = 0.0;
    float luminanceMaximum = max(temporalMean + luminanceDeviation * 3.0, 1.0);
    float clippedCenterLuminance = clamp(centerLuminance, luminanceMinimum,
                                         luminanceMaximum);
    if (centerLuminance > 0.00001) {
        center *= clippedCenterLuminance / centerLuminance;
    }
    centerLuminance = clippedCenterLuminance;
    float3 filtered = float3(0.0);
    float totalWeight = 0.0;
    for (int i = 0; i < 9; ++i) {
        int2 samplePosition =
            clamp(int2(gid) + offsets[i] * parameters.stepWidth, int2(0),
                  int2(width - 1, height - 1));
        if (spatial && currentGuideTexture.Load(int3(samplePosition, 0)).w != objectId)
            continue;
        float3 sampleColor = inputTexture.Load(int3(uint2(samplePosition), 0)).xyz;
        float4 sampleGuide = guideTexture.Load(int3(uint2(samplePosition), 0));
        float4 sampleAlbedoRoughness =
            albedoRoughnessTexture.Load(int3(uint2(samplePosition), 0));
        float sampleLuminance =
            dot(sampleColor, float3(0.2126, 0.7152, 0.0722));
        float clippedSampleLuminance = clamp(
            sampleLuminance, luminanceMinimum, luminanceMaximum);
        if (sampleLuminance > 0.00001) {
            sampleColor *= clippedSampleLuminance / sampleLuminance;
        }
        sampleLuminance = clippedSampleLuminance;
        float roughness = clamp(centerAlbedoRoughness.w, 0.0, 1.0);
        float luminanceScale = lerp(7.0, 3.0, roughness);
        float luminanceDifference =
            abs(sampleLuminance - centerLuminance) /
            max(luminanceDeviation, max(sampleLuminance, centerLuminance) *
                                         0.25);
        if (spatial)
            luminanceScale = lerp(0.55, 0.12, roughness) * sqrt(float(parameters.stepWidth));
        float edgeWeight = exp(-luminanceDifference * luminanceScale);
        float3 centerChroma = center / max(centerLuminance, 0.05);
        float3 sampleChroma = sampleColor / max(sampleLuminance, 0.05);
        if (!spatial)
            edgeWeight *= exp(-length(sampleChroma - centerChroma) *
                              lerp(3.0, 1.0, roughness));
        bool sampleSurface = sampleGuide.w > 0.0;
        float normalWeight = centerSurface == sampleSurface ? 1.0 : 0.0;
        float depthWeight = normalWeight;
        float albedoWeight = normalWeight;
        if (centerSurface && sampleSurface) {
            float sampleNormalLength = dot(sampleGuide.xyz, sampleGuide.xyz);
            if (centerNormalLength > 1e-6 && sampleNormalLength > 1e-6) {
                float normalSimilarity =
                    dot(centerGuide.xyz * rsqrt(centerNormalLength),
                        sampleGuide.xyz * rsqrt(sampleNormalLength));
                normalWeight *= pow(max(normalSimilarity, 0.0),
                                    lerp(48.0, 12.0, roughness));
            } else if (i != 0) {
                normalWeight = 0.0;
            }
            float depthScale = max(0.01, abs(centerGuide.w) * 0.01) *
                               max(float(parameters.stepWidth), 1.0);
            depthWeight *=
                exp(-abs(sampleGuide.w - centerGuide.w) / depthScale);
            albedoWeight *= exp(-length(sampleAlbedoRoughness.xyz -
                                        centerAlbedoRoughness.xyz) *
                                8.0);
        }
        if (spatial)
            albedoWeight *= exp(-12.0 * abs(sampleAlbedoRoughness.w - centerAlbedoRoughness.w));
        float weight = weights[i] * edgeWeight * normalWeight * depthWeight *
                       albedoWeight;
        filtered += sampleColor * weight;
        totalWeight += weight;
    }
    float3 spatialResult =
        totalWeight > 0.0001 ? filtered / totalWeight : center;
    float roughness = clamp(centerAlbedoRoughness.w, 0.0, 1.0);
    float relativeNoise = luminanceDeviation / max(temporalMean, 0.05);
    float samplingNoise = rsqrt(historyLength);
    float filterStrength = clamp(max(relativeNoise, samplingNoise) * 1.5,
                                 0.02, 1.0) *
                           lerp(0.08, 1.0, roughness * roughness);
    if (spatial) {
        float noise = saturate(max(relativeNoise, samplingNoise) * 2.0);
        float gloss = lerp(0.6, 1.0, smoothstep(0.02, 0.4, roughness));
        filterStrength = gloss * lerp(0.7, 1.0, noise);
        if (parameters.stepWidth > 2)
            filterStrength *= saturate(noise + 0.15);
    }
    if (!centerSurface) {
        filterStrength *= 0.25;
    }
    float3 result = lerp(center, spatialResult, filterStrength);
    float brightness = dot(result, float3(0.2126, 0.7152, 0.0722));
    const float bloomKnee = 0.35;
    float soft = clamp(brightness - parameters.bloomThreshold + bloomKnee, 0.0,
                       bloomKnee * 2.0);
    soft = soft * soft / max(bloomKnee * 4.0, 0.00001);
    float contribution = max(brightness - parameters.bloomThreshold, soft) /
                         max(brightness, 0.00001);
    outputTexture[gid] = float4(result, 1.0);
    brightTexture[gid] = float4(result * contribution, 1.0);
}
