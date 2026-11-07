// Path tracing, stage 1 (docs/pathtracing.md): ray generation shaders of ours, in a pipeline built from the game's own
// collections (rt_capture.cpp), that run right before the game's deferred reflection shading dispatch, with its global
// bindings. Unreal 4.27's RayTracingReflectionsRGS binds the ray tracing lights, the G-buffer and the scene in the
// global root signature all of the game's ray tracing shaders share (space 1), so ours declare the same registers and
// add only their outputs (u0-u5, the add-on's UAV table) and constants (b8):
// - PtDebugRayGen: one ray per pixel from the camera through the game's hit group table, the way Unreal's material rays
//   go (instance mask 1, opaque geometry; slot 0 of 2 per geometry; miss shader 0): the base color and normal the
//   game's material shaders return, and the G-buffer as the game's views read it, to compare.
// - PtLightsRayGen: the game's light records as stored.
// - PtDirectRayGen: direct light at the G-buffer's surfaces from every light in the game's list (Unreal's default lit
//   shading), with and without a shadow ray each, the way the game's shadow rays go (mask 12, slot 1).
// SPDX-License-Identifier: MIT

// Unreal 4.27's FPackedMaterialClosestHitPayload (64 bytes), as the game's material shaders declare it. Packing (from
// their DXIL): HitT the hit distance; PackedRayCone half width | half spread << 16 (in: the ray's cone, 0 for none);
// MipBias; RadianceAndNormal: half radiance r, g | b, normal x | normal y, z; BaseColorAndOpacity: half r, g | b,
// opacity; MetallicAndSpecularAndRoughness: metallic * 255 (bits 0-7), specular * 255 (8-15), half roughness (16-31);
// IorAndShadingModelIDAndBlendingModeAndFlags: half ior, shading model (bits 16-19), blending mode and flags above.
// Its input flags: bit 24 asks for the hit distance alone (Unreal's minimal payload); bit 25 adds the sky light to the
// radiance; bit 26 has the translucent materials' any-hit shaders ignore the hit; without bit 27 those shaders
// multiply RadianceAndNormal, read as a float3 throughput, by the surface's transmission and let the ray through while
// any is left (Unreal's shadows through glass).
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

// The game's, as RayTracingReflectionsRGS binds them.
cbuffer RaytracingLightsDataPacked : register(b2, space1) {
  uint LightCount;
  float IESLightProfileInvCount;
  uint CellCount;
  float CellScale;
};
// Unreal 4.27's FRTLightingData, 8 uint4 a light: Type (0 directional, 1 point, 2 spot, 3 rect), LightProfileIndex,
// RectLightTextureIndex, pad | LightPosition, InvRadius | Direction (toward the light), FalloffExponent (0: inverse
// squared) | LightColor, SpecularScale | Tangent, SourceRadius | SpotAngles (cos outer, 1 / (cos inner - cos outer)),
// SourceLength, SoftSourceRadius | DistanceFadeMAD, RectLightBarnCosAngle, RectLightBarnLength | unused.
StructuredBuffer<uint4> LightDataBuffer : register(t0, space1);
Texture2D<float> SceneDepthTexture : register(t8, space1);   // device Z, reverse
Texture2D<float4> GBufferATexture : register(t9, space1);    // the normal * 0.5 + 0.5
Texture2D<float4> GBufferBTexture : register(t10, space1);   // metallic, specular, roughness, shading model | flags << 4
Texture2D<float4> GBufferCTexture : register(t11, space1);   // the base color
RaytracingAccelerationStructure TLAS : register(t14, space1);

// Ours.
RWTexture2D<float4> BaseColorOut : register(u0, space1);         // rgb the base color, a the hit distance (0: no hit)
RWTexture2D<float4> NormalOut : register(u1, space1);            // xyz the world normal, w the shading model
RWTexture2D<float4> GBufferOut : register(u2, space1);           // rgb GBufferC as read here, a the shading model
RWTexture2D<uint4> LightsOut : register(u3, space1);             // a light a row, its 8 uint4
RWTexture2D<float4> DirectOut : register(u4, space1);            // rgb the direct light, a its irradiance (luminance)
RWTexture2D<float4> DirectUnshadowedOut : register(u5, space1);  // the same without shadows
cbuffer PtConstants : register(b8, space1) {
  row_major float4x4 ClipToTranslatedWorld;  // the inverse of the View's TranslatedWorldToClip, row vectors
  float3 CameraWorld;                        // the camera's world position
  float PreExposure;                         // the View's: the scene color is stored times it
  uint2 ViewRectMin;                         // the view's rectangle in the G-buffer
  uint2 ViewSize;
};

static const float PI = 3.14159265358979;

float2 UnpackHalf2(uint v) { return float2(f16tof32(v), f16tof32(v >> 16)); }
float Square(float x) { return x * x; }
float Pow5(float x) {
  const float x2 = x * x;
  return x2 * x2 * x;
}
float Luminance(float3 c) { return dot(c, float3(0.3, 0.59, 0.11)); }  // Unreal's

float2 PixelNdc(uint2 id) {
  return float2((id.x + 0.5) / ViewSize.x * 2.0 - 1.0, 1.0 - (id.y + 0.5) / ViewSize.y * 2.0);
}

[shader("raygeneration")]
void PtDebugRayGen() {
  const uint2 id = DispatchRaysIndex().xy;
  if (any(id >= ViewSize)) return;
  const int3 texel = int3(ViewRectMin + id, 0);
  GBufferOut[id] = float4(GBufferCTexture.Load(texel).rgb, float(uint(round(GBufferBTexture.Load(texel).a * 255.0)) & 15u));
  const float4 near_point = mul(float4(PixelNdc(id), 1.0, 1.0), ClipToTranslatedWorld);
  RayDesc ray;
  ray.Origin = CameraWorld;
  ray.Direction = normalize(near_point.xyz / near_point.w);
  ray.TMin = 0.0;
  ray.TMax = 1.0e7;
  FPackedMaterialClosestHitPayload payload = (FPackedMaterialClosestHitPayload)0;
  payload.IorAndShadingModelIDAndBlendingModeAndFlags = 1u << 26;  // translucent materials ignored, as in the G-buffer
  TraceRay(TLAS, RAY_FLAG_NONE, 1, 0, 2, 0, ray, payload);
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

[shader("raygeneration")]
void PtLightsRayGen() {
  const uint2 id = DispatchRaysIndex().xy;  // x: which uint4 of the record, y: the light
  LightsOut[id] = id.y < min(LightCount, 256u) ? LightDataBuffer[id.y * 8 + id.x] : uint4(0, 0, 0, 0);
}

struct FLight {
  uint type;
  float3 position;
  float inv_radius;
  float3 direction;
  float falloff_exponent;
  float3 color;
  float specular_scale;
  float source_radius;
  float2 spot_angles;
};

FLight LoadLight(uint i) {
  const uint base = i * 8;
  const float4 e1 = asfloat(LightDataBuffer[base + 1]);
  const float4 e2 = asfloat(LightDataBuffer[base + 2]);
  const float4 e3 = asfloat(LightDataBuffer[base + 3]);
  FLight light;
  light.type = LightDataBuffer[base].x;
  light.position = e1.xyz;
  light.inv_radius = e1.w;
  light.direction = e2.xyz;
  light.falloff_exponent = e2.w;
  light.color = e3.xyz;
  light.specular_scale = e3.w;
  light.source_radius = asfloat(LightDataBuffer[base + 4].w);
  light.spot_angles = asfloat(LightDataBuffer[base + 5].xy);
  return light;
}

// Unreal 4.27's default lit BxDF (DefaultLitBxDF) for light from L, per unit of light times NoL: Lambert's diffuse,
// GGX specular with the Smith joint visibility approximation and Schlick's Fresnel.
float3 DefaultLit(float3 diffuse_color, float3 specular_color, float roughness, float specular_scale, float3 N, float3 V,
                  float3 L) {
  const float3 H = normalize(V + L);
  const float NoL = saturate(dot(N, L));
  const float NoV = saturate(abs(dot(N, V)) + 1e-5);
  const float NoH = saturate(dot(N, H));
  const float VoH = saturate(dot(V, H));
  const float a2 = Square(Square(roughness));
  const float d = (NoH * a2 - NoH) * NoH + 1.0;
  const float distribution = a2 / (PI * d * d);
  const float a = sqrt(a2);
  const float visibility = 0.5 / (NoL * (NoV * (1.0 - a) + a) + NoV * (NoL * (1.0 - a) + a));
  const float fc = Pow5(1.0 - VoH);
  const float3 fresnel = saturate(50.0 * specular_color.g) * fc + (1.0 - fc) * specular_color;
  return diffuse_color / PI + distribution * visibility * fresnel * specular_scale;
}

// Whether nothing the game's shadow rays see lies between origin and origin + direction * t_max: its shadow rays'
// mask (12: shadow casters), slot (1) and minimal payload; any hit ends the search, no closest hit shader runs, so only
// the miss shader changes the payload.
bool Unoccluded(float3 origin, float3 direction, float t_max) {
  RayDesc ray;
  ray.Origin = origin;
  ray.Direction = direction;
  ray.TMin = 0.01;
  ray.TMax = t_max;
  FPackedMaterialClosestHitPayload payload = (FPackedMaterialClosestHitPayload)0;
  payload.HitT = 1.0;
  payload.IorAndShadingModelIDAndBlendingModeAndFlags = 1u << 24;
  TraceRay(TLAS, RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER, 12, 1, 2, 0, ray, payload);
  return payload.HitT < 0.0;
}

[shader("raygeneration")]
void PtDirectRayGen() {
  const uint2 id = DispatchRaysIndex().xy;
  if (any(id >= ViewSize)) return;
  const int3 texel = int3(ViewRectMin + id, 0);
  const float device_z = SceneDepthTexture.Load(texel);
  const float4 gbuffer_b = GBufferBTexture.Load(texel);
  const uint model = uint(round(gbuffer_b.a * 255.0)) & 15u;
  if (device_z <= 0.0 || model == 0) {  // the sky, unlit surfaces
    DirectOut[id] = float4(0.0, 0.0, 0.0, 0.0);
    DirectUnshadowedOut[id] = float4(0.0, 0.0, 0.0, 0.0);
    return;
  }
  const float4 h = mul(float4(PixelNdc(id), device_z, 1.0), ClipToTranslatedWorld);
  const float3 translated = h.xyz / h.w;  // from the camera
  const float3 P = CameraWorld + translated;
  const float3 V = normalize(-translated);
  const float3 N = normalize(GBufferATexture.Load(texel).xyz * 2.0 - 1.0);
  const float3 base_color = GBufferCTexture.Load(texel).rgb;
  const float metallic = gbuffer_b.r;
  const float specular = gbuffer_b.g;
  const float roughness = max(gbuffer_b.b, 0.02);  // Unreal's View.MinRoughness
  const float3 diffuse_color = base_color * (1.0 - metallic);
  const float3 specular_color = lerp(0.08 * specular.xxx, base_color, metallic);
  // Off the surface along its normal: a centimeter, more far away (the depth's precision).
  const float3 origin = P + N * (1.0 + 0.0005 * length(translated));
  float4 shadowed = float4(0.0, 0.0, 0.0, 0.0);
  float4 unshadowed = float4(0.0, 0.0, 0.0, 0.0);
  const uint count = min(LightCount, 256u);
  for (uint i = 0; i < count; ++i) {
    const FLight light = LoadLight(i);
    float3 L;
    float attenuation = 1.0;
    float3 shadow_direction;
    float shadow_t_max;
    if (light.type == 0) {
      L = normalize(light.direction);
      shadow_direction = L;
      shadow_t_max = 1.0e6;
    } else {
      const float3 to_light = light.position - P;
      const float d2 = dot(to_light, to_light);
      L = to_light * rsqrt(d2);
      const float r2 = d2 * Square(light.inv_radius);
      attenuation = light.falloff_exponent == 0.0 ? Square(saturate(1.0 - Square(r2))) / (d2 + 1.0)
                                                  : pow(1.0 - saturate(r2), light.falloff_exponent);
      if (light.type == 2)
        attenuation *= Square(saturate((dot(L, light.direction) - light.spot_angles.x) * light.spot_angles.y));
      if (light.type == 3 && dot(light.direction, L) < 0.0) attenuation = 0.0;
      const float3 to_light_from_origin = light.position - origin;
      const float distance = length(to_light_from_origin);
      shadow_direction = to_light_from_origin / distance;
      shadow_t_max = max(distance - max(light.source_radius, 2.0), 0.0);
    }
    const float NoL = dot(N, L);
    if (attenuation <= 0.0 || NoL <= 0.0) continue;
    const float4 contribution =
        float4(light.color * attenuation * NoL *
                   DefaultLit(diffuse_color, specular_color, roughness, light.specular_scale, N, V, L),
               Luminance(light.color) * attenuation * NoL);
    unshadowed += contribution;
    if (shadow_t_max > 0.01 && Unoccluded(origin, shadow_direction, shadow_t_max)) shadowed += contribution;
  }
  DirectOut[id] = shadowed * PreExposure;
  DirectUnshadowedOut[id] = unshadowed * PreExposure;
}

[shader("miss")]
void PtMiss(inout FPackedMaterialClosestHitPayload payload) { payload.HitT = -1.0; }
