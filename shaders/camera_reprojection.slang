struct CameraReprojection {
    column_major float4x4 currentToPrevious;
    float2 jitter;
};

[[vk::binding(0, 0)]] ConstantBuffer<CameraReprojection> camera;
[[vk::binding(0, 2)]] Texture2D<float> sceneDepth;
[[vk::binding(1, 2)]] RWTexture2D<float> invertedDepth;
[[vk::binding(2, 2)]] RWTexture2D<float4> motion;

[shader("compute")]
[numthreads(8, 8, 1)]
void computeMain(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    sceneDepth.GetDimensions(w, h);
    if (id.x >= w || id.y >= h)
        return;
    float depth = sceneDepth.Load(int3(id.xy, 0));
    float2 uv = (float2(id.xy) + 0.5 + camera.jitter) / float2(w, h);
    float4 clip = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0);
    float4 previous = mul(camera.currentToPrevious, clip);
    float2 previousUv = previous.xy / max(previous.w, 1e-6) * float2(0.5, -0.5) + 0.5;
    invertedDepth[id.xy] = saturate(1.0 - depth);
    motion[id.xy] = float4(previous.w > 0.0 ? (uv - previousUv) * float2(w, h) : float2(0.0), 0.0, 1.0);
}
