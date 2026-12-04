// VIspot reference kernel: ByteAddressBuffer.XB_TypedLoad and the packed fp16
// min/max intrinsics (compiled with -enable-16bit-types). The RWByteAddressBuffer
// is a root descriptor at u0 (the input buffer); outputs go to u1.

RWByteAddressBuffer Src : register(u0);
RWByteAddressBuffer Dst : register(u1);

#define TYPEMASK(n, d) (((n & 0x7) << 4) | (d & 0xf))

[numthreads(32, 1, 1)]
void main(uint3 tid : SV_GroupThreadID)
{
    uint lane = tid.x;
    uint test = Src.Load(0);
    uint base = 64 + lane * 16;
    uint4 v = Src.Load4(base);
    uint4 r = 0;

    switch (test)
    {
    case 0: // 8-bit uint at every byte position, 8-bit sint
        r.x = Src.XB_TypedLoad(base + (lane & 3), TYPEMASK(4, 1));
        r.y = Src.XB_TypedLoad(base + 4 + ((lane >> 2) & 3), TYPEMASK(5, 1));
        break;
    case 1: // 16-bit uint / sint, 32-bit uint
        r.x = Src.XB_TypedLoad(base + 2 * (lane & 1), TYPEMASK(4, 2));
        r.y = Src.XB_TypedLoad(base + 4 + 2 * ((lane >> 1) & 1), TYPEMASK(5, 2));
        r.z = Src.XB_TypedLoad(base + 8, TYPEMASK(4, 4));
        break;
    case 2:
    {
        float16_t2 a = asfloat16(uint16_t2(v.x & 0xffff, v.x >> 16));
        float16_t2 b = asfloat16(uint16_t2(v.y & 0xffff, v.y >> 16));
        uint16_t2 mn = asuint16(__XB_V_PK_MIN_F16(a, b));
        uint16_t2 mx = asuint16(__XB_V_PK_MAX_F16(a, b));
        r.x = mn.x | ((uint)mn.y << 16);
        r.y = mx.x | ((uint)mx.y << 16);
        break;
    }
    }

    Dst.Store4(lane * 16, r);
}
