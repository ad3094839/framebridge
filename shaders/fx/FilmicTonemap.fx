#include "ReShade.fxh"

uniform float Exposure <
    ui_label = "Exposure";
    ui_min = -1.0;
    ui_max = 1.0;
    ui_step = 0.02;
> = 0.05;

uniform float FilmicStrength <
    ui_label = "Filmic Curve Strength";
    ui_min = 0.0;
    ui_max = 1.0;
    ui_step = 0.02;
> = 0.55;

uniform float ShadowLift <
    ui_label = "Shadow Lift";
    ui_min = -0.15;
    ui_max = 0.15;
    ui_step = 0.01;
> = 0.0;

uniform float HighlightRoll <
    ui_label = "Highlight Rolloff";
    ui_min = 0.0;
    ui_max = 1.0;
    ui_step = 0.02;
> = 0.25;

float3 ACESFilmic(float3 x) {
    float a = 2.51;
    float b = 0.03;
    float c = 2.43;
    float d = 0.59;
    float e = 0.14;
    return saturate((x * (a * x + b)) / (x * (c * x + d) + e));
}

float4 FilmicTonemapPS(float4 vpos : SV_Position, float2 texcoord : TEXCOORD0) : SV_Target {
    float3 col = tex2D(ReShade::BackBuffer, texcoord).rgb;
    float3 lin = pow(saturate(col), 2.2) * exp2(Exposure);
    lin = max(lin + ShadowLift * (1.0 - lin), 0.0);

    float3 filmic = ACESFilmic(lin * (1.0 + HighlightRoll * 0.5));
    float3 srgbFilmic = pow(saturate(filmic), 1.0 / 2.2);
    float3 srgbPlain = pow(saturate(lin), 1.0 / 2.2);
    return float4(saturate(lerp(srgbPlain, srgbFilmic, FilmicStrength)), 1.0);
}

technique FilmicTonemap {
    pass {
        PixelShader = FilmicTonemapPS;
    }
}
