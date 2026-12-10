cbuffer MaskParams : register(b0) {
    uint gFlowWidth;
    uint gFlowHeight;
    uint gSceneCut;
    uint gEnableHudMask;
    float gDisocclusionBias;
    uint gHasPrevHistory;
    uint gPad0;
    uint gPad1;
};

Texture2D<float2> gFlowFwd : register(t0);
Texture2D<float2> gFlowBwd : register(t1);
Texture2D<uint> gPrevPyrL1 : register(t2);
Texture2D<uint> gCurrPyrL1 : register(t3);
Texture2D<float2> gPrevHudAccum : register(t4);

RWTexture2D<float2> gMotionMaskOut : register(u0);  // (confidence, hudMask)
RWTexture2D<float2> gCurrHudAccum : register(u1);   // (staticScore, edgeContrast)
SamplerState gLinearClamp : register(s0);

float LoadLumaNorm(Texture2D<uint> tex, int2 p) {
    int2 c = clamp(p, int2(0, 0), int2(int(gFlowWidth) - 1, int(gFlowHeight) - 1));
    return float(tex.Load(int3(c, 0)) & 0xFFu) / 255.0;
}

float2 LoadFlow(Texture2D<float2> tex, int2 p) {
    int2 c = clamp(p, int2(0, 0), int2(int(gFlowWidth) - 1, int(gFlowHeight) - 1));
    return tex.Load(int3(c, 0));
}

[numthreads(16, 16, 1)]
void CSMain(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= gFlowWidth || dtid.y >= gFlowHeight) {
        return;
    }

    int2 pos = int2(dtid.xy);
    float2 dims = float2(float(gFlowWidth), float(gFlowHeight));
    float2 uv = (float2(pos) + 0.5) / dims;

    if (gHasPrevHistory == 0u || gSceneCut != 0u) {
        gMotionMaskOut[dtid.xy] = float2(0.0, 0.0);
        gCurrHudAccum[dtid.xy] = float2(0.0, 0.0);
        return;
    }

    // Center + 3x3 cross-weighted smoothing for flow stability and consistency
    float2 fwdC = LoadFlow(gFlowFwd, pos);
    float2 bwdC = LoadFlow(gFlowBwd, pos);
    float2 fwdAvg = fwdC * 0.4;
    float2 bwdAvg = bwdC * 0.4;
    float wSum = 0.4;
    static const int2 kNbr[4] = { int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1) };
    [unroll]
    for (int i = 0; i < 4; ++i) {
        fwdAvg += LoadFlow(gFlowFwd, pos + kNbr[i]) * 0.15;
        bwdAvg += LoadFlow(gFlowBwd, pos + kNbr[i]) * 0.15;
        wSum += 0.15;
    }
    fwdAvg /= wSum;
    bwdAvg /= wSum;

    // Forward-Backward consistency error in pixels
    float2 targetUv = saturate(uv + fwdAvg / dims);
    float2 bwdAtTarget = gFlowBwd.SampleLevel(gLinearClamp, targetUv, 0.0);
    float fbErr = length(fwdAvg + bwdAtTarget);

    float2 prevUv = saturate(uv + bwdAvg / dims);
    float2 fwdAtPrev = gFlowFwd.SampleLevel(gLinearClamp, prevUv, 0.0);
    float bfErr = length(bwdAvg + fwdAtPrev);

    float err = min(fbErr, bfErr) * 0.65 + max(fbErr, bfErr) * 0.35;
    float confidence = saturate(1.0 - err * 0.28 * gDisocclusionBias);

    // Edge contrast + temporal constancy vs neighbor motion -> Static HUD detector
    float currY = LoadLumaNorm(gCurrPyrL1, pos);
    float prevY = LoadLumaNorm(gPrevPyrL1, pos);
    float dL = abs(currY - prevY);

    float yL = LoadLumaNorm(gCurrPyrL1, pos + int2(-1, 0));
    float yR = LoadLumaNorm(gCurrPyrL1, pos + int2( 1, 0));
    float yU = LoadLumaNorm(gCurrPyrL1, pos + int2( 0, -1));
    float yD = LoadLumaNorm(gCurrPyrL1, pos + int2( 0,  1));
    float edgeContrast = abs(yR - yL) + abs(yD - yU);

    float motionAccum = 0.0;
    [unroll]
    for (int oy = -2; oy <= 2; oy += 2) {
        [unroll]
        for (int ox = -2; ox <= 2; ox += 2) {
            motionAccum += length(LoadFlow(gFlowBwd, pos + int2(ox, oy)));
        }
    }
    float avgMotion = motionAccum / 9.0;

    float prevScore = gPrevHudAccum.Load(int3(pos, 0)).x;
    float score = prevScore;
    if (dL < 0.015 && avgMotion > 0.65) {
        score = saturate(prevScore + 0.08);
    } else if (dL > 0.040) {
        score = prevScore * 0.55;
    } else {
        score = prevScore * 0.96;
    }

    float hudMask = (gEnableHudMask != 0u)
        ? (smoothstep(0.35, 0.75, score) * saturate(0.35 + edgeContrast * 4.0))
        : 0.0;

    gMotionMaskOut[dtid.xy] = float2(confidence, hudMask);
    gCurrHudAccum[dtid.xy] = float2(score, edgeContrast);
}
