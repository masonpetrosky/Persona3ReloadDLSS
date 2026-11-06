// The add-on's stand-in for the game's AO composite (Unreal 4.27, pixel shader b9a947d6...), which applies the frame's
// AO (SSAO, or the ray traced AO in its place) to the scene color: it writes 1 + Intensity * (AO - 1) into the target's
// alpha for every pixel whose shading model is not unlit. The game's toon-shaded characters break under the ray traced
// AO (near black bodies, glowing rims; docs/recon.md "The game's ray tracing"). This one can skip pixels by shading
// model and by GBufferB's flag bits, from a control word the add-on writes into the int of $Globals that the original
// leaves unread, and clamps the AO to 0..1. Same inputs and bindings as the original, so it takes the original's place
// in a copy of the game's pipeline.
// SPDX-License-Identifier: MIT

cbuffer Globals : register(b0) {
  // Bits 0-15: shading model n gets no AO when bit n is set. Bits 24-31: GBufferB.a flag bits to test (upper nibble
  // only; 0 no test); bits 16-23: the value of those bits that skips a pixel.
  uint Control;
  float Intensity;
};
cbuffer View : register(b1) {
  float4 ViewRows[133];  // row 132 .zw: 1 / the buffer size, the original's pixel-to-UV scale
};
Texture2D GBufferB : register(t0);  // .a: the shading model ID in its low 4 bits, flags in its high 4
Texture2D AoMask : register(t1);    // the AO in .x
SamplerState GBufferSampler : register(s1, space1000);
SamplerState AoSampler : register(s0);

float4 main(float4 position : SV_Position) : SV_Target0 {
  const float2 uv = position.xy * ViewRows[132].zw;
  const uint packed = (uint)round(GBufferB.SampleLevel(GBufferSampler, uv, 0).a * 255.0);
  const uint shading_model = packed & 15u;
  const uint flag_mask = (Control >> 24) & 0xF0u;
  const uint flag_value = (Control >> 16) & 0xF0u;
  const bool skip = shading_model == 0u || ((Control >> shading_model) & 1u) != 0u ||
                    (flag_mask != 0u && (packed & flag_mask) == flag_value);
  const float ao = saturate(AoMask.SampleLevel(AoSampler, uv, 0).x);
  return float4(0.0, 0.0, 0.0, skip ? 1.0 : 1.0 + Intensity * (ao - 1.0));
}
