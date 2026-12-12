Texture2D<float4> scene_color : register(t0);

cbuffer Display : register(b0) {
    float exposure_ev;
    uint sample_scale;
    float sharpen_strength;
    float padding;
};

float4 VSMain(uint vertex : SV_VertexID) : SV_POSITION {
    const float2 uv = float2((vertex << 1) & 2, vertex & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

// Khronos PBR Neutral for linear Rec. 709, followed by the sRGB display transfer.
// https://github.com/KhronosGroup/ToneMapping/tree/main/PBR_Neutral
float3 neutral_tonemap(float3 color) {
    const float knee = 0.76;
    const float black = min(color.r, min(color.g, color.b));
    color -= black < 0.08 ? black * (1.0 - black * 6.25) : 0.04;
    const float peak = max(color.r, max(color.g, color.b));
    if (peak <= knee) return color;
    const float shoulder = 1.0 - knee;
    const float mapped = 1.0 - shoulder * shoulder / (peak + shoulder - knee);
    const float saturation = rcp(1.0 + 0.15 * (peak - mapped));
    return lerp(mapped.xxx, color * (mapped / peak), saturation);
}

float3 srgb_encode(float3 radiance) {
    const float3 upper = 1.055 * pow(radiance, 1.0 / 2.4) - 0.055;
    return lerp(12.92 * radiance, upper, step(0.0031308, radiance));
}

float3 display_linear(float3 hdr_rgb, float exposure_scale) {
    return saturate(neutral_tonemap(max(hdr_rgb, 0.0) * exposure_scale));
}

float4 PSMain(float4 position : SV_POSITION) : SV_TARGET {
    const float exposure_scale = exp2(exposure_ev);
    const int2 pixel = int2(position.xy) * int(sample_scale);
    float4 source = scene_color.Load(int3(pixel, 0));
    if (sample_scale == 2) {
        // Resolve the four coverage samples before tone mapping or encoding.
        source = (source + scene_color.Load(int3(pixel + int2(1, 0), 0)) +
            scene_color.Load(int3(pixel + int2(0, 1), 0)) + scene_color.Load(int3(pixel + int2(1, 1), 0))) * 0.25;
    } else if (sharpen_strength > 0.0) {
        uint width = 1, height = 1;
        scene_color.GetDimensions(width, height);
        const int2 max_pixel = max(int2(width, height) - 1, int2(0, 0));
        const float3 c = sqrt(display_linear(source.rgb, exposure_scale));
        const float3 n = sqrt(display_linear(scene_color.Load(int3(clamp(pixel + int2(0, -1), int2(0, 0), max_pixel), 0)).rgb, exposure_scale));
        const float3 s = sqrt(display_linear(scene_color.Load(int3(clamp(pixel + int2(0, 1), int2(0, 0), max_pixel), 0)).rgb, exposure_scale));
        const float3 e = sqrt(display_linear(scene_color.Load(int3(clamp(pixel + int2(1, 0), int2(0, 0), max_pixel), 0)).rgb, exposure_scale));
        const float3 w = sqrt(display_linear(scene_color.Load(int3(clamp(pixel + int2(-1, 0), int2(0, 0), max_pixel), 0)).rgb, exposure_scale));

        const float3 mn = min(c, min(min(n, s), min(e, w)));
        const float3 mx = max(c, max(max(n, s), max(e, w)));
        const float3 amp = sqrt(saturate(min(mn, 1.0 - mx) * rcp(max(mx, 1e-4))));
        const float peak = -rcp(lerp(8.0, 5.0, saturate(sharpen_strength)));
        const float3 weight = amp * peak;
        const float3 sharpened = saturate((c + (n + s + e + w) * weight) * rcp(1.0 + 4.0 * weight));
        return float4(srgb_encode(sharpened * sharpened), source.a);
    }
    return float4(srgb_encode(display_linear(source.rgb, exposure_scale)), source.a);
}
