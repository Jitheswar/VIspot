// VIspot reference kernel for the dxil-spirv title VA map hook
// (vispot_title_va_to_device, translator ABI 11; our own test code).
// Title addresses start at T0; gpu_dxil_xbox.rs maps three disjoint title
// ranges onto the input buffer and leaves the gaps between them unmapped:
//   R0 [T0, T0+0x200)            -> input +0x000 (word 0 = test id)
//   R1 [T0+0x1000, T0+0x1200)    -> input +0x200
//   R2 [T0+0x3000, T0+0x3100)    -> input +0x400 (atomic slot)
// An access that is not entirely inside one range reads 0 / is dropped.
// Output: 16 bytes per lane through Dst.

RWByteAddressBuffer Src : register(u0);
RWByteAddressBuffer Dst : register(u1);

#define T0 0x00007f0000000000ull

[numthreads(32, 1, 1)]
void main(uint3 tid : SV_GroupThreadID)
{
    uint lane = tid.x;
    uint test = Src.Load(0);
    uint4 r = 0;

    if (test == 0)
    {
        // Loads: two ranges with different deltas, a straddling x2 load and
        // unmapped scalar/vector loads.
        r.x = __XB_global_load_dword(T0 + 4 + lane * 4);
        r.y = __XB_global_load_dword(T0 + 0x1000 + lane * 8 + 4);
        uint2 s = __XB_global_load_dwordx2(T0 + 0x1f8 + (lane & 1) * 4);
        r.z = s.x;
        r.w = s.y + __XB_global_load_dword(T0 + 0x800 + lane * 4) + __XB_s_load_dword(T0 + 0x2000);
        r.x += __XB_s_load_dword(T0 + 0x1200); // just past R1's end
    }
    else
    {
        // Stores and atomics, read back through the map.
        __XB_global_store_dword(T0 + 0x1000 + lane * 4, lane + 0x100);
        if (lane == 0)
            __XB_global_store_dwordx2(T0 + 0x1f0, uint2(0xeeee0000, 0xffff0000));
        if (lane == 1)
            __XB_global_store_dwordx2(T0 + 0x1fc, uint2(0xbad0bad0, 0xbad1bad1)); // straddles: dropped
        __XB_global_store_dword(T0 + 0x800 + lane * 4, 1); // unmapped: dropped
        r.z = __XB_global_atomic_add(T0 + 0x3000, 1) + __XB_global_atomic_add(T0 + 0x2800, 5);
        AllMemoryBarrierWithGroupSync();
        r.x = __XB_global_load_dword(T0 + 0x1000 + lane * 4);
        r.y = __XB_global_load_dword(T0 + 0x1f0 + (lane & 3) * 4);
        r.w = __XB_global_load_dword(T0 + 0x3000);
    }
    Dst.Store4(lane * 16, r);
}
