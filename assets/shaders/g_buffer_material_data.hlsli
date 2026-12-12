#ifndef G_BUFFER_MATERIAL_DATA
#define G_BUFFER_MATERIAL_DATA

struct MaterialParameters {
    float4 albedo;
    float3 emission;
    float alpha_clip;
    float roughness;
    float metallic;
    float specular;
    float use_albedo_map;
    float use_normal_map;
    float use_arm_map;
    float use_roughness_map;
    float use_metallic_map;
    float use_ao_map;
    float use_emission_map;
    float use_packed_occlusion;
    float clearcoat_roughness;
};

struct GpuMaterial {
    MaterialParameters parameters;
    uint4 texture_indices_0;
    uint4 texture_indices_1;
};

#endif
