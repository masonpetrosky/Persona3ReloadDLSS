// Path tracing, stage 0: a ray generation shader that does nothing, added to a copy of the game's ray tracing pipeline
// to test whether the game's shader identifiers stay valid in a pipeline of ours (rt_capture.cpp). It uses no
// resources, so it fits any global root signature.
// SPDX-License-Identifier: MIT

[shader("raygeneration")]
void PtTestRayGen() {}
