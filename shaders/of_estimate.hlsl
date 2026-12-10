cbuffer FlowEstParams : register(b0) {
    uint gLvlWidth;
    uint gLvlHeight;
    uint gCoarseWidth;
    uint gCoarseHeight;
    int gSearchRadius;
    uint gHasCoarse;
    uint gPad0;
    uint gPad1;
};

Texture2D<uint> gSrcPyr : register(t0);
Texture2D<uint> gDstPyr : register(t1);
Texture2D<float2> gCoarseFlow : register(t2);
RWTexture2D<float2> gOutFlow : register(u0);
SamplerState gLinearClamp : register(s0);

void PackRow4(Texture2D<uint> tex, int2 rowStart, out uint outLumaRow, out uint outCensusRow) {
    int maxX = int(gLvlWidth) - 1;
    int maxY = int(gLvlHeight) - 1;
    int cy = clamp(rowStart.y, 0, maxY);

    uint p0 = tex.Load(int3(clamp(rowStart.x + 0, 0, maxX), cy, 0));
    uint p1 = tex.Load(int3(clamp(rowStart.x + 1, 0, maxX), cy, 0));
    uint p2 = tex.Load(int3(clamp(rowStart.x + 2, 0, maxX), cy, 0));
    uint p3 = tex.Load(int3(clamp(rowStart.x + 3, 0, maxX), cy, 0));

    outLumaRow = (p0 & 0xFFu) | ((p1 & 0xFFu) << 8u) | ((p2 & 0xFFu) << 16u) | ((p3 & 0xFFu) << 24u);
    outCensusRow = ((p0 >> 8u) & 0xFFu) | (((p1 >> 8u) & 0xFFu) << 8u) |
                   (((p2 >> 8u) & 0xFFu) << 16u) | (((p3 >> 8u) & 0xFFu) << 24u);
}

// 8x6 patch evaluation (2 horizontal 4-pixel packs per row x 6 rows = 48 pixels)
float EvalBlockCost8x6(
    int2 basePos,
    int2 candOffset,
    uint refLumaL[6],
    uint refLumaR[6],
    uint refCenL[6],
    uint refCenR[6],
    float2 priorFlow) {
    int2 dstOrigin = basePos + candOffset - int2(3, 2);
    uint4 sadAccum = uint4(0u, 0u, 0u, 0u);
    uint censusHamming = 0u;

    [unroll]
    for (int r = 0; r < 6; ++r) {
        uint candLumaL = 0u, candCenL = 0u;
        uint candLumaR = 0u, candCenR = 0u;
        PackRow4(gDstPyr, dstOrigin + int2(0, r), candLumaL, candCenL);
        PackRow4(gDstPyr, dstOrigin + int2(4, r), candLumaR, candCenR);

        sadAccum = msad4(refLumaL[r], uint2(candLumaL, 0u), sadAccum);
        sadAccum = msad4(refLumaR[r], uint2(candLumaR, 0u), sadAccum);
        censusHamming += countbits(refCenL[r] ^ candCenL);
        censusHamming += countbits(refCenR[r] ^ candCenR);
    }

    float reg = 0.55 * length(float2(candOffset) - priorFlow);
    return float(sadAccum.x) + float(censusHamming) * 6.0 + reg;
}

float2 SampleScaledCoarse(float2 uv, float2 coarseScale, float maxRange) {
    float2 v = gCoarseFlow.SampleLevel(gLinearClamp, saturate(uv), 0.0) * coarseScale;
    return clamp(v, -maxRange, maxRange);
}

[numthreads(16, 16, 1)]
void CSMain(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= gLvlWidth || dtid.y >= gLvlHeight) {
        return;
    }

    int2 pos = int2(dtid.xy);
    float2 lvlDims = float2(float(gLvlWidth), float(gLvlHeight));
    float2 uv = (float2(pos) + 0.5) / lvlDims;
    float maxRange = float(max(gLvlWidth, gLvlHeight)) * 0.25;

    // Preload 8x6 reference block [-3..4, -2..3] centered on pos
    uint refLumaL[6], refLumaR[6];
    uint refCenL[6], refCenR[6];
    [unroll]
    for (int r = 0; r < 6; ++r) {
        PackRow4(gSrcPyr, pos + int2(-3, r - 2), refLumaL[r], refCenL[r]);
        PackRow4(gSrcPyr, pos + int2( 1, r - 2), refLumaR[r], refCenR[r]);
    }

    float2 baseFlow = float2(0.0, 0.0);
    int2 centerOff = int2(0, 0);

    // PatchMatch spatial neighbor prior test (coarse center, zero-motion, + 4 cardinal coarse neighbors)
    if (gHasCoarse != 0u && gCoarseWidth > 0u && gCoarseHeight > 0u) {
        float2 coarseDims = float2(float(gCoarseWidth), float(gCoarseHeight));
        float2 coarseScale = lvlDims / coarseDims;
        float2 stepUv = 1.5 / coarseDims;

        float2 priors[6];
        priors[0] = SampleScaledCoarse(uv, coarseScale, maxRange);
        priors[1] = float2(0.0, 0.0);
        priors[2] = SampleScaledCoarse(uv + float2(-stepUv.x, 0.0), coarseScale, maxRange);
        priors[3] = SampleScaledCoarse(uv + float2( stepUv.x, 0.0), coarseScale, maxRange);
        priors[4] = SampleScaledCoarse(uv + float2(0.0, -stepUv.y), coarseScale, maxRange);
        priors[5] = SampleScaledCoarse(uv + float2(0.0,  stepUv.y), coarseScale, maxRange);

        baseFlow = priors[0];
        float bestPriorCost = 1e20;
        [unroll]
        for (int p = 0; p < 6; ++p) {
            int2 cand = int2(round(priors[p]));
            // Mild preference for center coarse prior (priors[0]) to keep uniform surfaces steady
            float c = EvalBlockCost8x6(pos, cand, refLumaL, refLumaR, refCenL, refCenR, priors[0])
                    + ((p > 0) ? 16.0 : 0.0);
            if (c < bestPriorCost) {
                bestPriorCost = c;
                centerOff = cand;
                baseFlow = priors[p];
            }
        }
    }

    int rad = clamp(gSearchRadius, 1, 6);
    float bestCost = 1e20;
    int2 bestOff = centerOff;

    for (int dy = -rad; dy <= rad; ++dy) {
        for (int dx = -rad; dx <= rad; ++dx) {
            int2 candOff = centerOff + int2(dx, dy);
            float cost = EvalBlockCost8x6(pos, candOff, refLumaL, refLumaR, refCenL, refCenR, baseFlow);
            if (cost < bestCost) {
                bestCost = cost;
                bestOff = candOff;
            }
        }
    }

    // 1D parabolic sub-pixel refinement on X and Y axes
    float costL = EvalBlockCost8x6(pos, bestOff + int2(-1,  0), refLumaL, refLumaR, refCenL, refCenR, baseFlow);
    float costR = EvalBlockCost8x6(pos, bestOff + int2( 1,  0), refLumaL, refLumaR, refCenL, refCenR, baseFlow);
    float costU = EvalBlockCost8x6(pos, bestOff + int2( 0, -1), refLumaL, refLumaR, refCenL, refCenR, baseFlow);
    float costD = EvalBlockCost8x6(pos, bestOff + int2( 0,  1), refLumaL, refLumaR, refCenL, refCenR, baseFlow);

    float denomX = costL + costR - 2.0 * bestCost;
    float denomY = costU + costD - 2.0 * bestCost;
    float subX = (denomX > 1e-3) ? clamp(0.5 * (costL - costR) / denomX, -0.5, 0.5) : 0.0;
    float subY = (denomY > 1e-3) ? clamp(0.5 * (costU - costD) / denomY, -0.5, 0.5) : 0.0;

    gOutFlow[dtid.xy] = float2(bestOff) + float2(subX, subY);
}
