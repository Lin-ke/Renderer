// Panorama to Cubemap Conversion - Compute Shader
// Converts an equirectangular (panorama) 2D texture to a cube texture
#include "cubemap_direction.hlsli"

// Output cubemap (as RWTexture2DArray for cube faces)
RWTexture2DArray<float4> output_cubemap : register(u0);

// Input panorama texture
Texture2D<float4> panorama_texture : register(t0);
SamplerState panorama_sampler : register(s0);

// Push constants
struct PushConstants {
    uint face_index;
    uint resolution;
    uint layout;
    float sun_radiance_limit;
    float3 sun_direction;
    float sun_cone_cosine;
};
cbuffer PushConstantsCB : register(b0) {
    PushConstants pc;
};

// Convert direction vector to equirectangular UV
float2 direction_to_equirect_uv(float3 dir) {
    const float pi = 3.14159265359;
    if (pc.layout == 1) {
        // Falcor latitude-longitude mapping after the FBX Z axis is flipped.
        return float2(atan2(dir.x, dir.z) / (2.0 * pi) + 0.5, acos(clamp(dir.y, -1.0, 1.0)) / pi);
    }
    // atan2 returns angle in [-pi, pi]
    float phi = atan2(dir.z, dir.x);  // azimuth
    float theta = asin(clamp(dir.y, -1.0, 1.0));  // elevation
    
    // Convert to [0,1] UV space
    float u = phi / (2.0 * pi) + 0.5;
    float v = theta / pi + 0.5;
    
    return float2(u, v);
}

[numthreads(8, 8, 1)]
void CSMain(uint3 dispatch_id : SV_DispatchThreadID) {
    uint2 xy = dispatch_id.xy;
    uint face = pc.face_index;
    
    // Skip if out of bounds
    if (xy.x >= pc.resolution || xy.y >= pc.resolution) {
        return;
    }
    
    // Calculate UV for this pixel
    float2 uv = (float2(xy) + 0.5) / float2(pc.resolution, pc.resolution);
    
    // Get direction for this cubemap texel
    float3 dir = get_cubemap_direction(face, uv);
    
    // Convert direction to equirectangular UV
    float2 panorama_uv = direction_to_equirect_uv(dir);
    
    // Sample the panorama texture
    float4 color = panorama_texture.SampleLevel(panorama_sampler, panorama_uv, 0);
    float limit = 65504.0;
    if (pc.sun_radiance_limit > 0.0 && dot(dir, pc.sun_direction) > pc.sun_cone_cosine) {
        limit = min(limit, pc.sun_radiance_limit);
    }
    color.rgb *= min(1.0, limit / max(1.0, max(color.r, max(color.g, color.b))));
    
    // Write to output cubemap
    output_cubemap[int3(xy, face)] = color;
}
