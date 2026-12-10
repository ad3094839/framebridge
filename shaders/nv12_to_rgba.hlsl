cbuffer CaptureParams : register(b0) {
    uint gSrcWidth;
    uint gSrcHeight;
    uint gSrcStrideBytes;
    uint gLimitedRange;
    uint gTestPattern;
    float gTestTimeSec;
};

ByteAddressBuffer gNv12Input : register(t0);
RWTexture2D<float4> gOutputRgba : register(u0);

uint LoadByte(uint addr) {
    uint aligned = addr & ~3u;
    uint word = gNv12Input.Load(aligned);
    return (word >> ((addr & 3u) * 8u)) & 0xFFu;
}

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

[numthreads(16, 16, 1)]
void CSMain(uint3 dtid : SV_DispatchThreadID) {
    uint x = dtid.x;
    uint y = dtid.y;
    if (x >= gSrcWidth || y >= gSrcHeight) {
        return;
    }

    uint yByte = LoadByte(y * gSrcStrideBytes + x);
    uint uvOffset = gSrcHeight * gSrcStrideBytes + (y >> 1) * gSrcStrideBytes + (x & ~1u);
    uint uByte = LoadByte(uvOffset);
    uint vByte = LoadByte(uvOffset + 1);

    gOutputRgba[uint2(x, y)] = float4(
        Yuv709ToLinearRgb(float(yByte) / 255.0, float(uByte) / 255.0, float(vByte) / 255.0),
        1.0);
}
