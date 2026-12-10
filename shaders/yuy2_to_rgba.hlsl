cbuffer CaptureParams : register(b0) {
    uint gSrcWidth;
    uint gSrcHeight;
    uint gSrcStrideBytes;
    uint gLimitedRange;
    uint gTestPattern;
    float gTestTimeSec;
};

ByteAddressBuffer gYuy2Input : register(t0);
RWTexture2D<float4> gOutputRgba : register(u0);

float3 SrgbToLinear(float3 c) {
    float3 lo = c / 12.92;
    float3 hi = pow(max((c + 0.055) / 1.055, 0.0), 2.4);
    return lerp(lo, hi, step(0.04045, c));
}

float3 Yuv709ToLinearRgb(float yVal, float uVal, float vVal) {
    float y, u, v;
    if (gLimitedRange != 0) {
        y = (yVal - (16.0 / 255.0)) * (255.0 / 219.0);
        u = (uVal - (128.0 / 255.0)) * (255.0 / 224.0);
        v = (vVal - (128.0 / 255.0)) * (255.0 / 224.0);
    } else {
        y = yVal;
        u = uVal - (128.0 / 255.0);
        v = vVal - (128.0 / 255.0);
    }

    float3 srgb;
    srgb.r = y + 1.5748 * v;
    srgb.g = y - 0.187324 * u - 0.468124 * v;
    srgb.b = y + 1.8556 * u;
    return SrgbToLinear(saturate(srgb));
}

float3 RenderTestPattern(uint x, uint y) {
    float2 uv = float2(x, y) / float2(gSrcWidth, gSrcHeight);
    // Moving diagonal grid + color bars + static HUD box for Motion Engine & CAS testing
    float pan = frac(gTestTimeSec * 0.25);
    float gx = frac((uv.x + pan) * 16.0);
    float gy = frac(uv.y * 9.0);
    float grid = (gx < 0.04 || gy < 0.04) ? 0.35 : 0.05;

    float3 col = float3(0.06, 0.08, 0.10) + grid;
    // Moving vertical sweep bar
    float barDist = abs(uv.x - frac(gTestTimeSec * 0.4));
    if (barDist < 0.015) {
        col = float3(0.15, 0.85, 0.25);
    }
    // SMPTE-inspired top strip
    if (uv.y < 0.10) {
        uint idx = min(uint(uv.x * 7.0), 6u);
        const float3 bars[7] = {
            float3(0.75, 0.75, 0.75),
            float3(0.75, 0.75, 0.00),
            float3(0.00, 0.75, 0.75),
            float3(0.00, 0.75, 0.00),
            float3(0.75, 0.00, 0.75),
            float3(0.75, 0.00, 0.00),
            float3(0.00, 0.00, 0.75),
        };
        col = bars[idx];
    }
    // Static HUD corner box
    if (uv.x > 0.76 && uv.x < 0.96 && uv.y > 0.78 && uv.y < 0.93) {
        col = float3(0.07, 0.49, 0.07);
    }
    return SrgbToLinear(col);
}

[numthreads(16, 16, 1)]
void CSMain(uint3 dtid : SV_DispatchThreadID) {
    uint pairX = dtid.x;
    uint x0 = pairX * 2;
    uint y = dtid.y;

    if (x0 >= gSrcWidth || y >= gSrcHeight) {
        return;
    }

    if (gTestPattern != 0) {
        gOutputRgba[uint2(x0, y)] = float4(RenderTestPattern(x0, y), 1.0);
        if (x0 + 1 < gSrcWidth) {
            gOutputRgba[uint2(x0 + 1, y)] = float4(RenderTestPattern(x0 + 1, y), 1.0);
        }
        return;
    }

    uint rowBase = y * gSrcStrideBytes;
    uint maxPair = (gSrcWidth / 2u) - 1u;
    uint pairM1 = (pairX > 0u) ? (pairX - 1u) : 0u;
    uint pairP1 = min(pairX + 1u, maxPair);
    uint pairP2 = min(pairX + 2u, maxPair);

    uint macro = gYuy2Input.Load(rowBase + pairX * 4u);
    uint macroM1 = gYuy2Input.Load(rowBase + pairM1 * 4u);
    uint macroP1 = gYuy2Input.Load(rowBase + pairP1 * 4u);
    uint macroP2 = gYuy2Input.Load(rowBase + pairP2 * 4u);

    float y0 = float(macro & 0xFFu) / 255.0;
    float u0 = float((macro >> 8) & 0xFFu) / 255.0;
    float y1 = float((macro >> 16) & 0xFFu) / 255.0;
    float v0 = float((macro >> 24) & 0xFFu) / 255.0;

    float2 uvM1 = float2((macroM1 >> 8) & 0xFFu, (macroM1 >> 24) & 0xFFu) / 255.0;
    float2 uv0  = float2(u0, v0);
    float2 uvP1 = float2((macroP1 >> 8) & 0xFFu, (macroP1 >> 24) & 0xFFu) / 255.0;
    float2 uvP2 = float2((macroP2 >> 8) & 0xFFu, (macroP2 >> 24) & 0xFFu) / 255.0;

    // 4-tap Catmull-Rom cubic chroma reconstruction at midpoint (t = 0.5)
    float2 uv1 = saturate(-0.0625 * uvM1 + 0.5625 * uv0 + 0.5625 * uvP1 - 0.0625 * uvP2);

    gOutputRgba[uint2(x0, y)] = float4(Yuv709ToLinearRgb(y0, u0, v0), 1.0);
    if (x0 + 1 < gSrcWidth) {
        gOutputRgba[uint2(x0 + 1, y)] = float4(Yuv709ToLinearRgb(y1, uv1.x, uv1.y), 1.0);
    }
}
