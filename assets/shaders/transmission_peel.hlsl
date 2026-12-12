Texture2D<float> opaque_depth : register(t0);
Texture2DArray<float> previous_depth : register(t1);

cbuffer TransmissionDraw : register(b0) {
    float4x4 model_to_clip;
    float4x4 inverse_model;
    uint medium;
    uint has_previous;
};

struct SurfaceVertex {
    float4 position : SV_POSITION;
    float3 normal : NORMAL0;
};

SurfaceVertex VSMain(float3 position : POSITION0, float3 normal : NORMAL0) {
    SurfaceVertex result;
    result.position = mul(model_to_clip, float4(position, 1.0));
    result.normal = mul(transpose((float3x3)inverse_model), normal);
    return result;
}

uint pack_normal(float3 normal) {
    normal /= max(dot(abs(normal), 1.0.xxx), 1e-7);
    float2 oct = normal.xy;
    if (normal.z < 0.0) oct = (1.0 - abs(oct.yx)) * lerp(-1.0, 1.0, step(0.0, oct));
    const uint2 bits = uint2(round(saturate(oct * 0.5 + 0.5) * 65535.0));
    return bits.x | (bits.y << 16);
}

uint2 PSMain(SurfaceVertex input, bool front_face : SV_IsFrontFace) : SV_TARGET {
    const int2 pixel = int2(input.position.xy);
    const float depth = input.position.z;
    if (depth >= opaque_depth.Load(int3(pixel, 0))) discard;
    if (has_previous != 0 && depth <= previous_depth.Load(int4(pixel, 0, 0)) + 0.0000002) discard;
    return uint2(pack_normal(input.normal), medium | (front_face ? 0u : 0x80000000u));
}
