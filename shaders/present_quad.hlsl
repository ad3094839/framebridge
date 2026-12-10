cbuffer PresentParams : register(b0) {
    float2 gUvScale;
    float2 gUvOffset;
};

Texture2D<float4> gScaledTex : register(t0);
SamplerState gPointSampler : register(s0);

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint vid : SV_VertexID) {
    VSOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.uv = uv;
    o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
    return o;
}

float4 PSMain(VSOut input) : SV_Target {
    return gScaledTex.SampleLevel(gPointSampler, input.uv * gUvScale + gUvOffset, 0.0);
}
