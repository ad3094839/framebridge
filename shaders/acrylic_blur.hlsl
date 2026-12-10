cbuffer AcrylicParams : register(b0) {
    uint gDstWidth;
    uint gDstHeight;
    uint gHorizontal;
    uint gHasVideo;
    float gRectX0;
    float gRectY0;
    float gRectX1;
    float gRectY1;
    float2 gUvScale;
    float2 gUvOffset;
};

Texture2D<float4> gSrcTex : register(t0);
SamplerState gLinearClamp : register(s0);
RWTexture2D<float4> gDstTex : register(u0);

float IgnNoise(float2 p) {
    return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}

float3 SampleScreen(float2 screenUv) {
    if (gHasVideo == 0) {
        return float3(0.04, 0.05, 0.06);
    }
    if (screenUv.x < gRectX0 || screenUv.x > gRectX1 || screenUv.y < gRectY0 || screenUv.y > gRectY1) {
        return float3(0.03, 0.035, 0.042);
    }
    float2 localUv = (screenUv - float2(gRectX0, gRectY0)) / max(float2(gRectX1 - gRectX0, gRectY1 - gRectY0), 1e-4);
    return gSrcTex.SampleLevel(gLinearClamp, localUv * gUvScale + gUvOffset, 0.0).rgb;
}

[numthreads(16, 16, 1)]
void CSMain(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= gDstWidth || dtid.y >= gDstHeight) {
        return;
    }

    float2 uv = (float2(dtid.xy) + 0.5) / float2(gDstWidth, gDstHeight);
    static const float weights[5] = { 0.227027, 0.1945946, 0.1216216, 0.054054, 0.016216 };
    float2 stepUv = (gHorizontal != 0)
        ? float2(2.2 / float(gDstWidth), 0.0)
        : float2(0.0, 2.2 / float(gDstHeight));

    float3 sum = (gHorizontal != 0 ? SampleScreen(uv) : gSrcTex.SampleLevel(gLinearClamp, uv, 0.0).rgb) * weights[0];
    [unroll]
    for (int i = 1; i < 5; ++i) {
        float2 off = stepUv * float(i);
        if (gHorizontal != 0) {
            sum += SampleScreen(uv + off) * weights[i];
            sum += SampleScreen(uv - off) * weights[i];
        } else {
            sum += gSrcTex.SampleLevel(gLinearClamp, uv + off, 0.0).rgb * weights[i];
            sum += gSrcTex.SampleLevel(gLinearClamp, uv - off, 0.0).rgb * weights[i];
        }
    }

    if (gHorizontal == 0) {
        // Subtle Windows 11 Acrylic luminosity grain
        float grain = (IgnNoise(float2(dtid.xy)) - 0.5) * 0.018;
        sum = saturate(sum + grain);
    }

    gDstTex[dtid.xy] = float4(sum, 1.0);
}
