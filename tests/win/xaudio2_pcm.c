// Exercise the same Wine XAudio2 2.9 entry point used by Bink with synthetic PCM.
#define COBJMACROS
#include <windows.h>
#include <xaudio2.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

enum { RATE = 48000, CHANNELS = 2, FRAMES = 5 * RATE };
static int16_t pcm[FRAMES * CHANNELS];

#define CHECK(call) do { \
    HRESULT result = (call); \
    if (FAILED(result)) { \
        printf("FAIL %s: %#lx\n", #call, (unsigned long)result); \
        goto cleanup; \
    } \
} while (0)

int main(void)
{
    int status = 1;
    IXAudio2 *engine = NULL;
    IXAudio2MasteringVoice *master = NULL;
    IXAudio2SourceVoice *voice = NULL;
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr)) {
        printf("FAIL CoInitializeEx: %#lx\n", (unsigned long)hr);
        return 1;
    }

    CHECK(XAudio2Create(&engine, 0, XAUDIO2_DEFAULT_PROCESSOR));
    CHECK(IXAudio2_CreateMasteringVoice(engine, &master, CHANNELS, RATE, 0,
                                      NULL, NULL, AudioCategory_GameMedia));
    WAVEFORMATEX format = {
        .wFormatTag = WAVE_FORMAT_PCM,
        .nChannels = CHANNELS,
        .nSamplesPerSec = RATE,
        .nAvgBytesPerSec = RATE * CHANNELS * sizeof(pcm[0]),
        .nBlockAlign = CHANNELS * sizeof(pcm[0]),
        .wBitsPerSample = 16,
    };
    CHECK(IXAudio2_CreateSourceVoice(engine, &voice, &format, 0, 1.0f, NULL, NULL, NULL));
    for (unsigned frame = 0; frame < FRAMES; ++frame) {
        pcm[2 * frame] = (int16_t)(8192 * sin(2 * 3.141592653589793 * (frame % 48) / 48));
        pcm[2 * frame + 1] = (int16_t)(4096 * sin(2 * 3.141592653589793 * (frame % 96) / 96));
    }
    XAUDIO2_BUFFER buffer = {
        .Flags = XAUDIO2_END_OF_STREAM,
        .AudioBytes = sizeof(pcm),
        .pAudioData = (const BYTE *)pcm,
    };

    CHECK(IXAudio2SourceVoice_SubmitSourceBuffer(voice, &buffer, NULL));
    CHECK(IXAudio2SourceVoice_Start(voice, 0, XAUDIO2_COMMIT_NOW));
    ULONGLONG deadline = GetTickCount64() + 10000;
    XAUDIO2_VOICE_STATE state;
    do {
        Sleep(20);
        IXAudio2SourceVoice_GetState(voice, &state, XAUDIO2_VOICE_NOSAMPLESPLAYED);
    } while (state.BuffersQueued && GetTickCount64() < deadline);
    if (state.BuffersQueued) {
        puts("FAIL XAudio2 did not drain the PCM buffer");
        goto cleanup;
    }
    puts("PASS XAudio2 stereo PCM");
    status = 0;

cleanup:
    if (voice) IXAudio2SourceVoice_DestroyVoice(voice);
    if (master) IXAudio2MasteringVoice_DestroyVoice(master);
    if (engine) IXAudio2_Release(engine);
    CoUninitialize();
    return status;
}
