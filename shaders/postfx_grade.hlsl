cbuffer PostFxParams : register(b0) {
    uint gSrcWidth;
    uint gSrcHeight;
    uint gEnableDeband;
    float gDebandThreshold;
    float gGamma;
    float gContrast;
    float gVibrance;
    float gSaturation;
    uint gFrameIndex;
    float gLift;
    float gGain;
    uint gPad2;
};

Texture2D<float4> gInputLinear : register(t0);
RWTexture2D<float4> gOutputLinear : register(u0);

float3 LinearToSrgb(float3 c) {
    c = saturate(c);
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(max(c, 0.0), 1.0 / 2.4) - 0.055;
    return lerp(lo, hi, step(0.0031308, c));
}

float3 SrgbToLinear(float3 c) {
    c = saturate(c);
    float3 lo = c / 12.92;
    float3 hi = pow(max((c + 0.055) / 1.055, 0.0), 2.4);
    return lerp(lo, hi, step(0.04045, c));
}

float IgnNoise(float2 p) {
    return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}

float3 LoadSrgbClamp(int2 p) {
    int2 c = clamp(p, int2(0, 0), int2(int(gSrcWidth) - 1, int(gSrcHeight) - 1));
    return LinearToSrgb(gInputLinear.Load(int3(c, 0)).rgb);
}

[numthreads(16, 16, 1)]
void CSMain(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= gSrcWidth || dtid.y >= gSrcHeight) {
        return;
    }

    int2 pos = int2(dtid.xy);
    float3 col = LoadSrgbClamp(pos);

    if (gEnableDeband != 0 && gDebandThreshold > 0.0001) {
        float2 seed = float2(pos) + float2((gFrameIndex & 7u) * 17.0, ((gFrameIndex >> 3) & 7u) * 31.0);
        float n1 = IgnNoise(seed);
        float n2 = IgnNoise(seed + float2(13.7, 29.3));
        float angle = n1 * 6.2831853;
        float radius = lerp(6.0, 14.0, n2);
        int2 d1 = int2(round(float2(cos(angle), sin(angle)) * radius));
        int2 d2 = int2(-d1.y, d1.x);

        float3 s0 = LoadSrgbClamp(pos + d1);
        float3 s1 = LoadSrgbClamp(pos - d1);
        float3 s2 = LoadSrgbClamp(pos + d2);
        float3 s3 = LoadSrgbClamp(pos - d2);
        float3 avg = (s0 + s1 + s2 + s3) * 0.25;

        float3 diffAvg = abs(avg - col);
        float maxAvgDiff = max(diffAvg.r, max(diffAvg.g, diffAvg.b));

        float3 maxTapDiff3 = max(
            max(abs(s0 - col), abs(s1 - col)),
            max(abs(s2 - col), abs(s3 - col)));
        float maxTapDiff = max(maxTapDiff3.r, max(maxTapDiff3.g, maxTapDiff3.b));

        if (maxAvgDiff < gDebandThreshold && maxTapDiff < gDebandThreshold * 2.0) {
            float dither = (n1 - 0.5) / 255.0;
            col = saturate(avg + dither);
        }
    }

    // HDMI Black-Level Calibration (Lift & Gain), Contrast & Gamma
    col = saturate(col + gLift * (1.0 - col));
    col = saturate(col * gGain);
    col = saturate((col - 0.5) * gContrast + 0.5);
    col = pow(col, 1.0 / max(gGamma, 0.05));

    // Vibrance (selective boost for low-saturation colors) & Saturation
    float luma = dot(col, float3(0.2126, 0.7152, 0.0722));
    float mx = max(col.r, max(col.g, col.b));
    float mn = min(col.r, min(col.g, col.b));
    float satBoost = 1.0 + gVibrance * (1.0 - saturate(mx - mn));
    col = saturate(lerp(luma.xxx, col, satBoost));
    luma = dot(col, float3(0.2126, 0.7152, 0.0722));
    col = saturate(lerp(luma.xxx, col, gSaturation));

    gOutputLinear[pos] = float4(SrgbToLinear(col), 1.0);
}
