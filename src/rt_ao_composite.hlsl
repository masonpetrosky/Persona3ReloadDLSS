// The add-on's stand-in for the game's ray traced AO composite (Unreal 4.27, pixel shader b9a947d6...). The original
// writes 1 + Intensity * (AO - 1) into the target's alpha for every pixel whose shading model is not unlit. The game's
// toon-shaded characters break with that (glowing rims, dark faces; docs/recon.md "The game's ray tracing"). This one
// skips the shading models set in ExcludeMask, which the add-on writes into the int of $Globals that the original
// leaves unread, and clamps the AO to 0..1. Same inputs and bindings as the original, so it takes the original's place
// in a copy of the game's pipeline.
// SPDX-License-Identifier: MIT

cbuffer Globals : register(b0) {
  uint ExcludeMask;  // bit n set: shading model n gets no ray traced AO
  float Intensity;
};
cbuffer View : register(b1) {
  float4 ViewRows[133];  // row 132 .zw: 1 / the buffer size, the original's pixel-to-UV scale
};
Texture2D GBufferB : register(t0);  // .a: the shading model ID in its low 4 bits
Texture2D AoMask : register(t1);    // the denoised ray traced AO in .x
SamplerState GBufferSampler : register(s1, space1000);
SamplerState AoSampler : register(s0);

float4 main(float4 position : SV_Position) : SV_Target0 {
  const float2 uv = position.xy * ViewRows[132].zw;
  const uint shading_model = (uint)round(GBufferB.SampleLevel(GBufferSampler, uv, 0).a * 255.0) & 15u;
  const float ao = saturate(AoMask.SampleLevel(AoSampler, uv, 0).x);
  const bool apply = shading_model != 0u && ((ExcludeMask >> shading_model) & 1u) == 0u;
  return float4(0.0, 0.0, 0.0, apply ? 1.0 + Intensity * (ao - 1.0) : 1.0);
}
