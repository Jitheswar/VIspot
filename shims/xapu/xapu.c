/* xapu shim (MIT OR Apache-2.0), clean-room against the GDKX XAPU reference.
 *
 * XAPU is the console's audio processing unit command channel: Opus decoding
 * (DecodeOpus), Opus decoding plus sample-rate conversion (DecodeConvertOpus)
 * and PCM rate conversion (ConvertPCM). There is no such unit here, so commands
 * run synchronously in XApuEnqueueCommand with libopus (BSD-3-Clause, built by
 * third_party/opus/build-opus.sh) and their results wait in a FIFO until the
 * title dequeues them, as the hardware's result queue would.
 *
 * Title evidence: XApuConnect(&DAT_149ae9890, &DAT_149ae98a8, &DAT_149ae8960)
 * from 0x1443aee50; Process commands from 0x144f20932, polled results.
 *
 * Packet windows (GDKX XApuDecodeConvertCommand): Opus is decoded whole, so
 * the decoder state always advances; firstFrameIndex frames are then dropped
 * (preroll and the stream's pre-skip) and frameCount truncates what follows
 * (0xFFFFFFFF: no truncation). The title uses DecodeOpus only: it asks for
 * first 312 on a stream's first packet and 960 frames thereafter.
 *
 * Not modelled: pitch (sample-rate conversion runs at pitch 1.0). Execution
 * time is the CPU decode time in microseconds. */
#include "vispot_shim.h"
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <opus/opus.h>

#define XAPU_E_QUEUE_FULL ((HRESULT)0x8AC81000)
#define XAPU_E_PENDING_RESULTS ((HRESULT)0x8AC81001)
#define XAPU_E_INVALID_COMMAND ((HRESULT)0x8AC81002)
#define XAPU_E_INVALID_STREAM_INDEX ((HRESULT)0x8AC81003)
#define XAPU_E_ALREADY_ACTIVE ((HRESULT)0x8AC81005)
#define XAPU_E_BUFFER_TOO_SMALL ((HRESULT)0x8AC81006)
#define XAPU_E_PROCESSING_ERROR ((HRESULT)0x8AC81007)
#define XAPU_E_BAD_OPUS_PACKET ((HRESULT)0x8AC81008)

enum { PT_DECODE_OPUS = 1, PT_DECODE_CONVERT_OPUS = 2, PT_CONVERT_PCM = 3 };
enum { CMD_ACTIVATE = 1, CMD_DEACTIVATE = 2, CMD_PROCESS = 3, CMD_NOTIFY = 4, CMD_RESET = 5 };
enum { OPT_SIGNAL = 1, OPT_FLUSH = 2, OPT_DECODER = 4 };
enum { ST_OUTPUT_READY = 1, ST_NEED_MORE_INPUT = 2, ST_MORE_OUTPUT = 4 };
/* XApuConnectOptions: the reference lists DisableFifoOrdering (1), then
 * DeinterleavedInput, DeinterleavedOutput, EnableResultReadyEvent. */
enum { CO_DEINTERLEAVED_INPUT = 2, CO_DEINTERLEAVED_OUTPUT = 4 };

/* The title's xapu.h structures are 4-byte packed: a Process command's
 * inputData pointer sits at +44, right after inputDataLength (a naturally
 * aligned read at +48 got its upper half plus maxOutputDataLength). */
#pragma pack(push, 4)
typedef struct {
    uint32_t process_type, max_streams, max_queued_per_stream, base_length, max_frames_per_output, options;
} connect_in;
typedef struct {
    void *base_data;
    HANDLE result_ready;
} connect_out;
typedef struct {
    uint32_t type, stream, sequence, options;
    void *context;
} command_id;
typedef struct {
    command_id id;
    uint32_t channels, init_length;
    void *init_data;
    float start_pitch;
    uint32_t processing_length;
    void *processing_buffer;
} activate_cmd;
typedef struct {
    command_id id;
    float pitch_ramp, target_pitch;
    uint32_t first_frame, frame_count, input_length;
    void *input;
    uint32_t max_output_length;
    void *output;
} process_cmd;
typedef struct {
    command_id id;
    uint32_t state;
    uint64_t state_data, execution_time;
    HRESULT error;
    uint32_t output_frames, output_length;
    void *output;
    float pitch;
    uint32_t input_length;
    void *input;
} xapu_result;
#pragma pack(pop)
_Static_assert(sizeof(command_id) == 24, "XApuCommandId");
_Static_assert(offsetof(process_cmd, input) == 44 && sizeof(process_cmd) == 64, "XApuDecodeConvertCommand");
_Static_assert(offsetof(activate_cmd, processing_buffer) == 48, "XApuDecodeConvertActivateCommand");
_Static_assert(sizeof(xapu_result) == 80, "XApuResult");

#define MAX_STREAMS 256
#define PCM_MAX (48000 * 2) /* buffered decoded frames per stream (1 s stereo) */
typedef struct {
    int active, channels;
    OpusDecoder *dec;
    float pcm[PCM_MAX]; /* interleaved, pcm_frames frames */
    uint32_t pcm_frames;
} stream;
typedef struct {
    uint32_t magic;
    connect_in in;
    void *base;
    HANDLE event;
    stream *streams;
    xapu_result *ring;
    uint32_t cap, head, count;
    uint32_t total_commands, total_results;
    /* CPU-cost window for the periodic stats log (under lock). */
    uint64_t win_start_ms, win_us, win_packets, win_frames, win_dequeues, win_empty;
    DWORD win_tid;
    uint64_t win_thread_cpu_us;
    CRITICAL_SECTION lock;
} xapu;
#define XAPU_MAGIC 0x55504158u

static xapu *from_handle(uint64_t h) {
    xapu *x = (xapu *)(uintptr_t)h;
    return x && x->magic == XAPU_MAGIC ? x : NULL;
}

__declspec(dllexport) HRESULT WINAPI XApuConnect(connect_in *in, connect_out *out, uint64_t *handle) {
    if (!in || !out || !handle) return E_INVALIDARG;
    if (in->process_type < PT_DECODE_OPUS || in->process_type > PT_CONVERT_PCM || !in->max_streams ||
        in->max_streams > MAX_STREAMS)
        return E_INVALIDARG;
    xapu *x = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *x);
    if (!x) return E_OUTOFMEMORY;
    x->magic = XAPU_MAGIC;
    x->in = *in;
    x->cap = in->max_streams * (in->max_queued_per_stream ? in->max_queued_per_stream : 1) + 16;
    x->base = in->base_length ? VirtualAlloc(NULL, in->base_length, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) : NULL;
    x->streams = VirtualAlloc(NULL, sizeof(stream) * in->max_streams, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    x->ring = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(xapu_result) * x->cap);
    x->event = CreateEventA(NULL, FALSE, FALSE, NULL);
    if ((in->base_length && !x->base) || !x->streams || !x->ring) {
        if (x->base) VirtualFree(x->base, 0, MEM_RELEASE);
        if (x->streams) VirtualFree(x->streams, 0, MEM_RELEASE);
        if (x->ring) HeapFree(GetProcessHeap(), 0, x->ring);
        if (x->event) CloseHandle(x->event);
        HeapFree(GetProcessHeap(), 0, x);
        return E_OUTOFMEMORY;
    }
    InitializeCriticalSection(&x->lock);
    out->base_data = x->base;
    out->result_ready = x->event;
    *handle = (uint64_t)(uintptr_t)x;
    vs_log("xapu: XApuConnect(type %u, streams %u, queued/stream %u, base %u B, max frames/output %u, options %#x) "
           "-> base %p event %p handle %p",
           in->process_type, in->max_streams, in->max_queued_per_stream, in->base_length, in->max_frames_per_output,
           in->options, x->base, x->event, (void *)x);
    return S_OK;
}

static void stream_reset(stream *s) {
    if (s->dec) opus_decoder_destroy(s->dec);
    memset(s, 0, offsetof(stream, pcm));
    s->pcm_frames = 0;
}

__declspec(dllexport) HRESULT WINAPI XApuDisconnect(uint64_t handle) {
    xapu *x = from_handle(handle);
    if (!x) return E_INVALIDARG;
    /* GDKX XAPU overview: Disconnect refuses while results wait to be picked up. */
    EnterCriticalSection(&x->lock);
    uint32_t pending = x->count;
    LeaveCriticalSection(&x->lock);
    if (pending) {
        vs_log("xapu: XApuDisconnect with %u results not dequeued -> XAPU_E_PENDING_RESULTS", pending);
        return XAPU_E_PENDING_RESULTS;
    }
    for (uint32_t i = 0; i < x->in.max_streams; i++) stream_reset(&x->streams[i]);
    x->magic = 0;
    DeleteCriticalSection(&x->lock);
    if (x->base) VirtualFree(x->base, 0, MEM_RELEASE);
    VirtualFree(x->streams, 0, MEM_RELEASE);
    HeapFree(GetProcessHeap(), 0, x->ring);
    CloseHandle(x->event);
    HeapFree(GetProcessHeap(), 0, x);
    return S_OK;
}

/* Copies up to `frames` buffered frames to out (interleaved or planar).
 * Planar output (GDKX XApuDecodeConvertCommand::outputData): DecodeOpus puts
 * the right channel right after the left one's outputFrameCount frames; the
 * converting types put it at maxFrameCountPerOutput, whatever was produced. */
static uint32_t drain(xapu *x, stream *s, void *out, uint32_t max_bytes, uint32_t frames) {
    uint32_t ch = (uint32_t)s->channels, fit = max_bytes / (ch * sizeof(float));
    uint32_t n = s->pcm_frames < frames ? s->pcm_frames : frames;
    if (n > fit) n = fit;
    if (!n || !out) return 0;
    float *o = out;
    if (x->in.options & CO_DEINTERLEAVED_OUTPUT && ch > 1) {
        uint32_t stride = n;
        if (x->in.process_type != PT_DECODE_OPUS && x->in.max_frames_per_output > n &&
            x->in.max_frames_per_output <= fit)
            stride = x->in.max_frames_per_output;
        for (uint32_t c = 0; c < ch; c++)
            for (uint32_t f = 0; f < n; f++) o[c * stride + f] = s->pcm[f * ch + c];
    } else {
        memcpy(o, s->pcm, (size_t)n * ch * sizeof(float));
    }
    memmove(s->pcm, s->pcm + (size_t)n * ch, (size_t)(s->pcm_frames - n) * ch * sizeof(float));
    s->pcm_frames -= n;
    return n;
}

/* XApuResult::stateData as uint16_t[4] (converting types only): [0] converted
 * frames stored, [1] input frames converted by this command. At unity pitch
 * the converter's input and output frames are the same. */
static uint64_t state_data(uint32_t stored, uint32_t converted) {
    return (uint64_t)(uint16_t)stored | (uint64_t)(uint16_t)converted << 16;
}

static uint64_t thread_cpu_us(void) {
    FILETIME created, exited, kernel, user;
    if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) return 0;
    return ((((ULONGLONG)user.dwHighDateTime << 32) | user.dwLowDateTime) +
            (((ULONGLONG)kernel.dwHighDateTime << 32) | kernel.dwLowDateTime)) / 10;
}

static HRESULT run(xapu *x, const command_id *id, xapu_result *r) {
    if (id->stream >= x->in.max_streams) return XAPU_E_INVALID_STREAM_INDEX;
    stream *s = &x->streams[id->stream];
    switch (id->type) {
    case CMD_ACTIVATE: {
        const activate_cmd *a = (const activate_cmd *)id;
        if (s->active) return XAPU_E_ALREADY_ACTIVE;
        if (a->channels < 1 || a->channels > 2) return E_INVALIDARG;
        int err = OPUS_OK;
        if (x->in.process_type != PT_CONVERT_PCM && !(s->dec = opus_decoder_create(48000, (int)a->channels, &err)))
            return XAPU_E_PROCESSING_ERROR;
        s->active = 1;
        s->channels = (int)a->channels;
        r->pitch = a->start_pitch;
        return S_OK;
    }
    case CMD_DEACTIVATE:
        stream_reset(s);
        return S_OK;
    case CMD_RESET:
        /* GDKX XApuCommandType::Reset returns the stream to its activated
         * state: decoder and buffered frames. The Decoder option (honoured
         * for DecodeConvertOpus only) resets just the decoder and keeps the
         * decoded frames still waiting for the converter. */
        if (s->dec) opus_decoder_ctl(s->dec, OPUS_RESET_STATE);
        if (!(id->options & OPT_DECODER) || x->in.process_type != PT_DECODE_CONVERT_OPUS) s->pcm_frames = 0;
        return S_OK;
    case CMD_NOTIFY:
        return S_OK;
    case CMD_PROCESS: {
        const process_cmd *p = (const process_cmd *)id;
        if (!s->active) return XAPU_E_INVALID_STREAM_INDEX;
        r->input = p->input;
        r->input_length = p->input_length;
        r->pitch = p->target_pitch;
        uint32_t ch = (uint32_t)s->channels, added = 0;
        if (p->input && p->input_length) {
            uint32_t room = PCM_MAX / ch - s->pcm_frames;
            float *dst = s->pcm + (size_t)s->pcm_frames * ch;
            int got;
            if (x->in.process_type == PT_CONVERT_PCM) {
                uint32_t in_frames = (uint32_t)(p->input_length / (ch * sizeof(float)));
                got = (int)(in_frames < room ? in_frames : room);
                if (x->in.options & CO_DEINTERLEAVED_INPUT && ch > 1) {
                    /* Channel c starts at inputData + c * inputDataLength / ch. */
                    const float *in = p->input;
                    for (uint32_t c = 0; c < ch; c++)
                        for (int f = 0; f < got; f++) dst[(size_t)f * ch + c] = in[c * in_frames + (uint32_t)f];
                } else {
                    memcpy(dst, p->input, (size_t)got * ch * sizeof(float));
                }
            } else {
                got = opus_decode_float(s->dec, p->input, (opus_int32)p->input_length, dst, (int)room, 0);
                if (got < 0) return XAPU_E_BAD_OPUS_PACKET;
                /* The caller supplies the packet's output window, including
                 * any preroll skip. Always decode to advance the codec state. */
                uint32_t first = p->first_frame < (uint32_t)got ? p->first_frame : (uint32_t)got;
                got -= (int)first;
                if (p->frame_count < (uint32_t)got) got = (int)p->frame_count;
                if (first && got)
                    memmove(dst, dst + (size_t)first * ch, (size_t)got * ch * sizeof(float));
            }
            s->pcm_frames += (uint32_t)got;
            added = (uint32_t)got;
        }
        uint32_t want = p->frame_count;
        if (x->in.process_type == PT_DECODE_OPUS) {
            /* Plain decode returns the selected packet window. */
            if ((uint64_t)s->pcm_frames * ch * sizeof(float) > p->max_output_length) {
                s->pcm_frames = 0;
                return XAPU_E_BUFFER_TOO_SMALL;
            }
            want = s->pcm_frames;
        } else if (x->in.max_frames_per_output && want > x->in.max_frames_per_output) {
            want = x->in.max_frames_per_output;
        }
        if (x->in.process_type != PT_DECODE_OPUS && !(p->id.options & OPT_FLUSH) && s->pcm_frames < want &&
            want != 0xffffffffu) {
            /* Not enough for the requested block yet: ask for more input. */
            r->state = ST_NEED_MORE_INPUT;
            r->state_data = state_data(s->pcm_frames, added);
            return S_OK;
        }
        uint32_t n = drain(x, s, p->output, p->max_output_length, want);
        r->output = p->output;
        r->output_frames = n;
        r->output_length = n * ch * sizeof(float);
        if (x->in.process_type != PT_DECODE_OPUS) {
            r->state = (n ? ST_OUTPUT_READY : 0) | (s->pcm_frames ? ST_MORE_OUTPUT : ST_NEED_MORE_INPUT);
            r->state_data = state_data(s->pcm_frames, added);
        }
        return S_OK;
    }
    default:
        return XAPU_E_INVALID_COMMAND;
    }
}

__declspec(dllexport) HRESULT WINAPI XApuEnqueueCommand(uint64_t handle, command_id *id, uint32_t *total) {
    xapu *x = from_handle(handle);
    if (!x || !id) return E_INVALIDARG;
    uint32_t output_frames = 0;
    EnterCriticalSection(&x->lock);
    HRESULT hr = S_OK;
    if (x->count >= x->cap) {
        hr = XAPU_E_QUEUE_FULL;
    } else {
        LARGE_INTEGER t0, t1;
        QueryPerformanceCounter(&t0);
        xapu_result *r = &x->ring[(x->head + x->count) % x->cap];
        memset(r, 0, sizeof *r);
        r->id = *id;
        r->error = run(x, id, r);
        output_frames = r->output_frames;
        QueryPerformanceCounter(&t1);
        static LARGE_INTEGER freq;
        if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
        uint64_t us = (uint64_t)(t1.QuadPart - t0.QuadPart) * 1000000u / (uint64_t)freq.QuadPart;
        r->execution_time = us; /* GDKX XApuResult::totalExecutionTime is in microseconds */
        if (id->type == CMD_PROCESS) {
            uint64_t now = GetTickCount64();
            if (!x->win_start_ms) {
                x->win_start_ms = now;
                x->win_tid = GetCurrentThreadId();
                x->win_thread_cpu_us = thread_cpu_us();
            }
            x->win_us += us;
            x->win_packets++;
            x->win_frames += r->output_frames;
            if (now - x->win_start_ms >= 10000) {
                /* Whole-channel decode cost (share of one core), how often the
                 * title polled an empty result queue (a busy-wait shows up as
                 * a huge count) and the CPU use of the enqueuing thread. */
                uint64_t span = now - x->win_start_ms, cpu = thread_cpu_us();
                double thread_pct = GetCurrentThreadId() == x->win_tid
                                        ? (double)(cpu - x->win_thread_cpu_us) / 10.0 / (double)span : -1.0;
                vs_log("xapu: %llu packets, %llu output frames (%.2f s of 48 kHz audio) decoded in %.1f ms CPU "
                       "over %.1f s wall (%.3f%% of one core); %llu dequeues (%llu empty); enqueuing thread "
                       "%04lx at %.1f%% CPU",
                       (unsigned long long)x->win_packets, (unsigned long long)x->win_frames,
                       (double)x->win_frames / 48000.0, (double)x->win_us / 1000.0, (double)span / 1000.0,
                       (double)x->win_us / 10.0 / (double)span, (unsigned long long)x->win_dequeues,
                       (unsigned long long)x->win_empty, x->win_tid, thread_pct);
                x->win_start_ms = now;
                x->win_tid = GetCurrentThreadId();
                x->win_thread_cpu_us = cpu;
                x->win_us = x->win_packets = x->win_frames = x->win_dequeues = x->win_empty = 0;
            }
        }
        x->count++;
        x->total_commands++;
        if (total) *total = x->total_commands;
        static volatile LONG logged;
        if (FAILED(r->error) && InterlockedIncrement(&logged) <= 16)
            vs_log("xapu: command type %u stream %u seq %u -> %#lx", id->type, id->stream, id->sequence,
                   (unsigned long)r->error);
    }
    LeaveCriticalSection(&x->lock);
    if (SUCCEEDED(hr) && (id->options & OPT_SIGNAL)) SetEvent(x->event);
    static volatile LONG calls;
    LONG call = InterlockedIncrement(&calls);
    if (vs_should_log(call)) {
        long long cpu_us = (long long)thread_cpu_us();
        const process_cmd *process = id->type == CMD_PROCESS ? (const process_cmd *)id : NULL;
        vs_log("xapu: XApuEnqueueCommand #%ld (type %u stream %u seq %u options %#x) -> %#lx "
               "at %llu ms, caller CPU %lld us, first %u requested %u output %u frames",
               call, id->type, id->stream, id->sequence, id->options, (unsigned long)hr, GetTickCount64(), cpu_us,
               process ? process->first_frame : 0, process ? process->frame_count : 0, output_frames);
    }
    return hr;
}

__declspec(dllexport) HRESULT WINAPI XApuDequeueResult(uint64_t handle, xapu_result *out) {
    xapu *x = from_handle(handle);
    if (!x || !out) return E_INVALIDARG;
    EnterCriticalSection(&x->lock);
    HRESULT hr = XAPU_E_PENDING_RESULTS;
    x->win_dequeues++;
    if (!x->count) x->win_empty++;
    if (x->count) {
        *out = x->ring[x->head];
        x->head = (x->head + 1) % x->cap;
        x->count--;
        x->total_results++;
        hr = S_OK;
    }
    LeaveCriticalSection(&x->lock);
    return hr;
}

__declspec(dllexport) UINT WINAPI XApuGetResultCount(uint64_t handle, uint32_t *total) {
    xapu *x = from_handle(handle);
    if (!x) return 0;
    EnterCriticalSection(&x->lock);
    UINT n = x->count;
    if (total) *total = x->total_results + x->count;
    LeaveCriticalSection(&x->lock);
    return n;
}
