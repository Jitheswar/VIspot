// VIspot reference kernel for the D3D12XBOX_DISPATCH_FLAG_USE_THREAD_DIMENSIONS
// guard that dxil-spirv-xbox.patch wraps around Xbox compute shaders: threads
// at or past the root-constant limit (space "VISP", b0) do not run.
// Input: [0] test id, [1] row width in threads. Output: one dword per thread.

cbuffer Addresses : register(b0) { uint2 inAddr; uint2 outAddr; };

uint64_t va(uint2 a) { return ((uint64_t)a.y << 32) | a.x; }

groupshared uint live;

[numthreads(32, 2, 1)]
void main(uint3 gid : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
    uint64_t I = va(inAddr);
    uint64_t O = va(outAddr);
    uint test = __XB_s_load_dword(I);
    uint width = __XB_s_load_dword(I + 4);
    uint index = gid.y * width + gid.x;

    if (test == 0)
    {
        __XB_global_store_dword(O + index * 4, index + 1);
    }
    else
    {
        // Group barrier with a partial group: every live thread counts itself.
        if (gi == 0)
            live = 0;
        GroupMemoryBarrierWithGroupSync();
        InterlockedAdd(live, 1);
        GroupMemoryBarrierWithGroupSync();
        __XB_global_store_dword(O + index * 4, live);
    }
}
