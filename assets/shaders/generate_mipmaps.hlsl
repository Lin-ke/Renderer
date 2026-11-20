Texture2DArray<float4> input_tex : register(t0);
RWTexture2DArray<float4> output_tex : register(u0);
SamplerState linear_sampler : register(s0);
cbuffer MipParams : register(b0) { uint encode_srgb; };
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint width, height, layers;
    output_tex.GetDimensions(width, height, layers);
    if (id.x >= width || id.y >= height || id.z >= layers) return;
    float2 uv = (float2(id.xy) + 0.5) / float2(width, height);
    float4 color = input_tex.SampleLevel(linear_sampler, float3(uv, id.z), 0);
    if (encode_srgb) color.rgb = lerp(12.92 * color.rgb, 1.055 * pow(max(color.rgb, 0.0), 1.0/2.4) - 0.055, step(0.0031308, color.rgb));
    output_tex[id] = color;
}
