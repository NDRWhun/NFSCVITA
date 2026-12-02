// GPU transform programs (-DGPU, setting gpu_transform): the per-object transform products from the world matrix,
// which the WorldViewProj registers hold (w: its columns, as Direct3D constant registers), and the view block uV
// (platform/render.h: view * projection, view, eye, headlight). Positions go through the world space per vertex,
// the same way in every program; terms of uniforms only are computed once per draw where registers allow. The
// per-draw block (uC, uP, uFog) is uniform buffer 2 (BLOCK), so only the registers read take secondary registers.

uniform float4 uV[12] : BUFFER[1];

#define BLOCK : BUFFER[2]

// The world position p * w, all four components.
float4 gtWorld4(float4 p, float4 w[4])
{
    return float4(dot(p, w[0]), dot(p, w[1]), dot(p, w[2]), dot(p, w[3]));
}

// The clip position: (p * w) * view projection.
float4 gtClip(float4 p, float4 w[4])
{
    float4 world = gtWorld4(p, w);
    return float4(dot(world, uV[0]), dot(world, uV[1]), dot(world, uV[2]), dot(world, uV[3]));
}

// The headlight's projective coordinate: (p * w) * headlight view projection * bias.
float4 gtHeadlight(float4 p, float4 w[4])
{
    float4 world = gtWorld4(p, w);
    return float4(dot(world, uV[8]), dot(world, uV[9]), dot(world, uV[10]), dot(world, uV[11]));
}

// The world position: p * w, x, y and z.
float3 gtWorld(float4 p, float4 w[4])
{
    return float3(dot(p, w[0]), dot(p, w[1]), dot(p, w[2]));
}

// A direction in view space: ((d, 0) * w) * view, x, y and z.
float3 gtViewDirection(float3 d, float4 w[4])
{
    float4 world = float4(dot(d, w[0].xyz), dot(d, w[1].xyz), dot(d, w[2].xyz), dot(d, w[3].xyz));
    return float3(dot(world, uV[4]), dot(world, uV[5]), dot(world, uV[6]));
}

// The eye position in object space: (eye - translation) by the transposed rotation (rigid inverse).
float3 gtEye(float4 w[4])
{
    float3 d = uV[7].xyz - float3(w[0].w, w[1].w, w[2].w);
    return float3(dot(d, float3(w[0].x, w[1].x, w[2].x)), dot(d, float3(w[0].y, w[1].y, w[2].y)),
                  dot(d, float3(w[0].z, w[1].z, w[2].z)));
}

// cmWorldMatTranspose's registers 0-2: the world matrix's rows 0 and 1 normalised and their cross product.
void gtRotation(float4 w[4], out float3 r0, out float3 r1, out float3 r2)
{
    r0 = normalize(float3(w[0].x, w[1].x, w[2].x));
    r1 = normalize(float3(w[0].y, w[1].y, w[2].y));
    r2 = cross(r0, r1);
}
