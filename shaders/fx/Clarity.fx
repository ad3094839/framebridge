#include "ReShade.fxh"

uniform float ClarityStrength <
    ui_label = "Clarity Strength";
    ui_min = 0.0;
    ui_max = 1.0;
    ui_step = 0.01;
> = 0.35;

uniform float ClarityRadius <
    ui_label = "Sample Radius (px)";
    ui_min = 1.0;
    ui_max = 6.0;
    ui_step = 0.25;
> = 2.5;

uniform float ClarityDarkClamp <
    ui_label = "Highlight/Dark Clamp";
    ui_min = 0.05;
    ui_max = 0.50;
    ui_step = 0.01;
> = 0.20;

float4 ClarityPS(float4 vpos : SV_Position, float2 texcoord : TEXCOORD0) : SV_Target {
    float3 center = tex2D(ReShade::BackBuffer, texcoord).rgb;
    float2 px = BUFFER_PIXEL_SIZE * ClarityRadius;

    float3 blur = 0.0;
    blur += tex2D(ReShade::BackBuffer, texcoord + float2(px.x, 0.0)).rgb;
    blur += tex2D(ReShade::BackBuffer, texcoord - float2(px.x, 0.0)).rgb;
    blur += tex2D(ReShade::BackBuffer, texcoord + float2(0.0, px.y)).rgb;
    blur += tex2D(ReShade::BackBuffer, texcoord - float2(0.0, px.y)).rgb;
    blur += tex2D(ReShade::BackBuffer, texcoord + float2(px.x, px.y)).rgb;
    blur += tex2D(ReShade::BackBuffer, texcoord + float2(-px.x, px.y)).rgb;
    blur += tex2D(ReShade::BackBuffer, texcoord + float2(px.x, -px.y)).rgb;
    blur += tex2D(ReShade::BackBuffer, texcoord - float2(px.x, px.y)).rgb;
    blur *= 0.125;

    float3 detail = clamp(center - blur, -ClarityDarkClamp, ClarityDarkClamp);
    float lumaWeight = 1.0 - abs(dot(center, float3(0.2126, 0.7152, 0.0722)) * 2.0 - 1.0);
    return float4(saturate(center + detail * ClarityStrength * (0.4 + 0.6 * lumaWeight)), 1.0);
}

technique Clarity {
    pass {
        PixelShader = ClarityPS;
    }
}
