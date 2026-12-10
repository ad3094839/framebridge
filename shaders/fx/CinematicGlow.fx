#include "ReShade.fxh"

uniform float BloomIntensity <
    ui_label = "Glow Intensity";
    ui_min = 0.0;
    ui_max = 0.8;
    ui_step = 0.02;
> = 0.18;

uniform float BloomThreshold <
    ui_label = "Glow Threshold";
    ui_min = 0.4;
    ui_max = 0.95;
    ui_step = 0.02;
> = 0.72;

uniform float VignetteAmount <
    ui_label = "Vignette";
    ui_min = 0.0;
    ui_max = 0.6;
    ui_step = 0.02;
> = 0.12;

float3 SampleBright(float2 uv) {
    float3 c = tex2D(ReShade::BackBuffer, uv).rgb;
    float l = dot(c, float3(0.2126, 0.7152, 0.0722));
    float w = smoothstep(BloomThreshold, 1.0, l);
    return c * w;
}

float4 CinematicGlowPS(float4 vpos : SV_Position, float2 texcoord : TEXCOORD0) : SV_Target {
    float3 base = tex2D(ReShade::BackBuffer, texcoord).rgb;
    float2 r1 = BUFFER_PIXEL_SIZE * 4.0;
    float2 r2 = BUFFER_PIXEL_SIZE * 9.0;

    float3 glow = 0.0;
    glow += SampleBright(texcoord + float2( r1.x,  r1.y));
    glow += SampleBright(texcoord + float2(-r1.x,  r1.y));
    glow += SampleBright(texcoord + float2( r1.x, -r1.y));
    glow += SampleBright(texcoord + float2(-r1.x, -r1.y));
    glow += SampleBright(texcoord + float2( r2.x,  0.0));
    glow += SampleBright(texcoord + float2(-r2.x,  0.0));
    glow += SampleBright(texcoord + float2( 0.0,  r2.y));
    glow += SampleBright(texcoord + float2( 0.0, -r2.y));
    glow *= 0.125;

    float2 d = texcoord - 0.5;
    float vig = 1.0 - dot(d, d) * VignetteAmount * 2.2;
    return float4(saturate((base + glow * BloomIntensity) * vig), 1.0);
}

technique CinematicGlow {
    pass {
        PixelShader = CinematicGlowPS;
    }
}
