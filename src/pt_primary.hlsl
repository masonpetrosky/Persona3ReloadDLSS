// Path tracing, stage 0b (docs/pathtracing.md): one primary ray per pixel from the camera against the game's own
// top-level acceleration structure (inline ray tracing), its hit turned into the game's device depth through the same
// jittered view, written beside the game's depth: x the game's depth, y ours (0 where the ray hits nothing).
// Non-opaque geometry counts as opaque here (the game's any-hit shaders, its alpha test, do not run in a ray query).
// SPDX-License-Identifier: MIT

cbuffer Constants : register(b0) {
  row_major float4x4 ClipToTranslatedWorld;  // the inverse of TranslatedWorldToClip, row vectors
  row_major float4x4 TranslatedWorldToClip;  // View's, with the jitter
  float3 CameraWorld;                         // the camera's world position (the translated world's origin)
  uint Pad0;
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
