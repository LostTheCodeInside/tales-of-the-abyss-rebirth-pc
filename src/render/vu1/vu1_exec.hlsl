// VU1 runs as a compute shader (docs/findings/016-vu1-gpu.md): one invocation runs one VU1 program run from the
// state, VU memory and decoded image the CPU prepared (vu1_layout.hlsli), the way the port's runtime runs it, and
// leaves the end state, the VU memory and the GIF packets the run kicked. Compiled by DXC to SPIR-V and DXIL.

#include "vu1_exec_io.hlsli"

#define VU1_STATE static
#include "vu1_core.hlsli"
#include "vu1_exec_main.hlsli"
