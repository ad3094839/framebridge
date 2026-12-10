#include "ReShade.fxh"

uniform float SharpStrength <
    ui_label = "Sharpen Strength";
    ui_min = 0.0;
    ui_max = 2.0;
    ui_step = 0.05;
> = 0.65;

uniform float SharpClamp <
    ui_label = "Sharpen Clamp";
    ui_min = 0.01;
    ui_max = 0.25;
    ui_step = 0.01;
> = 0.06;

uniform float OffsetBias <
    ui_label = "Sample Offset";
    ui_min = 0.5;
    ui_max = 2.0;
    ui_step = 0.1;
> = 1.0;

float4 LumaSharpenPS(float4 vpos : SV_Position, float2 texcoord : TEXCOORD0) : SV_Target {
    float3 ori = tex2D(ReShade::BackBuffer, texcoord).rgb;
    float2 px = BUFFER_PIXEL_SIZE * OffsetBias;

    float3 blur = 0.0;
    blur += tex2D(ReShade::BackBuffer, texcoord + float2(-px.x, -px.y)).rgb;
    blur += tex2D(ReShade::BackBuffer, texcoord + float2( px.x, -px.y)).rgb;
    blur += tex2D(ReShade::BackBuffer, texcoord + float2(-px.x,  px.y)).rgb;
    blur += tex2D(ReShade::BackBuffer, texcoord + float2( px.x,  px.y)).rgb;
    blur *= 0.25;

    float3 diff = ori - blur;
    float lumaDiff = dot(diff, float3(0.2126, 0.7152, 0.0722));
    lumaDiff = clamp(lumaDiff * SharpStrength, -SharpClamp, SharpClamp);
    return float4(saturate(ori + lumaDiff), 1.0);
}

technique LumaSharpen {
    pass {
        PixelShader = LumaSharpenPS;
    }
}
