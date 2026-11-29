// The skinning loop's kernel (vu1_skin.hlsli, docs/findings/016-vu1-gpu.md): one workgroup a run of the dispatch that
// stopped before the loop, one thread a vertex. The bindings and parameters of vu1_exec.hlsl.

#include "vu1_exec_io.hlsli"
#include "vu1_layout.hlsli"
#include "vu1_skin.hlsli"

[numthreads(SK_THREADS, 1, 1)]
void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID)
{
    const uint run = params.firstRun + group.x;
    sk_phase_init(run, thread.x, group.x < params.runCount);
    GroupMemoryBarrierWithGroupSync();
    sk_phase_read(run, thread.x);
    AllMemoryBarrierWithGroupSync();
    sk_phase_vertices(run, thread.x);
    AllMemoryBarrierWithGroupSync();
    sk_phase_finish(run, thread.x);
}
