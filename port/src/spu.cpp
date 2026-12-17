#include "spu.h"
#include <SDL2/SDL.h>
#include <string.h>
#include <stdio.h>
#include <atomic>
#include <mutex>

static constexpr int SPU_RAM_SIZE = 512 * 1024;
static constexpr int NUM_VOICES = 24;

struct SpuVoice {
    bool active = false;
    bool releasing = false;
    u32 start_addr = 0;
    u32 loop_addr = 0;
    u32 cur_addr = 0;
    u16 pitch = 0x1000;
    s16 vol_l = 0;
    s16 vol_r = 0;
    u16 adsr1 = 0;
    u16 adsr2 = 0;
    float env = 0.0f;

    /* ADPCM decoder state */
    s16 decoded[28];
    int block_pos = 28;
    u32 phase_fp = 0; /* 12-bit fractional sample position */
    s32 s1 = 0, s2 = 0;
    bool loop_flag = false;
    bool end_flag = false;
};

static u8 s_spu_ram[SPU_RAM_SIZE];
static u32 s_transfer_addr = 0;
static SpuVoice s_voices[NUM_VOICES];
static s16 s_master_l = 0x3FFF, s_master_r = 0x3FFF;
static SDL_AudioDeviceID s_audio_dev = 0;
static std::mutex s_spu_mtx;

static const int kPosFilter[5] = { 0, 60, 115, 98, 122 };
static const int kNegFilter[5] = { 0, 0, -52, -55, -60 };

static void decode_adpcm_block(SpuVoice &v) {
    u32 addr = v.cur_addr & (SPU_RAM_SIZE - 16);
    const u8 *blk = s_spu_ram + addr;
    u8 shift_filter = blk[0];
    u8 flags = blk[1];
    int shift = shift_filter & 0x0F;
    int filter = (shift_filter >> 4) & 0x07;
    if (shift > 12) shift = 9;
    if (filter > 4) filter = 0;

    if (flags & 4) {
        v.loop_addr = addr;
    }
    v.end_flag = (flags & 1) != 0;
    v.loop_flag = (flags & 2) != 0;

    int f0 = kPosFilter[filter];
    int f1 = kNegFilter[filter];

    for (int i = 0; i < 28; i++) {
        u8 b = blk[2 + (i >> 1)];
        int nib = (i & 1) ? (b >> 4) : (b & 0x0F);
        if (nib >= 8) nib -= 16;
        s32 sample = (nib << 12) >> shift;
        sample += (v.s1 * f0 + v.s2 * f1 + 32) >> 6;
        if (sample > 32767) sample = 32767;
        if (sample < -32768) sample = -32768;
        v.decoded[i] = (s16)sample;
        v.s2 = v.s1;
        v.s1 = sample;
    }

    if (v.end_flag) {
        if (v.loop_flag) {
            v.cur_addr = v.loop_addr & (SPU_RAM_SIZE - 16);
        } else {
            v.active = false;
        }
    } else {
        v.cur_addr = (addr + 16) & (SPU_RAM_SIZE - 16);
    }
    v.block_pos = 0;
}

static void audio_callback(void *userdata, Uint8 *stream, int len) {
    (void)userdata;
    s16 *out = (s16 *)stream;
    int frames = len / 4;
    std::lock_guard<std::mutex> lk(s_spu_mtx);

    float ml = (float)s_master_l / 16384.0f;
    float mr = (float)s_master_r / 16384.0f;

    for (int f = 0; f < frames; f++) {
        float mix_l = 0.0f, mix_r = 0.0f;
        for (int vi = 0; vi < NUM_VOICES; vi++) {
            SpuVoice &v = s_voices[vi];
            if (!v.active) continue;

            if (v.releasing) {
                v.env -= 0.002f;
                if (v.env <= 0.0f) { v.env = 0.0f; v.active = false; continue; }
            } else if (v.env < 1.0f) {
                v.env += 0.05f;
                if (v.env > 1.0f) v.env = 1.0f;
            }

            u32 step = v.pitch;
            if (step > 0x4000) step = 0x4000;
            v.phase_fp += step;
            while (v.phase_fp >= 0x1000) {
                v.phase_fp -= 0x1000;
                v.block_pos++;
                if (v.block_pos >= 28) {
                    decode_adpcm_block(v);
                    if (!v.active) break;
                }
            }
            if (!v.active) continue;

            float s = (float)v.decoded[v.block_pos] / 32768.0f * v.env;
            mix_l += s * ((float)v.vol_l / 16384.0f);
            mix_r += s * ((float)v.vol_r / 16384.0f);
        }
        mix_l *= ml * 0.5f;
        mix_r *= mr * 0.5f;
        if (mix_l > 1.0f) mix_l = 1.0f; else if (mix_l < -1.0f) mix_l = -1.0f;
        if (mix_r > 1.0f) mix_r = 1.0f; else if (mix_r < -1.0f) mix_r = -1.0f;
        out[f * 2 + 0] = (s16)(mix_l * 32767.0f);
        out[f * 2 + 1] = (s16)(mix_r * 32767.0f);
    }
}

void spu_init(void) {
    memset(s_spu_ram, 0, sizeof(s_spu_ram));
    for (int i = 0; i < NUM_VOICES; i++) s_voices[i] = SpuVoice{};

    SDL_AudioSpec want = {}, have = {};
    want.freq = 44100;
    want.format = AUDIO_S16LSB;
    want.channels = 2;
    want.samples = 512;
    want.callback = audio_callback;
    s_audio_dev = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
    if (s_audio_dev) {
        SDL_PauseAudioDevice(s_audio_dev, 0);
    }
}

void spu_shutdown(void) {
    if (s_audio_dev) {
        SDL_CloseAudioDevice(s_audio_dev);
        s_audio_dev = 0;
    }
}

void spu_set_transfer_addr(u32 addr) {
    std::lock_guard<std::mutex> lk(s_spu_mtx);
    s_transfer_addr = addr & (SPU_RAM_SIZE - 1);
}

u32 spu_write(const u8 *src, u32 size) {
    std::lock_guard<std::mutex> lk(s_spu_mtx);
    if (!src || size == 0) return 0;
    for (u32 i = 0; i < size; i++) {
        s_spu_ram[(s_transfer_addr + i) & (SPU_RAM_SIZE - 1)] = src[i];
    }
    s_transfer_addr = (s_transfer_addr + size) & (SPU_RAM_SIZE - 1);
    return size;
}

void spu_set_key(int on_off, u32 voice_bits) {
    std::lock_guard<std::mutex> lk(s_spu_mtx);
    for (int i = 0; i < NUM_VOICES; i++) {
        if (voice_bits & (1u << i)) {
            if (on_off) {
                SpuVoice &v = s_voices[i];
                v.active = true;
                v.releasing = false;
                v.cur_addr = v.start_addr & (SPU_RAM_SIZE - 16);
                v.loop_addr = v.cur_addr;
                v.s1 = v.s2 = 0;
                v.phase_fp = 0;
                v.env = 1.0f;
                v.block_pos = 28;
                decode_adpcm_block(v);
            } else {
                s_voices[i].releasing = true;
            }
        }
    }
}

void spu_set_voice_vol(int v, s16 vl, s16 vr) {
    if (v < 0 || v >= NUM_VOICES) return;
    std::lock_guard<std::mutex> lk(s_spu_mtx);
    s_voices[v].vol_l = vl;
    s_voices[v].vol_r = vr;
}

void spu_set_voice_pitch(int v, u16 pitch) {
    if (v < 0 || v >= NUM_VOICES) return;
    std::lock_guard<std::mutex> lk(s_spu_mtx);
    s_voices[v].pitch = pitch;
}

void spu_set_voice_start_addr(int v, u32 addr) {
    if (v < 0 || v >= NUM_VOICES) return;
    std::lock_guard<std::mutex> lk(s_spu_mtx);
    s_voices[v].start_addr = addr & (SPU_RAM_SIZE - 1);
}

void spu_set_voice_loop_addr(int v, u32 addr) {
    if (v < 0 || v >= NUM_VOICES) return;
    std::lock_guard<std::mutex> lk(s_spu_mtx);
    s_voices[v].loop_addr = addr & (SPU_RAM_SIZE - 1);
}

void spu_set_voice_adsr(int v, u16 adsr1, u16 adsr2) {
    if (v < 0 || v >= NUM_VOICES) return;
    std::lock_guard<std::mutex> lk(s_spu_mtx);
    s_voices[v].adsr1 = adsr1;
    s_voices[v].adsr2 = adsr2;
}

void spu_set_master_vol(s16 vl, s16 vr) {
    std::lock_guard<std::mutex> lk(s_spu_mtx);
    s_master_l = vl;
    s_master_r = vr;
}

u8 spu_get_voice_status(int v) {
    if (v < 0 || v >= NUM_VOICES) return 0;
    return s_voices[v].active ? (s_voices[v].releasing ? 2 : 1) : 0;
}

u16 spu_io_r16(u32 addr) {
    if (addr >= 0x1F801C00u && addr < 0x1F801D80u) {
        int v = (addr - 0x1F801C00u) >> 4;
        int reg = addr & 0xF;
        if (reg == 0xC) return s_voices[v].active ? 0x4000 : 0;
    }
    if (addr == 0x1F801DAE) return 0x0000; /* SPUSTAT: ready */
    return 0;
}

void spu_io_w16(u32 addr, u16 val) {
    if (addr >= 0x1F801C00u && addr < 0x1F801D80u) {
        int v = (addr - 0x1F801C00u) >> 4;
        int reg = addr & 0xF;
        switch (reg) {
        case 0x0: spu_set_voice_vol(v, (s16)val, s_voices[v].vol_r); break;
        case 0x2: spu_set_voice_vol(v, s_voices[v].vol_l, (s16)val); break;
        case 0x4: spu_set_voice_pitch(v, val); break;
        case 0x6: spu_set_voice_start_addr(v, (u32)val << 3); break;
        case 0x8: s_voices[v].adsr1 = val; break;
        case 0xA: s_voices[v].adsr2 = val; break;
        case 0xE: spu_set_voice_loop_addr(v, (u32)val << 3); break;
        }
        return;
    }
    static u32 kon_lo = 0, koff_lo = 0;
    switch (addr) {
    case 0x1F801D80: s_master_l = (s16)val; break;
    case 0x1F801D82: s_master_r = (s16)val; break;
    case 0x1F801D88: kon_lo = val; spu_set_key(1, kon_lo); break;
    case 0x1F801D8A: spu_set_key(1, ((u32)val << 16)); break;
    case 0x1F801D8C: koff_lo = val; spu_set_key(0, koff_lo); break;
    case 0x1F801D8E: spu_set_key(0, ((u32)val << 16)); break;
    case 0x1F801DA6: spu_set_transfer_addr((u32)val << 3); break;
    }
}
