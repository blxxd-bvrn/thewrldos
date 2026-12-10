/* MP4/MOV playback: MiniMP4 demuxing, Helix AAC-LC audio and h264bsd video.
 * PCM ('sowt'/'twos') and MPEG Layer III audio tracks are supported as well.
 * H.264 pictures are kept in presentation order and seeking restarts cleanly. */
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include "mediadec.h"
#include "mp3glue.h"
#include "../../third_party/minimp4/minimp4.h"
#include "../../third_party/helix-aac/aacdec.h"
#include "../../third_party/h264bsd/h264bsd_decoder.h"
#include "../../third_party/h264bsd/h264bsd_image.h"

static uint32_t fourcc(const char s[4]) { return (uint32_t)(uint8_t)s[0] << 24 | (uint32_t)(uint8_t)s[1] << 16 | (uint32_t)(uint8_t)s[2] << 8 | (uint8_t)s[3]; }
typedef struct { const uint8_t *d; size_t n; } mp4_mem_t;
static int mp4_read_cb(int64_t off, void *dst, size_t n, void *token) {
    const mp4_mem_t *mem = token; const uint8_t *d = mem->d; size_t total = mem->n;
    if (off < 0 || (uint64_t)off >= total) return 1;
    size_t take = n < total - (size_t)off ? n : total - (size_t)off;
    memcpy(dst, d + off, take); return take != n;
}
static void tag_copy(char *dst, int cap, const unsigned char *src) {
    if (!src) return;
    int i = 0; for (; src[i] && i < cap - 1 && i < 255; i++) dst[i] = src[i] < 128 ? (char)src[i] : '?'; dst[i] = 0;
}

enum { A_NONE, A_AAC, A_PCM_LE, A_PCM_BE, A_MP3, A_SILENCE };
typedef struct {
    const uint8_t *d; uint32_t n;
    MP4D_demux_t mp4;
    int track, kind;
    uint32_t sample;
    HAACDecoder aac;
    AACFrameInfo afi;
    int16_t pcm[2048 * 2];
    int pending, at;
    mp3s_t *mp3;
    uint8_t *mp3_data; size_t mp3_n, mp3_cap;
    uint32_t silent;
} mp4_audio_t;

static void append_mp3(mp4_audio_t *f, const uint8_t *p, size_t n) {
    if (n > SIZE_MAX - f->mp3_n) return;
    size_t need = f->mp3_n + n;
    if (need > f->mp3_cap) {
        size_t nc = f->mp3_cap ? f->mp3_cap * 2 : 65536;
        while (nc < need) nc *= 2;
        void *q = realloc(f->mp3_data, nc); if (!q) return;
        f->mp3_data = q; f->mp3_cap = nc;
    }
    memcpy(f->mp3_data + f->mp3_n, p, n); f->mp3_n += n;
}
static int mp4_sample(mp4_audio_t *f, uint32_t index, const uint8_t **data, uint32_t *bytes) {
    unsigned size, dts, dur; int sync;
    MP4D_file_offset_t off = MP4D_frame_offset(&f->mp4, (unsigned)f->track, index, &size, &dts, NULL, &dur, &sync);
    if (!off || off > f->n || size > f->n - (uint32_t)off) return 0;
    *data = f->d + off; *bytes = size; return 1;
}
mfmt_t *mp4_open(const uint8_t *d, uint32_t n, mdec_info_t *info, char *err, int errcap) {
    mp4_audio_t *f = calloc(1, sizeof *f); if (!f) return NULL;
    f->d = d; f->n = n; f->track = -1;
    mp4_mem_t mem = { d, n };
    if (!MP4D_open(&f->mp4, mp4_read_cb, &mem, n)) { free(f); snprintf(err, errcap, "not a valid MP4/MOV file"); return NULL; }
    int video_track = -1;
    for (unsigned i = 0; i < f->mp4.track_count; i++) {
        MP4D_track_t *tr = &f->mp4.track[i];
        if (tr->handler_type == MP4D_HANDLER_TYPE_VIDE && tr->sample_entry == fourcc("avc1")) video_track = (int)i;
        if (tr->handler_type == MP4D_HANDLER_TYPE_SOUN && f->track < 0) {
            f->track = (int)i;
            if (tr->sample_entry == fourcc("sowt")) f->kind = A_PCM_LE;
            else if (tr->sample_entry == fourcc("twos")) f->kind = A_PCM_BE;
            else if (tr->object_type_indication == 0x6B) f->kind = A_MP3;
            else if (tr->object_type_indication == 0x40 || tr->object_type_indication == 0x66 || tr->object_type_indication == 0x67 || tr->object_type_indication == 0x68) f->kind = A_AAC;
            info->rate = (int)tr->SampleDescription.audio.samplerate_hz;
            info->channels = (int)tr->SampleDescription.audio.channelcount;
        }
    }
    info->video = video_track >= 0;
    if (video_track >= 0) {
        MP4D_track_t *tr = &f->mp4.track[video_track];
        info->width = (int)tr->SampleDescription.video.width; info->height = (int)tr->SampleDescription.video.height;
        if (tr->sample_count && tr->timescale) {
            unsigned dts0 = 0, dts1 = 0;
            MP4D_frame_offset(&f->mp4, (unsigned)video_track, 0, &(unsigned){0}, &dts0, NULL, &(unsigned){0}, &(int){0});
            if (tr->sample_count > 1) MP4D_frame_offset(&f->mp4, (unsigned)video_track, 1, &(unsigned){0}, &dts1, NULL, &(unsigned){0}, &(int){0});
            if (dts1 > dts0) info->fps = (float)tr->timescale / (dts1 - dts0);
        }
    }
    if (f->mp4.timescale) info->ms = (uint32_t)(((uint64_t)f->mp4.duration_lo + ((uint64_t)f->mp4.duration_hi << 32)) * 1000 / f->mp4.timescale);
    if (info->rate < 4000 || info->rate > 192000) info->rate = 44100;
    if (info->channels < 1 || info->channels > 2) info->channels = 2;
    tag_copy(info->title, sizeof info->title, f->mp4.tag.title);
    tag_copy(info->artist, sizeof info->artist, f->mp4.tag.artist);
    tag_copy(info->album, sizeof info->album, f->mp4.tag.album);
    if (f->kind == A_AAC) {
        f->aac = AACInitDecoder();
        if (!f->aac) { MP4D_close(&f->mp4); free(f); return NULL; }
        f->afi.nChans = info->channels; f->afi.sampRateCore = f->afi.sampRateOut = info->rate;
        f->afi.profile = AAC_PROFILE_LC; f->afi.outputSamps = 1024 * info->channels;
        if (AACSetRawBlockParams(f->aac, 0, &f->afi) != ERR_AAC_NONE) { f->kind = A_SILENCE; }
        snprintf(info->format, sizeof info->format, "MP4 (%sAAC-LC)", info->video ? "H.264 + " : "");
    } else if (f->kind == A_PCM_LE || f->kind == A_PCM_BE) {
        snprintf(info->format, sizeof info->format, "MP4 (%sPCM)", info->video ? "H.264 + " : "");
    } else if (f->kind == A_MP3) {
        for (uint32_t i = 0; i < f->mp4.track[f->track].sample_count; i++) {
            const uint8_t *s; uint32_t bytes;
            if (mp4_sample(f, i, &s, &bytes)) append_mp3(f, s, bytes);
        }
        if (!f->mp3_n) { MP4D_close(&f->mp4); free(f); snprintf(err, errcap, "empty MP3 track"); return NULL; }
        f->mp3 = mp3s_open(f->mp3_data, (uint32_t)f->mp3_n);
        snprintf(info->format, sizeof info->format, "MP4 (%sMP3)", info->video ? "H.264 + " : "");
    } else {
        f->kind = A_SILENCE;
        f->silent = (uint32_t)((uint64_t)info->ms * info->rate / 1000);
        snprintf(info->format, sizeof info->format, "MP4 (H.264 video)");
    }
    if (!info->ms && f->track >= 0) {
        MP4D_track_t *tr = &f->mp4.track[f->track];
        if (tr->timescale) info->ms = (uint32_t)(((uint64_t)tr->duration_lo + ((uint64_t)tr->duration_hi << 32)) * 1000 / tr->timescale);
    }
    info->kbps = info->ms ? (int)((uint64_t)n * 8 / info->ms) : 0;
    return (mfmt_t *)f;
}

int mp4_read(mfmt_t *h, int16_t *pcm, int max) {
    mp4_audio_t *f = (mp4_audio_t *)h;
    if (f->kind == A_SILENCE) {
        int n = f->silent < (uint32_t)max ? (int)f->silent : max;
        memset(pcm, 0, (size_t)n * 4); f->silent -= (uint32_t)n; return n;
    }
    int out = 0;
    while (out < max) {
        if (f->kind == A_AAC) {
            if (f->at < f->pending) {
                int take = f->pending - f->at; if (take > max - out) take = max - out;
                for (int i = 0; i < take; i++) {
                    pcm[(out + i) * 2] = f->pcm[(f->at + i) * f->afi.nChans];
                    pcm[(out + i) * 2 + 1] = f->pcm[(f->at + i) * f->afi.nChans + (f->afi.nChans > 1)];
                }
                out += take; f->at += take; continue;
            }
            const uint8_t *s; uint32_t bytes;
            if (f->sample >= f->mp4.track[f->track].sample_count || !mp4_sample(f, f->sample, &s, &bytes)) break;
            f->sample++;
            unsigned char *in = (unsigned char *)s; int left = (int)bytes;
            if (AACDecode(f->aac, &in, &left, f->pcm) != ERR_AAC_NONE) { f->pending = 0; continue; }
            AACGetLastFrameInfo(f->aac, &f->afi);
            if (f->afi.nChans < 1 || f->afi.nChans > 2 || f->afi.outputSamps <= 0) continue;
            f->pending = f->afi.outputSamps / f->afi.nChans; if (f->pending > 2048) f->pending = 2048; f->at = 0;
        } else if (f->kind == A_MP3) {
            if (out + 1152 > max) break;
            int ch, rate;
            int nf = mp3s_read(f->mp3, pcm + out * 2, &ch, &rate);
            if (nf <= 0) break;
            if (ch == 1) for (int i = nf - 1; i >= 0; i--) { pcm[(out + i) * 2] = pcm[(out + i) * 2 + 1] = pcm[out + i]; }
            out += nf;
        } else {
            const uint8_t *s; uint32_t bytes;
            if (f->sample >= f->mp4.track[f->track].sample_count || !mp4_sample(f, f->sample, &s, &bytes)) break;
            f->sample++;
            int count = (int)(bytes / 4); if (count > max - out) count = max - out;
            for (int i = 0; i < count; i++) {
                if (f->kind == A_PCM_LE) {
                    pcm[(out + i) * 2] = (int16_t)(s[i * 4] | s[i * 4 + 1] << 8);
                    pcm[(out + i) * 2 + 1] = (int16_t)(s[i * 4 + 2] | s[i * 4 + 3] << 8);
                } else {
                    pcm[(out + i) * 2] = (int16_t)(s[i * 4] << 8 | s[i * 4 + 1]);
                    pcm[(out + i) * 2 + 1] = (int16_t)(s[i * 4 + 2] << 8 | s[i * 4 + 3]);
                }
            }
            out += count;
        }
    }
    return out;
}
void mp4_close(mfmt_t *h) {
    mp4_audio_t *f = (mp4_audio_t *)h; if (!f) return;
    if (f->aac) AACFreeDecoder(f->aac);
    if (f->mp3) mp3s_close(f->mp3);
    free(f->mp3_data); MP4D_close(&f->mp4); free(f);
}

/* ---------------- H.264 pictures ---------------- */
typedef struct {
    const uint8_t *d; uint32_t n;
    MP4D_demux_t mp4;
    int track;
    storage_t *dec;
    int w, h;
    uint32_t next, shown;
    bool have;
} mp4_video_t;

static void h264_nal(mp4_video_t *v, const uint8_t *p, uint32_t n, uint32_t id) {
    uint32_t used = 0;
    /* h264bsd accepts raw NAL units; a separate start-code-only input would
     * be treated as a malformed tiny stream rather than as a delimiter. */
    if (n) {
        u32 rc = h264bsdDecode(v->dec, (uint8_t *)p, n, id, &used);
        /* On H264BSD_HDRS_RDY the decoder deliberately consumes no bytes:
         * feed the same picture NAL again now that SPS/PPS are active. */
        if (rc == H264BSD_HDRS_RDY && used == 0) h264bsdDecode(v->dec, (uint8_t *)p, n, id, &used);
    }
}
static void h264_params(mp4_video_t *v) {
    for (int i = 0;; i++) {
        int n = 0; const void *p = MP4D_read_sps(&v->mp4, (unsigned)v->track, i, &n); if (!p) break;
        h264_nal(v, p, (uint32_t)n, 0);
    }
    for (int i = 0;; i++) {
        int n = 0; const void *p = MP4D_read_pps(&v->mp4, (unsigned)v->track, i, &n); if (!p) break;
        h264_nal(v, p, (uint32_t)n, 0);
    }
}
void *mp4_video_open(const uint8_t *d, uint32_t n, int *w, int *h, float *fps) {
    mp4_video_t *v = calloc(1, sizeof *v); if (!v) return NULL;
    v->d = d; v->n = n; v->track = -1;
    mp4_mem_t mem = { d, n };
    if (!MP4D_open(&v->mp4, mp4_read_cb, &mem, n)) { free(v); return NULL; }
    for (unsigned i = 0; i < v->mp4.track_count; i++) if (v->mp4.track[i].handler_type == MP4D_HANDLER_TYPE_VIDE && v->mp4.track[i].sample_entry == fourcc("avc1")) { v->track = (int)i; break; }
    if (v->track < 0) { MP4D_close(&v->mp4); free(v); return NULL; }
    MP4D_track_t *tr = &v->mp4.track[v->track];
    /* h264bsd implements Baseline CAVLC, not Main/High-profile CABAC. */
    if (tr->CodecDescription.avc1.AVCProfileIndication != 66) {
        MP4D_close(&v->mp4); free(v); return NULL;
    }
    v->w = (int)tr->SampleDescription.video.width; v->h = (int)tr->SampleDescription.video.height;
    if (v->w <= 0 || v->h <= 0 || v->w > 4096 || v->h > 4096) { MP4D_close(&v->mp4); free(v); return NULL; }
    v->dec = h264bsdAlloc();
    if (!v->dec || h264bsdInit(v->dec, 0) != H264BSD_RDY) { if (v->dec) h264bsdFree(v->dec); MP4D_close(&v->mp4); free(v); return NULL; }
    h264_params(v);
    *w = v->w; *h = v->h; *fps = 25;
    if (tr->sample_count > 1 && tr->timescale) {
        unsigned a, b;
        MP4D_frame_offset(&v->mp4, (unsigned)v->track, 0, &(unsigned){0}, &a, NULL, &(unsigned){0}, &(int){0});
        MP4D_frame_offset(&v->mp4, (unsigned)v->track, 1, &(unsigned){0}, &b, NULL, &(unsigned){0}, &(int){0});
        if (b > a) *fps = (float)tr->timescale / (b - a);
    }
    return v;
}
int mp4_video_frame(void *h, double t, uint32_t *px, int stride) {
    mp4_video_t *v = h; MP4D_track_t *tr = &v->mp4.track[v->track];
    if (!tr->sample_count) return 0;
    uint32_t target = 0;
    for (uint32_t i = 0; i < tr->sample_count; i++) {
        unsigned pts, dur;
        MP4D_frame_offset(&v->mp4, (unsigned)v->track, i, &(unsigned){0}, NULL, &pts, &dur, &(int){0});
        if (tr->timescale && (double)pts / tr->timescale > t + 0.0001) break;
        target = i;
    }
    if (target < v->next) {
        h264bsdShutdown(v->dec); if (h264bsdInit(v->dec, 0) != H264BSD_RDY) return 0;
        v->next = 0; v->have = false; h264_params(v);
    }
    while (v->next <= target) {
        unsigned bytes, dts, dur; int sync;
        MP4D_file_offset_t off = MP4D_frame_offset(&v->mp4, (unsigned)v->track, v->next, &bytes, &dts, NULL, &dur, &sync);
        if (!off || off > v->n || bytes > v->n - (uint32_t)off) return 0;
        const uint8_t *p = v->d + off; uint32_t left = bytes;
        /* Convert AVCC length-prefixed NALUs to Annex B start codes. */
        while (left >= 4) {
            uint32_t nl = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
            if (nl > left - 4) break;
            h264_nal(v, p + 4, nl, v->next);
            p += nl + 4; left -= nl + 4;
        }
        uint32_t pic, idr, errs;
        uint32_t *picpx = h264bsdNextOutputPictureBGRA(v->dec, &pic, &idr, &errs);
        if (picpx) {
            int fw = (int)h264bsdPicWidth(v->dec) * 16, fh = (int)h264bsdPicHeight(v->dec) * 16;
            for (int y = 0; y < v->h && y < fh; y++) {
                uint32_t *dst = px + (size_t)y * stride;
                const uint32_t *src = picpx + (size_t)y * fw;
                for (int x = 0; x < v->w && x < fw; x++) dst[x] = src[x] | 0xFF000000u;
            }
            v->have = true;
        }
        v->next++;
    }
    if (v->shown == target) return 0;
    v->shown = target; return v->have ? 1 : 0;
}
void mp4_video_close(void *h) {
    mp4_video_t *v = h; if (!v) return;
    if (v->dec) { h264bsdShutdown(v->dec); h264bsdFree(v->dec); }
    MP4D_close(&v->mp4); free(v);
}
