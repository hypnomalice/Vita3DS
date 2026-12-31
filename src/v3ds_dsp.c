/* SPDX-License-Identifier: MIT */
#include "v3ds_internal.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#if !defined(VITA3DS_HOST_ONLY)
#include <psp2/audioout.h>
#include <psp2/kernel/threadmgr.h>
#endif

/* =========================================================================
 * 3DS Teak DSP1 HLE (24-voice PCM8 / PCM16 / Nintendo 4-bit DSP ADPCM mixer)
 * ========================================================================= */

#define V3DS_DSP_DRAM_VA        (V3DS_VA_SHARED_MEM + 0x00200000u)
#define V3DS_DSP_NUM_VOICES     24u
#define V3DS_DSP_FRAME_SAMPLES  160u  /* 5 ms @ 32 kHz */
#define V3DS_DSP_RING_FRAMES    4096u /* power-of-two stereo ring */
#define V3DS_DSP_RING_MASK      (V3DS_DSP_RING_FRAMES - 1u)
#define V3DS_DSP_VITA_GRAIN     320u  /* 10.0 ms @ 32 kHz (5x64 valid Vita grain = exact 2x 160-sample DSP frames) */

/* Region word offsets matching g_dsp_pipe_audio_resp */
#define DSP_OFF_FRAME_COUNTER   0xBFFFu
#define DSP_OFF_SRC_CFG         0x9E92u
#define DSP_OFF_SRC_STATUS      0x8680u
#define DSP_OFF_ADPCM_COEF      0xA792u
#define DSP_OFF_DSP_CFG         0x9430u
#define DSP_OFF_DSP_STATUS      0x8400u

typedef struct DspBufDesc {
    uint32_t paddr;
    uint32_t sample_count;
    uint8_t  adpcm_ps;
    int16_t  adpcm_yn1;
    int16_t  adpcm_yn2;
    bool     adpcm_dirty;
    bool     is_looping;
    uint16_t buffer_id;
    bool     valid;
} DspBufDesc;

typedef struct DspVoiceState {
    bool       enabled;
    uint8_t    format;        /* 0=PCM8, 1=PCM16, 2=ADPCM */
    uint8_t    channels;      /* 1 or 2 */
    float      gain_l;
    float      gain_r;
    float      rate;
    uint16_t   sync_count;
    uint16_t   cur_buf_id;
    uint16_t   last_buf_id;
    bool       buf_id_dirty;

    /* Current playback cursor */
    DspBufDesc cur_buf;
    DspBufDesc queue[4];
    uint32_t   q_head;
    uint32_t   q_count;

    double     sample_pos;
    uint32_t   adpcm_pos;
    uint8_t    adpcm_ps;
    int16_t    adpcm_yn1;
    int16_t    adpcm_yn2;
    int16_t    adpcm_coefs[16];
    int16_t    prev_l;
    int16_t    prev_r;
} DspVoiceState;

static uint8_t       g_dsp_dram[0x40000]; /* 256 KiB: Region 0 [0..0x1FFFF] + Region 1 [0x20000..0x3FFFF] */
static uint16_t      g_dsp_pipe_audio_resp[16];
static uint32_t      g_dsp_pipe_read_pos = 0u;
static uint32_t      g_dsp_pipe_avail    = 0u;
static bool          g_dsp_loaded        = false;
static DspVoiceState g_voices[V3DS_DSP_NUM_VOICES];
static float         g_master_vol        = 1.0f;

/* Stereo S16 ring buffer drained by Core 2 SceAudio thread on Vita */
static int16_t           g_audio_ring[V3DS_DSP_RING_FRAMES * 2u];
static volatile uint32_t g_ring_w = 0u;
static volatile uint32_t g_ring_r = 0u;

static void v3ds_dsp_tick_once(bool clear_dirty);

#if !defined(VITA3DS_HOST_ONLY)
static SceUID        g_audio_thr = -1;
static volatile bool g_audio_run = false;

static int vita_dsp_audio_thread(SceSize args, void *argp) {
    (void)args; (void)argp;
    int port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, V3DS_DSP_VITA_GRAIN,
                                   32000, SCE_AUDIO_OUT_MODE_STEREO);
    if (port < 0) {
        port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, V3DS_DSP_VITA_GRAIN,
                                   32000, SCE_AUDIO_OUT_MODE_STEREO);
    }
    v3ds_logf("[DSP] Vita sceAudioOutOpenPort(32000Hz, grain=%u) -> port=%d\n",
              V3DS_DSP_VITA_GRAIN, port);
    if (port < 0) return 0;

    int vol[2] = { SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB };
    sceAudioOutSetVolume(port, (SceAudioOutChannelFlag)(SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH), vol);

    int16_t out[V3DS_DSP_VITA_GRAIN * 2u];
    while (g_audio_run) {
        if (__atomic_load_n(&g_dsp_loaded, __ATOMIC_ACQUIRE)) {
            /* Pace 2x 5 ms (160-sample) 3DS DSP ticks per 10 ms (320-sample) Vita DAC buffer */
            v3ds_dsp_tick_once(true);
            sceKernelDelayThread(4500);
            if (!g_audio_run) break;
            v3ds_dsp_tick_once(true);
        }

        uint32_t r = g_ring_r;
        uint32_t w = __atomic_load_n(&g_ring_w, __ATOMIC_ACQUIRE);
        uint32_t avail = w - r;
        if (avail >= V3DS_DSP_VITA_GRAIN) {
            /* If ring fell behind, skip oldest stale frames so latency stays <= 20 ms */
            if (avail > V3DS_DSP_VITA_GRAIN * 3u) {
                r = w - V3DS_DSP_VITA_GRAIN;
            }
            for (uint32_t i = 0; i < V3DS_DSP_VITA_GRAIN; ++i) {
                uint32_t idx = ((r + i) & V3DS_DSP_RING_MASK) * 2u;
                out[i * 2u + 0u] = g_audio_ring[idx + 0u];
                out[i * 2u + 1u] = g_audio_ring[idx + 1u];
            }
            __atomic_store_n(&g_ring_r, r + V3DS_DSP_VITA_GRAIN, __ATOMIC_RELEASE);
        } else {
            memset(out, 0, sizeof(out));
        }
        sceAudioOutOutput(port, out);
    }
    sceAudioOutReleasePort(port);
    return 0;
}
#endif

static inline uint16_t rd_u16_le(const uint8_t *p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}
static inline uint32_t rd_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
/* 3DS Teak DSP 32-bit values in shared DRAM are 16-bit word-swapped (HI16 at +0, LO16 at +2) */
static inline uint32_t rd_u32_dsp(const uint8_t *p) {
    return ((uint32_t)rd_u16_le(p) << 16) | (uint32_t)rd_u16_le(p + 2u);
}
static inline float rd_f32_le(const uint8_t *p) {
    uint32_t u = rd_u32_le(p);
    float f;
    memcpy(&f, &u, 4);
    return f;
}
static inline void wr_u16_le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}
static inline void wr_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)(v >> 24);
}
static inline void wr_u32_dsp(uint8_t *p, uint32_t v) {
    wr_u16_le(p,      (uint16_t)(v >> 16));
    wr_u16_le(p + 2u, (uint16_t)(v & 0xFFFFu));
}
static inline int16_t clamp_s16(int32_t v) {
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

/* Nintendo 4-bit GC/Wii/3DS DSP ADPCM single-sample decoder (14 samples per 8-byte frame) */
static int16_t decode_adpcm_sample(DspVoiceState *v, const uint8_t *data, uint32_t target_idx) {
    while (v->adpcm_pos <= target_idx) {
        uint32_t frame = v->adpcm_pos / 14u;
        uint32_t sub   = v->adpcm_pos % 14u;
        const uint8_t *fp = data + frame * 8u;
        if (sub == 0u) {
            v->adpcm_ps = fp[0];
        }
        uint8_t ps = v->adpcm_ps;
        int32_t scale = 1 << (ps & 0xFu);
        int32_t cidx  = (ps >> 4) & 0x7u;
        int32_t c1 = v->adpcm_coefs[cidx * 2 + 0];
        int32_t c2 = v->adpcm_coefs[cidx * 2 + 1];

        uint8_t byte_val = fp[1u + (sub >> 1)];
        int32_t nib = (sub & 1u) ? (byte_val & 0xFu) : (byte_val >> 4);
        if (nib >= 8) nib -= 16;

        int32_t s = ((nib * scale) << 11) + 1024 + (c1 * v->adpcm_yn1) + (c2 * v->adpcm_yn2);
        int16_t out = clamp_s16(s >> 11);
        v->adpcm_yn2 = v->adpcm_yn1;
        v->adpcm_yn1 = out;
        v->adpcm_pos++;
    }
    return v->adpcm_yn1;
}

static bool voice_pop_next_buffer(DspVoiceState *v) {
    if (v->q_count == 0u) {
        v->cur_buf.valid = false;
        v->cur_buf_id    = 0u;
        v->buf_id_dirty  = true;
        v->enabled       = false;
        return false;
    }
    v->cur_buf = v->queue[v->q_head];
    v->q_head = (v->q_head + 1u) & 3u;
    v->q_count--;
    v->cur_buf_id   = v->cur_buf.buffer_id;
    v->buf_id_dirty = true;
    v->sample_pos   = 0.0;
    v->adpcm_pos    = 0u;
    if (v->cur_buf.adpcm_dirty) {
        v->adpcm_ps  = v->cur_buf.adpcm_ps;
        v->adpcm_yn1 = v->cur_buf.adpcm_yn1;
        v->adpcm_yn2 = v->cur_buf.adpcm_yn2;
    }
    return true;
}

static void sync_voice_configs(uint32_t reg_base) {
    /* Master volume from DspConfiguration: +0x00 is dirty_raw, +0x04 is float master_volume */
    uint8_t *dcfg = g_dsp_dram + reg_base + (DSP_OFF_DSP_CFG << 1);
    uint32_t dcfg_dirty = rd_u32_le(dcfg + 0x00u);
    if (dcfg_dirty != 0u) {
        wr_u32_le(dcfg + 0x00u, 0u);
        float mv = rd_f32_le(dcfg + 0x04u);
        if (isfinite(mv) && mv > 0.0f && mv <= 4.0f) g_master_vol = mv;
    }

    for (uint32_t i = 0; i < V3DS_DSP_NUM_VOICES; ++i) {
        uint8_t *sc = g_dsp_dram + reg_base + (DSP_OFF_SRC_CFG << 1) + i * 0xC0u;
        uint32_t dirty = rd_u32_le(sc + 0x00u);
        if (dirty == 0u) continue;

        DspVoiceState *v = &g_voices[i];
        /* Reset dirty mask after latching */
        wr_u32_le(sc + 0x00u, 0u);

        /* Reset flag (bit 31 full reset, or bit 2 partial reset when voice disabled) */
        if ((dirty & (1u << 31)) || ((dirty & (1u << 2)) && sc[0xA0u] == 0u)) {
            memset(v, 0, sizeof(*v));
            v->rate = 1.0f;
            v->channels = 1u;
        }
        /* Format & channels (+0xB4: bits 0..1 = mono(1)/stereo(2), bits 2..3 = PCM8(0)/PCM16(1)/ADPCM(2)) */
        if (dirty & ((1u << 0) | (1u << 1) | (1u << 4) | (1u << 21) | (1u << 31))) {
            uint16_t flags1 = rd_u16_le(sc + 0xB4u);
            if (flags1 != 0u || (dirty & ((1u << 0) | (1u << 1)))) {
                v->format   = (uint8_t)((flags1 >> 2) & 3u);
                v->channels = ((flags1 & 3u) == 2u) ? 2u : 1u;
            }
        }
        if (dirty & (1u << 16)) { /* Enable (+0xA0) */
            v->enabled = (sc[0xA0u] != 0u);
        }
        if (dirty & ((1u << 29) | (1u << 30))) { /* Sync count (+0xA2) */
            v->sync_count = rd_u16_le(sc + 0xA2u);
        }
        if (dirty & (1u << 18)) { /* Rate multiplier (+0x34) */
            float r = rd_f32_le(sc + 0x34u);
            if (isfinite(r) && r > 0.001f && r < 16.0f) v->rate = r;
        }
        if (dirty & (1u << 25)) { /* Gain 0 main stereo (+0x04, +0x08) */
            float gl = rd_f32_le(sc + 0x04u);
            float gr = rd_f32_le(sc + 0x08u);
            if (isfinite(gl)) v->gain_l = gl;
            if (isfinite(gr)) v->gain_r = gr;
        }
        if (dirty & (1u << 28)) { /* ADPCM coefficients */
            const uint8_t *cp = g_dsp_dram + reg_base + (DSP_OFF_ADPCM_COEF << 1) + i * 32u;
            bool any_nz = false;
            for (int k = 0; k < 16; ++k) {
                v->adpcm_coefs[k] = (int16_t)rd_u16_le(cp + k * 2);
                if (v->adpcm_coefs[k] != 0) any_nz = true;
            }
            if (!any_nz) {
                const uint8_t *cp_alt = g_dsp_dram + (reg_base ^ 0x20000u) + (DSP_OFF_ADPCM_COEF << 1) + i * 32u;
                for (int k = 0; k < 16; ++k) v->adpcm_coefs[k] = (int16_t)rd_u16_le(cp_alt + k * 2);
            }
        }
        if (dirty & ((1u << 4) | (1u << 21))) { /* Embedded initial buffer (+0xAC..+0xBF) */
            uint32_t pa  = rd_u32_dsp(sc + 0xACu);
            uint32_t cnt = rd_u32_dsp(sc + 0xB0u);
            if (pa != 0u && cnt > 0u) {
                uint16_t flags2 = rd_u16_le(sc + 0xBCu);
                v->cur_buf.paddr        = pa;
                v->cur_buf.sample_count = cnt;
                v->cur_buf.adpcm_ps     = sc[0xB6u];
                v->cur_buf.adpcm_yn1    = (int16_t)rd_u16_le(sc + 0xB8u);
                v->cur_buf.adpcm_yn2    = (int16_t)rd_u16_le(sc + 0xBAu);
                v->cur_buf.adpcm_dirty  = (flags2 & 1u) != 0u;
                v->cur_buf.is_looping   = (flags2 & 2u) != 0u;
                v->cur_buf.buffer_id    = rd_u16_le(sc + 0xBEu);
                v->cur_buf.valid        = true;
                v->cur_buf_id           = v->cur_buf.buffer_id;
                v->buf_id_dirty         = true;
                v->sample_pos           = (double)rd_u32_dsp(sc + 0xA4u);
                v->adpcm_pos            = 0u;
                if (v->cur_buf.adpcm_dirty) {
                    v->adpcm_ps  = v->cur_buf.adpcm_ps;
                    v->adpcm_yn1 = v->cur_buf.adpcm_yn1;
                    v->adpcm_yn2 = v->cur_buf.adpcm_yn2;
                }
            }
        }
        if (dirty & (1u << 19)) { /* Buffer queue: +0x4A dirty mask, +0x4C Buffer[4] (20B each) */
            uint16_t qmask = rd_u16_le(sc + 0x4Au);
            wr_u16_le(sc + 0x4Au, 0u);
            for (uint32_t q = 0; q < 4u; ++q) {
                if (!(qmask & (1u << q))) continue;
                const uint8_t *qb = sc + 0x4Cu + q * 20u;
                DspBufDesc bd;
                memset(&bd, 0, sizeof(bd));
                bd.paddr        = rd_u32_dsp(qb + 0x00u);
                bd.sample_count = rd_u32_dsp(qb + 0x04u);
                bd.adpcm_ps     = qb[0x08u];
                bd.adpcm_yn1    = (int16_t)rd_u16_le(qb + 0x0Au);
                bd.adpcm_yn2    = (int16_t)rd_u16_le(qb + 0x0Cu);
                bd.adpcm_dirty  = (qb[0x0Eu] != 0u);
                bd.is_looping   = (qb[0x0Fu] != 0u);
                bd.buffer_id    = rd_u16_le(qb + 0x10u);
                bd.valid        = (bd.paddr != 0u && bd.sample_count > 0u);
                if (bd.valid && v->q_count < 4u) {
                    v->queue[(v->q_head + v->q_count) & 3u] = bd;
                    v->q_count++;
                }
            }
        }
        if (v->enabled && !v->cur_buf.valid && v->q_count > 0u) {
            voice_pop_next_buffer(v);
        }
    }
}

static void mix_dsp_frame(uint32_t status_base, bool clear_dirty) {
    float mix_l[V3DS_DSP_FRAME_SAMPLES];
    float mix_r[V3DS_DSP_FRAME_SAMPLES];
    memset(mix_l, 0, sizeof(mix_l));
    memset(mix_r, 0, sizeof(mix_r));

    for (uint32_t i = 0; i < V3DS_DSP_NUM_VOICES; ++i) {
        DspVoiceState *v = &g_voices[i];
        if (!v->enabled) continue;
        if (!v->cur_buf.valid && !voice_pop_next_buffer(v)) continue;

        float gl = v->gain_l * g_master_vol;
        float gr = v->gain_r * g_master_vol;
        float step = (v->rate > 0.001f) ? v->rate : 1.0f;

        for (uint32_t s = 0; s < V3DS_DSP_FRAME_SAMPLES; ++s) {
            if (!v->cur_buf.valid) break;
            uint32_t idx = (uint32_t)v->sample_pos;
            if (idx >= v->cur_buf.sample_count) {
                if (v->cur_buf.is_looping) {
                    v->sample_pos = 0.0;
                    v->adpcm_pos  = 0u;
                    idx = 0u;
                } else {
                    v->last_buf_id = v->cur_buf_id;
                    if (!voice_pop_next_buffer(v)) break;
                    idx = 0u;
                }
            }

            uint32_t need_bytes = (v->format == 2u) ? ((v->cur_buf.sample_count / 14u + 2u) * 8u)
                                : (v->cur_buf.sample_count * v->channels * (v->format == 1u ? 2u : 1u));
            const uint8_t *src = (const uint8_t *)v3ds_phys_to_host(v->cur_buf.paddr, need_bytes, NULL);
            if (!src) { v->enabled = false; break; }

            float sl = 0.0f, sr = 0.0f;
            if (v->format == 2u) { /* ADPCM mono */
                int16_t smp = decode_adpcm_sample(v, src, idx);
                sl = sr = (float)smp;
            } else if (v->format == 1u) { /* PCM16 */
                if (v->channels == 2u) {
                    sl = (float)(int16_t)rd_u16_le(src + idx * 4u);
                    sr = (float)(int16_t)rd_u16_le(src + idx * 4u + 2u);
                } else {
                    sl = sr = (float)(int16_t)rd_u16_le(src + idx * 2u);
                }
            } else { /* PCM8 */
                if (v->channels == 2u) {
                    sl = (float)((int8_t)src[idx * 2u]) * 256.0f;
                    sr = (float)((int8_t)src[idx * 2u + 1u]) * 256.0f;
                } else {
                    sl = sr = (float)((int8_t)src[idx]) * 256.0f;
                }
            }

            mix_l[s] += sl * gl;
            mix_r[s] += sr * gr;
            v->sample_pos += (double)step;
        }
    }

    /* Write mixed samples into lock-free ring buffer */
#ifdef VITA3DS_HOST_ONLY
    if (getenv("V3DS_TRACE_DSP")) {
        static uint32_t s_mix_cnt = 0;
        static int32_t s_peak = 0;
        static uint32_t s_active_voices = 0;
        uint32_t act = 0;
        for (uint32_t i = 0; i < V3DS_DSP_NUM_VOICES; ++i) if (g_voices[i].enabled) act++;
        if (act > s_active_voices) s_active_voices = act;
        for (uint32_t s = 0; s < V3DS_DSP_FRAME_SAMPLES; ++s) {
            int32_t a = abs((int32_t)mix_l[s]);
            int32_t b = abs((int32_t)mix_r[s]);
            if (a > s_peak) s_peak = a;
            if (b > s_peak) s_peak = b;
        }
        if ((++s_mix_cnt % 400u) == 0u) {
            v3ds_logf("[DSP MIX tick=%u] max_active=%u peak=%d master=%.2f\n",
                      s_mix_cnt, s_active_voices, s_peak, g_master_vol);
            s_peak = 0; s_active_voices = 0;
        }
    }
#endif
    uint32_t w = g_ring_w;
    uint32_t r = __atomic_load_n(&g_ring_r, __ATOMIC_ACQUIRE);
    uint32_t free_space = V3DS_DSP_RING_FRAMES - (w - r);
    if (free_space >= V3DS_DSP_FRAME_SAMPLES) {
        for (uint32_t s = 0; s < V3DS_DSP_FRAME_SAMPLES; ++s) {
            uint32_t idx = ((w + s) & V3DS_DSP_RING_MASK) * 2u;
            g_audio_ring[idx + 0u] = clamp_s16((int32_t)mix_l[s]);
            g_audio_ring[idx + 1u] = clamp_s16((int32_t)mix_r[s]);
        }
        __atomic_store_n(&g_ring_w, w + V3DS_DSP_FRAME_SAMPLES, __ATOMIC_RELEASE);
    }

    /* Publish SourceStatuses back to the target shared region */
    for (uint32_t i = 0; i < V3DS_DSP_NUM_VOICES; ++i) {
        DspVoiceState *v = &g_voices[i];
        uint8_t *st = g_dsp_dram + status_base + (DSP_OFF_SRC_STATUS << 1) + i * 12u;
        st[0] = v->enabled ? 1u : 0u;
        st[1] = v->buf_id_dirty ? 1u : 0u;
        wr_u16_le(st + 2u, v->sync_count);
        wr_u32_dsp(st + 4u, (uint32_t)v->sample_pos);
        wr_u16_le(st + 8u, v->cur_buf_id);
        wr_u16_le(st + 10u, v->last_buf_id);
        if (clear_dirty) v->buf_id_dirty = false;
    }
}

bool v3ds_dsp_init(void) {
    memset(g_dsp_dram, 0, sizeof(g_dsp_dram));
    memset(g_voices, 0, sizeof(g_voices));
    for (uint32_t i = 0; i < V3DS_DSP_NUM_VOICES; ++i) {
        g_voices[i].rate = 1.0f;
        g_voices[i].channels = 1u;
    }
    g_master_vol = 1.0f;
    g_ring_w = g_ring_r = 0u;
    v3ds_mem_map_pages(V3DS_DSP_DRAM_VA, g_dsp_dram, sizeof(g_dsp_dram));
    g_dsp_pipe_read_pos = 0u;
    g_dsp_pipe_avail = 0u;
    g_dsp_loaded = false;

    /* Standard 3DS DSP Audio pipe region-0 struct addresses (15 uint16 entries in DSP words) */
    g_dsp_pipe_audio_resp[0]  = 15u;
    g_dsp_pipe_audio_resp[1]  = DSP_OFF_FRAME_COUNTER;
    g_dsp_pipe_audio_resp[2]  = DSP_OFF_SRC_CFG;
    g_dsp_pipe_audio_resp[3]  = DSP_OFF_SRC_STATUS;
    g_dsp_pipe_audio_resp[4]  = DSP_OFF_ADPCM_COEF;
    g_dsp_pipe_audio_resp[5]  = DSP_OFF_DSP_CFG;
    g_dsp_pipe_audio_resp[6]  = DSP_OFF_DSP_STATUS;
    g_dsp_pipe_audio_resp[7]  = 0x8540; /* FinalSamples */
    g_dsp_pipe_audio_resp[8]  = 0x9492; /* IntermediateMixSamples */
    g_dsp_pipe_audio_resp[9]  = 0x8710; /* Compressor */
    g_dsp_pipe_audio_resp[10] = 0x8410; /* DspDebug */
    g_dsp_pipe_audio_resp[11] = 0xA912; /* Unknown10 */
    g_dsp_pipe_audio_resp[12] = 0xAA12; /* Unknown11 */
    g_dsp_pipe_audio_resp[13] = 0xAAD2; /* Unknown12 */
    g_dsp_pipe_audio_resp[14] = 0xAC52; /* Unknown13 */
    g_dsp_pipe_audio_resp[15] = 0xAC5C; /* Unknown14 */

#if !defined(VITA3DS_HOST_ONLY)
    g_audio_run = true;
    /* Pin audio drain thread to Core 2 (cpuAffinityMask = 0x40000) */
    g_audio_thr = sceKernelCreateThread("v3ds_dsp_audio", vita_dsp_audio_thread, 0x100000E0, 0x10000, 0, 0x40000, NULL);
    if (g_audio_thr >= 0) sceKernelStartThread(g_audio_thr, 0, NULL);
#endif
    return true;
}

void v3ds_dsp_shutdown(void) {
    g_dsp_loaded = false;
#if !defined(VITA3DS_HOST_ONLY)
    g_audio_run = false;
    if (g_audio_thr >= 0) {
        sceKernelWaitThreadEnd(g_audio_thr, NULL, NULL);
        sceKernelDeleteThread(g_audio_thr);
        g_audio_thr = -1;
    }
#endif
}

static uint32_t      g_dsp_sub_accum     = 0u;

static void v3ds_dsp_tick_once(bool clear_dirty) {
    uint16_t fc0 = rd_u16_le(g_dsp_dram + (DSP_OFF_FRAME_COUNTER << 1));
    uint16_t fc1 = rd_u16_le(g_dsp_dram + 0x20000u + (DSP_OFF_FRAME_COUNTER << 1));
    uint32_t read_base  = ((int16_t)(fc1 - fc0) > 0) ? 0x20000u : 0x00000u;
    uint32_t write_base = (read_base == 0u) ? 0x20000u : 0x00000u;

    sync_voice_configs(read_base);
    mix_dsp_frame(write_base, clear_dirty);

    g_v3ds.stats.dsp_frames++;
    uint16_t fc = (uint16_t)(g_v3ds.stats.dsp_frames & 0xFFFFu);
    wr_u16_le(g_dsp_dram + write_base + (DSP_OFF_FRAME_COUNTER << 1), fc);

    /* Wake guest audio threads waiting on DSP semaphore OR pipe 2 interrupt */
    v3ds_event_signal(g_v3ds.h_dsp_sema_event);
    v3ds_event_signal(g_v3ds.h_dsp_pipe_event);
}

void v3ds_dsp_tick_frame(void) {
#if defined(VITA3DS_HOST_ONLY)
    if (!g_dsp_loaded) return;

    /* Exact 32,000 Hz pacing @ 60 Hz VBlank (533.333 samples/frame = 10/3 x 160-sample DSP ticks) */
    g_dsp_sub_accum += 533333u;
    int subs = 0;
    while (g_dsp_sub_accum >= 160000u) {
        g_dsp_sub_accum -= 160000u;
        subs++;
    }
    for (int sub = 0; sub < subs; ++sub) {
        v3ds_dsp_tick_once(sub == (subs - 1));
    }
#else
    /* On Vita, vita_dsp_audio_thread on Core 2 paces exact 5 ms hardware-clocked DSP ticks */
    (void)g_dsp_sub_accum;
#endif
}

void v3ds_dsp_handle_ipc(V3dsCpu *cpu, uint32_t *cmd) {
    uint16_t id = (uint16_t)(cmd[0] >> 16);
    switch (id) {
    case 0x0001: /* RecvData */
        cmd[0] = 0x00010080u;
        cmd[1] = 0u;
        cmd[2] = 1u; /* DSP ready */
        break;
    case 0x0002: /* RecvDataIsReady */
        cmd[0] = 0x00020080u;
        cmd[1] = 0u;
        cmd[2] = 1u;
        break;
    case 0x000C: /* ConvertProcessAddressFromDspDram */ {
        uint32_t dsp_addr = cmd[1];
        cmd[0] = 0x000C0080u;
        cmd[1] = 0u;
        cmd[2] = V3DS_DSP_DRAM_VA + ((dsp_addr & 0x1FFFFu) << 1);
        break;
    }
    case 0x000D: /* WriteProcessPipe */ {
        uint32_t chan = cmd[1];
        uint32_t size = cmd[2];
        uint32_t buf_va = cmd[4];
        if (chan == 2u && size >= 2u) {
            uint16_t state = v3ds_ld16(buf_va);
            if (state == 0u || state == 2u /* Init / InitWithState */) {
                g_dsp_pipe_read_pos = 0u;
                g_dsp_pipe_avail = sizeof(g_dsp_pipe_audio_resp);
                v3ds_event_signal(g_v3ds.h_dsp_pipe_event);
            }
        }
        cmd[0] = 0x000D0040u;
        cmd[1] = 0u;
        break;
    }
    case 0x000E: /* ReadPipe */
    case 0x0010: /* ReadPipeIfPossible */ {
        uint32_t chan = cmd[1];
        uint32_t size = cmd[3] & 0xFFFFu;
        uint32_t sbuf_va = v3ds_ld32(cpu->tls_va + 0x184u);
        uint32_t nread = 0u;
        if (chan == 2u && g_dsp_pipe_avail > 0u && sbuf_va != 0u) {
            uint32_t avail = g_dsp_pipe_avail - g_dsp_pipe_read_pos;
            nread = (size < avail) ? size : avail;
            if (nread > 0u) {
                memcpy(v3ds_va_to_host(sbuf_va),
                       ((const uint8_t *)g_dsp_pipe_audio_resp) + g_dsp_pipe_read_pos, nread);
                g_dsp_pipe_read_pos += nread;
                if (g_dsp_pipe_read_pos >= g_dsp_pipe_avail) {
                    g_dsp_pipe_avail = 0u;
                    g_dsp_pipe_read_pos = 0u;
                }
            }
        }
        cmd[0] = ((uint32_t)id << 16) | 0x0082u;
        cmd[1] = 0u;
        cmd[2] = nread;
        cmd[3] = (nread << 14) | 2u;
        cmd[4] = sbuf_va;
        break;
    }
    case 0x000F: /* GetPipeReadableSize */ {
        uint32_t chan = cmd[1];
        cmd[0] = 0x000F0080u;
        cmd[1] = 0u;
        cmd[2] = (chan == 2u) ? (g_dsp_pipe_avail - g_dsp_pipe_read_pos) : 0u;
        break;
    }
    case 0x0011: /* LoadComponent */
        g_dsp_loaded = true;
        v3ds_mem_map_pages(V3DS_DSP_DRAM_VA, g_dsp_dram, sizeof(g_dsp_dram));
        cmd[0] = 0x00110080u;
        cmd[1] = 0u;
        cmd[2] = 1u; /* loaded = true */
        break;
    case 0x0012: /* UnloadComponent */
        g_dsp_loaded = false;
        cmd[0] = 0x00120040u;
        cmd[1] = 0u;
        break;
    case 0x0015: /* RegisterInterruptEvents */ {
        uint32_t type = cmd[1];
        uint32_t chan = cmd[2];
        uint32_t h_evt = cmd[4];
        if (type == 2u && chan == 2u && h_evt != 0u) {
            g_v3ds.h_dsp_pipe_event = h_evt;
        }
        cmd[0] = 0x00150040u;
        cmd[1] = 0u;
        break;
    }
    case 0x0016: /* GetSemaphoreEventHandle */
        cmd[0] = 0x00160042u;
        cmd[1] = 0u;
        cmd[2] = 0x00u;
        cmd[3] = g_v3ds.h_dsp_sema_event;
        break;
    case 0x0017: /* SetSemaphoreMask */
    case 0x0007: /* SetSemaphore */
    case 0x0013: /* FlushDataCache */
    case 0x0014: /* InvalidateDataCache */
    case 0x001F: /* GetHeadphoneStatus */
        cmd[0] = ((uint32_t)id << 16) | 0x0080u;
        cmd[1] = 0u;
        cmd[2] = 0u;
        break;
    default:
        cmd[0] = ((uint32_t)id << 16) | 0x0040u;
        cmd[1] = 0u;
        break;
    }
}
