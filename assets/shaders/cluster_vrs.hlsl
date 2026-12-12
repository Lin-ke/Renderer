#include "cluster_shading.hlsli"

static const uint FULL_RATE = 0xe4u; // 1x1: [0, 1, 2, 3]
static const uint RATE_2X1  = 0xa0u; // 2x1 horizontal merge: [0, 0, 2, 2]
static const uint RATE_1X2  = 0x44u; // 1x2 vertical merge:   [0, 1, 0, 1]
static const uint RATE_2X2  = 0x00u; // 2x2 quad merge:       [0, 0, 0, 0]

static const float WEBER_LUMA_THRESHOLD = 0.035;
static const float CHROMA_DELTA_THRESHOLD = 6.0 / 255.0;
static const float NORMAL_weighted_THRESHOLD = 3.0 / 255.0;
static const float MATERIAL_DELTA_THRESHOLD = 6.0 / 255.0;

Texture2D<float4> resolved_albedo : register(t28);
Texture2D<float4> resolved_normal : register(t29);
Texture2D<float4> resolved_material : register(t30);
Texture2D<uint> vrs_rates : register(t31);
Texture2D<float4> resolved_emission : register(t33);
RWTexture2D<unorm float4> output_albedo : register(u0);
RWTexture2D<unorm float4> output_normal : register(u1);
RWTexture2D<unorm float4> output_material : register(u2);
RWTexture2D<uint> output_rates : register(u3);
RWTexture2D<float4> output_emission : register(u4);

uint2 corner_offset(uint corner) {
    return uint2(corner & 1u, corner >> 1);
}

uint visible_primitive(uint2 pixel) {
    return all(pixel < extent) ? visible_pixels.Load(visibility_address(pixel)) : NO_HIT;
}

struct VrsPixel {
    uint primitive;
    float luma;
    float4 albedo, normal, material;
    float3 emission;
};

float perceptual_luma(float4 albedo_ao) {
    const float y = dot(albedo_ao.rgb * albedo_ao.a, float3(0.2126, 0.7152, 0.0722));
    return sqrt(max(y, 0.0));
}

VrsPixel read_vrs_pixel(uint2 pixel) {
    VrsPixel sample_value = (VrsPixel)0;
    sample_value.primitive = visible_primitive(pixel);
    if (sample_value.primitive != NO_HIT) {
        sample_value.albedo = resolved_albedo[pixel];
        sample_value.normal = resolved_normal[pixel];
        sample_value.material = resolved_material[pixel];
        [branch] if (sample_value.material.a > 0.5) {
            sample_value.emission = resolved_emission[pixel].rgb;
        }
        sample_value.luma = perceptual_luma(sample_value.albedo);
    }
    return sample_value;
}

// Returns normalized directional contrast score (<= 1.0 means mergeable, > 1.0 means edge).
float pair_contrast_score(VrsPixel a, VrsPixel b) {
    if (a.primitive == NO_HIT || b.primitive == NO_HIT || (a.primitive >> 7) != (b.primitive >> 7)) {
        return 1e6;
    }
    const float3 mat_delta = abs(a.material.rgb - b.material.rgb);
    const float rough_delta = abs(a.normal.a - b.normal.a);
    const float3 emission_delta = abs(a.emission - b.emission);
    if (any(mat_delta > MATERIAL_DELTA_THRESHOLD) || rough_delta > (12.0 / 255.0) ||
        any(emission_delta > MATERIAL_DELTA_THRESHOLD * max(1.0, max(a.emission, b.emission)))) {
        return 1e6;
    }

    // 1. Weber perceptual luminance contrast + chrominance guard
    const float mean_luma = 0.5 * (a.luma + b.luma);
    const float weber_luma = abs(a.luma - b.luma) / max(mean_luma, 0.12);
    const float3 albedo_delta = abs(a.albedo.rgb - b.albedo.rgb);
    const float chroma_score = max(max(albedo_delta.r, albedo_delta.g), albedo_delta.b) / CHROMA_DELTA_THRESHOLD;
    const float luma_score = weber_luma / WEBER_LUMA_THRESHOLD;

    // 2. PBR NDF roughness-coupled normal variation (Toksvig principle: rough BRDF filters high-frequency normals)
    const float roughness = 0.5 * (a.normal.a + b.normal.a);
    const float smoothness = 1.0 - roughness;
    const float ndf_weight = 0.25 + 0.75 * (smoothness * smoothness);
    const float normal_diff = length(a.normal.rgb - b.normal.rgb) * ndf_weight;
    const float normal_score = normal_diff / NORMAL_weighted_THRESHOLD;

    return max(max(luma_score, chroma_score), normal_score);
}

[numthreads(8, 8, 1)]
void ClassifyVrsRatesCS(uint2 quad : SV_DispatchThreadID) {
    const uint2 origin = quad * 2;
    if (any(origin >= extent)) return;
    const VrsPixel a = read_vrs_pixel(origin);
    const VrsPixel b = read_vrs_pixel(origin + uint2(1, 0));
    const VrsPixel c = read_vrs_pixel(origin + uint2(0, 1));
    const VrsPixel d = read_vrs_pixel(origin + 1u);

    // Directional Sobel/Roberts contrast across 2x2 quad (UE5 ContrastAdaptiveShading style)
    const float gx = max(pair_contrast_score(a, b), pair_contrast_score(c, d));
    const float gy = max(pair_contrast_score(a, c), pair_contrast_score(b, d));
    const bool merge_x = gx <= 1.0;
    const bool merge_y = gy <= 1.0;

    uint rate = FULL_RATE;
    if (merge_x && merge_y && pair_contrast_score(a, d) <= 1.15) {
        rate = RATE_2X2;
    } else if (merge_x && (!merge_y || gx <= gy)) {
        rate = RATE_2X1;
    } else if (merge_y) {
        rate = RATE_1X2;
    }
    output_rates[quad] = rate;
}

void store_gbuffer(uint2 pixel, PSOutput surface) {
    output_albedo[pixel] = surface.albedo_ao;
    output_normal[pixel] = surface.normal_roughness;
    output_material[pixel] = surface.material;
    output_emission[pixel] = surface.emission;
}

PSOutput empty_gbuffer() {
    PSOutput surface = {float4(0, 0, 0, 1), float4(0.5, 0.5, 1, 1), float4(0, 0, 0.5, 0), float4(0, 0, 0, 0)};
    return surface;
}

uint representative(uint rate, uint corner) {
    return (rate >> (corner * 2)) & 3u;
}

float4 ShadeVrsVS(uint vertex : SV_VertexID) : SV_Position {
    const float2 uv = float2((vertex << 1) & 2, vertex & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float ShadeVrsPS(float4 position : SV_Position) : SV_Depth {
    const uint2 pixel = uint2(position.xy);
    const uint2 hit = visible_pixels.Load2(visibility_address(pixel));
    if (hit.x == NO_HIT) {
        store_gbuffer(pixel, empty_gbuffer());
        return 1.0;
    }

    const uint2 origin = pixel & ~1u;
    const uint corner = (pixel.x & 1u) | ((pixel.y & 1u) << 1);
    const uint rate = use_vrs_history ? vrs_rates[origin / 2] : FULL_RATE;
    const uint leader = representative(rate, corner);
    if (leader != corner) return asfloat(hit.y);

    PSOutput surface;
    if (!shade_cluster_pixel(hit.x, position.xy, surface)) surface = empty_gbuffer();
    store_gbuffer(pixel, surface);
    if (rate != FULL_RATE) {
        if (corner != 0u) {
            store_gbuffer(origin + 1u, surface);
        } else {
            if (rate != RATE_1X2) store_gbuffer(origin + uint2(1u, 0u), surface);
            if (rate != RATE_2X1) store_gbuffer(origin + uint2(0u, 1u), surface);
            if (rate == RATE_2X2) store_gbuffer(origin + 1u, surface);
        }
    }
    return asfloat(hit.y);
}
