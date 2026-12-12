cbuffer ShadowDraw : register(b0) {
    float4x4 model_to_light_clip;
    float alpha_clip;
};

Texture2D<float4> base_color : register(t0);
SamplerState material_sampler : register(s0);

struct ShadowVertex {
    float4 position : SV_POSITION;
    float2 uv : TEXCOORD0;
};

float4 VSMain(float3 position : POSITION0) : SV_POSITION {
    return mul(model_to_light_clip, float4(position, 1.0));
}

ShadowVertex MaskedVS(float3 position : POSITION0, float2 uv : TEXCOORD0) {
    ShadowVertex output;
    output.position = mul(model_to_light_clip, float4(position, 1.0));
    output.uv = uv;
    return output;
}

void MaskedPS(ShadowVertex input) {
    clip(base_color.Sample(material_sampler, input.uv).a - alpha_clip);
}
