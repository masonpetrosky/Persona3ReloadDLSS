// Path tracing, stage 1 (docs/pathtracing.md): the game's materials at our rays' hits. A ray generation shader of
// ours, in a pipeline built from the game's own collections (rt_capture.cpp), traces one ray per pixel from the
// camera through the game's hit group table, the way Unreal's material rays do (instance mask 1: opaque geometry; hit
// group slot 0 of 2 per geometry; miss shader 0), so the game's material shaders fill Unreal 4.27's packed payload.
// Out: the base color and hit distance, the world normal and shading model, to compare with the G-buffer.
// Our resources sit in the game's global root signature (space 1): its SRV table (t0: the scene), its UAV table
// (u0, u1) and its first root constant buffer (b0).
// SPDX-License-Identifier: MIT

// Unreal 4.27's FPackedMaterialClosestHitPayload (64 bytes), as the game's material shaders declare it. Packing (from
// their DXIL): HitT the hit distance; PackedRayCone half width | half spread << 16 (in: the ray's cone, 0 for none);
// MipBias; RadianceAndNormal: half radiance r, g | b, normal x | normal y, z; BaseColorAndOpacity: half r, g | b,
// opacity; MetallicAndSpecularAndRoughness: metallic * 255 (bits 0-7), specular * 255 (8-15), half roughness (16-31);
// IorAndShadingModelIDAndBlendingModeAndFlags: half ior, shading model (bits 16-19), blending mode and flags above.
// Its input flags: bit 24 asks for the hit distance alone (Unreal's minimal payload, 0 here); bit 25 adds the sky
// light to the radiance; bit 26 has the translucent materials' any-hit shaders ignore the hit (set here: the G-buffer
// holds opaque surfaces only); without bit 27 those shaders multiply RadianceAndNormal, read as a float3 throughput, by
// the surface's transmission and let the ray through while any is left (Unreal's shadows through glass).
struct FPackedMaterialClosestHitPayload {
  float HitT;
  uint PackedRayCone;
  float MipBias;
  uint RadianceAndNormal[3];
  uint BaseColorAndOpacity[2];
  uint MetallicAndSpecularAndRoughness;
  uint IorAndShadingModelIDAndBlendingModeAndFlags;
  uint PackedIndirectIrradiance[2];
  uint PackedCustomData;
  uint WorldTangentAndAnisotropy[2];
  uint PackedPixelCoord;
};

RaytracingAccelerationStructure Scene : register(t0, space1);
RWTexture2D<float4> BaseColorOut : register(u0, space1);  // rgb the base color, a the hit distance (0: no hit)
RWTexture2D<float4> NormalOut : register(u1, space1);     // xyz the world normal, w the shading model
cbuffer PtDebugConstants : register(b0, space1) {
  row_major float4x4 ClipToTranslatedWorld;  // the inverse of TranslatedWorldToClip, row vectors
  float3 CameraWorld;                         // the camera's world position
  uint Pad0;
  uint2 Size;                                 // the render size
  uint2 Pad1;
};

float2 UnpackHalf2(uint v) { return float2(f16tof32(v), f16tof32(v >> 16)); }

[shader("raygeneration")]
void PtDebugRayGen() {
  const uint2 id = DispatchRaysIndex().xy;
  if (id.x >= Size.x || id.y >= Size.y) return;
  const float2 ndc = float2((id.x + 0.5) / Size.x * 2.0 - 1.0, 1.0 - (id.y + 0.5) / Size.y * 2.0);
  const float4 near_point = mul(float4(ndc, 1.0, 1.0), ClipToTranslatedWorld);
  RayDesc ray;
  ray.Origin = CameraWorld;
  ray.Direction = normalize(near_point.xyz / near_point.w);
  ray.TMin = 0.0;
  ray.TMax = 1.0e7;
  FPackedMaterialClosestHitPayload payload = (FPackedMaterialClosestHitPayload)0;
  payload.IorAndShadingModelIDAndBlendingModeAndFlags = 1u << 26;  // ignore translucent materials
  TraceRay(Scene, RAY_FLAG_NONE, 1, 0, 2, 0, ray, payload);
  if (payload.HitT <= 0.0) {
    BaseColorOut[id] = float4(0.0, 0.0, 0.0, 0.0);
    NormalOut[id] = float4(0.0, 0.0, 0.0, 0.0);
    return;
  }
  const float2 base_rg = UnpackHalf2(payload.BaseColorAndOpacity[0]);
  const float2 base_b_opacity = UnpackHalf2(payload.BaseColorAndOpacity[1]);
  BaseColorOut[id] = float4(base_rg, base_b_opacity.x, payload.HitT);
  const float2 normal_x = UnpackHalf2(payload.RadianceAndNormal[1]);
  const float2 normal_yz = UnpackHalf2(payload.RadianceAndNormal[2]);
  NormalOut[id] = float4(normal_x.y, normal_yz.x, normal_yz.y,
                         float((payload.IorAndShadingModelIDAndBlendingModeAndFlags >> 16) & 0xF));
}

[shader("miss")]
void PtDebugMiss(inout FPackedMaterialClosestHitPayload payload) { payload.HitT = -1.0; }
