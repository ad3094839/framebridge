cbuffer TsrParams : register(b0) {
    uint gSrcWidth;
    uint gSrcHeight;
    uint gDstWidth;
    uint gDstHeight;
    uint gFlowWidth;
    uint gFlowHeight;
    uint gUpscaleMode;     // 0 = Bilinear, 1 = EdgeAdaptive, 2 = TemporalSR
    uint gHasHistory;
    uint gSceneCut;
    uint gEnableCas;
    float gCasSharpness;
    float gTsrStability;
    uint gWriteSdr;
    uint gDebugView;       // 0 = Off, 1 = FlowVectors, 2 = Disocclusion, 3 = HudMask
    uint gFrameIndex;
    uint gPad0;
};

Texture2D<float4> gCurr1080 : register(t0);
Texture2D<float4> gPrevTsr1440 : register(t1);
Texture2D<float2> gFlowBwd : register(t2);
Texture2D<float2> gMotionMask : register(t3);
Texture2D<float2> gFlowFwd : register(t4);

RWTexture2D<float4> gCurrTsr1440 : register(u0);
RWTexture2D<float4> gScaledSdrOut : register(u1);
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

float3 LoadSrcClamp(int2 p) {
    int2 c = clamp(p, int2(0, 0), int2(int(gSrcWidth) - 1, int(gSrcHeight) - 1));
    return gCurr1080.Load(int3(c, 0)).rgb;
}

float Luma(float3 c) {
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

float3 RgbToYCoCg(float3 rgb) {
    float co = rgb.r - rgb.b;
    float t = rgb.b + 0.5 * co;
    float cg = rgb.g - t;
    float y = t + 0.5 * cg;
    return float3(y, co, cg);
}

float3 YCoCgToRgb(float3 ycocg) {
    float t = ycocg.x - 0.5 * ycocg.z;
    float g = ycocg.z + t;
    float b = t - 0.5 * ycocg.y;
    float r = b + ycocg.y;
    return float3(r, g, b);
}

void AccumTap(float2 off, float2 dir, float2 stretch, float3 col, inout float3 accum, inout float totalW) {
    float2 rot = float2(dot(off, dir), dot(off, float2(-dir.y, dir.x))) * stretch;
    float d2 = min(dot(rot, rot), 4.0);
    float a = 0.4 * d2 - 1.0;
    float b = 0.25 * d2 - 1.0;
    float w = ((25.0 / 16.0) * a * a - (25.0 / 16.0 - 1.0)) * (b * b);
    accum += col * w;
    totalW += w;
}

float3 EdgeAdaptiveSample(int2 sp, float2 f) {
    float3 b  = LoadSrcClamp(sp + int2( 0, -1));
    float3 c  = LoadSrcClamp(sp + int2( 1, -1));
    float3 e  = LoadSrcClamp(sp + int2(-1,  0));
    float3 f0 = LoadSrcClamp(sp + int2( 0,  0));
    float3 g  = LoadSrcClamp(sp + int2( 1,  0));
    float3 h  = LoadSrcClamp(sp + int2( 2,  0));
    float3 i  = LoadSrcClamp(sp + int2(-1,  1));
    float3 j  = LoadSrcClamp(sp + int2( 0,  1));
    float3 k  = LoadSrcClamp(sp + int2( 1,  1));
    float3 l  = LoadSrcClamp(sp + int2( 2,  1));
    float3 n  = LoadSrcClamp(sp + int2( 0,  2));
    float3 o  = LoadSrcClamp(sp + int2( 1,  2));

    float lb = Luma(b),  lc = Luma(c);
    float le = Luma(e),  lf = Luma(f0), lg = Luma(g),  lh = Luma(h);
    float li = Luma(i),  lj = Luma(j),  lk = Luma(k),  ll = Luma(l);
    float ln = Luma(n),  lo = Luma(o);

    float2 gradF = float2(lg - le, lj - lb);
    float2 gradG = float2(lh - lf, lk - lc);
    float2 gradJ = float2(lk - li, ln - lf);
    float2 gradK = float2(ll - lj, lo - lg);

    float2 grad = lerp(lerp(gradF, gradG, f.x), lerp(gradJ, gradK, f.x), f.y);
    float gradMag = length(grad);
    float2 normal = (gradMag > 1e-4) ? (grad / gradMag) : float2(1.0, 0.0);
    float2 tangent = float2(-normal.y, normal.x);

    float aniso = saturate(gradMag * 6.0);
    float2 stretch = float2(1.0 / (1.0 + 0.45 * aniso), 1.0 + 0.45 * aniso);

    float3 accum = 0.0;
    float totalW = 0.0;
    AccumTap(float2( 0.0, -1.0) - f, tangent, stretch, b,  accum, totalW);
    AccumTap(float2( 1.0, -1.0) - f, tangent, stretch, c,  accum, totalW);
    AccumTap(float2(-1.0,  0.0) - f, tangent, stretch, e,  accum, totalW);
    AccumTap(float2( 0.0,  0.0) - f, tangent, stretch, f0, accum, totalW);
    AccumTap(float2( 1.0,  0.0) - f, tangent, stretch, g,  accum, totalW);
    AccumTap(float2( 2.0,  0.0) - f, tangent, stretch, h,  accum, totalW);
    AccumTap(float2(-1.0,  1.0) - f, tangent, stretch, i,  accum, totalW);
    AccumTap(float2( 0.0,  1.0) - f, tangent, stretch, j,  accum, totalW);
    AccumTap(float2( 1.0,  1.0) - f, tangent, stretch, k,  accum, totalW);
    AccumTap(float2( 2.0,  1.0) - f, tangent, stretch, l,  accum, totalW);
    AccumTap(float2( 0.0,  2.0) - f, tangent, stretch, n,  accum, totalW);
    AccumTap(float2( 1.0,  2.0) - f, tangent, stretch, o,  accum, totalW);

    float3 recon = (abs(totalW) > 1e-5) ? (accum / totalW) : lerp(lerp(f0, g, f.x), lerp(j, k, f.x), f.y);
    float3 min4 = min(f0, min(g, min(j, k)));
    float3 max4 = max(f0, max(g, max(j, k)));
    return clamp(recon, min4, max4);
}

// 5-tap optimized Catmull-Rom bicubic filter on prevTsr1440 (Jimenez/Filmic SMAA)
float3 SampleHistoryCatmullRom5(float2 uv, float2 dstDims, float2 histTexSize) {
    float2 histScale = dstDims / max(histTexSize, 1.0);
    float2 clampedUv = clamp(uv, 0.5 / dstDims, 1.0 - 0.5 / dstDims);
    float2 position = clampedUv * dstDims;
    float2 centerPos = floor(position - 0.5) + 0.5;
    float2 f = position - centerPos;
    float2 f2 = f * f;
    float2 f3 = f * f2;

    float2 w0 = f2 - 0.5 * (f3 + f);
    float2 w1 = 1.5 * f3 - 2.5 * f2 + 1.0;
    float2 w3 = 0.5 * (f3 - f2);
    float2 w2 = 1.0 - w0 - w1 - w3;

    float2 w12 = w1 + w2;
    float2 tc12 = clamp((centerPos + w2 / max(w12, 1e-5)) / dstDims, 0.5 / dstDims, 1.0 - 0.5 / dstDims) * histScale;
    float2 tc0 = clamp((centerPos - 1.0) / dstDims, 0.5 / dstDims, 1.0 - 0.5 / dstDims) * histScale;
    float2 tc3 = clamp((centerPos + 2.0) / dstDims, 0.5 / dstDims, 1.0 - 0.5 / dstDims) * histScale;

    float2 uv0 = float2(tc12.x, tc0.y);
    float2 uv1 = float2(tc0.x, tc12.y);
    float2 uv2 = tc12;
    float2 uv3 = float2(tc3.x, tc12.y);
    float2 uv4 = float2(tc12.x, tc3.y);

    float cw0 = w12.x * w0.y;
    float cw1 = w0.x * w12.y;
    float cw2 = w12.x * w12.y;
    float cw3 = w3.x * w12.y;
    float cw4 = w12.x * w3.y;

    float3 sum = gPrevTsr1440.SampleLevel(gLinearClamp, uv0, 0.0).rgb * cw0
               + gPrevTsr1440.SampleLevel(gLinearClamp, uv1, 0.0).rgb * cw1
               + gPrevTsr1440.SampleLevel(gLinearClamp, uv2, 0.0).rgb * cw2
               + gPrevTsr1440.SampleLevel(gLinearClamp, uv3, 0.0).rgb * cw3
               + gPrevTsr1440.SampleLevel(gLinearClamp, uv4, 0.0).rgb * cw4;
    float wSum = cw0 + cw1 + cw2 + cw3 + cw4;
    return max(sum / max(wSum, 1e-5), 0.0);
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
        float mag = saturate(length(flow) / 16.0);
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

[numthreads(16, 16, 1)]
void CSMain(uint3 dtid : SV_DispatchThreadID) {
    uint dx = dtid.x;
    uint dy = dtid.y;
    if (dx >= gDstWidth || dy >= gDstHeight) {
        return;
    }

    float2 dstDims = float2(float(gDstWidth), float(gDstHeight));
    float2 uv = (float2(dx, dy) + 0.5) / dstDims;
    float2 srcPos = uv * float2(float(gSrcWidth), float(gSrcHeight)) - 0.5;
    int2 sp = int2(floor(srcPos));
    float2 f = frac(srcPos);

    float3 spatial;
    if (gUpscaleMode != 0u && (gDstWidth != gSrcWidth || gDstHeight != gSrcHeight)) {
        spatial = EdgeAdaptiveSample(sp, f);
    } else {
        float3 p00 = LoadSrcClamp(sp + int2(0, 0));
        float3 p10 = LoadSrcClamp(sp + int2(1, 0));
        float3 p01 = LoadSrcClamp(sp + int2(0, 1));
        float3 p11 = LoadSrcClamp(sp + int2(1, 1));
        spatial = lerp(lerp(p00, p10, f.x), lerp(p01, p11, f.x), f.y);
    }

    float3 resolved = spatial;
    if (gUpscaleMode == 2u && gHasHistory != 0u && gSceneCut == 0u) {
        float2 flowBwdPx = gFlowBwd.SampleLevel(gLinearClamp, uv, 0.0);
        float2 prevUv = uv + flowBwdPx / float2(float(gFlowWidth), float(gFlowHeight));

        if (prevUv.x >= 0.0 && prevUv.x <= 1.0 && prevUv.y >= 0.0 && prevUv.y <= 1.0) {
            uint histW = gDstWidth, histH = gDstHeight;
            gPrevTsr1440.GetDimensions(histW, histH);
            float3 histRgb = SampleHistoryCatmullRom5(prevUv, dstDims, float2(float(histW), float(histH)));

            // 3x3 YCoCg variance clipping from current 1080p neighborhood
            int2 centerSrc = int2(round(srcPos));
            float3 m1 = 0.0;
            float3 m2 = 0.0;
            [unroll]
            for (int oy = -1; oy <= 1; ++oy) {
                [unroll]
                for (int ox = -1; ox <= 1; ++ox) {
                    float3 cYCoCg = RgbToYCoCg(LoadSrcClamp(centerSrc + int2(ox, oy)));
                    m1 += cYCoCg;
                    m2 += cYCoCg * cYCoCg;
                }
            }
            float3 mu = m1 / 9.0;
            float3 sigma = sqrt(max(m2 / 9.0 - mu * mu, 0.0));
            float3 boxMin = mu - sigma * 1.25;
            float3 boxMax = mu + sigma * 1.25;

            float3 histYCoCg = RgbToYCoCg(histRgb);
            float3 clippedYCoCg = clamp(histYCoCg, boxMin, boxMax);
            float3 clippedHist = max(YCoCgToRgb(clippedYCoCg), 0.0);

            float2 mask = gMotionMask.SampleLevel(gLinearClamp, uv, 0.0);
            float confidence = mask.x;
            float hudMask = mask.y;

            // Keep static HUD crisp without over-accumulating jittered sub-pixels
            float blendW = gTsrStability * confidence * (1.0 - hudMask * 0.85);
            resolved = lerp(spatial, clippedHist, saturate(blendW));
        }
    }

    gCurrTsr1440[dtid.xy] = float4(resolved, 1.0);

    if (gWriteSdr != 0u) {
        float3 outLin = resolved;
        if (gEnableCas != 0u && gCasSharpness > 0.001) {
            int2 center = int2(round(srcPos));
            float3 a = LoadSrcClamp(center + int2(0, -1));
            float3 b = LoadSrcClamp(center + int2(-1, 0));
            float3 c = LoadSrcClamp(center);
            float3 d = LoadSrcClamp(center + int2(1, 0));
            float3 e = LoadSrcClamp(center + int2(0, 1));

            float3 minRgb = min(c, min(min(a, b), min(d, e)));
            float3 maxRgb = max(c, max(max(a, b), max(d, e)));

            float3 invMax = 1.0 / max(maxRgb, 1e-4);
            float3 amp = saturate(min(minRgb, 2.0 - maxRgb) * invMax);
            amp = sqrt(amp);

            float peak = -1.0 / lerp(8.0, 5.0, saturate(gCasSharpness));
            float3 w = amp * peak;
            float3 rcpW = 1.0 / (1.0 + 4.0 * w);

            outLin = saturate((b * w + d * w + a * w + e * w + resolved) * rcpW);
        }

        float3 srgb = ApplyDebugOverlay(LinearToSrgb(outLin), uv);
        float2 ditherSeed = float2(dx, dy) + float2((gFrameIndex & 7u) * 19.0, ((gFrameIndex >> 3) & 7u) * 37.0);
        float dither = (IgnNoise(ditherSeed) - 0.5) / 255.0;
        gScaledSdrOut[dtid.xy] = float4(saturate(srgb + dither), 1.0);
    }
}
