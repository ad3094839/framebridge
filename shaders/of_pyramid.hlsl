cbuffer PyramidParams : register(b0) {
    uint gSrcWidth;
    uint gSrcHeight;
    uint gDstWidth;
    uint gDstHeight;
    uint gPassMode;   // 0 = RGBA16F 1080p -> L0 uint; 1 = L_{n-1} uint -> L_n uint
    uint gPad0;
    uint gPad1;
    uint gPad2;
};

Texture2D<float4> gSrcColor : register(t0);
Texture2D<uint> gSrcPyr : register(t1);
RWTexture2D<uint> gDstPyr : register(u0);

float LoadColorPerceptualLuma(int2 p) {
    int2 c = clamp(p, int2(0, 0), int2(int(gSrcWidth) - 1, int(gSrcHeight) - 1));
    float3 rgb = max(gSrcColor.Load(int3(c, 0)).rgb, 0.0);
    float linY = dot(rgb, float3(0.2126, 0.7152, 0.0722));
    return saturate(sqrt(linY)) * 255.0;
}

float LoadPyrLuma(int2 p) {
    int2 c = clamp(p, int2(0, 0), int2(int(gSrcWidth) - 1, int(gSrcHeight) - 1));
    return float(gSrcPyr.Load(int3(c, 0)) & 0xFFu);
}

float Downsample2x2Luma(int2 dstCoord) {
    int2 sp = dstCoord * 2;
    if (gPassMode == 0u) {
        float y00 = LoadColorPerceptualLuma(sp + int2(0, 0));
        float y10 = LoadColorPerceptualLuma(sp + int2(1, 0));
        float y01 = LoadColorPerceptualLuma(sp + int2(0, 1));
        float y11 = LoadColorPerceptualLuma(sp + int2(1, 1));
        return 0.25 * (y00 + y10 + y01 + y11);
    } else {
        float y00 = LoadPyrLuma(sp + int2(0, 0));
        float y10 = LoadPyrLuma(sp + int2(1, 0));
        float y01 = LoadPyrLuma(sp + int2(0, 1));
        float y11 = LoadPyrLuma(sp + int2(1, 1));
        return 0.25 * (y00 + y10 + y01 + y11);
    }
}

[numthreads(16, 16, 1)]
void CSMain(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= gDstWidth || dtid.y >= gDstHeight) {
        return;
    }

    int2 dc = int2(dtid.xy);
    float centerY = Downsample2x2Luma(dc);
    // Clamp into [1..255] so HLSL msad4 never masks out black regions as 0-byte sentinel
    uint luma8 = clamp(uint(round(centerY)), 1u, 255u);

    // 8-bit 3x3 Census Transform bitstring relative to center intensity
    uint census8 = 0u;
    static const int2 kOffsets[8] = {
        int2(-1, -1), int2( 0, -1), int2( 1, -1),
        int2(-1,  0),               int2( 1,  0),
        int2(-1,  1), int2( 0,  1), int2( 1,  1)
    };
    [unroll]
    for (uint i = 0u; i < 8u; ++i) {
        float ny = Downsample2x2Luma(dc + kOffsets[i]);
        if (ny > centerY + 1.5) {
            census8 |= (1u << i);
        }
    }

    gDstPyr[dtid.xy] = ((census8 & 0xFFu) << 8u) | (luma8 & 0xFFu);
}
