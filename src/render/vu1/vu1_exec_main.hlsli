// The entry point of the interpreter's shaders: one invocation runs one record.
[numthreads(32, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= params.runCount)
        return;
    vu_run(params.firstRun + id.x, (params.flags & PARAM_KERNELS) != 0u);
}
