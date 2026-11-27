/* SSE4a EXTRQ/INSERTQ: emulated by xmem.dll's #UD handler on CPUs without
 * SSE4a (Intel), native on AMD. Either way the results must match the ISA. */
#include <windows.h>
#include <emmintrin.h>
#include <stdint.h>
#include <stdio.h>

static uint64_t lo(__m128i v) { return (uint64_t)_mm_cvtsi128_si64(v); }

static int check(const char *name, uint64_t got, uint64_t want) {
    if (got == want) return 0;
    printf("FAIL %s: got %#llx want %#llx\n", name, (unsigned long long)got, (unsigned long long)want);
    return 1;
}

int main(void) {
    if (!LoadLibraryA("xmem.dll")) { printf("FAIL load xmem.dll\n"); return 1; }
    int fail = 0;
    {   /* insertq xmm0, xmm1, len 16, idx 16 */
        register __m128i d asm("xmm0") = _mm_set_epi64x(0, 0x1111111111111111ll);
        register __m128i s asm("xmm1") = _mm_set_epi64x(0, 0xabcd);
        __asm__ volatile(".byte 0xf2,0x0f,0x78,0xc1,0x10,0x10" : "+x"(d) : "x"(s));
        fail |= check("insertq imm", lo(d), 0x11111111abcd1111ull);
    }
    {   /* extrq xmm0, len 8, idx 12 */
        register __m128i d asm("xmm0") = _mm_set_epi64x(0, 0x123456789abcdef0ll);
        __asm__ volatile(".byte 0x66,0x0f,0x78,0xc0,0x08,0x0c" : "+x"(d));
        fail |= check("extrq imm", lo(d), 0xcd);
    }
    {   /* insertq xmm0, xmm1 (len 4, idx 60 from xmm1[127:64]) */
        register __m128i d asm("xmm0") = _mm_set_epi64x(0, 0);
        register __m128i s asm("xmm1") = _mm_set_epi64x(4 | (60 << 8), 0xff);
        __asm__ volatile(".byte 0xf2,0x0f,0x79,0xc1" : "+x"(d) : "x"(s));
        fail |= check("insertq reg", lo(d), 0xf000000000000000ull);
    }
    {   /* extrq xmm0, xmm1 (len 4, idx 60 from xmm1[15:0]) */
        register __m128i d asm("xmm0") = _mm_set_epi64x(0, (long long)0xf000000000000000ull);
        register __m128i s asm("xmm1") = _mm_set_epi64x(0, 4 | (60 << 8));
        __asm__ volatile(".byte 0x66,0x0f,0x79,0xc1" : "+x"(d) : "x"(s));
        fail |= check("extrq reg", lo(d), 0xf);
    }
    {   /* insertq xmm8, xmm9, len 16, idx 16 (REX) */
        register __m128i d asm("xmm8") = _mm_set_epi64x(0, 0x2222222222222222ll);
        register __m128i s asm("xmm9") = _mm_set_epi64x(0, 0x1234);
        __asm__ volatile(".byte 0xf2,0x45,0x0f,0x78,0xc1,0x10,0x10" : "+x"(d) : "x"(s));
        fail |= check("insertq rex", lo(d), 0x2222222212342222ull);
    }
    if (!fail) printf("PASS xmem sse4a\n");
    return fail;
}
