/* chad.dll XDsp contract test (MIT OR Apache-2.0).
 *
 * Drives chad.dll the way the title does (analysis/xdsp.md):
 * XDspConnectWithMaximumStreamLimit -> XDspActivate (1-byte packed
 * parameters, Convolution block 1024 mono / forward FFT block 1024) ->
 * XDspSubmitCommand -> poll XDspStatus -> XDspDeactivate -> XDspDisconnect.
 *
 * Checks the completion contract the title relies on (sequence 1, 2, ...;
 * status lastSubmitted == lastProcessed == sequence and result S_OK as soon
 * as Submit returns), and the processing itself:
 * - convolution with an IR in the TransformImpulseResponseTool layout (built
 *   here with an independent double FFT) equals direct time-domain
 *   convolution, with zero latency, across commands;
 * - a trailing IR-reduction table block is not used as IR data;
 * - beginScale/endScale ramp, stereo deinterleaved with a stereo IR;
 * - forward FFT (with block multiplier, Cartesian and polar) against a DFT,
 *   and inverse FFT back to the signal;
 * - XDspDisconnect with an active stream, double deactivate, submit after
 *   deactivate. */
#include <windows.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#pragma pack(push, 1)
typedef struct { uint32_t type, options, block, channels, ir_floats; float *ir; } activation;
typedef struct { float begin_scale, end_scale; float *in, *out, *mult; } command;
typedef struct { uint32_t last_submitted, last_processed, first_failed; HRESULT result; } status;
#pragma pack(pop)

typedef HRESULT(WINAPI *connect_fn)(float *, uint32_t, uint32_t, uint32_t, uint32_t, void **);
typedef HRESULT(WINAPI *activate_fn)(void *, activation *, status **, void **);
typedef HRESULT(WINAPI *submit_fn)(void *, command *, uint32_t *);
typedef HRESULT(WINAPI *handle_fn)(void *);

static connect_fn xconnect;
static activate_fn xactivate;
static submit_fn xsubmit;
static handle_fn xdeactivate, xdisconnect;

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); exit(1); } while (0)
#define PI 3.14159265358979323846

static uint32_t rng = 12345;
static double frand(void) { /* [-1, 1) */
    rng = rng * 1664525u + 1013904223u;
    return (double)(rng >> 8) / (double)(1u << 23) - 1.0;
}

/* Independent reference: recursive radix-2 FFT in double. */
static void dfft(double *re, double *im, int n, int inverse) {
    if (n == 1) return;
    double *er = malloc(sizeof(double) * n * 2), *ei = er + n / 2, *orr = er + n, *oi = orr + n / 2;
    for (int i = 0; i < n / 2; i++) {
        er[i] = re[2 * i]; ei[i] = im[2 * i];
        orr[i] = re[2 * i + 1]; oi[i] = im[2 * i + 1];
    }
    dfft(er, ei, n / 2, inverse);
    dfft(orr, oi, n / 2, inverse);
    for (int k = 0; k < n / 2; k++) {
        double a = (inverse ? 2.0 : -2.0) * PI * k / n, c = cos(a), s = sin(a);
        double tr = orr[k] * c - oi[k] * s, ti = orr[k] * s + oi[k] * c;
        re[k] = er[k] + tr; im[k] = ei[k] + ti;
        re[k + n / 2] = er[k] - tr; im[k + n / 2] = ei[k] - ti;
    }
    free(er);
}

/* Tool layout: per channel, blocks q = 0..ceil(L/B) hold bins 0..B-1 of
 * FFT2B([h((q-1)B..qB-1) | h(qB..(q+1)B-1)]), then one reserved block. */
static uint32_t ir_blocks(uint32_t len, uint32_t B) { return (len + B - 1) / B + 2; }
static void make_ir(float *dst, double *nyq, const double *h, uint32_t len, uint32_t B) {
    uint32_t nb = ir_blocks(len, B);
    double *re = malloc(sizeof(double) * 4 * B), *im = re + 2 * B;
    for (uint32_t q = 0; q < nb; q++) {
        for (uint32_t m = 0; m < 2 * B; m++) {
            long idx = (long)q * B - (long)B + m;
            re[m] = (idx >= 0 && (uint32_t)idx < len) ? h[idx] : 0.0;
            im[m] = 0;
        }
        dfft(re, im, 2 * B, 0);
        nyq[q] = re[B]; /* not stored: the layout drops the Nyquist bin */
        for (uint32_t k = 0; k < B; k++) {
            dst[((size_t)q * B + k) * 2] = (float)re[k];
            dst[((size_t)q * B + k) * 2 + 1] = (float)im[k];
        }
    }
    free(re);
}

/* Smooth (low-pass) IR, decaying. */
static double *smooth_ir(uint32_t len, double decay) {
    double *raw = malloc(sizeof(double) * (len + 16)), *h = malloc(sizeof(double) * len);
    for (uint32_t i = 0; i < len + 16; i++) raw[i] = frand();
    for (uint32_t i = 0; i < len; i++) {
        double s = 0;
        for (int j = 0; j < 16; j++) s += raw[i + j];
        h[i] = s / 16.0 * exp(-(double)i / decay);
    }
    free(raw);
    return h;
}

static double conv_ref(const double *h, uint32_t len, const double *x, long n) {
    double y = 0;
    for (uint32_t k = 0; k < len && (long)k <= n; k++) y += h[k] * x[n - k];
    return y;
}

static void check_status(const status *st, uint32_t seq, uint32_t got, const char *what) {
    if (got != seq || st->last_submitted != seq || st->last_processed != seq || st->first_failed || st->result)
        FAIL("%s: sequence %u, status {%u, %u, %u, %#lx}, expected %u", what, got, st->last_submitted,
             st->last_processed, st->first_failed, (unsigned long)st->result, seq);
}

static float *base;          /* 4 MiB "XMemAlloc" base buffer */
static const uint32_t base_len = 4u << 20;

/* Mono (or stereo) convolution of `cmds` blocks against direct convolution. */
static void test_convolution(void *client, uint32_t B, uint32_t channels, int stereo_ir, int deinterleaved,
                             float begin, float end, int reduction, const char *name) {
    uint32_t len = 5 * B + B / 3; /* partial last partition */
    uint32_t nb = ir_blocks(len, B), irc = stereo_ir ? 2 : 1;
    double *h[2] = {smooth_ir(len, len / 3.0), smooth_ir(len, len / 5.0)};
    float *ir = malloc(sizeof(float) * 2 * B * nb * irc);
    double *hn[2] = {calloc(nb, sizeof(double)), calloc(nb, sizeof(double))};
    for (uint32_t c = 0; c < irc; c++) make_ir(ir + (size_t)c * 2 * B * nb, hn[c], h[c], len, B);
    if (reduction) {
        /* No-op table (entries start beyond the last block): its NaN signature
         * would poison every output sample if it were convolved. */
        for (uint32_t c = 0; c < irc; c++) {
            uint32_t *w = (uint32_t *)(ir + (size_t)c * 2 * B * nb + (size_t)(nb - 1) * 2 * B);
            w[0] = 0xFFFFACE1u;
            for (int e = 1; e <= 15; e++) w[e] = ((nb + 8u) << 16) | B;
        }
    }
    activation p = {1, (deinterleaved ? 2u : 0u) | (stereo_ir ? 8u : 0u), B, channels, 2 * B * nb, ir};
    status *st = NULL;
    void *stream = NULL;
    HRESULT hr = xactivate(client, &p, &st, &stream);
    if (hr != S_OK || !st || !stream) FAIL("%s: XDspActivate -> %#lx status %p stream %p", name, (unsigned long)hr,
                                           (void *)st, stream);
    if (((uintptr_t)st & 3) || st->last_submitted || st->last_processed || st->result)
        FAIL("%s: fresh status not zero", name);
    memset(ir, 0xcd, sizeof(float) * 2 * B * nb * irc); /* the caller may free the IR after activation */

    const uint32_t cmds = 8;
    double *x[2];
    for (uint32_t c = 0; c < 2; c++) {
        x[c] = malloc(sizeof(double) * cmds * B);
        for (uint32_t i = 0; i < cmds * B; i++) x[c][i] = frand() * 0.5;
    }
    float *in = base, *out = base + 2 * B;
    double maxerr = 0, maxref = 0;
    for (uint32_t n = 0; n < cmds; n++) {
        for (uint32_t c = 0; c < channels; c++)
            for (uint32_t t = 0; t < B; t++) {
                float v = (float)x[c][n * B + t];
                if (channels == 1) in[t] = v;
                else if (deinterleaved) in[c * B + t] = v;
                else in[2 * t + c] = v;
            }
        command cmd = {begin, end, in, out, NULL};
        uint32_t seq = 0;
        hr = xsubmit(stream, &cmd, &seq);
        if (hr != S_OK) FAIL("%s: XDspSubmitCommand #%u -> %#lx", name, n + 1, (unsigned long)hr);
        check_status(st, n + 1, seq, name);
        for (uint32_t c = 0; c < channels; c++)
            for (uint32_t t = 0; t < B; t++) {
                /* Exact convolution minus the dropped Nyquist bin:
                 * sum_q X_(n-q)[B] H_q[B] (-1)^(B+t) / 2B, X = FFT([x | 0]). */
                uint32_t hc = stereo_ir ? c : 0;
                double nyq = 0;
                for (uint32_t q = 0; q < nb && q <= n; q++) {
                    double xn = 0;
                    for (uint32_t j = 0; j < B; j++) xn += (j & 1 ? -1.0 : 1.0) * x[c][(n - q) * B + j];
                    nyq += xn * hn[hc][q];
                }
                nyq *= ((B + t) & 1 ? -1.0 : 1.0) / (2.0 * B);
                double ref = (conv_ref(h[hc], len, x[c], (long)(n * B + t)) - nyq) *
                             (begin + t * (double)(end - begin) / B);
                float got = channels == 1 ? out[t] : deinterleaved ? out[c * B + t] : out[2 * t + c];
                if (!isfinite(got)) FAIL("%s: non-finite output at block %u ch %u frame %u", name, n, c, t);
                double e = fabs(got - ref);
                if (e > maxerr) maxerr = e;
                if (fabs(ref) > maxref) maxref = fabs(ref);
            }
    }
    if (maxref < 0.1 || maxerr > 1e-4 * maxref)
        FAIL("%s: max error %.3g vs max output %.3g", name, maxerr, maxref);
    hr = xdeactivate(stream);
    if (hr != S_OK) FAIL("%s: XDspDeactivate -> %#lx", name, (unsigned long)hr);
    printf("ok %s: B=%u ch=%u blocks=%u, %u commands, max error %.2g of %.2g\n", name, B, channels, nb, cmds, maxerr,
           maxref);
    free(h[0]); free(h[1]); free(hn[0]); free(hn[1]); free(x[0]); free(x[1]); free(ir);
}

static void test_fft(void *client, uint32_t B, int polar) {
    activation f = {2, polar ? 4u : 0u, B, 1, 0, NULL}, i = {3, polar ? 4u : 0u, B, 1, 0, NULL};
    status *fs = NULL, *is = NULL;
    void *fh = NULL, *ih = NULL;
    if (xactivate(client, &f, &fs, &fh) != S_OK || xactivate(client, &i, &is, &ih) != S_OK)
        FAIL("fft: XDspActivate");
    float *in = base, *win = base + B, *spec = base + 2 * B, *back = base + 3 * B;
    double *re = malloc(sizeof(double) * 2 * B), *im = re + B;
    /* Sinusoids below Nyquist plus noise; Hann multiplier. */
    for (uint32_t t = 0; t < B; t++) {
        in[t] = (float)(0.6 * sin(2 * PI * 37.0 * t / B) + 0.3 * cos(2 * PI * 101.5 * t / B) + 0.05 * frand());
        win[t] = (float)(0.5 - 0.5 * cos(2 * PI * t / B));
    }
    for (uint32_t round = 1; round <= 3; round++) {
        command c = {1.0f, 1.0f, in, spec, win};
        uint32_t seq = 0;
        if (xsubmit(fh, &c, &seq) != S_OK) FAIL("fft: submit");
        check_status(fs, round, seq, "fft");
        for (uint32_t t = 0; t < B; t++) { re[t] = (double)in[t] * win[t]; im[t] = 0; }
        dfft(re, im, (int)B, 0);
        double maxerr = 0;
        for (uint32_t k = 0; k < B / 2; k++) {
            double a = re[k], b = im[k];
            if (polar) {
                double mag = sqrt(a * a + b * b);
                maxerr = fmax(maxerr, fabs(spec[2 * k] - mag));
                if (mag > 1.0) {
                    double d = fabs(remainder(spec[2 * k + 1] - atan2(b, a), 2 * PI));
                    maxerr = fmax(maxerr, d * mag);
                }
            } else {
                maxerr = fmax(maxerr, fmax(fabs(spec[2 * k] - a), fabs(spec[2 * k + 1] - b)));
            }
        }
        if (maxerr > 2e-3) FAIL("fft%s: bin error %.3g", polar ? " polar" : "", maxerr);
        /* Inverse: back to the windowed block (minus its Nyquist term). */
        command ci = {1.0f, 1.0f, spec, back, NULL};
        if (xsubmit(ih, &ci, &seq) != S_OK) FAIL("ifft: submit");
        check_status(is, round, seq, "ifft");
        double nyq = 0;
        for (uint32_t t = 0; t < B; t++) nyq += (t & 1 ? -1.0 : 1.0) * in[t] * win[t];
        nyq /= B;
        maxerr = 0;
        for (uint32_t t = 0; t < B; t++)
            maxerr = fmax(maxerr, fabs(back[t] - ((double)in[t] * win[t] - nyq * (t & 1 ? -1.0 : 1.0))));
        if (maxerr > 1e-4) FAIL("ifft%s: sample error %.3g", polar ? " polar" : "", maxerr);
    }
    if (xdeactivate(fh) != S_OK || xdeactivate(ih) != S_OK) FAIL("fft: deactivate");
    printf("ok fft%s: B=%u forward + inverse, 3 commands each\n", polar ? " polar" : "", B);
    free(re);
}

int main(void) {
    HMODULE m = LoadLibraryA("chad.dll");
    if (!m) FAIL("LoadLibrary(chad.dll) %lu", GetLastError());
    xconnect = (connect_fn)(void *)GetProcAddress(m, "XDspConnectWithMaximumStreamLimit");
    xactivate = (activate_fn)(void *)GetProcAddress(m, "XDspActivate");
    xsubmit = (submit_fn)(void *)GetProcAddress(m, "XDspSubmitCommand");
    xdeactivate = (handle_fn)(void *)GetProcAddress(m, "XDspDeactivate");
    xdisconnect = (handle_fn)(void *)GetProcAddress(m, "XDspDisconnect");
    if (!xconnect || !xactivate || !xsubmit || !xdeactivate || !xdisconnect) FAIL("missing exports");
    if (sizeof(activation) != 28 || sizeof(command) != 32 || sizeof(status) != 16) FAIL("struct layout");

    base = VirtualAlloc(NULL, base_len, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!base) FAIL("VirtualAlloc");
    void *client = NULL, *bad = NULL;
    if (xconnect(base, 1024, 24, 128, 1, &bad) != E_INVALIDARG) FAIL("connect: short base accepted");
    if (xconnect(base, base_len, 24, 128, 3, &bad) != E_INVALIDARG) FAIL("connect: 3 channels accepted");
    /* The title's call: 24 s aggregate IR, 128 streams, mono. */
    HRESULT hr = xconnect(base, base_len, 24, 128, 2, &client);
    if (hr != S_OK || !client) FAIL("connect -> %#lx", (unsigned long)hr);

    test_convolution(client, 1024, 1, 0, 0, 1.0f, 1.0f, 1, "convolution (title shape)");
    test_convolution(client, 512, 1, 0, 0, 0.25f, 1.75f, 0, "convolution ramp");
    test_convolution(client, 512, 2, 1, 1, 1.0f, 1.0f, 1, "convolution stereo deinterleaved");
    test_convolution(client, 512, 2, 0, 0, 1.0f, 1.0f, 0, "convolution stereo interleaved, mono IR");
    test_fft(client, 1024, 0);
    test_fft(client, 512, 1);

    /* Lifecycle errors. */
    activation f = {2, 0, 1024, 1, 0, NULL};
    status *st = NULL;
    void *h = NULL;
    if (xactivate(client, &f, &st, &h) != S_OK) FAIL("lifecycle: activate");
    activation badp = {1, 0, 1000, 1, 2000, base};
    void *h2 = NULL;
    if (xactivate(client, &badp, &st, &h2) != E_INVALIDARG || h2) FAIL("lifecycle: block 1000 accepted");
    hr = xdisconnect(client);
    if (hr != (HRESULT)0x8AC810A4) FAIL("lifecycle: disconnect with an active stream -> %#lx", (unsigned long)hr);
    if (xdeactivate(h) != S_OK) FAIL("lifecycle: deactivate");
    if (xdeactivate(h) != E_INVALIDARG) FAIL("lifecycle: double deactivate accepted");
    command c = {1, 1, base, base + 1024, NULL};
    uint32_t seq = 0;
    if (xsubmit(h, &c, &seq) != E_INVALIDARG) FAIL("lifecycle: submit after deactivate accepted");
    if (xdisconnect(client) != S_OK) FAIL("lifecycle: disconnect");
    if (xdisconnect(client) != E_INVALIDARG) FAIL("lifecycle: double disconnect accepted");
    printf("PASS xdsp: completion contract, convolution, FFT, lifecycle\n");
    return 0;
}
