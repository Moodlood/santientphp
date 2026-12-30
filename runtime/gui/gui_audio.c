// ============================================================================
// SantientPHP (SPH) - Generic PCM Audio Stream & 4-Voice Software Synthesizer
// Uses Windows Multimedia (winmm.dll) waveOut API on Windows
// ============================================================================

#include "gui.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define DEFAULT_SAMPLE_RATE 44100
#define BUFFER_FRAMES 1024
#define NUM_BUFFERS 3
#define PCM_RING_CAPACITY (44100 * 2) // Ring buffer capacity in int16 samples

#define WAVE_SQUARE   0
#define WAVE_TRIANGLE 1
#define WAVE_SAWTOOTH 2
#define WAVE_NOISE    3

typedef struct SynthVoice {
    int waveform;
    float freq;
    float target_freq;
    float slide_rate;
    float phase;
    float volume;
    float decay_rate;
    float duty;
    uint32_t lfsr;
    int active;
} SynthVoice;

static SynthVoice g_voices[4];
static float g_master_volume = 0.5f;
static int g_muted = 0;
static int32_t g_sample_rate = DEFAULT_SAMPLE_RATE;
static int32_t g_channels = 1;
static sph_audio_callback g_user_cb = NULL;
static void* g_user_data = NULL;

static int16_t g_ring_buf[PCM_RING_CAPACITY];
static int32_t g_ring_read = 0;
static int32_t g_ring_write = 0;
static int32_t g_ring_count = 0;

static void mix_synth_and_stream(int16_t* out_samples, int32_t frame_count) {
    int32_t total_samples = frame_count * g_channels;
    memset(out_samples, 0, (size_t)total_samples * sizeof(int16_t));

    if (g_user_cb) {
        g_user_cb(out_samples, frame_count, g_channels, g_user_data);
    }

    float dt = 1.0f / (float)(g_sample_rate > 0 ? g_sample_rate : DEFAULT_SAMPLE_RATE);
    for (int32_t f = 0; f < frame_count; ++f) {
        float synth_mix = 0.0f;
        for (int v = 0; v < 4; ++v) {
            SynthVoice* voice = &g_voices[v];
            if (!voice->active || voice->volume <= 0.001f) continue;

            if (voice->slide_rate != 0.0f) {
                if (voice->freq < voice->target_freq) {
                    voice->freq += voice->slide_rate * dt;
                    if (voice->freq > voice->target_freq) voice->freq = voice->target_freq;
                } else if (voice->freq > voice->target_freq) {
                    voice->freq -= voice->slide_rate * dt;
                    if (voice->freq < voice->target_freq) voice->freq = voice->target_freq;
                }
            }

            float s = 0.0f;
            if (voice->waveform == WAVE_SQUARE) {
                voice->phase += voice->freq * dt;
                if (voice->phase >= 1.0f) voice->phase -= 1.0f;
                s = (voice->phase < voice->duty) ? 1.0f : -1.0f;
            } else if (voice->waveform == WAVE_TRIANGLE) {
                voice->phase += voice->freq * dt;
                if (voice->phase >= 1.0f) voice->phase -= 1.0f;
                s = (voice->phase < 0.5f) ? (4.0f * voice->phase - 1.0f) : (3.0f - 4.0f * voice->phase);
            } else if (voice->waveform == WAVE_SAWTOOTH) {
                voice->phase += voice->freq * dt;
                if (voice->phase >= 1.0f) voice->phase -= 1.0f;
                s = 2.0f * voice->phase - 1.0f;
            } else if (voice->waveform == WAVE_NOISE) {
                uint32_t bit = ((voice->lfsr >> 0) ^ (voice->lfsr >> 2) ^ (voice->lfsr >> 3) ^ (voice->lfsr >> 5)) & 1;
                voice->lfsr = (voice->lfsr >> 1) | (bit << 15);
                s = (voice->lfsr & 1) ? 1.0f : -1.0f;
            }

            voice->volume -= voice->volume * voice->decay_rate * dt;
            if (voice->volume < 0.005f) {
                voice->volume = 0.0f;
                voice->active = 0;
            }
            synth_mix += s * voice->volume;
        }

        for (int32_t c = 0; c < g_channels; ++c) {
            int32_t idx = f * g_channels + c;
            float base = (float)out_samples[idx] / 32768.0f;
            if (g_ring_count > 0) {
                base += (float)g_ring_buf[g_ring_read] / 32768.0f;
                g_ring_read = (g_ring_read + 1) % PCM_RING_CAPACITY;
                g_ring_count--;
            }
            float combined = g_muted ? 0.0f : (base + synth_mix) * g_master_volume;
            if (combined > 1.0f) combined = 1.0f;
            if (combined < -1.0f) combined = -1.0f;
            out_samples[idx] = (int16_t)(combined * 30000.0f);
        }
    }
}

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>

static HWAVEOUT g_hWaveOut = NULL;
static HANDLE g_hAudioEvent = NULL;
static HANDLE g_hAudioThread = NULL;
static volatile int g_audio_running = 0;
static CRITICAL_SECTION g_audio_cs;
static volatile int g_audio_cs_state = 0;

static void ensure_audio_cs(void) {
    if (__atomic_load_n(&g_audio_cs_state, __ATOMIC_ACQUIRE) != 2) {
        int expected = 0;
        if (__atomic_compare_exchange_n(&g_audio_cs_state, &expected, 1, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            InitializeCriticalSection(&g_audio_cs);
            __atomic_store_n(&g_audio_cs_state, 2, __ATOMIC_RELEASE);
        } else {
            while (__atomic_load_n(&g_audio_cs_state, __ATOMIC_ACQUIRE) != 2) {
                Sleep(0);
            }
        }
    }
}

static DWORD WINAPI audio_thread_proc(LPVOID lpParam) {
    (void)lpParam;
    WAVEHDR headers[NUM_BUFFERS];
    int32_t samples_per_block = BUFFER_FRAMES * (g_channels > 0 ? g_channels : 1);
    int16_t* block_buf = (int16_t*)calloc((size_t)(NUM_BUFFERS * samples_per_block), sizeof(int16_t));
    if (!block_buf) return 0;

    for (int i = 0; i < NUM_BUFFERS; ++i) {
        memset(&headers[i], 0, sizeof(WAVEHDR));
        int16_t* dst = block_buf + i * samples_per_block;
        headers[i].lpData = (LPSTR)dst;
        headers[i].dwBufferLength = (DWORD)(samples_per_block * sizeof(int16_t));
        waveOutPrepareHeader(g_hWaveOut, &headers[i], sizeof(WAVEHDR));
        EnterCriticalSection(&g_audio_cs);
        mix_synth_and_stream(dst, BUFFER_FRAMES);
        LeaveCriticalSection(&g_audio_cs);
        waveOutWrite(g_hWaveOut, &headers[i], sizeof(WAVEHDR));
    }

    while (g_audio_running) {
        WaitForSingleObject(g_hAudioEvent, 50);
        if (!g_audio_running) break;

        for (int i = 0; i < NUM_BUFFERS; ++i) {
            if (headers[i].dwFlags & WHDR_DONE) {
                int16_t* dst = block_buf + i * samples_per_block;
                EnterCriticalSection(&g_audio_cs);
                mix_synth_and_stream(dst, BUFFER_FRAMES);
                LeaveCriticalSection(&g_audio_cs);
                waveOutWrite(g_hWaveOut, &headers[i], sizeof(WAVEHDR));
            }
        }
    }

    for (int i = 0; i < NUM_BUFFERS; ++i) {
        waveOutUnprepareHeader(g_hWaveOut, &headers[i], sizeof(WAVEHDR));
    }
    free(block_buf);
    return 0;
}

int32_t sph_audio_open(int32_t sample_rate, int32_t channels, sph_audio_callback cb, void* user_data) {
    ensure_audio_cs();
    if (g_audio_running) {
        sph_audio_close();
    }

    EnterCriticalSection(&g_audio_cs);
    g_sample_rate = (sample_rate > 0) ? sample_rate : DEFAULT_SAMPLE_RATE;
    g_channels = (channels == 2) ? 2 : 1;
    g_user_cb = cb;
    g_user_data = user_data;
    g_ring_read = 0;
    g_ring_write = 0;
    g_ring_count = 0;
    memset(g_voices, 0, sizeof(g_voices));
    g_voices[0].waveform = WAVE_SQUARE;
    g_voices[0].duty = 0.5f;
    g_voices[1].waveform = WAVE_TRIANGLE;
    g_voices[2].waveform = WAVE_SAWTOOTH;
    g_voices[3].waveform = WAVE_NOISE;
    g_voices[3].lfsr = 0xACE1u;
    LeaveCriticalSection(&g_audio_cs);

    WAVEFORMATEX wfx;
    memset(&wfx, 0, sizeof(wfx));
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = (WORD)g_channels;
    wfx.nSamplesPerSec = (DWORD)g_sample_rate;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = (WORD)((wfx.nChannels * wfx.wBitsPerSample) / 8);
    wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;

    g_hAudioEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
    if (!g_hAudioEvent) return 0;

    MMRESULT res = waveOutOpen(&g_hWaveOut, WAVE_MAPPER, &wfx, (DWORD_PTR)g_hAudioEvent, 0, CALLBACK_EVENT);
    if (res != MMSYSERR_NOERROR) {
        CloseHandle(g_hAudioEvent);
        g_hAudioEvent = NULL;
        return 0;
    }

    g_audio_running = 1;
    g_hAudioThread = CreateThread(NULL, 0, audio_thread_proc, NULL, 0, NULL);
    if (!g_hAudioThread) {
        g_audio_running = 0;
        waveOutClose(g_hWaveOut);
        g_hWaveOut = NULL;
        CloseHandle(g_hAudioEvent);
        g_hAudioEvent = NULL;
        return 0;
    }
    return 1;
}

int32_t sph_audio_push_samples(const int16_t* samples, int32_t frame_count) {
    if (!samples || frame_count <= 0) return 0;
    ensure_audio_cs();
    EnterCriticalSection(&g_audio_cs);
    int32_t total = frame_count * (g_channels > 0 ? g_channels : 1);
    int32_t pushed = 0;
    for (int32_t i = 0; i < total; ++i) {
        if (g_ring_count >= PCM_RING_CAPACITY) break;
        g_ring_buf[g_ring_write] = samples[i];
        g_ring_write = (g_ring_write + 1) % PCM_RING_CAPACITY;
        g_ring_count++;
        pushed++;
    }
    LeaveCriticalSection(&g_audio_cs);
    return pushed / (g_channels > 0 ? g_channels : 1);
}

void sph_audio_close(void) {
    if (!g_audio_running) return;
    __atomic_store_n(&g_audio_running, 0, __ATOMIC_RELEASE);
    if (g_hWaveOut) {
        waveOutReset(g_hWaveOut);
    }
    if (g_hAudioEvent) SetEvent(g_hAudioEvent);
    if (g_hAudioThread) {
        WaitForSingleObject(g_hAudioThread, 5000);
        CloseHandle(g_hAudioThread);
        g_hAudioThread = NULL;
    }
    if (g_hWaveOut) {
        waveOutClose(g_hWaveOut);
        g_hWaveOut = NULL;
    }
    if (g_hAudioEvent) {
        CloseHandle(g_hAudioEvent);
        g_hAudioEvent = NULL;
    }
}

void sph_audio_init(void) {
    sph_audio_open(DEFAULT_SAMPLE_RATE, 1, NULL, NULL);
}

void sph_audio_shutdown(void) {
    sph_audio_close();
}

int32_t sph_audio_trigger_tone(int32_t voice_idx, int32_t waveform, float freq, float target_freq,
                               float slide_rate, float volume, float decay_rate, float duty) {
    if (voice_idx < 0 || voice_idx >= 4) return 0;
    ensure_audio_cs();
    EnterCriticalSection(&g_audio_cs);
    SynthVoice* v = &g_voices[voice_idx];
    v->waveform = waveform;
    v->freq = freq;
    v->target_freq = target_freq;
    v->slide_rate = slide_rate;
    v->volume = volume;
    v->decay_rate = decay_rate;
    v->duty = (duty > 0.0f && duty < 1.0f) ? duty : 0.5f;
    if (waveform == WAVE_NOISE && v->lfsr == 0) v->lfsr = 0xACE1u;
    v->active = 1;
    LeaveCriticalSection(&g_audio_cs);
    return 1;
}

void sph_audio_set_volume(float vol) {
    ensure_audio_cs();
    EnterCriticalSection(&g_audio_cs);
    if (vol < 0.0f) vol = 0.0f;
    if (vol > 1.0f) vol = 1.0f;
    g_master_volume = vol;
    LeaveCriticalSection(&g_audio_cs);
}

void sph_audio_toggle_mute(void) {
    ensure_audio_cs();
    EnterCriticalSection(&g_audio_cs);
    g_muted = !g_muted;
    LeaveCriticalSection(&g_audio_cs);
}

#else

int32_t sph_audio_open(int32_t sample_rate, int32_t channels, sph_audio_callback cb, void* user_data) {
    g_sample_rate = (sample_rate > 0) ? sample_rate : DEFAULT_SAMPLE_RATE;
    g_channels = (channels == 2) ? 2 : 1;
    g_user_cb = cb;
    g_user_data = user_data;
    g_ring_read = 0;
    g_ring_write = 0;
    g_ring_count = 0;
    return 1;
}

int32_t sph_audio_push_samples(const int16_t* samples, int32_t frame_count) {
    if (!samples || frame_count <= 0) return 0;
    int32_t total = frame_count * (g_channels > 0 ? g_channels : 1);
    int32_t pushed = 0;
    for (int32_t i = 0; i < total; ++i) {
        if (g_ring_count >= PCM_RING_CAPACITY) break;
        g_ring_buf[g_ring_write] = samples[i];
        g_ring_write = (g_ring_write + 1) % PCM_RING_CAPACITY;
        g_ring_count++;
        pushed++;
    }
    return pushed / (g_channels > 0 ? g_channels : 1);
}

void sph_audio_close(void) {
    g_user_cb = NULL;
    g_user_data = NULL;
}

void sph_audio_init(void) {
    sph_audio_open(DEFAULT_SAMPLE_RATE, 1, NULL, NULL);
}

void sph_audio_shutdown(void) {
    sph_audio_close();
}

int32_t sph_audio_trigger_tone(int32_t voice_idx, int32_t waveform, float freq, float target_freq,
                               float slide_rate, float volume, float decay_rate, float duty) {
    if (voice_idx < 0 || voice_idx >= 4) return 0;
    SynthVoice* v = &g_voices[voice_idx];
    v->waveform = waveform;
    v->freq = freq;
    v->target_freq = target_freq;
    v->slide_rate = slide_rate;
    v->volume = volume;
    v->decay_rate = decay_rate;
    v->duty = (duty > 0.0f && duty < 1.0f) ? duty : 0.5f;
    if (waveform == WAVE_NOISE && v->lfsr == 0) v->lfsr = 0xACE1u;
    v->active = 1;
    return 1;
}

void sph_audio_set_volume(float vol) {
    if (vol < 0.0f) vol = 0.0f;
    if (vol > 1.0f) vol = 1.0f;
    g_master_volume = vol;
}

void sph_audio_toggle_mute(void) {
    g_muted = !g_muted;
}

#endif
