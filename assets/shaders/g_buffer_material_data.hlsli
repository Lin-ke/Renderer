#ifndef G_BUFFER_MATERIAL_DATA
#define G_BUFFER_MATERIAL_DATA

struct MaterialParameters {
    float4 albedo;
    float roughness;
    float metallic;
    float emission;
    float alpha_clip;
    float specular;
    float use_albedo_map;
    float use_normal_map;
    float use_arm_map;
    float use_roughness_map;
    float use_metallic_map;
    float use_ao_map;
    float use_emission_map;
};

struct GpuMaterial {
    MaterialParameters parameters;
    uint4 texture_indices_0;
    uint4 texture_indices_1;
};

#endif
