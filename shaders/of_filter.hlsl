cbuffer FilterParams : register(b0) {
    uint gLvlWidth;
    uint gLvlHeight;
    uint gPad0;
    uint gPad1;
    uint gPad2;
    uint gPad3;
    uint gPad4;
    uint gPad5;
};

Texture2D<float2> gRawFlow : register(t0);
Texture2D<uint> gSrcPyr : register(t1);
RWTexture2D<float2> gOutFilteredFlow : register(u0);

float2 LoadFlowClamp(int2 p) {
    int2 c = clamp(p, int2(0, 0), int2(int(gLvlWidth) - 1, int(gLvlHeight) - 1));
    return gRawFlow.Load(int3(c, 0));
}

float LoadLumaClamp(int2 p) {
    int2 c = clamp(p, int2(0, 0), int2(int(gLvlWidth) - 1, int(gLvlHeight) - 1));
    return float(gSrcPyr.Load(int3(c, 0)) & 0xFFu);
}

void CSwap(inout float a, inout float b) {
    float lo = min(a, b);
    float hi = max(a, b);
    a = lo;
    b = hi;
}

float Median9(float v[9]) {
    CSwap(v[0], v[1]); CSwap(v[3], v[4]); CSwap(v[6], v[7]);
    CSwap(v[1], v[2]); CSwap(v[4], v[5]); CSwap(v[7], v[8]);
    CSwap(v[0], v[1]); CSwap(v[3], v[4]); CSwap(v[6], v[7]);
    CSwap(v[0], v[3]); CSwap(v[3], v[6]); CSwap(v[0], v[3]);
    CSwap(v[1], v[4]); CSwap(v[4], v[7]); CSwap(v[1], v[4]);
    CSwap(v[2], v[5]); CSwap(v[5], v[8]); CSwap(v[2], v[5]);
    CSwap(v[2], v[4]); CSwap(v[4], v[6]); CSwap(v[2], v[4]);
    return v[4];
}

[numthreads(16, 16, 1)]
void CSMain(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= gLvlWidth || dtid.y >= gLvlHeight) {
        return;
    }

    int2 pos = int2(dtid.xy);
    float vx[9];
    float vy[9];
    float2 flows[9];
    float lumas[9];

    int idx = 0;
    [unroll]
    for (int oy = -1; oy <= 1; ++oy) {
        [unroll]
        for (int ox = -1; ox <= 1; ++ox) {
            float2 f = LoadFlowClamp(pos + int2(ox, oy));
            flows[idx] = f;
            vx[idx] = f.x;
            vy[idx] = f.y;
            lumas[idx] = LoadLumaClamp(pos + int2(ox, oy));
            ++idx;
        }
    }

    // 3x3 vector median eliminates single-block "boiling" warp outliers
    float2 med = float2(Median9(vx), Median9(vy));
    float centerY = lumas[4];

    // Edge-aware joint bilateral refinement around median vector
    float2 accum = float2(0.0, 0.0);
    float wSum = 0.0;
    [unroll]
    for (int k = 0; k < 9; ++k) {
        float wY = exp(-abs(lumas[k] - centerY) / 14.0);
        float wV = exp(-length(flows[k] - med) * 0.45);
        float w = wY * wV;
        accum += flows[k] * w;
        wSum += w;
    }

    gOutFilteredFlow[dtid.xy] = (wSum > 1e-4) ? (accum / wSum) : med;
}
