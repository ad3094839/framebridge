#include "ReShade.fxh"

uniform float EdgeThreshold <
    ui_label = "Edge Threshold";
    ui_min = 0.04;
    ui_max = 0.30;
    ui_step = 0.01;
> = 0.10;

uniform float SubpixelBlend <
    ui_label = "Subpixel AA Blend";
    ui_min = 0.0;
    ui_max = 1.0;
    ui_step = 0.05;
> = 0.65;

float FxaaLuma(float3 c) {
    return dot(c, float3(0.299, 0.587, 0.114));
}

float4 FxaaFastPS(float4 vpos : SV_Position, float2 texcoord : TEXCOORD0) : SV_Target {
    float2 px = BUFFER_PIXEL_SIZE;
    float3 cM  = tex2D(ReShade::BackBuffer, texcoord).rgb;
    float3 cNW = tex2D(ReShade::BackBuffer, texcoord + float2(-px.x, -px.y)).rgb;
    float3 cNE = tex2D(ReShade::BackBuffer, texcoord + float2( px.x, -px.y)).rgb;
    float3 cSW = tex2D(ReShade::BackBuffer, texcoord + float2(-px.x,  px.y)).rgb;
    float3 cSE = tex2D(ReShade::BackBuffer, texcoord + float2( px.x,  px.y)).rgb;

    float lM  = FxaaLuma(cM);
    float lNW = FxaaLuma(cNW);
    float lNE = FxaaLuma(cNE);
    float lSW = FxaaLuma(cSW);
    float lSE = FxaaLuma(cSE);

    float lMin = min(lM, min(min(lNW, lNE), min(lSW, lSE)));
    float lMax = max(lM, max(max(lNW, lNE), max(lSW, lSE)));
    float range = lMax - lMin;

    if (range < max(EdgeThreshold * 0.5, lMax * EdgeThreshold)) {
        return float4(cM, 1.0);
    }

    float2 dir;
    dir.x = -((lNW + lNE) - (lSW + lSE));
    dir.y =  ((lNW + lSW) - (lNE + lSE));

    float dirReduce = max((lNW + lNE + lSW + lSE) * 0.03125, 1.0 / 128.0);
    float rcpDirMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + dirReduce);
    dir = clamp(dir * rcpDirMin, -4.0, 4.0) * px;

    float3 rgbA = 0.5 * (
        tex2D(ReShade::BackBuffer, texcoord + dir * (1.0 / 3.0 - 0.5)).rgb +
        tex2D(ReShade::BackBuffer, texcoord + dir * (2.0 / 3.0 - 0.5)).rgb);
    float3 rgbB = rgbA * 0.5 + 0.25 * (
        tex2D(ReShade::BackBuffer, texcoord + dir * -0.5).rgb +
        tex2D(ReShade::BackBuffer, texcoord + dir *  0.5).rgb);

    float lB = FxaaLuma(rgbB);
    float3 outCol = (lB < lMin || lB > lMax) ? rgbA : rgbB;
    return float4(lerp(cM, outCol, SubpixelBlend), 1.0);
}

technique FXAA_Fast {
    pass {
        PixelShader = FxaaFastPS;
    }
}
