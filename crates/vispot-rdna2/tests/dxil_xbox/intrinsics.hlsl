// VIspot reference kernel for the Xbox GDK __XB_* intrinsics lowered by
// third_party/vkd3d-proton/dxil-spirv-xbox.patch (our own test code).
// Compiled with the GDKX dxc (cs_6_5), converted by the patched dxil-spirv,
// and checked lane by lane against CPU references in gpu_dxil_xbox.rs.
//
// Input (title VA == device address while vispot_title_va_to_device is the
// identity): [0] test id, [1..8] uniform parameters, lanes at +64 (16 bytes
// each), atomic slots at +0x400. Output: lanes at +0 (16 bytes each), final
// atomic slot values at +0x400.

cbuffer Addresses : register(b0) { uint2 inAddr; uint2 outAddr; };

uint64_t va(uint2 a) { return ((uint64_t)a.y << 32) | a.x; }

#define ATOMICS 0x400

[numthreads(32, 1, 1)]
void main(uint3 tid : SV_GroupThreadID)
{
    uint64_t I = va(inAddr);
    uint64_t O = va(outAddr);
    uint lane = tid.x;
    uint test = __XB_s_load_dword(I);
    uint64_t lin = I + 64 + lane * 16;
    uint64_t lout = O + lane * 16;
    uint4 v = __XB_global_load_dwordx4(lin);
    uint4 r = 0;
    bool store_r = true;

    switch (test)
    {
    case 0: // global_load_dword, global_load_dwordx3
        r.x = __XB_global_load_dword(lin + 4);
        r.yzw = __XB_global_load_dwordx3(lin);
        break;
    case 1: // global_load_dwordx2, s_load_dwordx2
        r.xy = __XB_global_load_dwordx2(lin + 8);
        r.zw = __XB_s_load_dwordx2(I + 8);
        break;
    case 2: // s_load_dwordx4
        r = __XB_s_load_dwordx4(I + 16);
        break;
    case 3: // global_store_dword, global_store_dwordx3
        __XB_global_store_dwordx3(lout + 4, v.xyz);
        __XB_global_store_dword(lout, v.w);
        store_r = false;
        break;
    case 4: // global_store_dwordx4, global_store_dwordx2
        __XB_global_store_dwordx4(lout, v.wzyx);
        __XB_global_store_dwordx2(lout + 8, uint2(v.x ^ 1, v.y ^ 1));
        store_r = false;
        break;
    case 5: // global_atomic_add
        r.x = __XB_global_atomic_add(I + ATOMICS, v.x);
        break;
    case 6: // global_atomic_sub
        r.x = __XB_global_atomic_sub(I + ATOMICS, v.x);
        break;
    case 7: // global_atomic_fmin, 4 slots
        r.x = asuint(__XB_global_atomic_fmin(I + ATOMICS + (lane & 3) * 4, asfloat(v.x)));
        break;
    case 8: // global_atomic_fmax, 4 slots
        r.x = asuint(__XB_global_atomic_fmax(I + ATOMICS + (lane & 3) * 4, asfloat(v.x)));
        break;
    case 9:
        r.x = asuint(__XB_Min3_F32(asfloat(v.x), asfloat(v.y), asfloat(v.z)));
        break;
    case 10:
        r.x = asuint(__XB_Max3_F32(asfloat(v.x), asfloat(v.y), asfloat(v.z)));
        break;
    case 11:
        r.x = asuint(__XB_Med3_F32(asfloat(v.x), asfloat(v.y), asfloat(v.z)));
        break;
    case 12:
        r.x = __XB_Min3_U32(v.x, v.y, v.z);
        break;
    case 13:
        r.x = __XB_Max3_U32(v.x, v.y, v.z);
        break;
    case 14:
        r.x = __XB_Med3_U32(v.x, v.y, v.z);
        break;
    case 15:
        r.x = __XB_BFI(v.x, v.y, v.z);
        break;
    case 16:
        r.x = __XB_V_ALIGNBYTE_B32(v.x, v.y, v.z);
        break;
    case 17: // uniform 64-bit mask
        r.x = __XB_V_CNDMASK_B32(__XB_s_load_dwordx2(I + 8), v.xy);
        break;
    case 18:
        r.xy = __XB_Ballot64(v.x & 1);
        break;
    case 19:
        r.x = __XB_MBCNT64(__XB_s_load_dwordx2(I + 8));
        break;
    case 20:
        r.x = __XB_S_BCNT1_U64(v.xy);
        break;
    case 21:
        r.x = __XB_LaneSwizzle(v.x, 30u);
        r.y = __XB_LaneSwizzle(v.x, 480u);
        r.z = __XB_LaneSwizzle(v.x, 0x41fu);
        r.w = __XB_LaneSwizzle(v.x, 0x801bu);
        break;
    case 22:
        r.x = __XB_ReadLane(v.x, 31);
        r.y = __XB_ReadLane(v.y, __XB_s_load_dword(I + 8));
        break;
    case 23:
        r.x = __XB_MakeUniform(v.x);
        if (lane >= 5)
            r.y = __XB_MakeUniform(v.y);
        break;
    case 24:
        r.x = __XB_GetLaneID();
        break;
    case 25:
        r.x = __XB_WaveMin_U32(v.x);
        if (lane & 1)
            r.y = __XB_WaveMin_U32(v.y);
        break;
    case 26: // sign() reaches the converter as llvm.copysign.f32
        r.x = asuint(sign(asfloat(v.x)) * 1.0f);
        break;
    }

    if (test >= 5 && test <= 8)
    {
        AllMemoryBarrierWithGroupSync();
        if (lane < 4)
            __XB_global_store_dword(O + ATOMICS + lane * 4, __XB_global_load_dword(I + ATOMICS + lane * 4));
    }

    if (store_r)
        __XB_global_store_dwordx4(lout, r);
}
