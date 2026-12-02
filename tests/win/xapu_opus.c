/* xapu.dll Opus decode test (MIT OR Apache-2.0).
 * Encodes three 20 ms packets of a 440 Hz mono sine with libopus, then drives
 * xapu.dll the way the title does: XApuConnect (DecodeOpus) -> Activate ->
 * Process per packet (input copied into the connection's baseData) ->
 * XApuDequeueResult. Checks the 4-byte-packed command/result layout, the
 * result FIFO (XAPU_E_PENDING_RESULTS when empty) and packet output windows
 * against the complete PCM from an independent libopus decoder. It also
 * checks that unity-pitch ConvertPCM preserves the first stereo block.
 *
 * stereo_stream() replays the title's pattern on a whole stereo stream: the
 * first packet asks for first 312 (the encoder lookahead, i.e. pre-skip),
 * every later one for 960 frames, the last one truncates. The concatenated
 * output must have exactly the source length (nothing dropped or repeated),
 * match the reference decode sample for sample, keep L and R apart, and line
 * up with the source signal at lag 0. It then checks Reset (fresh decoder),
 * Disconnect refusing while a result is pending,
 * planar DecodeOpus output, ConvertPCM planar input/output midpoints and that
 * totalExecutionTime is in microseconds (GDKX XApuResult).
 *
 * Run: tests/win/build.sh && tests/win/run.sh xapu_opus  (or wine the .exe
 * with target/win64-dlls on WINEDLLPATH). */
#include <windows.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <opus/opus.h>

#pragma pack(push, 4)
typedef struct { uint32_t process_type, max_streams, max_queued, base_length, max_frames, options; } connect_in;
typedef struct { void *base_data; HANDLE event; } connect_out;
typedef struct { uint32_t type, stream, sequence, options; void *context; } command_id;
typedef struct { command_id id; uint32_t channels, init_length; void *init; float pitch; uint32_t proc_length; void *proc; } activate_cmd;
typedef struct { command_id id; float ramp, pitch; uint32_t first, frames, in_length; void *in; uint32_t max_out; void *out; } process_cmd;
typedef struct { command_id id; uint32_t state; uint64_t state_data, time; HRESULT error; uint32_t out_frames, out_length; void *out; float pitch; uint32_t in_length; void *in; } xapu_result;
#pragma pack(pop)

typedef HRESULT(WINAPI *connect_fn)(connect_in *, connect_out *, uint64_t *);
typedef HRESULT(WINAPI *enqueue_fn)(uint64_t, command_id *, uint32_t *);
typedef HRESULT(WINAPI *dequeue_fn)(uint64_t, xapu_result *);
typedef UINT(WINAPI *count_fn)(uint64_t, uint32_t *);
typedef HRESULT(WINAPI *disconnect_fn)(uint64_t);

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); return 1; } while (0)

static connect_fn xconnect;
static enqueue_fn enqueue;
static dequeue_fn dequeue;
static disconnect_fn disconnect;

enum { STREAM_PACKETS = 25, STREAM_FRAMES = STREAM_PACKETS * 960 - 312 - 517 /* last packet truncated */ };
static float source[STREAM_PACKETS * 960 * 2], decoded[STREAM_PACKETS * 960 * 2], reference_pcm[STREAM_PACKETS * 960 * 2];

static double correlate(const float *a, const float *b, int frames, int lag, int ca, int cb) {
    double ab = 0, aa = 0, bb = 0;
    for (int i = 0; i < frames; i++) {
        int j = i + lag;
        if (j < 0 || j >= frames) continue;
        double x = a[2 * i + ca], y = b[2 * j + cb];
        ab += x * y, aa += x * x, bb += y * y;
    }
    return aa > 0 && bb > 0 ? ab / sqrt(aa * bb) : 0;
}

static uint64_t now_us(void) {
    LARGE_INTEGER t, f;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    return (uint64_t)t.QuadPart * 1000000u / (uint64_t)f.QuadPart;
}

static int stereo_stream(void) {
    int err;
    OpusEncoder *enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &err);
    if (!enc) FAIL("stereo opus_encoder_create %d", err);
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(160000));
    opus_int32 lookahead = 0;
    opus_encoder_ctl(enc, OPUS_GET_LOOKAHEAD(&lookahead));
    if (lookahead != 312) FAIL("encoder lookahead %d, the title's pre-skip is 312", (int)lookahead);
    /* L: rising chirp 200 Hz -> 2 kHz at 0.5, R: falling chirp 3 kHz -> 600 Hz
     * at 0.25 (chirps have a single autocorrelation peak, so the lag search
     * cannot lock onto a whole period); silence after STREAM_FRAMES (the
     * encoder still needs lookahead frames of input past the end). */
    const double T = STREAM_FRAMES / 48000.0, PI = 3.14159265358979;
    for (int i = 0; i < STREAM_PACKETS * 960; i++) {
        int on = i < STREAM_FRAMES;
        double t = i / 48000.0;
        source[2 * i] = on ? (float)(0.5 * sin(2 * PI * (200 * t + 900 * t * t / T))) : 0.0f;
        source[2 * i + 1] = on ? (float)(0.25 * sin(2 * PI * (3000 * t - 1200 * t * t / T))) : 0.0f;
    }
    static unsigned char packets[STREAM_PACKETS][1500];
    int lengths[STREAM_PACKETS];
    /* Packet p encodes source frames [p*960, (p+1)*960); the decoder output is
     * that signal delayed by the lookahead, which the pre-skip removes. */
    for (int p = 0; p < STREAM_PACKETS; p++) {
        lengths[p] = opus_encode_float(enc, source + (size_t)p * 960 * 2, 960, packets[p], sizeof packets[p]);
        if (lengths[p] <= 0 || lengths[p] > 1008) FAIL("stereo opus_encode_float %d", lengths[p]);
    }
    opus_encoder_destroy(enc);

    OpusDecoder *ref = opus_decoder_create(48000, 2, &err);
    if (!ref) FAIL("stereo opus_decoder_create %d", err);
    for (int p = 0; p < STREAM_PACKETS; p++)
        if (opus_decode_float(ref, packets[p], lengths[p], reference_pcm + (size_t)p * 960 * 2, 960, 0) != 960)
            FAIL("stereo reference decode %d", p);

    enum { IN_BYTES = 1024, OUT_BYTES = 960 * 2 * 4 };
    connect_in in = {1 /* DecodeOpus */, 256, 2, 256 * (IN_BYTES + OUT_BYTES), 0, 1 /* DisableFifoOrdering */};
    connect_out out = {0};
    uint64_t h = 0;
    if (FAILED(xconnect(&in, &out, &h)) || !out.base_data) FAIL("stereo connect");
    uint8_t *input = out.base_data;
    float *output = (float *)(input + IN_BYTES);
    xapu_result r;
    const uint32_t stream = 7; /* any stream index, as the title spreads voices */
    activate_cmd a = {{1, stream, 0, 0, NULL}, 2, 0, NULL, 1.0f, 0, NULL};
    if (FAILED(enqueue(h, &a.id, NULL)) || FAILED(dequeue(h, &r)) || FAILED(r.error)) FAIL("stereo activate");

    uint32_t produced = 0;
    uint64_t exec_us = 0, wall0 = now_us();
    for (int p = 0; p < STREAM_PACKETS; p++) {
        uint32_t first = p == 0 ? 312 : 0, frames = 960;
        uint32_t left = STREAM_FRAMES - produced, expect = 960 - first < left ? 960 - first : left;
        if (p == STREAM_PACKETS - 1) frames = left; /* end-of-stream truncation */
        memcpy(input, packets[p], (size_t)lengths[p]);
        process_cmd c = {{3, stream, (uint32_t)p, 0, NULL}, 0, 1.0f, first, frames, (uint32_t)lengths[p], input,
                         OUT_BYTES, output};
        if (FAILED(enqueue(h, &c.id, NULL)) || FAILED(dequeue(h, &r)) || FAILED(r.error))
            FAIL("stereo process %d (error %#lx)", p, (unsigned long)r.error);
        if (r.out_frames != expect || r.out_length != expect * 8 || r.state != 0 || r.state_data != 0)
            FAIL("stereo packet %d: %u frames (state %#x), expected %u", p, r.out_frames, r.state, expect);
        memcpy(decoded + (size_t)produced * 2, output, (size_t)r.out_frames * 8);
        produced += r.out_frames;
        exec_us += r.time;
    }
    uint64_t wall = now_us() - wall0;
    if (produced != STREAM_FRAMES) FAIL("stereo stream produced %u frames, source has %u", produced, STREAM_FRAMES);
    /* Sample-exact against the reference decode with the pre-skip removed. */
    for (uint32_t i = 0; i < 2 * STREAM_FRAMES; i++)
        if (fabsf(decoded[i] - reference_pcm[312 * 2 + i]) > 1e-6f)
            FAIL("stereo sample %u (frame %u ch %u) differs from reference", i, i / 2, i % 2);
    /* Lined up with the source: best lag 0 and channels not swapped. */
    for (int ch = 0; ch < 2; ch++) {
        int best = 0;
        double best_c = -2;
        for (int lag = -400; lag <= 400; lag++) {
            double c = correlate(source, decoded, STREAM_FRAMES, lag, ch, ch);
            if (c > best_c) best_c = c, best = lag;
        }
        double cross = fabs(correlate(source, decoded, STREAM_FRAMES, 0, ch, 1 - ch));
        if (best != 0 || best_c < 0.95 || cross > 0.1)
            FAIL("stereo ch%d: best lag %d (corr %.4f), cross-channel corr %.4f", ch, best, best_c, cross);
    }
    /* totalExecutionTime is microseconds: it cannot exceed the wall time. */
    if (exec_us > wall + STREAM_PACKETS)
        FAIL("totalExecutionTime sums to %llu over %llu us wall: not microseconds", (unsigned long long)exec_us,
             (unsigned long long)wall);

    /* Reset (no options) returns the stream to its activated state, so the
     * next packet decodes as on a fresh decoder. */
    command_id reset = {5 /* Reset */, stream, 0, 0, NULL};
    if (FAILED(enqueue(h, &reset, NULL)) || FAILED(dequeue(h, &r)) || FAILED(r.error)) FAIL("reset");
    OpusDecoder *fresh = opus_decoder_create(48000, 2, &err);
    float want[960 * 2];
    if (!fresh || opus_decode_float(fresh, packets[5], lengths[5], want, 960, 0) != 960) FAIL("fresh decode");
    opus_decoder_destroy(fresh);
    memcpy(input, packets[5], (size_t)lengths[5]);
    process_cmd c = {{3, stream, 99, 0, NULL}, 0, 1.0f, 0, UINT32_MAX, (uint32_t)lengths[5], input, OUT_BYTES, output};
    if (FAILED(enqueue(h, &c.id, NULL)) || FAILED(dequeue(h, &r)) || FAILED(r.error) || r.out_frames != 960)
        FAIL("process after reset");
    for (int i = 0; i < 960 * 2; i++)
        if (fabsf(output[i] - want[i]) > 1e-6f) FAIL("reset did not reset the decoder (sample %d)", i);
    command_id d = {2, stream, 0, 0, NULL};
    if (FAILED(enqueue(h, &d, NULL))) FAIL("stereo deactivate");
    if (disconnect(h) != (HRESULT)0x8AC81001) FAIL("disconnect with a result pending must fail");
    if (FAILED(dequeue(h, &r)) || FAILED(disconnect(h))) FAIL("stereo teardown");

    /* DeinterleavedOutput (4) for DecodeOpus: R starts at outputFrameCount. */
    in.options = 4;
    if (FAILED(xconnect(&in, &out, &h))) FAIL("planar connect");
    input = out.base_data;
    output = (float *)(input + IN_BYTES);
    if (FAILED(enqueue(h, &a.id, NULL)) || FAILED(dequeue(h, &r)) || FAILED(r.error)) FAIL("planar activate");
    memcpy(input, packets[0], (size_t)lengths[0]);
    c = (process_cmd){{3, stream, 0, 0, NULL}, 0, 1.0f, 312, 960, (uint32_t)lengths[0], input, OUT_BYTES, output};
    if (FAILED(enqueue(h, &c.id, NULL)) || FAILED(dequeue(h, &r)) || FAILED(r.error) || r.out_frames != 648)
        FAIL("planar process");
    for (int i = 0; i < 648; i++)
        if (output[i] != reference_pcm[2 * (312 + i)] || output[648 + i] != reference_pcm[2 * (312 + i) + 1])
            FAIL("planar DecodeOpus frame %d", i);
    if (FAILED(disconnect(h))) FAIL("planar disconnect");
    opus_decoder_destroy(ref);
    printf("stereo stream: %u frames, pre-skip 312, %d packets, decode %llu us CPU for %.2f s of audio\n",
           produced, STREAM_PACKETS, (unsigned long long)exec_us, STREAM_FRAMES / 48000.0);
    return 0;
}

int main(void) {
    HMODULE x = LoadLibraryA("xapu.dll");
    if (!x) FAIL("LoadLibrary(xapu.dll) %lu", GetLastError());
    xconnect = (connect_fn)(void *)GetProcAddress(x, "XApuConnect");
    enqueue = (enqueue_fn)(void *)GetProcAddress(x, "XApuEnqueueCommand");
    dequeue = (dequeue_fn)(void *)GetProcAddress(x, "XApuDequeueResult");
    count_fn count = (count_fn)(void *)GetProcAddress(x, "XApuGetResultCount");
    disconnect = (disconnect_fn)(void *)GetProcAddress(x, "XApuDisconnect");
    if (!xconnect || !enqueue || !dequeue || !count || !disconnect) FAIL("missing exports");

    int err;
    OpusEncoder *enc = opus_encoder_create(48000, 1, OPUS_APPLICATION_AUDIO, &err);
    if (!enc) FAIL("opus_encoder_create %d", err);
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(64000));
    unsigned char packets[3][1024];
    int lengths[3];
    float pcm[960];
    for (int p = 0; p < 3; p++) {
        for (int i = 0; i < 960; i++) pcm[i] = 0.5f * sinf(2.0f * 3.14159265f * 440.0f * (float)(p * 960 + i) / 48000.0f);
        lengths[p] = opus_encode_float(enc, pcm, 960, packets[p], sizeof packets[p]);
        if (lengths[p] <= 0) FAIL("opus_encode_float %d", lengths[p]);
    }
    opus_encoder_destroy(enc);

    connect_in in = {1 /* DecodeOpus */, 1, 4, 1024 + 3840, 0, 0};
    connect_out out = {0};
    uint64_t h = 0;
    if (FAILED(xconnect(&in, &out, &h)) || !h || !out.base_data) FAIL("XApuConnect");
    uint8_t *input = out.base_data;
    float *output = (float *)(input + 1024);
    xapu_result r;
    if (dequeue(h, &r) != (HRESULT)0x8AC81001) FAIL("empty queue should return XAPU_E_PENDING_RESULTS");

    activate_cmd a = {{1 /* Activate */, 0, 0, 0, NULL}, 1, 0, NULL, 1.0f, 0, NULL};
    if (FAILED(enqueue(h, &a.id, NULL)) || FAILED(dequeue(h, &r)) || r.id.type != 1 || FAILED(r.error))
        FAIL("activate");

    OpusDecoder *reference = opus_decoder_create(48000, 1, &err);
    if (!reference) FAIL("opus_decoder_create %d", err);
    const uint32_t first[] = {0, 960, 64};
    const uint32_t requested[] = {UINT32_MAX, UINT32_MAX, 384};
    const uint32_t expected[] = {960, 0, 384};
    uint32_t frames = 0;
    for (int p = 0; p < 3; p++) {
        if (opus_decode_float(reference, packets[p], lengths[p], pcm, 960, 0) != 960)
            FAIL("reference decode %d", p);
        memcpy(input, packets[p], (size_t)lengths[p]);
        memset(output, 0, 3840);
        process_cmd c = {{3 /* Process */, 0, (uint32_t)p, 0, NULL}, 0, 1.0f, first[p], requested[p],
                         (uint32_t)lengths[p], input, 3840, output};
        uint32_t total = 0;
        if (FAILED(enqueue(h, &c.id, &total)) || total != (uint32_t)p + 2) FAIL("process %d enqueue", p);
        if (count(h, NULL) != 1) FAIL("result count after process %d", p);
        if (FAILED(dequeue(h, &r)) || FAILED(r.error) || r.id.sequence != (uint32_t)p || r.out != output ||
            r.in != input || r.in_length != (uint32_t)lengths[p] || r.state != 0)
            FAIL("process %d result (error %#lx, state %#x)", p, (unsigned long)r.error, r.state);
        if (r.out_frames != expected[p] || r.out_length != expected[p] * sizeof(float))
            FAIL("process %d returned %u frames and %u bytes, expected %u frames", p, r.out_frames,
                 r.out_length, expected[p]);
        for (uint32_t i = 0; i < r.out_frames; i++)
            if (fabsf(output[i] - pcm[first[p] + i]) > 1e-6f)
                FAIL("process %d frame %u differs from full packet decode", p, i);
        if (!expected[p] && output[0] != 0.0f) FAIL("preroll wrote output");
        frames += r.out_frames;
    }
    opus_decoder_destroy(reference);

    command_id d = {2 /* Deactivate */, 0, 0, 0, NULL};
    if (FAILED(enqueue(h, &d, NULL)) || FAILED(dequeue(h, &r)) || r.id.type != 2) FAIL("deactivate");
    if (FAILED(disconnect(h))) FAIL("disconnect");

    enum { PCM_FRAMES = 512, PCM_CHANNELS = 2, PCM_BYTES = PCM_FRAMES * PCM_CHANNELS * sizeof(float) };
    in = (connect_in){3 /* ConvertPCM */, 1, 4, 2 * PCM_BYTES, PCM_FRAMES, 0};
    if (FAILED(xconnect(&in, &out, &h)) || !out.base_data) FAIL("connect PCM");
    a.channels = PCM_CHANNELS;
    if (FAILED(enqueue(h, &a.id, NULL)) || FAILED(dequeue(h, &r)) || FAILED(r.error))
        FAIL("activate PCM");
    float *stereo = out.base_data;
    output = stereo + PCM_FRAMES * PCM_CHANNELS;
    for (int frame = 0; frame < PCM_FRAMES; frame++) {
        stereo[2 * frame] = (float)frame / PCM_FRAMES;
        stereo[2 * frame + 1] = -stereo[2 * frame];
    }
    process_cmd c = {{3 /* Process */, 0, 0, 0, NULL}, 0, 1.0f, 0, PCM_FRAMES, PCM_BYTES,
                     stereo, PCM_BYTES, output};
    if (FAILED(enqueue(h, &c.id, NULL)) || FAILED(dequeue(h, &r)) || FAILED(r.error) ||
        !(r.state & 1 /* OutputReady */) || r.out_frames != PCM_FRAMES || r.out_length != PCM_BYTES ||
        memcmp(stereo, output, PCM_BYTES) != 0)
        FAIL("unity-pitch conversion must preserve all PCM frames and both channels");
    if (FAILED(disconnect(h))) FAIL("disconnect PCM");

    /* ConvertPCM planar in and out (DeinterleavedInput 2 | DeinterleavedOutput
     * 4): input R starts at inputDataLength / 2, output R at
     * maxFrameCountPerOutput even for a shorter (flushed) block. */
    enum { HALF = PCM_FRAMES / 2 };
    in = (connect_in){3, 1, 4, 2 * PCM_BYTES, PCM_FRAMES, 2 | 4};
    if (FAILED(xconnect(&in, &out, &h))) FAIL("connect planar PCM");
    if (FAILED(enqueue(h, &a.id, NULL)) || FAILED(dequeue(h, &r)) || FAILED(r.error)) FAIL("activate planar PCM");
    float *planar = out.base_data;
    output = planar + PCM_FRAMES * PCM_CHANNELS;
    for (int f = 0; f < HALF; f++) planar[f] = (float)f, planar[HALF + f] = -(float)f - 1;
    memset(output, 0, PCM_BYTES);
    c = (process_cmd){{3, 0, 0, 2 /* Flush */, NULL}, 0, 1.0f, 0, HALF, HALF * PCM_CHANNELS * sizeof(float),
                      planar, PCM_BYTES, output};
    if (FAILED(enqueue(h, &c.id, NULL)) || FAILED(dequeue(h, &r)) || FAILED(r.error) || r.out_frames != HALF ||
        !(r.state & 1) || (uint16_t)(r.state_data >> 16) != HALF || (uint16_t)r.state_data != 0)
        FAIL("planar PCM result (%u frames, state %#x, stateData %#llx)", r.out_frames, r.state,
             (unsigned long long)r.state_data);
    for (int f = 0; f < HALF; f++)
        if (output[f] != (float)f || output[PCM_FRAMES + f] != -(float)f - 1)
            FAIL("planar PCM frame %d: L %g R %g", f, output[f], output[PCM_FRAMES + f]);
    if (FAILED(disconnect(h))) FAIL("disconnect planar PCM");

    if (stereo_stream()) return 1;

    printf("PASS xapu opus: %u frames match reference packet windows\n", frames);
    return 0;
}
