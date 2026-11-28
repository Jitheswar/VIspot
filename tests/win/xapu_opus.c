/* xapu.dll Opus decode test (MIT OR Apache-2.0).
 * Encodes three 20 ms packets of a 440 Hz mono sine with libopus, then drives
 * xapu.dll the way the title does: XApuConnect (DecodeOpus) -> Activate ->
 * Process per packet (input copied into the connection's baseData) ->
 * XApuDequeueResult. Checks the 4-byte-packed command/result layout, the
 * result FIFO (XAPU_E_PENDING_RESULTS when empty), the stream's priming skip
 * and that the decoded audio is the sine. */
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

int main(void) {
    HMODULE x = LoadLibraryA("xapu.dll");
    if (!x) FAIL("LoadLibrary(xapu.dll) %lu", GetLastError());
    connect_fn xconnect = (connect_fn)(void *)GetProcAddress(x, "XApuConnect");
    enqueue_fn enqueue = (enqueue_fn)(void *)GetProcAddress(x, "XApuEnqueueCommand");
    dequeue_fn dequeue = (dequeue_fn)(void *)GetProcAddress(x, "XApuDequeueResult");
    count_fn count = (count_fn)(void *)GetProcAddress(x, "XApuGetResultCount");
    disconnect_fn disconnect = (disconnect_fn)(void *)GetProcAddress(x, "XApuDisconnect");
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

    uint32_t frames = 0;
    double dot = 0, ref = 0, energy = 0;
    for (int p = 0; p < 3; p++) {
        memcpy(input, packets[p], (size_t)lengths[p]);
        process_cmd c = {{3 /* Process */, 0, (uint32_t)p, 0, NULL}, 0, 1.0f, 0, 0xffffffffu, (uint32_t)lengths[p],
                         input, 3840, output};
        uint32_t total = 0;
        if (FAILED(enqueue(h, &c.id, &total)) || total != (uint32_t)p + 2) FAIL("process %d enqueue", p);
        if (count(h, NULL) != 1) FAIL("result count after process %d", p);
        if (FAILED(dequeue(h, &r)) || FAILED(r.error) || r.id.sequence != (uint32_t)p || r.out != output ||
            r.in != input || r.in_length != (uint32_t)lengths[p])
            FAIL("process %d result (error %#lx)", p, (unsigned long)r.error);
        if (r.out_length != r.out_frames * sizeof(float)) FAIL("output length %u for %u frames", r.out_length, r.out_frames);
        /* Compare with the sine, shifted by the codec's priming delay. */
        for (uint32_t i = 0; i < r.out_frames; i++) {
            float s = 0.5f * sinf(2.0f * 3.14159265f * 440.0f * (float)(frames + i) / 48000.0f);
            dot += output[i] * s;
            ref += s * s;
            energy += output[i] * output[i];
        }
        frames += r.out_frames;
    }
    if (frames != 3 * 960 - 312) FAIL("decoded %u frames, expected %u (priming skipped)", frames, 3 * 960 - 312);
    double corr = dot / sqrt(ref * energy + 1e-12);
    if (energy < 0.1 * ref || corr < 0.9) FAIL("decoded audio is not the sine (energy %.3f of %.3f, correlation %.3f)", energy, ref, corr);

    command_id d = {2 /* Deactivate */, 0, 0, 0, NULL};
    if (FAILED(enqueue(h, &d, NULL)) || FAILED(dequeue(h, &r)) || r.id.type != 2) FAIL("deactivate");
    if (FAILED(disconnect(h))) FAIL("disconnect");
    printf("PASS xapu opus: %u frames, correlation %.3f\n", frames, corr);
    return 0;
}
