// Path tracing, stage 0b (docs/pathtracing.md): one primary ray per pixel from the camera against the game's own
// top-level acceleration structure (inline ray tracing), its hit turned into the game's device depth through the same
// jittered view, written beside the game's depth: x the game's depth, y ours (0 where the ray hits nothing).
// Non-opaque geometry counts as opaque here (the game's any-hit shaders, its alpha test, do not run in a ray query).
// SPDX-License-Identifier: MIT

cbuffer Constants : register(b0) {
  row_major float4x4 ClipToTranslatedWorld;  // the inverse of TranslatedWorldToClip, row vectors
  row_major float4x4 TranslatedWorldToClip;  // View's, with the jitter
  float3 CameraWorld;                         // the camera's world position (the translated world's origin)
  uint ProbeShell;
  uint2 Size;                                 // the render size
  uint2 Pad1;
};
RaytracingAccelerationStructure Scene : register(t0);
Texture2D<float> Depth : register(t1);
RWTexture2D<float2> Output : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (id.x >= Size.x || id.y >= Size.y) return;
  const float2 ndc = float2((id.x + 0.5) / Size.x * 2.0 - 1.0, 1.0 - (id.y + 0.5) / Size.y * 2.0);
  const float4 near_point = mul(float4(ndc, 1.0, 1.0), ClipToTranslatedWorld);  // reverse Z: 1 is the near plane
  const float3 direction = normalize(near_point.xyz / near_point.w);

  RayDesc ray;
  if (ProbeShell) {
    // From the visible surface, shoot back toward the eye using the game's AO instance mask. The signed
    // separation in cm records a front (+) or back (-) hit. Exclude the raster surface itself. Also
    // identify a triangle at that surface in the original view direction. Inline queries skip alpha tests.
    const float depth = Depth.Load(int3(id.xy, 0));
    if (depth <= 0.0) {
      Output[id.xy] = 0.0;
      return;
    }
    const float4 position = mul(float4(ndc, depth, 1.0), ClipToTranslatedWorld);
    const float3 surface_pos = position.xyz / position.w;
    ray.Origin = CameraWorld + surface_pos;
    ray.Direction = -direction;
    ray.TMin = 0.02;
    ray.TMax = 10.0;
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> outer;
    outer.TraceRayInline(Scene, RAY_FLAG_NONE, 0x0C, ray);
    outer.Proceed();
    const bool blocked = outer.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
    ray.Origin = CameraWorld;
    ray.Direction = direction;
    ray.TMin = max(length(surface_pos) - 0.02, 0.0);
    ray.TMax = length(surface_pos) + 0.02;
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> surface;
    surface.TraceRayInline(Scene, RAY_FLAG_NONE, 0x0C, ray);
    surface.Proceed();
    const bool matched = surface.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
    float gap = 0.0;
    uint code = 0x38000000u;  // keep a finite, normal float even with all 26 payload bits set
    if (blocked) {
      gap = outer.CommittedRayT() * (outer.CommittedTriangleFrontFace() ? 1.0 : -1.0);
      code |= min(outer.CommittedGeometryIndex() + 1, 63u) << 18;
    }
    if (matched) {
      code |= min(surface.CommittedInstanceIndex() + 1, 4095u) |
              (min(surface.CommittedGeometryIndex() + 1, 63u) << 12);
      if (surface.CommittedTriangleFrontFace()) code |= 1u << 24;
      if (blocked && surface.CommittedInstanceIndex() == outer.CommittedInstanceIndex()) code |= 1u << 25;
    }
    Output[id.xy] = float2(gap, asfloat(code));
    return;
  }
  ray.Origin = CameraWorld;
  ray.Direction = direction;
  ray.TMin = 0.0;
  ray.TMax = 1.0e7;
  RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
  query.TraceRayInline(Scene, RAY_FLAG_NONE, 0xFF, ray);
  query.Proceed();

  float ours = 0.0;
  if (query.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
    const float4 clip = mul(float4(direction * query.CommittedRayT(), 1.0), TranslatedWorldToClip);
    ours = clip.z / clip.w;
  }
  Output[id.xy] = float2(Depth.Load(int3(id.xy, 0)), ours);
}
