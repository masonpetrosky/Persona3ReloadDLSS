// DLSS Ray Reconstruction's guide buffers from Unreal 4.27's G-buffer, at the render resolution, one thread a pixel:
// - the diffuse albedo: base color * (1 - metallic), as Unreal's DiffuseColor;
// - the specular albedo: NVIDIA's EnvBRDFApprox2 (the DLSS-RR integration guide's appendix) of Unreal's F0
//   (lerp(0.08 * specular, base color, metallic)), the squared roughness and N.V;
// - the world space normal with the linear roughness in .w (NVSDK_NGX_DLSS_Roughness_Mode_Packed).
// Sky pixels (reverse-Z depth 0) and unlit ones (shading model 0, no albedo of their own) get NVIDIA's defaults:
// albedo 0.5, specular albedo 0, normal and roughness 0.
// SPDX-License-Identifier: MIT

cbuffer Constants : register(b0) {
  float4 WorldToView0;  // TranslatedWorldToView's rows (xyz), row vectors: v_view = v_world * M
  float4 WorldToView1;
  float4 WorldToView2;
  float2 ProjectionScale;  // ViewToClip[0][0], [1][1]
  uint2 Size;              // the render size (the view's top-left part of the textures)
};
Texture2D<float4> GBufferA : register(t0);  // world normal * 0.5 + 0.5
Texture2D<float4> GBufferB : register(t1);  // metallic, specular, roughness, shading model | flags << 4
Texture2D<float4> GBufferC : register(t2);  // base color (an sRGB view: linear)
Texture2D<float> Depth : register(t3);      // reverse Z
RWTexture2D<float4> DiffuseAlbedo : register(u0);
RWTexture2D<float4> SpecularAlbedo : register(u1);
RWTexture2D<float4> NormalsRoughness : register(u2);

// The DLSS-RR integration guide's appendix (Ray Tracing Gems, chapter 32).
float3 EnvBRDFApprox2(float3 specular_color, float alpha, float NoV) {
  NoV = abs(NoV);
  float4 X;
  X.x = 1.0;
  X.y = NoV;
  X.z = NoV * NoV;
  X.w = NoV * X.z;
  float4 Y;
  Y.x = 1.0;
  Y.y = alpha;
  Y.z = alpha * alpha;
  Y.w = alpha * Y.z;
  const float2x2 M1 = float2x2(0.99044, -1.28514, 1.29678, -0.755907);
  const float3x3 M2 = float3x3(1.0, 2.92338, 59.4188, 20.3225, -27.0302, 222.592, 121.563, 626.13, 316.627);
  const float2x2 M3 = float2x2(0.0365463, 3.32707, 9.0632, -9.04756);
  const float3x3 M4 = float3x3(1.0, 3.59685, -1.36772, 9.04401, -16.3174, 9.22949, 5.56589, 19.7886, -20.2123);
  float bias = dot(mul(M1, X.xy), Y.xy) * rcp(dot(mul(M2, X.xyw), Y.xyw));
  const float scale = dot(mul(M3, X.xy), Y.xy) * rcp(dot(mul(M4, X.xzw), Y.xyw));
  bias *= saturate(specular_color.g * 50.0);  // the guide's hack for a specular reflectance of 0
  return mad(specular_color, max(0.0, scale), max(0.0, bias));
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (id.x >= Size.x || id.y >= Size.y) return;
  const int3 p = int3(id.xy, 0);
  const float4 b = GBufferB.Load(p);
  const uint shading_model = (uint)round(b.a * 255.0) & 15u;
  if (Depth.Load(p) <= 0.0 || shading_model == 0u) {
    DiffuseAlbedo[id.xy] = float4(0.5, 0.5, 0.5, 1.0);
    SpecularAlbedo[id.xy] = float4(0.0, 0.0, 0.0, 1.0);
    NormalsRoughness[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
    return;
  }
  const float3 normal = normalize(GBufferA.Load(p).xyz * 2.0 - 1.0);
  const float metallic = b.r, specular = b.g, roughness = b.b;
  const float3 base_color = GBufferC.Load(p).rgb;
  // N.V in view space: the pixel's view ray from the projection (Unreal's view space: x right, y up, z forward).
  const float3 n_view = normal.x * WorldToView0.xyz + normal.y * WorldToView1.xyz + normal.z * WorldToView2.xyz;
  const float2 ndc = float2((id.x + 0.5) / Size.x * 2.0 - 1.0, 1.0 - (id.y + 0.5) / Size.y * 2.0);
  const float3 ray = normalize(float3(ndc / ProjectionScale, 1.0));
  const float NoV = dot(n_view, -ray);
  const float3 f0 = lerp((0.08 * specular).xxx, base_color, metallic);
  DiffuseAlbedo[id.xy] = float4(base_color * (1.0 - metallic), 1.0);
  SpecularAlbedo[id.xy] = float4(EnvBRDFApprox2(f0, roughness * roughness, NoV), 1.0);
  NormalsRoughness[id.xy] = float4(normal, roughness);
}
