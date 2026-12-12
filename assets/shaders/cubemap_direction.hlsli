#ifndef CUBEMAP_DIRECTION
#define CUBEMAP_DIRECTION

float3 get_cubemap_direction(uint face, float2 uv) {
    const float2 p = uv * 2.0 - 1.0;
    switch (face) {
        case 0: return normalize(float3(1.0, -p.y, -p.x));
        case 1: return normalize(float3(-1.0, -p.y, p.x));
        case 2: return normalize(float3(p.x, 1.0, p.y));
        case 3: return normalize(float3(p.x, -1.0, -p.y));
        case 4: return normalize(float3(p.x, -p.y, 1.0));
        default: return normalize(float3(-p.x, -p.y, -1.0));
    }
}

float3 cubemap_address(float3 direction, uint cube, out float radial_to_axial) {
    const float3 axis = abs(direction);
    const float major = max(axis.x, max(axis.y, axis.z));
    uint face;
    float2 face_xy;
    if (axis.x == major) {
        face = direction.x > 0.0 ? 0 : 1;
        face_xy = float2(direction.x > 0.0 ? -direction.z : direction.z, -direction.y);
    } else if (axis.y == major) {
        face = direction.y > 0.0 ? 2 : 3;
        face_xy = float2(direction.x, direction.y > 0.0 ? direction.z : -direction.z);
    } else {
        face = direction.z > 0.0 ? 4 : 5;
        face_xy = float2(direction.z > 0.0 ? direction.x : -direction.x, -direction.y);
    }
    radial_to_axial = major / max(length(direction), 1e-6);
    return float3(face_xy * (0.5 / max(major, 1e-6)) + 0.5, cube * 6 + face);
}

#endif
