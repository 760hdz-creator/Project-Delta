/* DSOUND (XDK 5849) HLE at the C-API level (ported from Project Underground's XDK 5659 version).
 *
 * The game calls DSOUND only through the C wrappers listed in recomp/hle.txt (IDirectSound_*,
 * IDirectSoundBuffer_*, DirectSoundCreate*, DirectSoundDoWork) and through the vtable of the
 * IDirectSoundStream objects it creates (the WMV player). Every other DSOUND function is lifted as
 * an HLE stub that fails loudly (recomp/lift.py), so the library never runs on our fake objects.
 *
 * Objects are small guest allocations; the guest only passes their addresses back to us, except the
 * stream, whose vtable points at HLE sentinels (HSENTINEL_BASE + slot*4, dispatched from
 * x86_call_indirect). Refcounts are cosmetic and objects are never freed.
 *
 * A host mixer thread owns the play cursors: buffers advance only as audio is mixed, so status and
 * cursor queries move in real time. Output is waveOut 48 kHz stereo s16; without a device (or with
 * RC_NOAUDIO=1) the mixer still runs, paced by Sleep, and discards its output. RC_WAVDUMP=<file>
 * writes the mixed output as raw s16 stereo 48 kHz. RC_DSLOG=1 traces IDirectSoundBuffer calls.
 */
#include <windows.h>
#include <mmsystem.h>
#include <math.h>
#include "rt.h"

#define OUT_RATE    48000
#define OUT_FRAMES  480          /* 10 ms per output buffer */
#define OUT_BUFS_MAX 8
/* Output buffers queued ahead (RC_AUDIOBUFS, 2..8). Each is 10 ms of latency between the mixer, which is in step
 * with the game, and the speakers: cutscene speech measured ~80 ms behind the picture with 4 x 20 ms. */
static int out_bufs(void) {
    static int n;
    if (!n) {
        const char *e = getenv("RC_AUDIOBUFS");
#ifdef __ANDROID__
        n = 6;
#else
        n = 4;   /* 3 underruns through waveOut */
#endif
        if (e && *e) n = atoi(e);
        if (n < 2) n = 2;
        if (n > OUT_BUFS_MAX) n = OUT_BUFS_MAX;
    }
    return n;
}

#define MAX_BUFFERS 512
#define DSBSTATUS_PLAYING 0x1
#define DSBSTATUS_LOOPING 0x4
#define DSBPLAY_LOOPING   0x1
#define DSBPLAY_FROMSTART 0x2
#define WAVE_FORMAT_PCM_       1
#define WAVE_FORMAT_XBOX_ADPCM 0x69
#define XMEDIAPACKET_STATUS_SUCCESS 0
#define XMEDIAPACKET_STATUS_PENDING 0x8000000Au   /* E_PENDING: THUG's streamer polls packet status for it */
#define XMEDIAPACKET_STATUS_FLUSHED 0x80004004u   /* E_ABORT */

typedef struct {
    uint16_t tag, channels, block_align, bits;
    uint32_t rate;
} Fmt;

/* Voice levels. Each voice (buffer or stream) is sent to up to 8 mix bins, each with its own level; the hardware level
 * per bin is volume - headroom + bin level, with -64 dB = mute (XDK 5659 0x1C3356). THUG keeps SetVolume at 0 and puts
 * every slider, pan and distance into the bin levels (33D70 and 33EC0 streams, 3EC30 sound effects). */
#define DSMIXBINS_MAX 8
#define DSBHEADROOM_DEFAULT_ 600
#define DSBVOLUME_HW_MIN (-6400)
typedef struct {
    int32_t volume;              /* hundredths of a dB, <= 0 */
    int32_t headroom;
    int nbins;                   /* bins the voice is routed to */
    uint8_t bins[DSMIXBINS_MAX];
    int32_t bin_vol[32];         /* level per bin, hundredths of a dB */
    float gl, gr;                /* resulting gain in the stereo output (levels_update) */
    int kind;                    /* MIX_*: which player mix trim applies */
    int use3d;                   /* Use3DVoiceData */
    struct { int32_t dist, cone, front, back, pitch; float az, el; } d3;   /* Set3DVoiceData: hundredths of a dB; degrees, right and up */
} Levels;
enum { MIX_NONE, MIX_SFX, MIX_VOICE, MIX_MUSIC };

typedef struct {
    uint32_t guest;              /* object address the guest holds */
    Fmt fmt;
    uint32_t data, bytes;        /* guest audio data the mixer plays: the play region of src */
    uint32_t src, srcbytes;      /* SetBufferData / created buffer */
    uint32_t pr_start, pr_len;   /* SetPlayRegion (bytes; len 0 = to the end) */
    uint32_t owned;              /* buffer we allocated at create (freed on Release); 0 if none */
    uint32_t freq;               /* 0 = fmt.rate */
    Levels lv;
    int playing, looping;
    double pos;                  /* in frames */
    float cl, cr;                /* gain at the end of the last block; below 0: start at the voice's own */
    int32_t adpcm_block;         /* decoded block cache */
    int16_t adpcm[2 * 65];
} Voice;

static CRITICAL_SECTION g_lock;
static Voice g_voices[MAX_BUFFERS];
static int g_nvoices;
static uint32_t g_ds_obj;        /* the IDirectSound the game holds */

/* ---- streams (music, cutscene speech; Xbox ADPCM is decoded to PCM as packets arrive). A packet completes when
 * the mixer has played past its end, not when it is submitted: the game queues dwMaxAttachedPackets packets and
 * refills each one as it completes (completed at once, it streamed whole tracks into the FIFO in seconds). ---- */
#define FIFO_BYTES (4u << 20)
#define STREAM_QUEUE 64
typedef struct { uint32_t end, size, pdone, pstat, evh, ctx; } Packet;
typedef struct {
    uint32_t guest;
    int adpcm;                   /* source is Xbox ADPCM (fmt below is the decoded PCM) */
    uint32_t maxpk;
    Packet q[STREAM_QUEUE];      /* attached packets, oldest first */
    int qh, qn;
    Fmt fmt;
    int paused;
    int release;                 /* FlushEx with a release: 1 fading out, 2 done (silent until Flush) */
    Levels lv;
    uint32_t callback, context;  /* DSSTREAMDESC lpfnCallback / lpvContext: run on packet completion */
    uint32_t outbuf;             /* SetOutputBuffer: a mix-in buffer (XACT 3D sounds: shots, impacts, speech). The
                                  * stream's own bins then only feed that buffer, so it plays at the buffer's levels */
    uint8_t *fifo;               /* raw packet bytes in fmt */
    uint32_t rd, wr;             /* byte counters, wrap at FIFO_BYTES */
    double frac;                 /* fractional source frame */
    uint32_t freq;               /* SetPitch; 0 = fmt.rate */
    float cl, cr;                /* as in Voice */
    double dry;                  /* when it ran dry (host ms); 0: it did not, or was flushed */
    int started;                 /* mixing (RC_AVSYNCLOG: logs the first sample after an underrun) */
    double av_t0, av_last, av_log;  /* RC_AVSYNCLOG: first sample / last mix / last log (host ms) */
    uint64_t av_frames;          /* RC_AVSYNCLOG: source frames played since av_t0 */
    int av_starves;              /* RC_AVSYNCLOG: underruns since av_t0 (each one delays the rest of the sound) */
} Stream;
#define MAX_STREAMS 256
static Stream g_streams[MAX_STREAMS];
static int g_nstreams;
static uint32_t g_stream_vtbl;

#define STREAM_SLOTS 32

/* ------------------------------------------------------------------ helpers */

double host_ms(void) {
    static LARGE_INTEGER f;
    LARGE_INTEGER t;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
}

/* RC_AVSYNCLOG=1: cutscene/stream timing (hle.c hooks) plus, here, when each stream's first sample is mixed and
 * how much audio sits in the output queue (mixed but not yet heard). */
static int g_avlog = -1;
static int avlog(void) { if (g_avlog < 0) { const char *e = getenv("RC_AVSYNCLOG"); g_avlog = e && *e == '1'; } return g_avlog; }

static void ret_std(X86Context *c, int nargs, uint32_t eax) {
    c->eax = eax;
    c->esp += 4 + 4 * nargs;
}

static void read_fmt(uint32_t wfx, Fmt *f) {
    if (!wfx) { f->tag = WAVE_FORMAT_PCM_; f->channels = 2; f->rate = 48000; f->bits = 16; f->block_align = 4; return; }
    f->tag = RD16(wfx);
    f->channels = RD16(wfx + 2);
    f->rate = RD32(wfx + 4);
    f->block_align = RD16(wfx + 12);
    f->bits = RD16(wfx + 14);
    if (f->channels < 1) f->channels = 1;
    if (f->channels > 2) f->channels = 2;   /* 6-channel would need mix bins: not used by the game so far */
    if (!f->block_align) f->block_align = (uint16_t)(f->channels * f->bits / 8);
}

static uint32_t fmt_frames(const Fmt *f, uint32_t bytes) {
    if (f->tag == WAVE_FORMAT_XBOX_ADPCM) return bytes / (36u * f->channels) * 64u;
    return f->block_align ? bytes / f->block_align : 0;
}

static uint32_t frames_to_bytes(const Fmt *f, uint32_t frames) {
    if (f->tag == WAVE_FORMAT_XBOX_ADPCM) return frames / 64u * 36u * f->channels;
    return frames * f->block_align;
}

static Voice *voice_of(uint32_t guest) {
    for (int i = 0; i < g_nvoices; i++)
        if (g_voices[i].guest == guest) return &g_voices[i];
    rt_fatal("DSOUND: unknown buffer object %08X", guest);
}

/* Xbox ADPCM = IMA ADPCM, 36-byte blocks per channel: 4-byte header (sample, step index) then
 * 64 nibble samples interleaved in 4-byte words per channel. The header sample is not output
 * (64 frames per block), matching DSOUND's own frame accounting. */
static const int ima_index[16] = { -1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8 };
static const int ima_step[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97,
    107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871,
    5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623,
    27086, 29794, 32767 };

static void adpcm_decode_block(uint32_t src, int ch, int16_t *out /* [64*ch] interleaved */) {
    for (int c = 0; c < ch; c++) {
        int pred = (int16_t)RD16(src + 4 * c);
        int idx = RD8(src + 4 * c + 2);
        if (idx > 88) idx = 88;
        int n = 0;
        for (int word = 0; word < 8; word++) {
            uint32_t w = RD32(src + 4 * ch + (word * ch + c) * 4);
            for (int k = 0; k < 8; k++, w >>= 4) {
                int nib = w & 15, step = ima_step[idx];
                int diff = step >> 3;
                if (nib & 1) diff += step >> 2;
                if (nib & 2) diff += step >> 1;
                if (nib & 4) diff += step;
                pred += (nib & 8) ? -diff : diff;
                if (pred > 32767) pred = 32767;
                if (pred < -32768) pred = -32768;
                idx += ima_index[nib];
                if (idx < 0) idx = 0;
                if (idx > 88) idx = 88;
                out[n++ * ch + c] = (int16_t)pred;
            }
        }
    }
}

/* One source frame as floats in [-1, 1]. */
static void voice_frame(Voice *v, uint32_t frame, float *l, float *r) {
    const Fmt *f = &v->fmt;
    float a, b;
    if (f->tag == WAVE_FORMAT_XBOX_ADPCM) {
        int32_t blk = (int32_t)(frame / 64);
        if (blk != v->adpcm_block) {
            adpcm_decode_block(v->data + (uint32_t)blk * 36u * f->channels, f->channels, v->adpcm);
            v->adpcm_block = blk;
        }
        int k = (int)(frame % 64) * f->channels;
        a = v->adpcm[k] / 32768.0f;
        b = f->channels == 2 ? v->adpcm[k + 1] / 32768.0f : a;
    } else {
        uint32_t p = v->data + frame * f->block_align;
        if (f->bits == 8) {
            a = ((int)RD8(p) - 128) / 128.0f;
            b = f->channels == 2 ? ((int)RD8(p + 1) - 128) / 128.0f : a;
        } else {
            a = (int16_t)RD16(p) / 32768.0f;
            b = f->channels == 2 ? (int16_t)RD16(p + 2) / 32768.0f : a;
        }
    }
    *l = a; *r = b;
}

static float db_gain(int32_t vol) {
    if (vol >= 0) return 1.0f;
    if (vol <= DSBVOLUME_HW_MIN) return 0.0f;
    return powf(10.0f, vol / 2000.0f);
}

/* Stereo downmix of the mix bins: 0/1 front, 2 center, 4/5 back, 6/7 and 8/9 the crosstalk (3D) front and back pairs;
 * center and back at -3 dB. Left out: 3 (low frequency: the same sound again for a subwoofer), 10 (I3DL2 reverb) and up
 * (effect sends, no DSP here). */
/* Player mix trims in dB (settings.ini or environment): RC_MIXSFX (sound effect buffers), RC_MIXVOICE (mono
 * streams: positional speech), RC_MIXMUSIC (stereo streams: music). All 0 by default: the game's own mix, as on the
 * Xbox (the +4 music / +3 voice / -4 effects of the THUG port made music loud and shots quiet). The output has a soft
 * limiter, so the trims do not clip. */
static float mix_trim(int kind) {
    static float t[4];
    static int init;
    if (!init) {
        static const char *const names[4] = {NULL, "RC_MIXSFX", "RC_MIXVOICE", "RC_MIXMUSIC"};
        static const float defs[4] = {0, 0, 0, 0};
        for (int k = 0; k < 4; k++) {
            const char *e = names[k] ? getenv(names[k]) : NULL;
            float db = e && *e ? (float)atof(e) : defs[k];
            if (db > 12) db = 12;
            t[k] = powf(10.0f, db / 20.0f);
        }
        init = 1;
    }
    return t[kind & 3];
}

/* The 3D part of a voice's volume. XACT gives a stream the distance and cone, and the direction to the mix-in buffer the
 * stream plays into (its own 3D calculator is lifted, recomp/lift.py DSOUND_LIFT). Without it every sound of the level was
 * as loud as if it were next to you. */
static int32_t vol3d(const Levels *lv) { return lv->use3d ? lv->d3.dist + lv->d3.cone : 0; }
static double pitch3d(const Levels *lv) { return lv->use3d && lv->d3.pitch ? exp2(lv->d3.pitch / 4096.0) : 1; }

static void levels_update(Levels *lv) {
    static const float left[10]  = {1, 0, 0.7071f, 0, 0.7071f, 0, 1, 0, 0.7071f, 0};
    static const float right[10] = {0, 1, 0.7071f, 0, 0, 0.7071f, 0, 1, 0, 0.7071f};
    float gl = 0, gr = 0;
    for (int i = 0; i < lv->nbins; i++) {
        int b = lv->bins[i];
        if (b >= 10) continue;
        int32_t d = vol3d(lv);
        if (lv->use3d && b >= 6) d += b < 8 ? lv->d3.front : lv->d3.back;
        float g = db_gain(lv->volume - lv->headroom + lv->bin_vol[b] + d);
        gl += left[b] * g;
        gr += right[b] * g;
    }
    if (lv->use3d) {   /* for the hardware's head filters: the far ear hears less */
        float p = sinf(lv->d3.az * 0.0174533f) * cosf(lv->d3.el * 0.0174533f);
        if (p > 0) gl *= 1 - 0.75f * p; else gr *= 1 + 0.75f * p;
    }
    int kind = lv->kind == MIX_SFX && lv->headroom != DSBHEADROOM_DEFAULT_ ? MIX_NONE : lv->kind;
    float t = mix_trim(kind);
    lv->gl = gl * t;
    lv->gr = gr * t;
}

/* SetMixBinVolumes (0x1BE6CA): only the bins listed change, the others keep their level. `mb` is a guest DSMIXBINS
 * {count, {bin, LONG volume} *}. */
static void levels_bin_volumes(Levels *lv, uint32_t mb) {
    uint32_t n = mb ? RD32(mb) : 0, pairs = mb ? RD32(mb + 4) : 0;
    for (uint32_t i = 0; pairs && i < n && i < 32; i++)
        lv->bin_vol[RD32(pairs + i * 8) & 31] = (int32_t)RD32(pairs + i * 8 + 4);
    levels_update(lv);
}

/* Set3DVoiceData: DS3DVOICEDATA {flags, distance, cone, front, back, 2 center, 2 reverb, pitch, azimuth, elevation, ...}.
 * Only the parts whose flag is set are meant. */
static void levels_3d(Levels *lv, uint32_t p) {
    if (!p) return;
    uint32_t f = RD32(p);
    if (f & 1) lv->d3.dist = (int32_t)RD32(p + 4);
    if (f & 2) lv->d3.cone = (int32_t)RD32(p + 8);
    if (f & 4) { lv->d3.front = (int32_t)RD32(p + 12); lv->d3.back = (int32_t)RD32(p + 16); }
    if (f & 0x20) lv->d3.pitch = (int32_t)RD32(p + 36);
    if (f & 0x40) { uint32_t a = RD32(p + 40), e = RD32(p + 44); memcpy(&lv->d3.az, &a, 4); memcpy(&lv->d3.el, &e, 4); }
    levels_update(lv);
}

/* SetMixBins (0x1BF62C), also at creation: routing and levels. No list: the defaults of the XDK (0x1C7B94 for 3D
 * voices, else 0x1C798C by channel count; all at 0 dB). */
static void levels_mix_bins(Levels *lv, uint32_t mb, int is3d) {
    static const uint8_t def3d[5] = {6, 8, 7, 9, 10};
    uint32_t n = mb ? RD32(mb) : 0, pairs = mb ? RD32(mb + 4) : 0;
    if (!mb) {
        lv->nbins = is3d ? 5 : 2;   /* mono and stereo: front pair */
        for (int i = 0; i < lv->nbins; i++) { lv->bins[i] = is3d ? def3d[i] : (uint8_t)i; lv->bin_vol[lv->bins[i]] = 0; }
    } else {
        if (n > DSMIXBINS_MAX) n = DSMIXBINS_MAX;
        if (!pairs) n = 0;
        lv->nbins = (int)n;
        for (uint32_t i = 0; i < n; i++) lv->bins[i] = (uint8_t)(RD32(pairs + i * 8) & 31);
        levels_bin_volumes(lv, mb);
    }
    levels_update(lv);
}

/* RC_DSLOG: a guest DSMIXBINS as text */
static const char *mixbins_text(uint32_t mb, char *buf, size_t cap) {
    uint32_t n = mb ? RD32(mb) : 0, pairs = mb ? RD32(mb + 4) : 0;
    size_t k = 0;
    buf[0] = 0;
    for (uint32_t i = 0; pairs && i < n && i < 16 && k + 24 < cap; i++)
        k += (size_t)snprintf(buf + k, cap - k, " %u:%d", RD32(pairs + i * 8), (int)RD32(pairs + i * 8 + 4));
    return buf;
}
static int dslog(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("RC_DSLOG"); v = e && *e == '1'; }
    return v;
}

/* ------------------------------------------------------------------ mixer */

static void mix_voice(Voice *v, float *out, int n) {
    uint32_t frames = fmt_frames(&v->fmt, v->bytes);
    if (!v->data || !frames) { v->playing = 0; return; }
    uint32_t rate = v->freq ? v->freq : v->fmt.rate;
    double step = (double)rate / OUT_RATE * pitch3d(&v->lv);
    if (v->cl < 0) { v->cl = v->lv.gl; v->cr = v->lv.gr; }
    float gl = v->cl, gr = v->cr, dl = (v->lv.gl - gl) / n, dr = (v->lv.gr - gr) / n;   /* a step in the volume clicks */
    v->cl = v->lv.gl; v->cr = v->lv.gr;
    for (int i = 0; i < n; i++) {
        if (v->pos >= frames) {
            if (!v->looping) { v->playing = 0; v->pos = 0; return; }
            v->pos = fmod(v->pos, frames);
        }
        float l, r, l1, r1;   /* linear interpolation between frame k and k+1 (wraps when looping) */
        uint32_t k = (uint32_t)v->pos, k1 = k + 1 < frames ? k + 1 : v->looping ? 0 : k;
        float t = (float)(v->pos - k);
        voice_frame(v, k1, &l1, &r1);
        voice_frame(v, k, &l, &r);
        l += (l1 - l) * t; r += (r1 - r) * t;
        out[2 * i] += l * (gl += dl);
        out[2 * i + 1] += r * (gr += dr);
        v->pos += step;
    }
}

static int g_gaps; static double g_gap_ms;   /* streams that ran dry and went on */
static void mix_stream(Stream *s, float *out, int n) {
    if (!s->guest || s->paused || !s->fifo || s->release == 2) return;
    float gl = s->lv.gl, gr = s->lv.gr;
    if (s->outbuf) {   /* routed into a mix-in buffer: that buffer's levels (volume, 3D bins) times the stream volume */
        for (int i = 0; i < g_nvoices; i++)
            if (g_voices[i].guest == s->outbuf) {
                float sg = db_gain(s->lv.volume + vol3d(&s->lv));
                gl = g_voices[i].lv.gl * sg;
                gr = g_voices[i].lv.gr * sg;
                break;
            }
    }
    const Fmt *f = &s->fmt;
    if (f->tag != WAVE_FORMAT_PCM_ || !f->block_align) return;
    double step = (double)(s->freq ? s->freq : f->rate) / OUT_RATE * pitch3d(&s->lv);
    if (!s->started) { s->cl = gl; s->cr = gr; }
    if (s->release) gl = gr = 0;
    float tl = gl, tr = gr, dl = (gl - s->cl) / n, dr = (gr - s->cr) / n;
    gl = s->cl; gr = s->cr; s->cl = tl; s->cr = tr;
    for (int i = 0; i < n; i++) {
        if (s->wr - s->rd < f->block_align) {   /* underrun */
            if (s->started && avlog()) {
                s->av_starves++;
                if (s->callback) LOG("[avsync] %.1f ms stream %08X ran dry\n", host_ms(), s->guest);
            }
            if (s->started) s->dry = host_ms();
            s->started = 0;
            return;
        }
        if (!s->started) {
            s->started = 1;
            if (s->dry && host_ms() - s->dry < 300) { g_gaps++; g_gap_ms += host_ms() - s->dry; }   /* the game fed it too late: heard as a stutter */
            s->dry = 0;
            if (avlog()) {
                double now = host_ms();
                if (now - s->av_last > 1000) { s->av_t0 = s->av_log = now; s->av_frames = 0; s->av_starves = 0; }
                LOG("[avsync] %.1f ms stream %08X first sample mixed (out frame +%d)\n", now, s->guest, i);
            }
        }
        if (avlog() && i == 0) {   /* stream clock vs wall clock: "behind" = time lost to underruns */
            double now = host_ms();
            s->av_last = now;
            if (now - s->av_log > 2000) {
                double played = (double)s->av_frames * 1000.0 / f->rate, wall = now - s->av_t0;
                s->av_log = now;
                LOG("[avsync] %.1f ms stream %08X played %.0f ms, wall %.0f ms, behind %.0f ms, underruns %d\n",
                    now, s->guest, played, wall, wall - played, s->av_starves);
            }
        }
        const uint8_t *p = s->fifo + (s->rd % FIFO_BYTES);
        float l, r;
        if (f->bits == 8) { l = (p[0] - 128) / 128.0f; r = f->channels == 2 ? (p[1] - 128) / 128.0f : l; }
        else {
            l = *(const int16_t *)p / 32768.0f;
            r = f->channels == 2 ? *(const int16_t *)(p + 2) / 32768.0f : l;
        }
        if (s->wr - s->rd >= 2u * f->block_align) {   /* linear interpolation with the next frame */
            const uint8_t *q = s->fifo + ((s->rd + f->block_align) % FIFO_BYTES);
            float l1, r1, t = (float)s->frac;
            if (f->bits == 8) { l1 = (q[0] - 128) / 128.0f; r1 = f->channels == 2 ? (q[1] - 128) / 128.0f : l1; }
            else {
                l1 = *(const int16_t *)q / 32768.0f;
                r1 = f->channels == 2 ? *(const int16_t *)(q + 2) / 32768.0f : l1;
            }
            l += (l1 - l) * t; r += (r1 - r) * t;
        }
        out[2 * i] += l * (gl += dl);
        out[2 * i + 1] += r * (gr += dr);
        s->frac += step;
        while (s->frac >= 1.0) { s->frac -= 1.0; s->rd += f->block_align; s->av_frames++; }
    }
}

/* Master volume, RC_VOLUME=0..100 (launcher, F1 menu; default 70): gain (v/100)^2, so 70 = -6 dB. The game's mix
 * at full scale peaked into the limiter in fights. */
volatile int g_volume = -1;
int dsound_volume(void) {
    if (g_volume < 0) {
        const char *e = getenv("RC_VOLUME");
        int v = e && *e ? atoi(e) : 70;
        g_volume = v < 0 ? 0 : v > 100 ? 100 : v;
    }
    return g_volume;
}
static float dsound_volume_gain(void) {
    float v = dsound_volume() / 100.0f;
    return v * v;
}

/* RC_DSLOG */
static float stream_az(const Stream *s) {
    for (int i = 0; i < g_nvoices; i++) if (s->outbuf && g_voices[i].guest == s->outbuf) return g_voices[i].lv.use3d ? g_voices[i].lv.d3.az : 999;
    return -999;
}
volatile int g_audio_hold;   /* in-game menu open: output silence, voices and streams stay where they are */
static void mix(int16_t *dst, int n) {
    static float acc[2 * OUT_FRAMES];
    if (g_audio_hold) { memset(dst, 0, (size_t)n * 4); return; }
    /* APU sample counter (DirectSoundGetSampleTime reads it directly; XMV paces video by it): 48 kHz frames mixed */
    static uint32_t apu_time;
    apu_time += (uint32_t)n;
    WR32(0xFE80200Cu, apu_time);
    memset(acc, 0, sizeof(float) * 2 * n);
    EnterCriticalSection(&g_lock);
    for (int i = 0; i < g_nvoices; i++)
        if (g_voices[i].playing) mix_voice(&g_voices[i], acc, n);
    for (int i = 0; i < g_nstreams; i++) mix_stream(&g_streams[i], acc, n);
    for (int i = 0; i < g_nstreams; i++) if (g_streams[i].release == 1) g_streams[i].release = 2;   /* faded out over this block */
    static int gap_t;
    if ((gap_t += n) >= 10 * OUT_RATE) {
        if (g_gaps) LOG("[dsound] %d gaps in streams in 10 s, %.0f ms\n", g_gaps, g_gap_ms);
        gap_t = g_gaps = 0; g_gap_ms = 0;
    }
    /* RC_DSLOG: once a second, what is audible (gain in dB left/right) and the peak before the clamp */
    static int frames;
    static float peak;
    if (dslog()) {
        for (int i = 0; i < 2 * n; i++) if (fabsf(acc[i]) > peak) peak = fabsf(acc[i]);
        if ((frames += n) >= OUT_RATE) {
            LOG("[dsound] levels: peak %.2f\n", peak);
            frames = 0; peak = 0;
            for (int i = 0; i < g_nvoices; i++)
                if (g_voices[i].playing)
                    LOG("[dsound]   voice %08X 3d %d dist %d front %d az %.0f ch %u %.1f / %.1f dB\n", g_voices[i].guest, g_voices[i].lv.use3d, g_voices[i].lv.d3.dist, g_voices[i].lv.d3.front, g_voices[i].lv.d3.az, g_voices[i].fmt.channels,
                        20 * log10f(g_voices[i].lv.gl + 1e-5f), 20 * log10f(g_voices[i].lv.gr + 1e-5f));
            for (int i = 0; i < g_nstreams; i++)
                if (g_streams[i].guest && g_streams[i].started)
                    LOG("[dsound]   stream %08X 3d %d dist %d cone %d pitch %d out %08X az %.0f ch %u %.1f / %.1f dB\n", g_streams[i].guest, g_streams[i].lv.use3d, g_streams[i].lv.d3.dist, g_streams[i].lv.d3.cone, g_streams[i].lv.d3.pitch, g_streams[i].outbuf, stream_az(&g_streams[i]), g_streams[i].fmt.channels,
                        20 * log10f(g_streams[i].cl + 1e-5f), 20 * log10f(g_streams[i].cr + 1e-5f));
        }
    }
    LeaveCriticalSection(&g_lock);
    const float vol = dsound_volume_gain();
    for (int i = 0; i < 2 * n; i++) {
        float a = acc[i] * vol, m = fabsf(a);
        if (m > 0.8f) a = copysignf(0.8f + 0.2f * tanhf((m - 0.8f) / 0.2f), a);   /* soft limit above -2 dB */
        float x = a * 32767.0f;
        dst[i] = (int16_t)(x > 32767.0f ? 32767 : x < -32768.0f ? -32768 : x);
    }
    /* RC_WAVDUMP=<file>: raw s16 stereo 48 kHz copy of the mixer output, for checking audio offline */
    static FILE *dump;
    static int dump_init;
    if (!dump_init++) { const char *p = getenv("RC_WAVDUMP"); if (p && *p) dump = fopen(p, "wb"); }
    if (dump) fwrite(dst, 4, (size_t)n, dump);
}

#ifndef _WIN32
/* Linux: SDL3 audio stream, kept out_bufs() buffers ahead like the waveOut queue. */
#include <SDL3/SDL.h>
static DWORD WINAPI mixer_thread(void *arg) {
    (void)arg;
    static int16_t pcm[2 * OUT_FRAMES];
    SDL_AudioStream *st = NULL;
    const char *no = getenv("RC_NOAUDIO");
    if (!(no && *no == '1') && SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        SDL_AudioSpec spec = {SDL_AUDIO_S16LE, 2, OUT_RATE};
        st = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
        if (st) SDL_ResumeAudioStreamDevice(st);
    }
    LOG("[dsound] mixer: %s\n", st ? "SDL audio 48 kHz" : "no output device (silent, paced)");
    if (!st) {
        for (;;) { mix(pcm, OUT_FRAMES); Sleep(OUT_FRAMES * 1000 / OUT_RATE); }
    }
    for (;;) {
        while (SDL_GetAudioStreamQueued(st) < out_bufs() * (int)sizeof pcm) {
            mix(pcm, OUT_FRAMES);
            SDL_PutAudioStreamData(st, pcm, sizeof pcm);
        }
        Sleep(2);
    }
}
#else
static DWORD WINAPI mixer_thread(void *arg) {
    (void)arg;
    static int16_t pcm[OUT_BUFS_MAX][2 * OUT_FRAMES];
    const int nbufs = out_bufs();
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    HWAVEOUT wo = NULL;
    HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    const char *no = getenv("RC_NOAUDIO");
    if (!(no && *no == '1')) {
        WAVEFORMATEX wf = { WAVE_FORMAT_PCM, 2, OUT_RATE, OUT_RATE * 4, 4, 16, 0 };
        if (waveOutOpen(&wo, WAVE_MAPPER, &wf, (DWORD_PTR)ev, 0, CALLBACK_EVENT) != MMSYSERR_NOERROR) wo = NULL;
    }
    LOG("[dsound] mixer: %s\n", wo ? "waveOut 48 kHz" : "no output device (silent, paced)");
    if (!wo) {
        for (;;) { mix(pcm[0], OUT_FRAMES); Sleep(OUT_FRAMES * 1000 / OUT_RATE); }
    }
    WAVEHDR hdr[OUT_BUFS_MAX];
    memset(hdr, 0, sizeof hdr);
    LOG("[dsound] output queue %d x %d ms\n", nbufs, OUT_FRAMES * 1000 / OUT_RATE);
    for (int i = 0; i < nbufs; i++) {
        hdr[i].lpData = (LPSTR)pcm[i];
        hdr[i].dwBufferLength = sizeof pcm[i];
        waveOutPrepareHeader(wo, &hdr[i], sizeof hdr[i]);
        mix(pcm[i], OUT_FRAMES);
        waveOutWrite(wo, &hdr[i], sizeof hdr[i]);
    }
    uint64_t written = (uint64_t)nbufs * OUT_FRAMES;
    double lag_t = 0;
    int underruns = 0;
    for (;;) {
        WaitForSingleObject(ev, 100);
        int done = 0;
        for (int i = 0; i < nbufs; i++) done += (hdr[i].dwFlags & WHDR_DONE) != 0;
        if (done == nbufs && ++underruns <= 20)   /* the device ran dry: audible gap (raise RC_AUDIOBUFS) */
            LOG("[dsound] output underrun %d\n", underruns);
        for (int i = 0; i < nbufs; i++) {
            if (!(hdr[i].dwFlags & WHDR_DONE)) continue;
            mix(pcm[i], OUT_FRAMES);
            waveOutWrite(wo, &hdr[i], sizeof hdr[i]);
            written += OUT_FRAMES;
        }
        if (avlog() && host_ms() - lag_t > 2000) {   /* mixed but not yet played by the device */
            MMTIME mt = { TIME_SAMPLES };
            lag_t = host_ms();
            if (waveOutGetPosition(wo, &mt, sizeof mt) == MMSYSERR_NOERROR && mt.wType == TIME_SAMPLES)
                LOG("[avsync] %.1f ms output queue %.1f ms, underruns %d\n", lag_t,
                    (double)(written - mt.u.sample) * 1000.0 / OUT_RATE, underruns);
        }
    }
}
#endif


static void dsound_init(void) {
    static int done;
    if (done++) return;
    InitializeCriticalSection(&g_lock);
    /* stream vtable: one sentinel per slot */
    g_stream_vtbl = karea_alloc(4 * STREAM_SLOTS);
    for (int i = 0; i < STREAM_SLOTS; i++) WR32(g_stream_vtbl + 4 * i, HSENTINEL_BASE + 4 * i);
    CreateThread(NULL, 0, mixer_thread, NULL, 0, NULL);
}

static Stream *stream_of(uint32_t guest) {
    for (int i = 0; i < g_nstreams; i++)
        if (guest && g_streams[i].guest == guest) return &g_streams[i];
    return NULL;
}

/* ------------------------------------------------------------------ stream vtable (XMediaObject) */

/* Completes the oldest attached packet with `status`: size done, status word, event, callback (guest thread only). */
static void stream_complete_head(X86Context *c, Stream *s, uint32_t status) {
    EnterCriticalSection(&g_lock);
    if (!s->qn) { LeaveCriticalSection(&g_lock); return; }
    Packet p = s->q[s->qh];
    s->qh = (s->qh + 1) % STREAM_QUEUE;
    s->qn--;
    uint32_t cb = s->callback, cctx = s->context;
    LeaveCriticalSection(&g_lock);
    if (dslog()) LOG("[dsound] stream %08X packet done %X size %X cb %08X\n", s->guest, status, p.size, cb);
    if (p.pdone) WR32(p.pdone, status == XMEDIAPACKET_STATUS_SUCCESS ? p.size : 0);
    if (p.pstat) WR32(p.pstat, status);
    if (p.evh) { uint32_t ev = handle_object(p.evh); if (ev) WR32(ev + 4, 1); }
    if (cb) {   /* VOID CALLBACK (LPVOID pStreamContext, LPVOID pPacketContext, DWORD dwStatus) */
        uint32_t args[3] = {cctx, p.ctx, status};
        X86Context sub = *c;
        sub.esp = c->esp - 64;
        guest_call(&sub, cb, 3, args);
    }
}
/* every packet the mixer has played past */
static void stream_complete(X86Context *c, Stream *s) {
    for (;;) {
        EnterCriticalSection(&g_lock);
        int done = s->qn && (int32_t)(s->rd - s->q[s->qh].end) >= 0;
        LeaveCriticalSection(&g_lock);
        if (!done) return;
        stream_complete_head(c, s, XMEDIAPACKET_STATUS_SUCCESS);
    }
}
static void stream_flush(X86Context *c, Stream *s) {
    EnterCriticalSection(&g_lock);
    s->rd = s->wr;
    s->dry = 0; s->started = 0; s->release = 0;
    LeaveCriticalSection(&g_lock);
    while (s->qn) stream_complete_head(c, s, XMEDIAPACKET_STATUS_FLUSHED);
}
static void streams_poll(X86Context *c) {
    for (int i = 0; i < g_nstreams; i++) if (g_streams[i].guest) stream_complete(c, &g_streams[i]);
}

static void stream_release(X86Context *c, Stream *s) {
    stream_flush(c, s);
    EnterCriticalSection(&g_lock);
    free(s->fifo);
    s->fifo = NULL;
    mem_free(s->guest);
    s->guest = 0;
    LeaveCriticalSection(&g_lock);
}

int dsound_vcall(X86Context *c, uint32_t va) {
    if (va < HSENTINEL_BASE || va >= HSENTINEL_BASE + 4 * STREAM_SLOTS || (va & 3)) return 0;
    int slot = (int)(va - HSENTINEL_BASE) / 4;
    sched_maybe_yield();
    Stream *s = stream_of(ARG(0));
    if (!s) rt_fatal("DSOUND stream method %d on unknown object %08X", slot, ARG(0));
    switch (slot) {
    case 0: /* ULONG AddRef(this) */
        ret_std(c, 1, 1);
        return 1;
    case 1: /* ULONG Release(this): pending packets complete as flushed, the slot is reused (one stream per track) */
        stream_release(c, s);
        ret_std(c, 1, 0);
        return 1;
    case 2: { /* HRESULT GetInfo(this, XMEDIAINFO *): dwFlags, dwInputSize, dwOutputSize, dwMaxLookahead */
        uint32_t p = ARG(1);
        if (p) { WR32(p, 0); WR32(p + 4, s->fmt.block_align); WR32(p + 8, 0); WR32(p + 12, 0); }
        ret_std(c, 2, 0);
        return 1;
    }
    case 3: { /* HRESULT GetStatus(this, DWORD *), bits as in the library (0x32C40B): 1 a packet slot is free, 0x10000 playing,
             * 0x20000 paused, 0x40000 starved (also paused), 0x80000 the release of FlushEx is done. XACT ends a stopped
             * track at the last one: without it the menu music went on for ever, also under the extras' movies. */
        stream_complete(c, s);
        uint32_t st = s->qn < (int)(s->maxpk ? s->maxpk : 8) && s->qn < STREAM_QUEUE ? 1 : 0;
        EnterCriticalSection(&g_lock);
        if (s->release == 2) st |= 0x80000;
        else if (s->paused) st |= 0x20000;
        else if (s->qn) st |= 0x10000;
        else if (s->dry) st |= 0x60000;
        LeaveCriticalSection(&g_lock);
        if (ARG(1)) WR32(ARG(1), st);
        ret_std(c, 2, 0);
        return 1;
    }
    case 4: { /* HRESULT Process(this, XMEDIAPACKET *in, XMEDIAPACKET *out): queued, completes once played */
        uint32_t pk = ARG(1);
        stream_complete(c, s);
        if (pk) {
            uint32_t buf = RD32(pk), size = RD32(pk + 4), pdone = RD32(pk + 8), pstat = RD32(pk + 12);
            /* +16 is a union: pContext for a stream with a callback, else hCompletionEvent. The context was read from +24, past
             * the structure: XMV, which passes each packet's time there to keep the picture with the sound, got stack garbage
             * and now and then waited for ever (intro, trailer). */
            uint32_t evh = s->callback ? 0 : RD32(pk + 16), pctx = s->callback ? RD32(pk + 16) : 0;
            if (dslog()) LOG("[dsound] stream %08X Process buf %08X size %X ev %X\n", s->guest, buf, size, evh);
            if (avlog() && s->callback)
                LOG("[avsync] %.1f ms stream %08X Process %u bytes, queued %u bytes, %d packets\n", host_ms(), s->guest,
                    size, s->wr - s->rd, s->qn);
            if (s->qn == STREAM_QUEUE) stream_complete_head(c, s, XMEDIAPACKET_STATUS_SUCCESS);   /* cannot happen */
            EnterCriticalSection(&g_lock);
            if (s->adpcm) {   /* 36-byte blocks per channel -> 64 s16 frames */
                uint32_t bb = 36u * s->fmt.channels, nb = size / bb;
                int16_t pcm[64 * 2];
                for (uint32_t b = 0; b < nb; b++) {
                    adpcm_decode_block(buf + b * bb, s->fmt.channels, pcm);
                    uint32_t n = 64u * s->fmt.channels * 2;
                    if (s->wr - s->rd + n > FIFO_BYTES) s->rd = s->wr + n - FIFO_BYTES;   /* overflow: drop oldest */
                    for (uint32_t i = 0; i < n; i++) s->fifo[(s->wr + i) % FIFO_BYTES] = ((uint8_t *)pcm)[i];
                    s->wr += n;
                }
            } else {
                if (s->wr - s->rd + size > FIFO_BYTES) s->rd = s->wr + size - FIFO_BYTES;
                for (uint32_t i = 0; i < size; i++) s->fifo[(s->wr + i) % FIFO_BYTES] = RD8(buf + i);
                s->wr += size;
            }
            Packet *p = &s->q[(s->qh + s->qn) % STREAM_QUEUE];
            p->end = s->wr; p->size = size; p->pdone = pdone; p->pstat = pstat; p->evh = evh; p->ctx = pctx;
            s->qn++;
            LeaveCriticalSection(&g_lock);
            if (pdone) WR32(pdone, 0);
            if (pstat) WR32(pstat, XMEDIAPACKET_STATUS_PENDING);
        }
        ret_std(c, 3, 0);
        return 1;
    }
    case 5: /* HRESULT Discontinuity(this) */
        ret_std(c, 1, 0);
        return 1;
    case 6: /* HRESULT Flush(this) */
        stream_flush(c, s);
        ret_std(c, 1, 0);
        return 1;
    default:
        rt_fatal("DSOUND stream vtable slot %d (+0x%X) not implemented (return %08X)", slot, slot * 4, RD32(c->esp));
    }
}

/* ------------------------------------------------------------------ C API (addresses: tools/oovpa_scan.py) */

static uint32_t create_buffer(uint32_t d) {
    /* DSBUFFERDESC: dwSize, dwFlags, dwBufferBytes, lpwfxFormat, lpMixBins, dwInputMixBin */
    uint32_t flags = RD32(d + 4), bytes = RD32(d + 8), wfx = RD32(d + 12);
    EnterCriticalSection(&g_lock);
    int slot = 0;
    while (slot < g_nvoices && g_voices[slot].guest) slot++;   /* reuse a released slot */
    if (slot >= MAX_BUFFERS) rt_fatal("DSOUND: more than %d live buffers", MAX_BUFFERS);
    Voice *v = &g_voices[slot];
    memset(v, 0, sizeof *v);
    v->guest = mem_alloc(0x40, 16);
    read_fmt(wfx, &v->fmt);
    v->adpcm_block = -1;
    v->cl = v->cr = -1;
    v->lv.headroom = DSBHEADROOM_DEFAULT_;
    v->lv.kind = MIX_SFX;
    levels_mix_bins(&v->lv, RD32(d + 16), (flags & 0x10) != 0);
    if (bytes) { v->src = v->data = v->owned = mem_alloc(bytes, 16); v->srcbytes = v->bytes = bytes; }
    if (slot == g_nvoices) g_nvoices++;
    LeaveCriticalSection(&g_lock);
    if (g_log_kernel || g_nvoices <= 4)
        LOG("[dsound] CreateSoundBuffer flags %X bytes %X fmt %X ch %u rate %u bits %u -> %08X\n", flags, bytes,
            v->fmt.tag, v->fmt.channels, v->fmt.rate, v->fmt.bits, v->guest);
    return v->guest;
}

/* Xbox ADPCM sources are decoded to s16 PCM in Process */
static void stream_format(Stream *s, uint32_t wfx) {
    read_fmt(wfx, &s->fmt);
    s->adpcm = s->fmt.tag == WAVE_FORMAT_XBOX_ADPCM;
    if (s->adpcm) { s->fmt.tag = WAVE_FORMAT_PCM_; s->fmt.bits = 16; s->fmt.block_align = (uint16_t)(2 * s->fmt.channels); }
}

static uint32_t create_stream(uint32_t d) {
    /* DSSTREAMDESC: dwFlags, dwMaxAttachedPackets, lpwfxFormat, lpfnCallback, lpvContext, lpMixBins */
    uint32_t flags = RD32(d), maxpk = RD32(d + 4), wfx = RD32(d + 8);
    EnterCriticalSection(&g_lock);
    int slot = 0;
    while (slot < g_nstreams && g_streams[slot].guest) slot++;   /* released streams are reused (one per track) */
    if (slot >= MAX_STREAMS) rt_fatal("DSOUND: more than %d live streams", MAX_STREAMS);
    {   /* live-stream high-water mark (leak check) */
        static int hw;
        int live = 1;
        for (int i = 0; i < g_nstreams; i++) if (g_streams[i].guest) live++;
        if (live > hw) { hw = live; if (hw > 32) LOG("[dsound] live streams: %d (t=%.0f s)\n", hw, sched_now_100ns() / 1e7); }
    }
    Stream *s = &g_streams[slot];
    memset(s, 0, sizeof *s);
    s->guest = mem_alloc(0x40, 16);
    WR32(s->guest, g_stream_vtbl);
    s->fifo = malloc(FIFO_BYTES);
    s->callback = RD32(d + 12);
    s->context = RD32(d + 16);
    stream_format(s, wfx);
    s->maxpk = maxpk;
    s->lv.headroom = DSBHEADROOM_DEFAULT_;
    s->lv.kind = s->fmt.channels == 2 ? MIX_MUSIC : MIX_VOICE;
    levels_mix_bins(&s->lv, RD32(d + 20), 0);
    if (slot == g_nstreams) g_nstreams++;
    LeaveCriticalSection(&g_lock);
    LOG("[dsound] CreateStream flags %X packets %u fmt %X ch %u rate %u bits %u cb %08X -> %08X\n", flags, maxpk,
        s->fmt.tag, s->fmt.channels, s->fmt.rate, s->fmt.bits, s->callback, s->guest);
    return s->guest;
}

/* play region of src -> data/bytes */
static void voice_region(Voice *v) {
    uint32_t st = v->pr_start < v->srcbytes ? v->pr_start : 0;
    uint32_t n = v->srcbytes - st;
    if (v->pr_len && v->pr_len < n) n = v->pr_len;
    v->data = v->src + st;
    v->bytes = n;
    v->adpcm_block = -1;
    if (v->pos >= fmt_frames(&v->fmt, v->bytes)) v->pos = 0;
}

/* LPDSEFFECTIMAGEDESC for XAudioDownloadEffectsImage: no DSP. Effect maps point at zeroed scratch memory so a game
 * that writes effect state (SetEffectData is a no-op) writes somewhere harmless. */
static uint32_t effect_desc(void) {
    static uint32_t desc;
    if (desc) return desc;
    enum { NFX = 32 };
    desc = mem_alloc(8 + 32 * NFX, 16);
    uint32_t scratch = mem_alloc(0x1000 * NFX, 16);
    WR32(desc, NFX);
    WR32(desc + 4, 0);
    for (int i = 0; i < NFX; i++) {   /* DSEFFECTMAP: code, size, state, size, ymem, size, scratch, size */
        uint32_t m = desc + 8 + 32 * i, a = scratch + 0x1000 * i;
        WR32(m, a); WR32(m + 4, 0x400); WR32(m + 8, a + 0x400); WR32(m + 12, 0x400);
        WR32(m + 16, a + 0x800); WR32(m + 20, 0x400); WR32(m + 24, a + 0xC00); WR32(m + 28, 0x400);
    }
    return desc;
}

/* DSVOICEPROPS (dwMixBinCount, MixBinVolumePairs[8], lPitch, lI3DL2DirectVolume, lI3DL2RoomVolume) */
static void voice_props(uint32_t p, const Levels *lv, int32_t pitch) {
    if (!p) return;
    for (int i = 0; i < 20; i++) WR32(p + 4 * i, 0);
    WR32(p, (uint32_t)lv->nbins);
    for (int i = 0; i < lv->nbins && i < DSMIXBINS_MAX; i++) {
        WR32(p + 4 + 8 * i, lv->bins[i]);
        WR32(p + 8 + 8 * i, (uint32_t)lv->bin_vol[lv->bins[i] & 31]);
    }
    WR32(p + 68, (uint32_t)pitch);
}

static uint32_t pitch_to_freq(int32_t pitch) { return (uint32_t)(48000.0 * exp2((double)pitch / 4096.0) + 0.5); }

/* the functions the lifted 3D calculator calls (0x32B099 fills this table in the library) */
static void calc3d_table(void) {
    static const uint32_t fn[10] = {0x32A965, 0x32A9AE, 0x32AB11, 0x32ABA7, 0x32ABF2, 0x32AD03, 0x32AD93, 0x32AE62, 0x32AF04, 0x32AF7D};
    for (int i = 0; i < 10; i++) WR32(0x345804 + 4 * i, fn[i]);
    WR32(0x34582C, 3);
}

/* Entry points: the C wrappers other sections call (tools/ds_map.py; argument counts from each wrapper's ret). */
int dsound_hle(X86Context *c, uint32_t va) {
    switch (va) {
    case 0x32A502: /* HRESULT DirectSoundCreate(LPGUID, LPDIRECTSOUND *, LPUNKNOWN) */
        dsound_init();
        if (!g_ds_obj) g_ds_obj = mem_alloc(16, 16);
        calc3d_table();
        if (ARG(1)) WR32(ARG(1), g_ds_obj);
        LOG("[dsound] DirectSoundCreate -> %08X\n", g_ds_obj);
        ret_std(c, 3, 0);
        return 1;
    case 0x3273CA: /* ULONG IDirectSound_Release(this) */
        ret_std(c, 1, 1);
        return 1;
    case 0x3273E0: { /* ULONG IDirectSoundBuffer_Release(this): XACT never AddRefs, so this frees */
        /* XACT releases its streams through this thunk too (C++ Release on any DSOUND object): they leaked, and
         * the Prologue hit the stream limit after ~4 min */
        Stream *st = stream_of(ARG(0));
        if (st) { stream_release(c, st); ret_std(c, 1, 0); return 1; }
        EnterCriticalSection(&g_lock);
        for (int i = 0; i < g_nvoices; i++) {
            Voice *v = &g_voices[i];
            if (v->guest != ARG(0)) continue;
            mem_free(v->guest);
            if (v->owned) mem_free(v->owned);
            memset(v, 0, sizeof *v);
            break;
        }
        LeaveCriticalSection(&g_lock);
        ret_std(c, 1, 0);
        return 1;
    }
    case 0x3273F6: /* VOID DirectSoundUse{Full,Light}HRTF[4Channel](void) */
        calc3d_table();
        c->esp += 4;
        return 1;
    case 0x327415: { /* LONG XAudioCalculatePitch(DWORD dwFrequency): 4096 * log2(f / 48000) */
        uint32_t f = ARG(0);
        int32_t p = f ? (int32_t)lround(4096.0 * log2((double)f / 48000.0)) : -0x10000;
        ret_std(c, 1, (uint32_t)p);
        return 1;
    }
    case 0x328C85: /* VOID DirectSoundDoWork(void): stream packets the mixer has played complete here */
        streams_poll(c);
        c->esp += 4;
        return 1;
    case 0x328CAE: /* HRESULT XAudioDownloadEffectsImage(LPCSTR, LPCDSEFFECTIMAGELOC, DWORD, LPDSEFFECTIMAGEDESC *) */
        if (ARG(3)) WR32(ARG(3), effect_desc());
        LOG("[dsound] XAudioDownloadEffectsImage: no DSP, empty image\n");
        ret_std(c, 4, 0);
        return 1;
    case 0x3289FB: /* HRESULT IDirectSound_SetEffectData(this, DWORD effect, DWORD offset, LPCVOID, DWORD, DWORD) */
        ret_std(c, 6, 0);
        return 1;
    case 0x328A25: /* HRESULT IDirectSound_SetMixBinHeadroom(this, DWORD bin, DWORD headroom) */
        if (dslog()) LOG("[dsound] SetMixBinHeadroom bin %u headroom %u\n", ARG(1), ARG(2));
        ret_std(c, 3, 0);
        return 1;
    case 0x32A2F4: /* HRESULT IDirectSound_SetDopplerFactor(this, FLOAT, DWORD apply) */
    case 0x32A318: /* HRESULT IDirectSound_SetRolloffFactor(this, FLOAT, DWORD apply) */
    case 0x32A33C: /* HRESULT IDirectSound_SetI3DL2Listener(this, LPCDSI3DL2LISTENER, DWORD apply): no reverb */
        ret_std(c, 3, 0);
        return 1;
    case 0x328A45: /* HRESULT IDirectSound_SynchPlayback(this) */
    case 0x329F86: /* HRESULT IDirectSound_CommitDeferredSettings(this) */
        ret_std(c, 1, 0);
        return 1;
    case 0x32A2AC: /* HRESULT IDirectSound_CreateSoundBuffer(this, LPCDSBUFFERDESC, LPDIRECTSOUNDBUFFER *, LPUNKNOWN) */
        dsound_init();
        WR32(ARG(2), create_buffer(ARG(1)));
        ret_std(c, 4, 0);
        return 1;
    case 0x32A2D0: /* HRESULT IDirectSound_CreateSoundStream(this, LPCDSSTREAMDESC, LPDIRECTSOUNDSTREAM *, LPUNKNOWN) */
        dsound_init();
        WR32(ARG(2), create_stream(ARG(1)));
        ret_std(c, 4, 0);
        return 1;
    case 0x32A549: /* HRESULT DirectSoundCreateStream(LPCDSSTREAMDESC, LPDIRECTSOUNDSTREAM *) */
        dsound_init();
        WR32(ARG(1), create_stream(ARG(0)));
        ret_std(c, 2, 0);
        return 1;
    }

    /* IDirectSoundStream_* (bare jmp wrappers: `this` is the stream) */
    switch (va) {
    case 0x328C2D: case 0x328C32: case 0x328C37: case 0x328C3C: case 0x328C41: case 0x328C46: case 0x328C4B:
    case 0x328C50: case 0x328C55: case 0x328C6D: case 0x328C72: case 0x328C77: case 0x329440: case 0x329445:
    case 0x329AA5: {
        Stream *s = stream_of(ARG(0));
        if (!s) rt_fatal("DSOUND: stream call %X on unknown object %08X (return %08X)", va, ARG(0), RD32(c->esp));
        if (dslog()) LOG("[dsound] stream %06X(%08X, %08X)\n", va, ARG(0), ARG(1));
        int nargs = va == 0x328C55 ? 4 : 2;
        EnterCriticalSection(&g_lock);
        switch (va) {
        case 0x328C2D: s->lv.volume = (int32_t)ARG(1); levels_update(&s->lv); break;      /* SetVolume */
        case 0x328C46: s->lv.headroom = (int32_t)ARG(1); levels_update(&s->lv); break;    /* SetHeadroom */
        case 0x328C4B: levels_bin_volumes(&s->lv, ARG(1)); break;                         /* SetMixBinVolumes */
        case 0x329445: levels_mix_bins(&s->lv, ARG(1), 0); break;                         /* SetMixBins */
        case 0x329440: s->outbuf = ARG(1); break;                                         /* SetOutputBuffer */
        case 0x328C50: s->paused = (ARG(1) & 1) != 0; break;                              /* Pause(DWORD) */
        case 0x328C6D: voice_props(ARG(1), &s->lv, 0); break;                             /* GetVoiceProperties */
        case 0x329AA5:                                                                    /* SetFormat(LPCWAVEFORMATEX) */
            stream_format(s, ARG(1));
            s->frac = 0; s->freq = 0;
            LOG("[dsound] stream %08X SetFormat fmt %X ch %u rate %u bits %u%s\n", s->guest, s->fmt.tag, s->fmt.channels,
                s->fmt.rate, s->fmt.bits, s->adpcm ? " (ADPCM)" : "");
            break;
        case 0x328C32: s->freq = pitch_to_freq((int32_t)ARG(1)); break;                   /* SetPitch */
        case 0x328C72: levels_3d(&s->lv, ARG(1)); break;                                  /* Set3DVoiceData */
        case 0x328C77: s->lv.use3d = ARG(1) != 0; levels_update(&s->lv); break;           /* Use3DVoiceData */
        default: break;   /* SetLFO, SetEG, SetFilter: no effect */
        }
        LeaveCriticalSection(&g_lock);
        if (va == 0x328C55) {   /* FlushEx(REFERENCE_TIME, flags): 1 async, 2 release then flush, 4 release, and the caller flushes */
            if (dslog()) LOG("[dsound] stream %08X FlushEx flags %X\n", s->guest, ARG(3));
            if (ARG(3) & 4) { EnterCriticalSection(&g_lock); if (!s->release) s->release = s->paused || !s->qn ? 2 : 1; LeaveCriticalSection(&g_lock); }
            else stream_flush(c, s);
        }
        ret_std(c, nargs, 0);
        return 1;
    }
    }

    /* IDirectSoundBuffer_* */
    int nargs;
    switch (va) {
    case 0x328A5D: case 0x328A79: case 0x328A95: case 0x328AB1: case 0x328ACD: case 0x328AE9: case 0x328B05:
    case 0x328BA1: case 0x328BBD: case 0x328BD9: case 0x328BF5: case 0x328C11: case 0x3293E8: case 0x329404:
    case 0x329A69:
        nargs = 2; break;
    case 0x328B81: case 0x329420: case 0x329A85: nargs = 3; break;
    case 0x328B21: case 0x328B5D: nargs = 4; break;
    case 0x328B45: nargs = 1; break;
    default: return 0;
    }
    if (dslog()) LOG("[dsound] %06X(%08X, %08X, %08X, %08X)\n", va, ARG(0), ARG(1), ARG(2), ARG(3));
    EnterCriticalSection(&g_lock);
    Voice *v = voice_of(ARG(0));
    switch (va) {
    case 0x328A5D: /* SetVolume(this, LONG) */
        v->lv.volume = (int32_t)ARG(1);
        levels_update(&v->lv);
        break;
    case 0x328A79: /* SetPitch(this, LONG) */
        v->freq = pitch_to_freq((int32_t)ARG(1));
        break;
    case 0x328AE9: /* SetHeadroom(this, DWORD) */
        v->lv.headroom = (int32_t)ARG(1);
        levels_update(&v->lv);
        break;
    case 0x328B05: /* SetMixBinVolumes(this, LPCDSMIXBINS) */
        levels_bin_volumes(&v->lv, ARG(1));
        break;
    case 0x329404: /* SetMixBins(this, LPCDSMIXBINS) */
        levels_mix_bins(&v->lv, ARG(1), 0);
        break;
    case 0x328B21: /* Play(this, reserved, reserved, DWORD flags) */
        v->looping = (ARG(3) & DSBPLAY_LOOPING) != 0;
        if (ARG(3) & DSBPLAY_FROMSTART) v->pos = 0;
        if (!v->playing) v->cl = v->cr = -1;
        v->playing = 1;
        break;
    case 0x328B45: /* Stop(this) */
    case 0x328B5D: /* StopEx(this, REFERENCE_TIME, DWORD flags) */
        v->playing = 0;
        break;
    case 0x328BA1: { /* GetStatus(this, LPDWORD) */
        uint32_t st = v->playing ? DSBSTATUS_PLAYING | (v->looping ? DSBSTATUS_LOOPING : 0) : 0;
        if (ARG(1)) WR32(ARG(1), st);
        break;
    }
    case 0x328BBD: /* SetCurrentPosition(this, DWORD bytes) */
        v->pos = fmt_frames(&v->fmt, ARG(1));
        break;
    case 0x328BD9: /* GetVoiceProperties(this, LPDSVOICEPROPS) */
        voice_props(ARG(1), &v->lv, 0);
        break;
    case 0x329A85: /* SetBufferData(this, LPVOID, DWORD bytes) */
        v->src = ARG(1);
        v->srcbytes = ARG(2);
        v->pr_start = v->pr_len = 0;
        v->pos = 0;
        voice_region(v);
        break;
    case 0x329420: /* SetPlayRegion(this, DWORD start, DWORD length) */
        v->pr_start = ARG(1);
        v->pr_len = ARG(2);
        voice_region(v);
        break;
    case 0x329A69: /* SetFormat(this, LPCWAVEFORMATEX) */
        read_fmt(ARG(1), &v->fmt);
        v->adpcm_block = -1;
        break;
    case 0x328BF5: /* Set3DVoiceData(this, LPCDS3DVOICEDATA) */
        levels_3d(&v->lv, ARG(1));
        break;
    case 0x328C11: /* Use3DVoiceData(this, LPUNKNOWN or BOOL) */
        v->lv.use3d = ARG(1) != 0;
        levels_update(&v->lv);
        break;
    default: /* SetLFO, SetEG, SetFilter, SetLoopRegion, SetOutputBuffer: no effect */
        break;
    }
    LeaveCriticalSection(&g_lock);
    ret_std(c, nargs, 0);
    return 1;
}
