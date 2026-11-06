// Corrects one of the frame's ray traced lighting textures in place, right before the game's composite reads it, so the
// composite and every later pass that reads it see the same values. On the pixels the control word selects (the
// characters and other movable objects, by GBufferB's flag bits; or by shading model, for development):
// - Mode 0, the ambient occlusion (.x): clamped to 0..1, and the selected pixels keep only a share of the occlusion,
//   1 - Share * (1 - AO). The game's character pass divides their color by the square root of the AO, which it was
//   made to do for SSAO's 0.5 to 1; a share of at most 0.5 keeps them in that range.
// - Mode 1, the global illumination (.rgb, the denoised diffuse indirect light): the selected pixels keep Share of it.
// SPDX-License-Identifier: MIT

cbuffer Constants : register(b0) {
  uint Control;  // bits 0-15: shading models to select; bits 24-31: GBufferB.a flags to test; bits 16-23: their value
  float Share;   // the share the selected pixels keep
  uint2 Size;    // the texture's size; GBufferB is read at the same UV
  float2 GBufferScale;  // GBufferB's size / the texture's size
  uint Mode;     // 0 ambient occlusion, 1 global illumination
  uint Padding;
};
Texture2D<float4> GBufferB : register(t0);
RWTexture2D<float4> Target : register(u0);  // typed loads and stores keep the channels not written

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (id.x >= Size.x || id.y >= Size.y) return;
  const uint2 g = (uint2)((float2(id.xy) + 0.5) * GBufferScale);
  const uint packed = (uint)round(GBufferB.Load(int3(g, 0)).a * 255.0);
  const uint shading_model = packed & 15u;
  const uint flag_mask = (Control >> 24) & 0xF0u;
  const uint flag_value = (Control >> 16) & 0xF0u;
  const bool selected =
      ((Control >> shading_model) & 1u) != 0u || (flag_mask != 0u && (packed & flag_mask) == flag_value);
  float4 v = Target[id.xy];
  if (Mode == 0u) {
    const float ao = saturate(v.x);
    v.x = selected ? 1.0 - Share * (1.0 - ao) : ao;
  } else {
    if (!selected) return;
    v.rgb *= Share;
  }
  Target[id.xy] = v;
}
