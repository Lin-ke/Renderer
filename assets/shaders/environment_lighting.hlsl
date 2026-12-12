#include "cubemap_direction.hlsli"

TextureCube<float4> environment_map : register(t0);
SamplerState environment_sampler : register(s0);
RWTexture2DArray<float4> filtered_cube : register(u0);
RWTexture2D<float2> integrated_brdf : register(u1);

cbuffer FilterConstants : register(b0) {
    uint resolution;
    float roughness;
};

static const uint sample_count = 256;
static const float pi = 3.14159265359;

float2 hammersley(uint sample_index) {
    return float2((sample_index + 0.5) / sample_count, reversebits(sample_index) * 2.3283064365387e-10);
}

float3 sample_ggx(float2 xi, float perceptual_roughness) {
    const float alpha = perceptual_roughness * perceptual_roughness;
    const float cosine = sqrt((1.0 - xi.y) / (1.0 + (alpha * alpha - 1.0) * xi.y));
    const float sine = sqrt(saturate(1.0 - cosine * cosine));
    const float phi = 2.0 * pi * xi.x;
    return float3(cos(phi) * sine, sin(phi) * sine, cosine);
}

[numthreads(8, 8, 1)]
void FilterCubeCS(uint3 pixel : SV_DispatchThreadID) {
    if (any(pixel.xy >= resolution)) return;
    const float3 normal = get_cubemap_direction(pixel.z, (pixel.xy + 0.5) / resolution);
    if (roughness == 0.0) {
        filtered_cube[pixel] = environment_map.SampleLevel(environment_sampler, normal, 0);
        return;
    }
    const float3 up = abs(normal.y) < 0.99 ? float3(0, 1, 0) : float3(1, 0, 0);
    const float3 tangent = normalize(cross(up, normal));
    const float3 bitangent = cross(normal, tangent);
    float3 radiance = 0.0;
    float total_weight = 0.0;
    [loop] for (uint i = 0; i < sample_count; ++i) {
        const float2 xi = hammersley(i);
        float3 direction;
        float weight = 1.0;
        if (roughness < 0.0) {
            const float phi = xi.x * 2.0 * pi;
            const float radius = sqrt(xi.y);
            direction = float3(radius * cos(phi), radius * sin(phi), sqrt(1.0 - xi.y));
        } else {
            const float3 halfway = sample_ggx(xi, roughness);
            direction = reflect(float3(0, 0, -1), halfway);
            weight = max(direction.z, 0.0);
        }
        if (weight > 0.0) {
            const float3 world = direction.x * tangent + direction.y * bitangent + direction.z * normal;
            radiance += environment_map.SampleLevel(environment_sampler, world, 0).rgb * weight;
            total_weight += weight;
        }
    }
    // Cosine importance sampling integrates irradiance divided by pi.
    filtered_cube[pixel] = float4(radiance / max(total_weight, 1e-4), 1.0);
}

float smith_g1(float cosine, float alpha_squared) {
    return 2.0 * cosine / (cosine + sqrt(alpha_squared + (1.0 - alpha_squared) * cosine * cosine));
}

[numthreads(8, 8, 1)]
void IntegrateBrdfCS(uint2 pixel : SV_DispatchThreadID) {
    if (any(pixel >= resolution)) return;
    const float2 parameters = (pixel + 0.5) / resolution;
    const float no_v = parameters.x;
    const float perceptual_roughness = parameters.y;
    const float alpha = perceptual_roughness * perceptual_roughness;
    const float3 view = float3(sqrt(1.0 - no_v * no_v), 0, no_v);
    float2 response = 0.0;
    [loop] for (uint i = 0; i < sample_count; ++i) {
        const float3 halfway = sample_ggx(hammersley(i), perceptual_roughness);
        const float vo_h = saturate(dot(view, halfway));
        const float no_l = reflect(-view, halfway).z;
        if (no_l > 0.0) {
            const float geometry = smith_g1(no_v, alpha * alpha) * smith_g1(no_l, alpha * alpha);
            const float weight = geometry * vo_h / max(halfway.z * no_v, 1e-5);
            const float fresnel = pow(1.0 - vo_h, 5.0);
            response += weight * float2(1.0 - fresnel, fresnel);
        }
    }
    integrated_brdf[pixel] = response / sample_count;
}
