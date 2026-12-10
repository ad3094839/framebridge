cbuffer DmlTensorParams : register(b0) {
    uint gTensorWidth;    // Padded tensor width (e.g. 960)
    uint gTensorHeight;   // Padded tensor height (e.g. 576)
    uint gActiveWidth;    // Unpadded active image width (e.g. 960)
    uint gActiveHeight;   // Unpadded active image height (e.g. 540)
    uint gDstWidth;       // Final SDR output width (e.g. 2560)
    uint gDstHeight;      // Final SDR output height (e.g. 1440)
    float gAlpha;
    uint gPassMode;       // 0 = Pack tensor(s), 1 = Unpack -> scaledSdrOut
    uint gTensorFormat;   // 0 = Dual 3ch FP32 (img0, img1), 1 = Packed 7ch FP16
    uint gEnableHudMask;
    uint gEnableCas;
    float gCasSharpness;
    uint gFrameIndex;
    uint gPad0;
    uint gPad1;
    uint gPad2;
};

Texture2D<float4> gTsrFrameA : register(t0);
Texture2D<float4> gTsrFrameB : register(t1);
Texture2D<float2> gMotionMask : register(t2);
ByteAddressBuffer gDmlOutBuf : register(t3);

RWByteAddressBuffer gDmlInBufA : register(u0);
RWByteAddressBuffer gDmlInBufB : register(u1);
RWTexture2D<float4> gScaledSdrOut : register(u2);
SamplerState gLinearClamp : register(s0);

float3 SrgbToLinear(float3 c) {
    c = saturate(c);
    float3 lo = c / 12.92;
    float3 hi = pow(max((c + 0.055) / 1.055, 0.0), 2.4);
    return lerp(lo, hi, step(0.04045, c));
}

float3 LinearToSrgb(float3 c) {
    c = saturate(c);
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(max(c, 0.0), 1.0 / 2.4) - 0.055;
    return lerp(lo, hi, step(0.0031308, c));
}

float IgnNoise(float2 p) {
    return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}

float Luma(float3 c) {
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

uint PackF16Pair(float a, float b) {
    return (f32tof16(a) & 0xFFFFu) | ((f32tof16(b) & 0xFFFFu) << 16u);
}

void WritePlanePairF16(uint plane, uint x0, uint y, float v0, float v1) {
    uint byteOff = ((plane * gTensorHeight + y) * gTensorWidth + x0) * 2u;
    gDmlInBufA.Store(byteOff, PackF16Pair(v0, v1));
}

void WritePlaneF32(RWByteAddressBuffer dstBuf, uint plane, uint x, uint y, float v) {
    uint byteOff = ((plane * gTensorHeight + y) * gTensorWidth + x) * 4u;
    dstBuf.Store(byteOff, asuint(v));
}

float LoadDmlPlane(uint plane, uint x, uint y) {
    uint idx = (plane * gTensorHeight + y) * gTensorWidth + x;
    if (gTensorFormat == 0u) {
        return asfloat(gDmlOutBuf.Load(idx * 4u));
    }
    uint alignedOff = (idx & ~1u) * 2u;
    uint packed = gDmlOutBuf.Load(alignedOff);
    uint halfBits = ((idx & 1u) == 0u) ? (packed & 0xFFFFu) : (packed >> 16u);
    return f16tof32(halfBits);
}

float3 LoadDmlLinearClamp(int2 p) {
    int2 c = clamp(p, int2(0, 0), int2(int(gActiveWidth) - 1, int(gActiveHeight) - 1));
    float3 srgb = float3(
        LoadDmlPlane(0u, uint(c.x), uint(c.y)),
        LoadDmlPlane(1u, uint(c.x), uint(c.y)),
        LoadDmlPlane(2u, uint(c.x), uint(c.y))
    );
    return SrgbToLinear(srgb);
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

// 12-tap directional edge-adaptive upscaler operating on RIFE output tensor
float3 EdgeAdaptiveDmlSample(float2 uv) {
    float2 srcPos = clamp(uv, 0.0, 1.0) * float2(float(gActiveWidth), float(gActiveHeight)) - 0.5;
    int2 sp = int2(floor(srcPos));
    float2 f = frac(srcPos);

    float3 b  = LoadDmlLinearClamp(sp + int2( 0, -1));
    float3 c  = LoadDmlLinearClamp(sp + int2( 1, -1));
    float3 e  = LoadDmlLinearClamp(sp + int2(-1,  0));
    float3 f0 = LoadDmlLinearClamp(sp + int2( 0,  0));
    float3 g  = LoadDmlLinearClamp(sp + int2( 1,  0));
    float3 h  = LoadDmlLinearClamp(sp + int2( 2,  0));
    float3 i  = LoadDmlLinearClamp(sp + int2(-1,  1));
    float3 j  = LoadDmlLinearClamp(sp + int2( 0,  1));
    float3 k  = LoadDmlLinearClamp(sp + int2( 1,  1));
    float3 l  = LoadDmlLinearClamp(sp + int2( 2,  1));
    float3 n  = LoadDmlLinearClamp(sp + int2( 0,  2));
    float3 o  = LoadDmlLinearClamp(sp + int2( 1,  2));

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

[numthreads(16, 16, 1)]
void CSMain(uint3 dtid : SV_DispatchThreadID) {
    if (gPassMode == 0u) {
        uint tw = 2560u, th = 1440u;
        gTsrFrameB.GetDimensions(tw, th);
        float2 histScale = float2(float(gDstWidth), float(gDstHeight)) / max(float2(float(tw), float(th)), 1.0);

        if (gTensorFormat == 0u) {
            uint x = dtid.x;
            uint y = dtid.y;
            if (x >= gTensorWidth || y >= gTensorHeight) return;

            float2 uv = saturate((float2(float(min(x, gActiveWidth - 1u)), float(min(y, gActiveHeight - 1u))) + 0.5) /
                                 float2(float(gActiveWidth), float(gActiveHeight))) * histScale;
            float3 a = LinearToSrgb(gTsrFrameA.SampleLevel(gLinearClamp, uv, 0.0).rgb);
            float3 b = LinearToSrgb(gTsrFrameB.SampleLevel(gLinearClamp, uv, 0.0).rgb);

            WritePlaneF32(gDmlInBufA, 0u, x, y, a.r);
            WritePlaneF32(gDmlInBufA, 1u, x, y, a.g);
            WritePlaneF32(gDmlInBufA, 2u, x, y, a.b);

            WritePlaneF32(gDmlInBufB, 0u, x, y, b.r);
            WritePlaneF32(gDmlInBufB, 1u, x, y, b.g);
            WritePlaneF32(gDmlInBufB, 2u, x, y, b.b);
        } else {
            uint x0 = dtid.x * 2u;
            uint y = dtid.y;
            if (x0 + 1u >= gTensorWidth || y >= gTensorHeight) return;

            float2 uv0 = saturate((float2(float(min(x0, gActiveWidth - 1u)), float(min(y, gActiveHeight - 1u))) + 0.5) /
                                  float2(float(gActiveWidth), float(gActiveHeight))) * histScale;
            float2 uv1 = saturate((float2(float(min(x0 + 1u, gActiveWidth - 1u)), float(min(y, gActiveHeight - 1u))) + 0.5) /
                                  float2(float(gActiveWidth), float(gActiveHeight))) * histScale;

            float3 a0 = LinearToSrgb(gTsrFrameA.SampleLevel(gLinearClamp, uv0, 0.0).rgb);
            float3 a1 = LinearToSrgb(gTsrFrameA.SampleLevel(gLinearClamp, uv1, 0.0).rgb);
            float3 b0 = LinearToSrgb(gTsrFrameB.SampleLevel(gLinearClamp, uv0, 0.0).rgb);
            float3 b1 = LinearToSrgb(gTsrFrameB.SampleLevel(gLinearClamp, uv1, 0.0).rgb);

            WritePlanePairF16(0u, x0, y, a0.r, a1.r);
            WritePlanePairF16(1u, x0, y, a0.g, a1.g);
            WritePlanePairF16(2u, x0, y, a0.b, a1.b);
            WritePlanePairF16(3u, x0, y, b0.r, b1.r);
            WritePlanePairF16(4u, x0, y, b0.g, b1.g);
            WritePlanePairF16(5u, x0, y, b0.b, b1.b);
            WritePlanePairF16(6u, x0, y, gAlpha, gAlpha);
        }
    } else {
        uint dx = dtid.x;
        uint dy = dtid.y;
        if (dx >= gDstWidth || dy >= gDstHeight) {
            return;
        }

        uint tw = 2560u, th = 1440u;
        gTsrFrameB.GetDimensions(tw, th);
        float2 histScale = float2(float(gDstWidth), float(gDstHeight)) / max(float2(float(tw), float(th)), 1.0);
        float2 texel = 1.0 / float2(float(gDstWidth), float(gDstHeight));
        float2 uv = (float2(dx, dy) + 0.5) * texel;
        float2 mask = gMotionMask.SampleLevel(gLinearClamp, uv, 0.0);

        // 1. Sharp 12-tap edge-adaptive reconstruction of RIFE output (in linear space)
        float3 dmlLin = EdgeAdaptiveDmlSample(uv);

        // 2. Confidence-gated High-Frequency Detail Injection from 1440p keyframe
        float2 uvH = uv * histScale;
        float3 keyB = gTsrFrameB.SampleLevel(gLinearClamp, uvH, 0.0).rgb;
        float matchGate = saturate(1.0 - abs(Luma(dmlLin) - Luma(keyB)) * 12.0) * saturate((mask.x - 0.55) * 2.2);
        if (matchGate > 0.01) {
            float2 hStep = texel * histScale;
            float3 blurB = 0.25 * (
                gTsrFrameB.SampleLevel(gLinearClamp, uvH + float2( hStep.x, 0.0), 0.0).rgb +
                gTsrFrameB.SampleLevel(gLinearClamp, uvH + float2(-hStep.x, 0.0), 0.0).rgb +
                gTsrFrameB.SampleLevel(gLinearClamp, uvH + float2(0.0,  hStep.y), 0.0).rgb +
                gTsrFrameB.SampleLevel(gLinearClamp, uvH + float2(0.0, -hStep.y), 0.0).rgb
            );
            float3 hfDetail = clamp(keyB - blurB, -0.08, 0.08);
            dmlLin = saturate(dmlLin + hfDetail * (0.45 * matchGate));
        }

        // 3. Contrast Adaptive Sharpening on reconstructed linear 1440p frame
        if (gEnableCas != 0u && gCasSharpness > 0.001) {
            float2 dmlStep = 1.0 / float2(float(gActiveWidth), float(gActiveHeight));
            float3 a = EdgeAdaptiveDmlSample(uv + float2(0.0, -dmlStep.y));
            float3 b = EdgeAdaptiveDmlSample(uv + float2(-dmlStep.x, 0.0));
            float3 d = EdgeAdaptiveDmlSample(uv + float2( dmlStep.x, 0.0));
            float3 e = EdgeAdaptiveDmlSample(uv + float2(0.0,  dmlStep.y));
            float3 minRgb = min(dmlLin, min(min(a, b), min(d, e)));
            float3 maxRgb = max(dmlLin, max(max(a, b), max(d, e)));
            float3 amp = sqrt(saturate(min(minRgb, 2.0 - maxRgb) / max(maxRgb, 1e-4)));
            float peak = -1.0 / lerp(8.0, 5.0, saturate(gCasSharpness));
            float3 w = amp * peak;
            dmlLin = saturate((b * w + d * w + a * w + e * w + dmlLin) / (1.0 + 4.0 * w));
        }

        float3 srgb = LinearToSrgb(dmlLin);

        // 4. Crisp unwarped Static-HUD preservation
        if (gEnableHudMask != 0u && mask.y > 0.02) {
            srgb = lerp(srgb, LinearToSrgb(keyB), mask.y);
        }

        // 5. Final 1-bit temporal IGN dither
        float2 ditherSeed = float2(dx, dy) + float2((gFrameIndex & 7u) * 19.0, ((gFrameIndex >> 3) & 7u) * 37.0);
        float dither = (IgnNoise(ditherSeed) - 0.5) / 255.0;
        gScaledSdrOut[dtid.xy] = float4(saturate(srgb + dither), 1.0);
    }
}
