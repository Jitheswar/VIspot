/* chad shim (MIT OR Apache-2.0): XDsp, the Scarlett audio convolution/FFT
 * accelerator (mf_x/xdspaudio.h), executed on the CPU.
 *
 * Contract (GDKX xdspaudio reference + overviews; analysis/xdsp.md):
 * - XDspConnect[WithMaximumStreamLimit] registers the title's base buffer and
 *   returns a client handle.
 * - XDspActivate creates a stream and hands back a pointer to its XDspStatus
 *   {lastSubmitted, lastProcessed, firstFailed, result}. The title keeps that
 *   pointer and polls it. The stub never wrote it, and the title faulted on
 *   status->result at the first story cutscene (story-loading.md 12.5).
 * - XDspSubmitCommand returns sequence 1, 2, ... per stream. A command is
 *   complete once status->lastProcessedCommandSequence reaches its sequence.
 *   The title checks on its next audio tick that lastProcessed equals the
 *   last sequence it submitted and result is S_OK; anything else sends its
 *   stream to an error path. So commands run synchronously inside Submit and
 *   the status is final when Submit returns.
 *
 * Processing (verified against the GDKX TransformImpulseResponseTool output,
 * analysis/xdsp.md):
 * - Convolution, block B: the impulse response holds per-channel blocks of B
 *   complex floats. Block q is bins 0..B-1 of the unnormalized 2B-point FFT of
 *   [h((q-1)B .. qB-1) | h(qB .. (q+1)B-1)] (h(<0) = 0). A block whose first
 *   word is 0xFFFFACE1 is an IR-reduction table (cut-off bins per block
 *   range), not IR data. With X_n = FFT([x_n | 0]) the exact block
 *   convolution is out_n = IFFT(sum_q X_(n-q) H_q)[B .. 2B-1] / 2B: zero
 *   latency, unity gain for a unit impulse. The Nyquist bin is not stored and
 *   is treated as zero. beginScale/endScale ramp the output block.
 * - Forward FFT, block B: B real frames (times blockBufferMultiplier when
 *   given) -> B/2 complex bins (re, im) of the unnormalized B-point DFT, B
 *   floats. Inverse FFT takes the same layout back to B frames (1/B). The
 *   polar option stores (magnitude, phase) per bin. */
#include "vispot_shim.h"
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define XDSP_E_QUEUE_FULL ((HRESULT)0x8AC810A0)
#define XDSP_E_PENDING_RESULTS ((HRESULT)0x8AC810A1)
#define XDSP_E_NO_DEVICE_RESOURCES ((HRESULT)0x8AC810A2)
#define XDSP_E_DEVICE_FATAL_ERROR ((HRESULT)0x8AC810A3)
#define XDSP_E_NOT_ALL_HANDLES_DEACTIVATED ((HRESULT)0x8AC810A4)
#define XDSP_E_MAX_CLIENTS_EXCEEDED ((HRESULT)0x8AC810A5)
#define XDSP_E_MAX_AGGREGATE_IMPULSE_RESPONSE_EXCEEDED ((HRESULT)0x8AC810A6)
#define XDSP_E_INVALID_IMPULSE_RESPONSE_LENGTH ((HRESULT)0x8AC810A7)

enum { XDSP_CONVOLUTION = 1, XDSP_FFT = 2, XDSP_IFFT = 3 };
enum { XDSP_OPT_DEINTERLEAVED = 2, XDSP_OPT_POLAR = 4, XDSP_OPT_STEREO_IR = 8 };

/* The SDK header packs every XDsp struct to 1 byte. */
#pragma pack(push, 1)
typedef struct {
    uint32_t type, options, block_frames, channels, ir_floats;
    float *ir;
} xdsp_activation;
typedef struct {
    float begin_scale, end_scale;
    float *input, *output, *multiplier;
} xdsp_command;
typedef struct {
    volatile uint32_t last_submitted, last_processed, first_failed;
    volatile HRESULT result;
} xdsp_status;
#pragma pack(pop)
_Static_assert(sizeof(xdsp_activation) == 28, "XDspActivationParameters layout");
_Static_assert(sizeof(xdsp_command) == 32, "XDspCommand layout");
_Static_assert(sizeof(xdsp_status) == 16, "XDspStatus layout");

#define MAX_CLIENTS 8
#define MAX_STREAMS 256
#define MAX_AGGREGATE_SECONDS 128
#define REDUCTION_SIGNATURE 0xFFFFACE1u

typedef struct { float re, im; } cpx;

/* Radix-2 complex FFT, unnormalized both ways. */
typedef struct {
    uint32_t n;
    cpx *tw;       /* exp(-2 pi i k / n), k < n/2 */
    uint32_t *rev; /* bit reversal */
} fft_plan;

static int fft_init(fft_plan *p, uint32_t n) {
    uint32_t bits = 0;
    while ((1u << bits) < n) bits++;
    p->n = n;
    p->tw = malloc(sizeof(cpx) * (n / 2));
    p->rev = malloc(sizeof(uint32_t) * n);
    if (!p->tw || !p->rev) return 0;
    for (uint32_t k = 0; k < n / 2; k++) {
        double a = -2.0 * 3.14159265358979323846 * (double)k / (double)n;
        p->tw[k].re = (float)cos(a);
        p->tw[k].im = (float)sin(a);
    }
    for (uint32_t i = 0; i < n; i++) {
        uint32_t r = 0;
        for (uint32_t b = 0; b < bits; b++)
            if (i & (1u << b)) r |= 1u << (bits - 1 - b);
        p->rev[i] = r;
    }
    return 1;
}

static void fft_free(fft_plan *p) {
    free(p->tw);
    free(p->rev);
    p->tw = NULL;
    p->rev = NULL;
}

static void fft_run(const fft_plan *p, cpx *a, int inverse) {
    uint32_t n = p->n;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t r = p->rev[i];
        if (r > i) {
            cpx t = a[i];
            a[i] = a[r];
            a[r] = t;
        }
    }
    for (uint32_t len = 2; len <= n; len <<= 1) {
        uint32_t half = len / 2, step = n / len;
        for (uint32_t i = 0; i < n; i += len) {
            for (uint32_t j = 0; j < half; j++) {
                cpx w = p->tw[j * step];
                if (inverse) w.im = -w.im;
                cpx u = a[i + j], v = a[i + j + half];
                cpx t = {v.re * w.re - v.im * w.im, v.re * w.im + v.im * w.re};
                a[i + j].re = u.re + t.re;
                a[i + j].im = u.im + t.im;
                a[i + j + half].re = u.re - t.re;
                a[i + j + half].im = u.im - t.im;
            }
        }
    }
}

typedef struct xdsp_client xdsp_client;

typedef struct {
    xdsp_client *client;
    uint32_t slot;
    xdsp_status *status;
    SRWLOCK lock;
    uint32_t type, options, block, channels;
    uint32_t sequence;
    fft_plan plan;
    cpx *work; /* FFT size */
    /* Convolution */
    uint32_t blocks;      /* stored IR blocks per IR channel */
    uint32_t ir_channels; /* 1 or 2 */
    cpx *ir;              /* [ir_channels][blocks][block] */
    uint16_t *cutoff;     /* [ir_channels][blocks] bins used; 0 = block unused */
    cpx *history;         /* [channels][blocks][block] input spectra ring */
    cpx *acc;             /* [block] */
    uint32_t pos;         /* ring slot of the newest input spectrum */
    uint64_t processed;
} xdsp_stream;

struct xdsp_client {
    float *base;
    uint32_t length, aggregate_seconds, max_streams, max_channels;
    xdsp_status *statuses; /* [max_streams], valid until XDspDisconnect */
    xdsp_stream *streams[MAX_STREAMS];
    uint32_t active;
};

static SRWLOCK g_lock = SRWLOCK_INIT;
static xdsp_client *g_clients[MAX_CLIENTS];
static uint32_t g_aggregate_seconds;
static volatile LONG g_log_activate, g_log_submit, g_log_error, g_log_range;

static int in_base(const xdsp_client *c, const void *p, size_t bytes) {
    uintptr_t a = (uintptr_t)p, b = (uintptr_t)c->base;
    return a >= b && a - b <= c->length && bytes <= c->length - (a - b);
}

/* The IR may live anywhere in title memory: check it is readable. */
static int readable(const void *p, size_t bytes) {
    uintptr_t a = (uintptr_t)p, end = a + bytes;
    if (!p || end < a) return 0;
    while (a < end) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((void *)a, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT ||
            (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) || !mbi.Protect)
            return 0;
        a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    }
    return 1;
}

/* Caller holds g_lock (shared or exclusive). */
static xdsp_client *find_client(const void *h) {
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (g_clients[i] && g_clients[i] == h) return g_clients[i];
    return NULL;
}

static xdsp_stream *find_stream(const void *h) {
    if (!h) return NULL;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        xdsp_client *c = g_clients[i];
        if (!c) continue;
        for (uint32_t s = 0; s < c->max_streams; s++)
            if (c->streams[s] && c->streams[s] == h) return c->streams[s];
    }
    return NULL;
}

static void stream_free(xdsp_stream *s) {
    if (!s) return;
    fft_free(&s->plan);
    free(s->work);
    free(s->ir);
    free(s->cutoff);
    free(s->history);
    free(s->acc);
    free(s);
}

static HRESULT connect_client(float *base, uint32_t length, uint32_t aggregate, uint32_t max_streams,
                              uint32_t max_channels, void **out) {
    if (!out) return E_POINTER;
    *out = NULL;
    if (!base || length < 64 * 1024 || length > 500u * 1024 * 1024 || ((uintptr_t)base & 15) ||
        max_streams == 0 || max_streams > MAX_STREAMS || (max_channels != 1 && max_channels != 2))
        return E_INVALIDARG;
    xdsp_client *c = calloc(1, sizeof *c);
    xdsp_status *st = _aligned_malloc(sizeof(xdsp_status) * max_streams, 64);
    if (!c || !st) {
        free(c);
        _aligned_free(st);
        return E_OUTOFMEMORY;
    }
    memset(st, 0, sizeof(xdsp_status) * max_streams);
    c->base = base;
    c->length = length;
    c->aggregate_seconds = aggregate;
    c->max_streams = max_streams;
    c->max_channels = max_channels;
    c->statuses = st;
    HRESULT hr = XDSP_E_MAX_CLIENTS_EXCEEDED;
    AcquireSRWLockExclusive(&g_lock);
    if (g_aggregate_seconds + aggregate > MAX_AGGREGATE_SECONDS) {
        hr = XDSP_E_MAX_AGGREGATE_IMPULSE_RESPONSE_EXCEEDED;
    } else {
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (!g_clients[i]) {
                g_clients[i] = c;
                g_aggregate_seconds += aggregate;
                hr = S_OK;
                break;
            }
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (FAILED(hr)) {
        _aligned_free(st);
        free(c);
        return hr;
    }
    *out = c;
    return S_OK;
}

__declspec(dllexport) HRESULT WINAPI XDspConnectWithMaximumStreamLimit(float *base, uint32_t length, uint32_t aggregate,
                                                                      uint32_t max_streams, uint32_t max_channels,
                                                                      void **out) {
    HRESULT hr = connect_client(base, length, aggregate, max_streams, max_channels, out);
    vs_log("chad: XDspConnectWithMaximumStreamLimit(base=%p, length=%#x, ir=%us, streams=%u, channels=%u) -> %#lx "
           "client=%p (CPU XDsp)", base, length, aggregate, max_streams, max_channels, (unsigned long)hr,
           out ? *out : NULL);
    return hr;
}

__declspec(dllexport) HRESULT WINAPI XDspConnect(float *base, uint32_t length, uint32_t aggregate, void **out) {
    HRESULT hr = connect_client(base, length, aggregate, MAX_STREAMS, 2, out);
    vs_log("chad: XDspConnect(base=%p, length=%#x, ir=%us) -> %#lx client=%p (CPU XDsp)", base, length, aggregate,
           (unsigned long)hr, out ? *out : NULL);
    return hr;
}

__declspec(dllexport) HRESULT WINAPI XDspDisconnect(void *handle) {
    HRESULT hr = E_INVALIDARG;
    xdsp_client *c = NULL;
    AcquireSRWLockExclusive(&g_lock);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (g_clients[i] && g_clients[i] == handle) {
            if (g_clients[i]->active) {
                hr = XDSP_E_NOT_ALL_HANDLES_DEACTIVATED;
            } else {
                c = g_clients[i];
                g_clients[i] = NULL;
                g_aggregate_seconds -= c->aggregate_seconds;
                hr = S_OK;
            }
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (c) {
        _aligned_free(c->statuses);
        free(c);
    }
    vs_log("chad: XDspDisconnect(%p) -> %#lx", handle, (unsigned long)hr);
    return hr;
}

/* Reads the IR blocks and reduction tables of one stream. */
static HRESULT load_ir(xdsp_stream *s, const xdsp_activation *p) {
    uint32_t B = s->block, per_block = 2 * B;
    if (p->ir_floats == 0 || p->ir_floats % per_block) return XDSP_E_INVALID_IMPULSE_RESPONSE_LENGTH;
    s->ir_channels = (s->channels == 2 && (p->options & XDSP_OPT_STEREO_IR)) ? 2 : 1;
    s->blocks = p->ir_floats / per_block;
    size_t total_floats = (size_t)p->ir_floats * s->ir_channels;
    if (!readable(p->ir, total_floats * sizeof(float))) return E_INVALIDARG;
    if (p->ir_floats < 9 * B * 2 || p->ir_floats > 16 * 48000 * 2)
        VS_LOG_ONCE_PER_POW2(g_log_range, "chad: XDspActivate IR length %u floats outside the documented %u..%u "
                             "(accepted)", p->ir_floats, 9 * B * 2, 16 * 48000 * 2);
    s->ir = malloc(sizeof(float) * total_floats);
    s->cutoff = malloc(sizeof(uint16_t) * s->blocks * s->ir_channels);
    s->history = calloc((size_t)s->channels * s->blocks * B, sizeof(cpx));
    s->acc = malloc(sizeof(cpx) * B);
    if (!s->ir || !s->cutoff || !s->history || !s->acc) return E_OUTOFMEMORY;
    memcpy(s->ir, p->ir, sizeof(float) * total_floats);
    for (uint32_t ch = 0; ch < s->ir_channels; ch++) {
        uint16_t *cut = s->cutoff + (size_t)ch * s->blocks;
        const cpx *ir = s->ir + (size_t)ch * s->blocks * B;
        for (uint32_t q = 0; q < s->blocks; q++) cut[q] = (uint16_t)B;
        for (uint32_t q = 0; q < s->blocks; q++) {
            uint32_t sig;
            memcpy(&sig, &ir[(size_t)q * B], 4);
            if (sig != REDUCTION_SIGNATURE) continue;
            cut[q] = 0; /* the table itself is not IR data */
            /* Up to 15 {cut-off bins, first block} entries; an entry is
             * valid only when its block index exceeds the previous one. */
            const uint32_t *words = (const uint32_t *)&ir[(size_t)q * B];
            uint32_t prev = 0;
            for (uint32_t e = 1; e <= 15; e++) {
                uint32_t bins = words[e] & 0xffff, first = words[e] >> 16;
                if (first <= prev || first < 8 || bins < 16 || bins % 16 || bins > B) break;
                for (uint32_t k = first; k < s->blocks; k++)
                    if (cut[k]) cut[k] = (uint16_t)bins;
                prev = first;
            }
        }
    }
    return S_OK;
}

__declspec(dllexport) HRESULT WINAPI XDspActivate(void *client, xdsp_activation *p, xdsp_status **status,
                                                  void **stream) {
    if (!p || !status || !stream) return E_POINTER;
    *status = NULL;
    *stream = NULL;
    HRESULT hr = S_OK;
    uint32_t B = p->block_frames;
    int pow2 = B && !(B & (B - 1));
    if (p->type == XDSP_CONVOLUTION) {
        if ((B != 512 && B != 1024) || (p->channels != 1 && p->channels != 2) || !p->ir ||
            (p->options & XDSP_OPT_POLAR) || ((p->options & XDSP_OPT_DEINTERLEAVED) && p->channels != 2))
            hr = E_INVALIDARG;
    } else if (p->type == XDSP_FFT || p->type == XDSP_IFFT) {
        if (!pow2 || B < 512 || B > 2048 || p->channels != 1 || p->ir_floats || p->ir) hr = E_INVALIDARG;
    } else {
        hr = E_INVALIDARG;
    }
    xdsp_stream *s = NULL;
    if (SUCCEEDED(hr)) {
        s = calloc(1, sizeof *s);
        if (!s) hr = E_OUTOFMEMORY;
    }
    if (SUCCEEDED(hr)) {
        InitializeSRWLock(&s->lock);
        s->type = p->type;
        s->options = p->options;
        s->block = B;
        s->channels = p->channels;
        uint32_t n = p->type == XDSP_CONVOLUTION ? 2 * B : B;
        s->work = malloc(sizeof(cpx) * n);
        if (!s->work || !fft_init(&s->plan, n)) hr = E_OUTOFMEMORY;
        else if (p->type == XDSP_CONVOLUTION) hr = load_ir(s, p);
    }
    if (SUCCEEDED(hr)) {
        AcquireSRWLockExclusive(&g_lock);
        xdsp_client *c = find_client(client);
        if (!c) {
            hr = E_INVALIDARG;
        } else if (p->type == XDSP_CONVOLUTION && !c->aggregate_seconds) {
            hr = E_INVALIDARG; /* the client reserved no IR time */
        } else {
            if (p->channels > c->max_channels)
                VS_LOG_ONCE_PER_POW2(g_log_range, "chad: XDspActivate %u-channel stream on a client limited to %u "
                                     "channels (accepted)", p->channels, c->max_channels);
            hr = XDSP_E_NO_DEVICE_RESOURCES;
            for (uint32_t i = 0; i < c->max_streams; i++) {
                if (c->streams[i]) continue;
                s->client = c;
                s->slot = i;
                s->status = &c->statuses[i];
                memset((void *)s->status, 0, sizeof *s->status);
                c->streams[i] = s;
                c->active++;
                hr = S_OK;
                break;
            }
        }
        ReleaseSRWLockExclusive(&g_lock);
    }
    if (FAILED(hr)) {
        stream_free(s);
        VS_LOG_ONCE_PER_POW2(g_log_error, "chad: XDspActivate(client=%p, type=%u, options=%#x, block=%u, channels=%u, "
                             "ir=%p/%u floats) -> %#lx", client, p->type, p->options, B, p->channels, p->ir,
                             p->ir_floats, (unsigned long)hr);
        return hr;
    }
    *status = s->status;
    *stream = s;
    VS_LOG_ONCE_PER_POW2(g_log_activate, "chad: XDspActivate(client=%p, type=%u, options=%#x, block=%u, channels=%u, "
                         "ir=%p/%u floats = %u blocks x %u ch) -> stream %p status %p", client, p->type, p->options, B,
                         p->channels, p->ir, p->ir_floats, s->blocks, s->ir_channels, (void *)s, (void *)s->status);
    return S_OK;
}

__declspec(dllexport) HRESULT WINAPI XDspDeactivate(void *handle) {
    HRESULT hr = E_INVALIDARG;
    xdsp_stream *s = NULL;
    AcquireSRWLockExclusive(&g_lock);
    s = find_stream(handle);
    if (s) {
        /* Commands complete inside Submit: nothing is ever pending. */
        s->client->streams[s->slot] = NULL;
        s->client->active--;
        hr = S_OK;
    }
    ReleaseSRWLockExclusive(&g_lock);
    stream_free(s);
    if (FAILED(hr)) VS_LOG_ONCE_PER_POW2(g_log_error, "chad: XDspDeactivate(%p) -> %#lx", handle, (unsigned long)hr);
    return hr;
}

static inline float in_frame(const xdsp_stream *s, const float *in, uint32_t ch, uint32_t t) {
    if (s->channels == 1) return in[t];
    return (s->options & XDSP_OPT_DEINTERLEAVED) ? in[ch * s->block + t] : in[2 * t + ch];
}

static inline float *out_frame(const xdsp_stream *s, float *out, uint32_t ch, uint32_t t) {
    if (s->channels == 1) return &out[t];
    return (s->options & XDSP_OPT_DEINTERLEAVED) ? &out[ch * s->block + t] : &out[2 * t + ch];
}

static void run_convolution(xdsp_stream *s, const xdsp_command *cmd, const float *envelope) {
    uint32_t B = s->block, n = 2 * B;
    uint32_t pos = s->pos = (s->pos + 1) % s->blocks;
    float step = (cmd->end_scale - cmd->begin_scale) / (float)B;
    for (uint32_t ch = 0; ch < s->channels; ch++) {
        cpx *w = s->work;
        for (uint32_t t = 0; t < B; t++) {
            w[t].re = in_frame(s, cmd->input, ch, t);
            w[t].im = 0;
        }
        memset(w + B, 0, sizeof(cpx) * B);
        fft_run(&s->plan, w, 0);
        cpx *hist = s->history + (size_t)ch * s->blocks * B;
        memcpy(hist + (size_t)pos * B, w, sizeof(cpx) * B);

        uint32_t irc = s->ir_channels == 2 ? ch : 0;
        const cpx *ir = s->ir + (size_t)irc * s->blocks * B;
        const uint16_t *cut = s->cutoff + (size_t)irc * s->blocks;
        cpx *acc = s->acc;
        memset(acc, 0, sizeof(cpx) * B);
        for (uint32_t q = 0; q < s->blocks; q++) {
            uint32_t bins = cut[q];
            if (!bins) continue;
            /* Gains per IR channel, each list padded to 16 bytes. */
            float g = envelope ? envelope[(size_t)irc * ((s->blocks + 3) & ~3u) + q] : 1.0f;
            if (g == 0.0f) continue;
            const cpx *x = hist + (size_t)((pos + s->blocks - q) % s->blocks) * B;
            const cpx *h = ir + (size_t)q * B;
            if (g == 1.0f) {
                for (uint32_t k = 0; k < bins; k++) {
                    acc[k].re += x[k].re * h[k].re - x[k].im * h[k].im;
                    acc[k].im += x[k].re * h[k].im + x[k].im * h[k].re;
                }
            } else {
                for (uint32_t k = 0; k < bins; k++) {
                    acc[k].re += g * (x[k].re * h[k].re - x[k].im * h[k].im);
                    acc[k].im += g * (x[k].re * h[k].im + x[k].im * h[k].re);
                }
            }
        }
        /* Hermitian spectrum of the real 2B-sample result; Nyquist = 0. */
        w[0] = acc[0];
        w[B].re = w[B].im = 0;
        for (uint32_t k = 1; k < B; k++) {
            w[k] = acc[k];
            w[n - k].re = acc[k].re;
            w[n - k].im = -acc[k].im;
        }
        fft_run(&s->plan, w, 1);
        float scale = 1.0f / (float)n;
        for (uint32_t t = 0; t < B; t++)
            *out_frame(s, cmd->output, ch, t) = w[B + t].re * scale * (cmd->begin_scale + (float)t * step);
    }
}

static void run_fft(xdsp_stream *s, const xdsp_command *cmd) {
    uint32_t B = s->block, half = B / 2;
    int polar = (s->options & XDSP_OPT_POLAR) != 0;
    cpx *w = s->work;
    if (s->type == XDSP_FFT) {
        for (uint32_t t = 0; t < B; t++) {
            w[t].re = cmd->input[t] * (cmd->multiplier ? cmd->multiplier[t] : 1.0f);
            w[t].im = 0;
        }
        fft_run(&s->plan, w, 0);
        for (uint32_t k = 0; k < half; k++) {
            if (polar) {
                cmd->output[2 * k] = sqrtf(w[k].re * w[k].re + w[k].im * w[k].im);
                cmd->output[2 * k + 1] = atan2f(w[k].im, w[k].re);
            } else {
                cmd->output[2 * k] = w[k].re;
                cmd->output[2 * k + 1] = w[k].im;
            }
        }
        return;
    }
    for (uint32_t k = 0; k < half; k++) {
        float a = cmd->input[2 * k], b = cmd->input[2 * k + 1];
        if (polar) {
            w[k].re = a * cosf(b);
            w[k].im = a * sinf(b);
        } else {
            w[k].re = a;
            w[k].im = b;
        }
        if (k) {
            w[B - k].re = w[k].re;
            w[B - k].im = -w[k].im;
        }
    }
    w[half].re = w[half].im = 0;
    fft_run(&s->plan, w, 1);
    float scale = 1.0f / (float)B;
    for (uint32_t t = 0; t < B; t++) cmd->output[t] = w[t].re * scale;
}

static HRESULT submit(void *handle, xdsp_command *cmd, const float *envelope, uint32_t *sequence, const char *api) {
    static int refuse = -1;
    if (refuse < 0) refuse = GetEnvironmentVariableA("VISPOT_XDSP_SUBMIT_FAIL", NULL, 0) != 0;
    if (refuse) {
        VS_LOG_ONCE_PER_POW2(g_log_submit, "chad: %s refused (VISPOT_XDSP_SUBMIT_FAIL diagnostics)", api);
        return E_FAIL;
    }
    if (!cmd || !sequence) return E_INVALIDARG;
    HRESULT hr = S_OK;
    AcquireSRWLockShared(&g_lock);
    xdsp_stream *s = find_stream(handle);
    if (!s || !cmd->input || !cmd->output || (envelope && s->type != XDSP_CONVOLUTION)) {
        hr = E_INVALIDARG;
    } else {
        AcquireSRWLockExclusive(&s->lock);
        if (s->status->result != S_OK) {
            hr = XDSP_E_DEVICE_FATAL_ERROR;
        } else {
            size_t frames = (size_t)s->block * (s->type == XDSP_CONVOLUTION ? s->channels : 1);
            if (!in_base(s->client, cmd->input, frames * 4) || !in_base(s->client, cmd->output, frames * 4))
                VS_LOG_ONCE_PER_POW2(g_log_range, "chad: %s buffers outside the registered base buffer (in=%p, out=%p,"
                                     " base=%p+%#x); processed anyway", api, cmd->input, cmd->output, s->client->base,
                                     s->client->length);
            uint32_t seq = ++s->sequence;
            s->status->last_submitted = seq;
            if (s->type == XDSP_CONVOLUTION) run_convolution(s, cmd, envelope);
            else run_fft(s, cmd);
            s->processed++;
            MemoryBarrier(); /* output before the completion the title polls */
            s->status->last_processed = seq;
            *sequence = seq;
            if (s->processed == 1)
                VS_LOG_ONCE_PER_POW2(g_log_submit, "chad: %s first command on stream %p (type %u, block %u) -> "
                                     "sequence 1 processed", api, (void *)s, s->type, s->block);
        }
        ReleaseSRWLockExclusive(&s->lock);
    }
    ReleaseSRWLockShared(&g_lock);
    if (FAILED(hr))
        VS_LOG_ONCE_PER_POW2(g_log_error, "chad: %s(%p, %p) -> %#lx", api, handle, (void *)cmd, (unsigned long)hr);
    return hr;
}

__declspec(dllexport) HRESULT WINAPI XDspSubmitCommand(void *handle, xdsp_command *cmd, uint32_t *sequence) {
    return submit(handle, cmd, NULL, sequence, "XDspSubmitCommand");
}

__declspec(dllexport) HRESULT WINAPI XDspSubmitCommandWithEnvelope(void *handle, xdsp_command *cmd, float *envelope,
                                                                  uint32_t *sequence) {
    return submit(handle, cmd, envelope, sequence, "XDspSubmitCommandWithEnvelope");
}
