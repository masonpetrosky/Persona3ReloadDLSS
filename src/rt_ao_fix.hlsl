// Development: corrects the frame's ray traced AO texture in place, right before the game's AO composite reads it, so
// the composite and every later pass that reads it see the same values: AO clamped to 0..1, and 1 (no occlusion) on
// the pixels the control word skips (by shading model and by GBufferB's flag bits, as in rt_ao_composite.hlsl).
// SPDX-License-Identifier: MIT

cbuffer Constants : register(b0) {
  uint Control;  // bits 0-15: shading models to skip; bits 24-31: GBufferB.a flags to test; bits 16-23: skip value
  uint Unused;
  uint2 AoSize;  // the AO texture's size; GBufferB is read at the same UV
  float2 GBufferScale;  // GBufferB's size / the AO texture's size
  float2 Padding;
};
Texture2D<float4> GBufferB : register(t0);
RWTexture2D<float4> Ao : register(u0);  // the AO in .x (typed loads and stores keep the other channels)

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (id.x >= AoSize.x || id.y >= AoSize.y) return;
  const uint2 g = (uint2)((float2(id.xy) + 0.5) * GBufferScale);
  const uint packed = (uint)round(GBufferB.Load(int3(g, 0)).a * 255.0);
  const uint shading_model = packed & 15u;
  const uint flag_mask = (Control >> 24) & 0xF0u;
  const uint flag_value = (Control >> 16) & 0xF0u;
  const bool skip = ((Control >> shading_model) & 1u) != 0u || (flag_mask != 0u && (packed & flag_mask) == flag_value);
  float4 v = Ao[id.xy];
  v.x = skip ? 1.0 : saturate(v.x);
  Ao[id.xy] = v;
}
