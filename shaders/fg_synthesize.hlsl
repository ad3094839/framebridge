cbuffer FgSynthParams : register(b0) {
    uint gDstWidth;
    uint gDstHeight;
    uint gFlowWidth;
    uint gFlowHeight;
    float gAlpha;
    uint gSceneCut;
    uint gEnableCas;
    float gCasSharpness;
    uint gEnableHudMask;
    uint gDebugView;
    uint gFrameIndex;
    uint gHasPrevHistory;
};

Texture2D<float4> gTsrFrameA : register(t0);
Texture2D<float4> gTsrFrameB : register(t1);
Texture2D<float2> gFlowFwd : register(t2);
Texture2D<float2> gFlowBwd : register(t3);
Texture2D<float2> gMotionMask : register(t4);

RWTexture2D<float4> gScaledSdrOut : register(u0);
SamplerState gLinearClamp : register(s0);

float3 LinearToSrgb(float3 c) {
    c = saturate(c);
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(max(c, 0.0), 1.0 / 2.4) - 0.055;
    return lerp(lo, hi, step(0.0031308, c));
}

float IgnNoise(float2 p) {
    return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}

float3 LoadBClamp(int2 p) {
    int2 c = clamp(p, int2(0, 0), int2(int(gDstWidth) - 1, int(gDstHeight) - 1));
    return gTsrFrameB.Load(int3(c, 0)).rgb;
}

float3 HsvToRgb(float3 hsv) {
    float4 K = float4(1.0, 2.0 / 3.0, 1.0 / 3.0, 3.0);
    float3 p = abs(frac(hsv.xxx + K.xyz) * 6.0 - K.www);
    return hsv.z * lerp(K.xxx, saturate(p - K.xxx), hsv.y);
}

float3 ApplyDebugOverlay(float3 srgb, float2 uv) {
    if (gDebugView == 0u) return srgb;
    float2 flow = gFlowBwd.SampleLevel(gLinearClamp, uv, 0.0);
    float2 mask = gMotionMask.SampleLevel(gLinearClamp, uv, 0.0);

    if (gDebugView == 1u) {
        float mag = saturate(length(flow) / 24.0);
        float angle = atan2(flow.y, flow.x) / 6.2831853 + 0.5;
        float3 flowCol = HsvToRgb(float3(angle, 0.9, mag));
        return lerp(srgb * 0.45, flowCol, 0.72);
    } else if (gDebugView == 2u) {
        float disocc = 1.0 - mask.x;
        float3 col = lerp(float3(0.05, 0.75, 0.25), float3(1.0, 0.12, 0.08), disocc);
        return lerp(srgb * 0.55, col, 0.55);
    } else if (gDebugView == 3u) {
        float hud = mask.y;
        return lerp(srgb * 0.60, float3(0.05, 0.92, 1.0), hud * 0.80);
    }
    return srgb;
}

float3 SampleTsrPhys(Texture2D<float4> tex, float2 logicalUv, float2 dstDims, float2 histScale) {
    float2 safeUv = clamp(logicalUv, 0.5 / dstDims, 1.0 - 0.5 / dstDims) * histScale;
    return tex.SampleLevel(gLinearClamp, safeUv, 0.0).rgb;
}

float ComputeFlowDivergence(Texture2D<float2> flowTex, float2 uv, float2 flowStep) {
    float2 fl = flowTex.SampleLevel(gLinearClamp, saturate(uv + float2(-flowStep.x, 0.0)), 0.0);
    float2 fr = flowTex.SampleLevel(gLinearClamp, saturate(uv + float2( flowStep.x, 0.0)), 0.0);
    float2 fu = flowTex.SampleLevel(gLinearClamp, saturate(uv + float2(0.0, -flowStep.y)), 0.0);
    float2 fd = flowTex.SampleLevel(gLinearClamp, saturate(uv + float2(0.0,  flowStep.y)), 0.0);
    return abs(fr.x - fl.x) + abs(fd.y - fu.y);
}

float3 SampleWarpFrame(
    float2 uv,
    float2 dstDims,
    float2 histScale,
    out float2 outUvA,
    out float2 outUvB,
    out float outHudMask,
    out float outConfidence) {
    float2 flowDims = float2(float(gFlowWidth), float(gFlowHeight));
    float2 flowStep = 1.0 / flowDims;

    float2 fwdAtUv = gFlowFwd.SampleLevel(gLinearClamp, uv, 0.0);
    float2 bwdAtUv = gFlowBwd.SampleLevel(gLinearClamp, uv, 0.0);
    float2 maskC = gMotionMask.SampleLevel(gLinearClamp, uv, 0.0);

    // 1-step midpoint relaxation keeps moving objects anchored along motion trajectories
    float2 vEst = 0.5 * (fwdAtUv - bwdAtUv) / flowDims;
    float2 fwdMid = gFlowFwd.SampleLevel(gLinearClamp, saturate(uv - gAlpha * vEst), 0.0) / flowDims;
    float2 bwdMid = gFlowBwd.SampleLevel(gLinearClamp, saturate(uv + (1.0 - gAlpha) * vEst), 0.0) / flowDims;

    outUvA = uv - gAlpha * fwdMid;
    outUvB = uv - (1.0 - gAlpha) * bwdMid;

    float2 safeUvA = saturate(outUvA);
    float2 safeUvB = saturate(outUvB);

    float3 colA = SampleTsrPhys(gTsrFrameA, safeUvA, dstDims, histScale);
    float3 colB = SampleTsrPhys(gTsrFrameB, safeUvB, dstDims, histScale);

    float oobA = (outUvA.x < 0.0 || outUvA.x > 1.0 || outUvA.y < 0.0 || outUvA.y > 1.0) ? 0.0 : 1.0;
    float oobB = (outUvB.x < 0.0 || outUvB.x > 1.0 || outUvB.y < 0.0 || outUvB.y > 1.0) ? 0.0 : 1.0;

    float confA = gMotionMask.SampleLevel(gLinearClamp, safeUvA, 0.0).x * oobA;
    float confB = gMotionMask.SampleLevel(gLinearClamp, safeUvB, 0.0).x * oobB;

    // Local flow divergence spots tearing silhouettes (covering / uncovering background)
    float divA = ComputeFlowDivergence(gFlowFwd, safeUvA, flowStep);
    float divB = ComputeFlowDivergence(gFlowBwd, safeUvB, flowStep);
    float relA = saturate(confA * exp(-max(divA - 1.5, 0.0) * 0.25));
    float relB = saturate(confB * exp(-max(divB - 1.5, 0.0) * 0.25));

    float photoDiff = length(colA - colB);
    float photoW = exp(-photoDiff * 3.5);
    outConfidence = saturate(maskC.x * photoW);
    outHudMask = (gEnableHudMask != 0u) ? maskC.y : 0.0;

    // Directional Occlusion Selection (eliminates double-image ghost halos on moving silhouettes):
    // When one direction is occluded/newly revealed, take the unoccluded frame instead of ghost blending.
    float3 sceneCol;
    float maxRel = max(relA, relB);
    if (maxRel < 0.12 && photoDiff > 0.22) {
        // Both directions broke down cleanly (hard discontinuity) -> snap to nearest unwarped real frame
        sceneCol = (gAlpha < 0.5)
            ? SampleTsrPhys(gTsrFrameA, uv, dstDims, histScale)
            : SampleTsrPhys(gTsrFrameB, uv, dstDims, histScale);
    } else if (relB - relA > 0.25) {
        sceneCol = colB;
    } else if (relA - relB > 0.25) {
        sceneCol = colA;
    } else {
        float wA = (1.0 - gAlpha) * (0.05 + 0.95 * relA);
        float wB = gAlpha * (0.05 + 0.95 * relB);
        float sumW = wA + wB;
        float3 warped = (sumW > 1e-4) ? ((colA * wA + colB * wB) / sumW) : colB;

        // If photometric diff is high despite symmetric confidence, lean toward nearest temporal frame
        float3 nearestReal = (gAlpha < 0.5)
            ? SampleTsrPhys(gTsrFrameA, uv, dstDims, histScale)
            : SampleTsrPhys(gTsrFrameB, uv, dstDims, histScale);
        float acceptWarp = saturate(maxRel * lerp(0.55, 1.0, photoW));
        sceneCol = lerp(nearestReal, warped, acceptWarp);
    }

    if (outHudMask > 0.02) {
        float3 hudCol = SampleTsrPhys(gTsrFrameB, uv, dstDims, histScale);
        sceneCol = lerp(sceneCol, hudCol, outHudMask);
    }
    return sceneCol;
}

[numthreads(16, 16, 1)]
void CSMain(uint3 dtid : SV_DispatchThreadID) {
    uint dx = dtid.x;
    uint dy = dtid.y;
    if (dx >= gDstWidth || dy >= gDstHeight) {
        return;
    }

    float2 dstDims = float2(float(gDstWidth), float(gDstHeight));
    uint histW = gDstWidth, histH = gDstHeight;
    gTsrFrameB.GetDimensions(histW, histH);
    float2 histScale = dstDims / max(float2(float(histW), float(histH)), 1.0);
    float2 texel = 1.0 / dstDims;
    float2 uv = (float2(dx, dy) + 0.5) * texel;
    int2 pos = int2(dx, dy);

    float3 outLin;
    if (gHasPrevHistory == 0u || gSceneCut != 0u || gAlpha >= 0.999) {
        float3 c = LoadBClamp(pos);
        outLin = c;
        if (gEnableCas != 0u && gCasSharpness > 0.001) {
            float3 a = LoadBClamp(pos + int2( 0, -1));
            float3 b = LoadBClamp(pos + int2(-1,  0));
            float3 d = LoadBClamp(pos + int2( 1,  0));
            float3 e = LoadBClamp(pos + int2( 0,  1));

            float3 minRgb = min(c, min(min(a, b), min(d, e)));
            float3 maxRgb = max(c, max(max(a, b), max(d, e)));
            float3 amp = saturate(min(minRgb, 2.0 - maxRgb) / max(maxRgb, 1e-4));
            amp = sqrt(amp);

            float peak = -1.0 / lerp(8.0, 5.0, saturate(gCasSharpness));
            float3 w = amp * peak;
            outLin = saturate((b * w + d * w + a * w + e * w + c) / (1.0 + 4.0 * w));
        }
    } else {
        float2 uvA = 0.0, uvB = 0.0;
        float hudMask = 0.0, conf = 1.0;
        float3 c = SampleWarpFrame(uv, dstDims, histScale, uvA, uvB, hudMask, conf);
        outLin = c;

        if (gEnableCas != 0u && gCasSharpness > 0.001) {
            float3 a = lerp(SampleTsrPhys(gTsrFrameA, uvA + float2(0.0, -texel.y), dstDims, histScale),
                            SampleTsrPhys(gTsrFrameB, uvB + float2(0.0, -texel.y), dstDims, histScale), gAlpha);
            float3 b = lerp(SampleTsrPhys(gTsrFrameA, uvA + float2(-texel.x, 0.0), dstDims, histScale),
                            SampleTsrPhys(gTsrFrameB, uvB + float2(-texel.x, 0.0), dstDims, histScale), gAlpha);
            float3 d = lerp(SampleTsrPhys(gTsrFrameA, uvA + float2( texel.x, 0.0), dstDims, histScale),
                            SampleTsrPhys(gTsrFrameB, uvB + float2( texel.x, 0.0), dstDims, histScale), gAlpha);
            float3 e = lerp(SampleTsrPhys(gTsrFrameA, uvA + float2(0.0,  texel.y), dstDims, histScale),
                            SampleTsrPhys(gTsrFrameB, uvB + float2(0.0,  texel.y), dstDims, histScale), gAlpha);

            float3 minRgb = min(c, min(min(a, b), min(d, e)));
            float3 maxRgb = max(c, max(max(a, b), max(d, e)));
            float3 amp = saturate(min(minRgb, 2.0 - maxRgb) / max(maxRgb, 1e-4));
            amp = sqrt(amp);

            float peak = -1.0 / lerp(8.0, 5.0, saturate(gCasSharpness));
            float3 w = amp * peak;
            outLin = saturate((b * w + d * w + a * w + e * w + c) / (1.0 + 4.0 * w));
        }
    }

    float3 srgb = ApplyDebugOverlay(LinearToSrgb(outLin), uv);
    float2 ditherSeed = float2(dx, dy) + float2((gFrameIndex & 7u) * 19.0, ((gFrameIndex >> 3) & 7u) * 37.0);
    float dither = (IgnNoise(ditherSeed) - 0.5) / 255.0;
    gScaledSdrOut[dtid.xy] = float4(saturate(srgb + dither), 1.0);
}
