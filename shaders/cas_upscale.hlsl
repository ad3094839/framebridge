cbuffer CasParams : register(b0) {
    uint gSrcWidth;
    uint gSrcHeight;
    uint gDstWidth;
    uint gDstHeight;
    float gSharpness;
    uint gEnableCas;
    uint gEdgeAdaptive;
    uint gFrameIndex;
};

Texture2D<float4> gInputLinear : register(t0);
RWTexture2D<float4> gOutputSrgb : register(u0);

float3 LinearToSrgb(float3 c) {
    c = saturate(c);
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(max(c, 0.0), 1.0 / 2.4) - 0.055;
    return lerp(lo, hi, step(0.0031308, c));
}

float IgnNoise(float2 p) {
    return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}

float3 LoadClamp(int2 p) {
    int2 c = clamp(p, int2(0, 0), int2(int(gSrcWidth) - 1, int(gSrcHeight) - 1));
    return gInputLinear.Load(int3(c, 0)).rgb;
}

float Luma(float3 c) {
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

void AccumTap(float2 off, float2 dir, float2 stretch, float3 col, inout float3 accum, inout float totalW) {
    // Rotate offset into local edge frame (tangent vs normal)
    float2 rot = float2(dot(off, dir), dot(off, float2(-dir.y, dir.x))) * stretch;
    float d2 = min(dot(rot, rot), 4.0);
    float a = 0.4 * d2 - 1.0;
    float b = 0.25 * d2 - 1.0;
    float w = ((25.0 / 16.0) * a * a - (25.0 / 16.0 - 1.0)) * (b * b);
    accum += col * w;
    totalW += w;
}

float3 EdgeAdaptiveSample(int2 sp, float2 f) {
    // 12-tap neighborhood around [f0(0,0), g(1,0), j(0,1), k(1,1)]
    float3 b  = LoadClamp(sp + int2( 0, -1));
    float3 c  = LoadClamp(sp + int2( 1, -1));
    float3 e  = LoadClamp(sp + int2(-1,  0));
    float3 f0 = LoadClamp(sp + int2( 0,  0));
    float3 g  = LoadClamp(sp + int2( 1,  0));
    float3 h  = LoadClamp(sp + int2( 2,  0));
    float3 i  = LoadClamp(sp + int2(-1,  1));
    float3 j  = LoadClamp(sp + int2( 0,  1));
    float3 k  = LoadClamp(sp + int2( 1,  1));
    float3 l  = LoadClamp(sp + int2( 2,  1));
    float3 n  = LoadClamp(sp + int2( 0,  2));
    float3 o  = LoadClamp(sp + int2( 1,  2));

    float lb = Luma(b),  lc = Luma(c);
    float le = Luma(e),  lf = Luma(f0), lg = Luma(g),  lh = Luma(h);
    float li = Luma(i),  lj = Luma(j),  lk = Luma(k),  ll = Luma(l);
    float ln = Luma(n),  lo = Luma(o);

    // Estimate local edge direction and anisotropy around the 4 central texels
    float2 gradF = float2(lg - le, lj - lb);
    float2 gradG = float2(lh - lf, lk - lc);
    float2 gradJ = float2(lk - li, ln - lf);
    float2 gradK = float2(ll - lj, lo - lg);

    float2 grad = lerp(lerp(gradF, gradG, f.x), lerp(gradJ, gradK, f.x), f.y);
    float gradMag = length(grad);
    float2 normal = (gradMag > 1e-4) ? (grad / gradMag) : float2(1.0, 0.0);
    float2 tangent = float2(-normal.y, normal.x);

    float aniso = saturate(gradMag * 6.0);
    // Stretch kernel along edge tangent and tighten across normal to reconstruct crisp diagonals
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
    uint dx = dtid.x;
    uint dy = dtid.y;
    if (dx >= gDstWidth || dy >= gDstHeight) {
        return;
    }

    float2 srcPos = (float2(dx, dy) + 0.5) * float2(float(gSrcWidth) / float(gDstWidth), float(gSrcHeight) / float(gDstHeight)) - 0.5;
    int2 sp = int2(floor(srcPos));
    float2 f = frac(srcPos);

    float3 base;
    if (gEdgeAdaptive != 0 && (gDstWidth != gSrcWidth || gDstHeight != gSrcHeight)) {
        base = EdgeAdaptiveSample(sp, f);
    } else {
        float3 p00 = LoadClamp(sp + int2(0, 0));
        float3 p10 = LoadClamp(sp + int2(1, 0));
        float3 p01 = LoadClamp(sp + int2(0, 1));
        float3 p11 = LoadClamp(sp + int2(1, 1));
        base = lerp(lerp(p00, p10, f.x), lerp(p01, p11, f.x), f.y);
    }

    float3 outLin = base;
    if (gEnableCas != 0 && gSharpness > 0.001) {
        int2 center = int2(round(srcPos));
        float3 a = LoadClamp(center + int2(0, -1));
        float3 b = LoadClamp(center + int2(-1, 0));
        float3 c = LoadClamp(center);
        float3 d = LoadClamp(center + int2(1, 0));
        float3 e = LoadClamp(center + int2(0, 1));

        float3 minRgb = min(c, min(min(a, b), min(d, e)));
        float3 maxRgb = max(c, max(max(a, b), max(d, e)));

        float3 invMax = 1.0 / max(maxRgb, 1e-4);
        float3 amp = saturate(min(minRgb, 2.0 - maxRgb) * invMax);
        amp = sqrt(amp);

        float peak = -1.0 / lerp(8.0, 5.0, saturate(gSharpness));
        float3 w = amp * peak;
        float3 rcpW = 1.0 / (1.0 + 4.0 * w);

        outLin = saturate((b * w + d * w + a * w + e * w + base) * rcpW);
    }

    // Final 1-bit temporal IGN dither before 8-bit swapchain quantization
    float3 srgb = LinearToSrgb(outLin);
    float2 ditherSeed = float2(dx, dy) + float2((gFrameIndex & 7u) * 19.0, ((gFrameIndex >> 3) & 7u) * 37.0);
    float dither = (IgnNoise(ditherSeed) - 0.5) / 255.0;
    gOutputSrgb[uint2(dx, dy)] = float4(saturate(srgb + dither), 1.0);
}
