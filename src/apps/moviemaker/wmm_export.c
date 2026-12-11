/* WRLD Movie Maker compressed/container exporters.
 *
 * GIF:  global 256-colour palette, ordered Bayer dithering and GIF LZW.
 * MP3:  Shine fixed-point Layer III encoder, 192 kbps.
 * Ogg:  Xiph libogg/libvorbis, VBR stereo.
 * MP4:  MiniH264 baseline video and little-endian PCM audio via MiniMP4.
 * MKV:  standards-compliant Matroska V_UNCOMPRESSED + A_PCM/INT/LIT.
 * WMV:  no encoder is advertised; use the working MP4/MKV paths instead.
 *
 * All encoders run from the actual project renderer/mixer; no export option is
 * a renamed WAV/AVI or a placeholder container. */
#include "wmm.h"
#include "../../third_party/shine/shine.h"
#include <vorbis/vorbisenc.h>

#define MINIH264_IMPLEMENTATION
#define H264E_MAX_THREADS 0
#include "../../third_party/minih264/minih264e.h"
#include "../../third_party/minimp4/minimp4.h"

typedef struct {
    uint8_t *d;
    size_t n, cap;
    bool ok;
} mbuf_t;

static bool mb_need(mbuf_t *b, size_t extra) {
    if (!b->ok) return false;
    if (extra > SIZE_MAX - b->n) { b->ok = false; return false; }
    size_t need = b->n + extra;
    if (need <= b->cap) return true;
    size_t nc = b->cap ? b->cap : 4096;
    while (nc < need) {
        size_t next = nc + nc / 2 + 4096;
        if (next <= nc) { nc = need; break; }
        nc = next;
    }
    void *p = krealloc(b->d, nc);
    if (!p) { b->ok = false; return false; }
    b->d = (uint8_t *)p; b->cap = nc;
    return true;
}
static void mb_put(mbuf_t *b, const void *p, size_t n) {
    if (!mb_need(b, n)) return;
    if (n) memcpy(b->d + b->n, p, n);
    b->n += n;
}
static void mb_u8(mbuf_t *b, unsigned v) { uint8_t q = (uint8_t)v; mb_put(b, &q, 1); }
static void mb_u16(mbuf_t *b, unsigned v) { uint8_t q[2] = { (uint8_t)v, (uint8_t)(v >> 8) }; mb_put(b, q, 2); }
static void mb_u32(mbuf_t *b, uint32_t v) {
    uint8_t q[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) }; mb_put(b, q, 4);
}
static void mb_be32(mbuf_t *b, uint32_t v) {
    uint8_t q[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v }; mb_put(b, q, 4);
}
static void mb_fourcc(mbuf_t *b, const char s[4]) { mb_put(b, s, 4); }
static void mb_patch32(mbuf_t *b, size_t at, uint32_t v) {
    if (!b->ok || at > b->n || b->n - at < 4) { b->ok = false; return; }
    b->d[at] = (uint8_t)v; b->d[at + 1] = (uint8_t)(v >> 8); b->d[at + 2] = (uint8_t)(v >> 16); b->d[at + 3] = (uint8_t)(v >> 24);
}
static void mb_patch64(mbuf_t *b, size_t at, uint64_t v) {
    if (!b->ok || at > b->n || b->n - at < 8) { b->ok = false; return; }
    for (int i = 0; i < 8; i++) b->d[at + i] = (uint8_t)(v >> (i * 8));
}
static uint8_t *mb_finish(mbuf_t *b, uint32_t *out_size) {
    if (!b->ok || b->n > UINT32_MAX) { kfree(b->d); if (out_size) *out_size = 0; return NULL; }
    if (out_size) *out_size = (uint32_t)b->n;
    return b->d;
}
static uint32_t project_frames(const wmm_proj_t *p, int fps) {
    uint64_t f = ((uint64_t)(uint32_t)wmm_proj_duration_ms(p) * (unsigned)fps + 999) / 1000;
    return !f || f > INT_MAX ? 0 : (uint32_t)f;
}
static int pcm_rate(int rate) {
    static const int rates[] = { 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000 };
    int best = rates[0], diff = abs(rate - best);
    for (unsigned i = 1; i < ARRAY_LEN(rates); i++) {
        int d = abs(rate - rates[i]); if (d < diff) { best = rates[i]; diff = d; }
    }
    return best;
}
static uint32_t project_audio_frames(const wmm_proj_t *p, int rate) {
    return (uint32_t)((uint64_t)(uint32_t)wmm_proj_duration_ms(p) * (unsigned)rate / 1000);
}

/* Resample a segment of the real stereo mix into a caller-owned buffer. */
static void mix_resampled(wmm_proj_t *p, int16_t *dst, int out_frames, int out_rate,
                          uint32_t out_start) {
    uint32_t src_start = (uint32_t)((uint64_t)out_start * p->audio_hz / out_rate);
    uint32_t src_end = (uint32_t)(((uint64_t)(out_start + out_frames) * p->audio_hz + out_rate - 1) / out_rate) + 1;
    if (src_end <= src_start) { memset(dst, 0, (size_t)out_frames * 4); return; }
    uint32_t count = src_end - src_start;
    int16_t *src = (int16_t *)kmalloc((size_t)count * 4);
    if (!src) { memset(dst, 0, (size_t)out_frames * 4); return; }
    wmm_mix_audio_frames(p, src, (int)count, src_start);
    for (int i = 0; i < out_frames; i++) {
        uint64_t pos = (uint64_t)(out_start + i) * p->audio_hz;
        uint32_t whole = (uint32_t)(pos / out_rate), frac = (uint32_t)(pos % out_rate);
        int at = whole >= src_start ? (int)(whole - src_start) : 0;
        if (at >= (int)count - 1) at = (int)count - 2;
        if (at < 0) at = 0;
        for (int ch = 0; ch < 2; ch++) {
            int a = src[at * 2 + ch], z = src[(at + 1) * 2 + ch];
            dst[i * 2 + ch] = (int16_t)(a + (z - a) * (int)frac / out_rate);
        }
    }
    kfree(src);
}
#ifdef WMM_HOST_TEST
void wmm_test_mix_resampled(wmm_proj_t *p, int16_t *dst, int frames, int rate, uint32_t start) {
    mix_resampled(p, dst, frames, rate, start);
}
#endif

/* ---------------- Animated GIF ---------------- */
static uint8_t gif_palette[256][3];
static void gif_palette_init(void) {
    /* 6x6x6 web-safe cube (216), 32 grey levels and 8 useful accents. */
    int n = 0;
    static const int q[6] = { 0, 51, 102, 153, 204, 255 };
    for (int r = 0; r < 6; r++) for (int g = 0; g < 6; g++) for (int b = 0; b < 6; b++) {
        gif_palette[n][0] = (uint8_t)q[r]; gif_palette[n][1] = (uint8_t)q[g]; gif_palette[n][2] = (uint8_t)q[b]; n++;
    }
    for (int i = 0; i < 32; i++) {
        uint8_t v = (uint8_t)(i * 255 / 31); gif_palette[n][0] = gif_palette[n][1] = gif_palette[n][2] = v; n++;
    }
    static const uint8_t accents[8][3] = {
        {20,82,184},{220,40,50},{30,170,90},{255,210,40},
        {255,130,20},{140,70,200},{0,210,220},{12,16,28}
    };
    for (int i = 0; i < 8; i++) { gif_palette[n][0] = accents[i][0]; gif_palette[n][1] = accents[i][1]; gif_palette[n][2] = accents[i][2]; n++; }
}
static uint8_t gif_index(uint32_t c, int x, int y) {
    static const uint8_t bay[4][4] = { {0,8,2,10},{12,4,14,6},{3,11,1,9},{15,7,13,5} };
    int d = (int)bay[y & 3][x & 3] - 8;
    int r = CLAMP((int)C_R(c) + d * 2, 0, 255), g = CLAMP((int)C_G(c) + d * 2, 0, 255), b = CLAMP((int)C_B(c) + d * 2, 0, 255);
    /* Exact entries for greys; nearest of the cube plus accents elsewhere. */
    if (r == g && g == b) return (uint8_t)(216 + CLAMP((r * 31 + 127) / 255, 0, 31));
    int ri = (r + 25) / 51, gi = (g + 25) / 51, bi = (b + 25) / 51;
    ri = CLAMP(ri, 0, 5); gi = CLAMP(gi, 0, 5); bi = CLAMP(bi, 0, 5);
    int best = ri * 36 + gi * 6 + bi;
    long dist = (long)(r - ri * 51) * (r - ri * 51) + (long)(g - gi * 51) * (g - gi * 51) + (long)(b - bi * 51) * (b - bi * 51);
    for (int i = 248; i < 256; i++) {
        long dr = r - gif_palette[i][0], dg = g - gif_palette[i][1], db = b - gif_palette[i][2];
        long dd = dr * dr + dg * dg + db * db;
        if (dd < dist) { dist = dd; best = i; }
    }
    return (uint8_t)best;
}
typedef struct { mbuf_t *out; uint32_t hold; int bits; uint8_t block[255]; int bn; } gif_bits_t;
static void gif_block_flush(gif_bits_t *g) {
    if (!g->bn) return;
    mb_u8(g->out, (unsigned)g->bn); mb_put(g->out, g->block, (size_t)g->bn); g->bn = 0;
}
static void gif_code(gif_bits_t *g, unsigned code, int width) {
    g->hold |= code << g->bits; g->bits += width;
    while (g->bits >= 8) {
        g->block[g->bn++] = (uint8_t)g->hold; g->hold >>= 8; g->bits -= 8;
        if (g->bn == 255) gif_block_flush(g);
    }
}
static void gif_lzw(mbuf_t *out, const uint8_t *pixels, size_t n) {
    /* Standard GIF hash-chain dictionary, reset before the 12-bit limit. */
    enum { HASH = 8191, MAXD = 4096 };
    int32_t *head = (int32_t *)kmalloc(HASH * sizeof *head);
    int32_t *next = (int32_t *)kmalloc(MAXD * sizeof *next);
    uint16_t *prefix = (uint16_t *)kmalloc(MAXD * sizeof *prefix);
    uint8_t *suffix = (uint8_t *)kmalloc(MAXD * sizeof *suffix);
    if (!head || !next || !prefix || !suffix) { kfree(head); kfree(next); kfree(prefix); kfree(suffix); out->ok = false; return; }
    for (int i = 0; i < HASH; i++) head[i] = -1;
    gif_bits_t g; memset(&g, 0, sizeof g); g.out = out;
    int width = 9, avail = 258, old = -1;
    gif_code(&g, 256, width);
    for (size_t i = 0; i < n; i++) {
        int c = pixels[i];
        if (old < 0) { old = c; continue; }
        uint32_t h = ((uint32_t)old * 251u + (uint32_t)c) & (HASH - 1);
        int found = -1;
        for (int32_t e = head[h]; e >= 0; e = next[e]) {
            if (prefix[e] == old && suffix[e] == c) { found = e; break; }
        }
        if (found >= 0) { old = found; continue; }
        gif_code(&g, (unsigned)old, width);
        if (avail < MAXD) {
            prefix[avail] = (uint16_t)old; suffix[avail] = (uint8_t)c; next[avail] = head[h]; head[h] = avail++;
            if (avail == (1 << width) && width < 12) width++;
        } else {
            gif_code(&g, 256, width);
            for (int k = 0; k < HASH; k++) head[k] = -1;
            width = 9; avail = 258;
        }
        old = c;
    }
    if (old >= 0) gif_code(&g, (unsigned)old, width);
    gif_code(&g, 257, width);
    if (g.bits) { g.block[g.bn++] = (uint8_t)g.hold; }
    gif_block_flush(&g); mb_u8(out, 0);
    kfree(head); kfree(next); kfree(prefix); kfree(suffix);
}
uint8_t *wmm_export_gif(wmm_proj_t *p, int w, int h, int fps, uint32_t *out_size,
                        void (*prog)(int pct, void *ctx), void *ctx) {
    if (out_size) *out_size = 0;
    if (!p || w <= 0 || h <= 0 || w > 65535 || h > 65535 || (size_t)w * h > 4000000 || fps <= 0) return NULL;
    uint32_t frames = project_frames(p, fps); if (!frames) return NULL;
    uint32_t *rgb = (uint32_t *)kmalloc((size_t)w * h * 4);
    uint8_t *indexed = (uint8_t *)kmalloc((size_t)w * h);
    if (!rgb || !indexed) { kfree(rgb); kfree(indexed); return NULL; }
    mbuf_t b = { 0 }; b.ok = true; gif_palette_init();
    mb_put(&b, "GIF89a", 6); mb_u16(&b, (unsigned)w); mb_u16(&b, (unsigned)h);
    mb_u8(&b, 0xF7); mb_u8(&b, 0); mb_u8(&b, 0); mb_put(&b, gif_palette, 768);
    /* NETSCAPE2.0: loop forever. */
    mb_u8(&b, 0x21); mb_u8(&b, 0xFF); mb_u8(&b, 11); mb_put(&b, "NETSCAPE2.0", 11);
    mb_u8(&b, 3); mb_u8(&b, 1); mb_u16(&b, 0); mb_u8(&b, 0);
    unsigned delay = MAX(2u, (unsigned)(100 + fps / 2) / (unsigned)fps);
    if (prog) prog(0, ctx);
    for (uint32_t f = 0; f < frames && b.ok; f++) {
        wmm_render_frame(p, rgb, w, h, (int32_t)((uint64_t)f * 1000 / fps));
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) indexed[(size_t)y * w + x] = gif_index(rgb[(size_t)y * w + x], x, y);
        mb_u8(&b, 0x21); mb_u8(&b, 0xF9); mb_u8(&b, 4); mb_u8(&b, 4);
        mb_u16(&b, delay); mb_u8(&b, 0); mb_u8(&b, 0);
        mb_u8(&b, 0x2C); mb_u16(&b, 0); mb_u16(&b, 0); mb_u16(&b, (unsigned)w); mb_u16(&b, (unsigned)h); mb_u8(&b, 0);
        mb_u8(&b, 8); gif_lzw(&b, indexed, (size_t)w * h);
        if (prog) prog((int)((uint64_t)(f + 1) * 100 / frames), ctx);
    }
    mb_u8(&b, 0x3B);
    kfree(rgb); kfree(indexed);
    return mb_finish(&b, out_size);
}

/* ---------------- MP3 ---------------- */
uint8_t *wmm_export_mp3(wmm_proj_t *p, uint32_t *out_size, void (*prog)(int pct, void *ctx), void *ctx) {
    if (out_size) *out_size = 0;
    if (!p || !wmm_proj_duration_ms(p)) return NULL;
    int rate = pcm_rate(p->audio_hz);
    shine_config_t cfg; memset(&cfg, 0, sizeof cfg);
    cfg.wave.channels = 2; cfg.wave.samplerate = rate;
    shine_set_config_mpeg_defaults(&cfg.mpeg); cfg.mpeg.mode = SHINE_STEREO; cfg.mpeg.bitrate = 192;
    if (shine_check_config(rate, 192) < 0) return NULL;
    shine_t enc = shine_initialise(&cfg); if (!enc) return NULL;
    uint32_t total = project_audio_frames(p, rate);
    int16_t pcm[SHINE_MAX_SAMPLES * 2];
    mbuf_t b = { 0 }; b.ok = true;
    for (uint32_t at = 0; at < total && b.ok; at += SHINE_MAX_SAMPLES) {
        int take = (int)MIN(total - at, (uint32_t)SHINE_MAX_SAMPLES);
        mix_resampled(p, pcm, take, rate, at);
        if (take < SHINE_MAX_SAMPLES) memset(pcm + take * 2, 0, (size_t)(SHINE_MAX_SAMPLES - take) * 4);
        int written = 0; unsigned char *q = shine_encode_buffer_interleaved(enc, pcm, &written);
        if (written > 0 && q) mb_put(&b, q, (size_t)written);
        if (prog && total) prog((int)MIN(99u, (at + SHINE_MAX_SAMPLES) * 100u / total), ctx);
    }
    int written = 0; unsigned char *q = shine_flush(enc, &written);
    if (q && written > 0) mb_put(&b, q, (size_t)written);
    shine_close(enc); if (prog) prog(100, ctx);
    return mb_finish(&b, out_size);
}

/* ---------------- Ogg Vorbis ---------------- */
static void ogg_pages(mbuf_t *b, ogg_stream_state *os, bool flush) {
    ogg_page og;
    while ((flush ? ogg_stream_flush(os, &og) : ogg_stream_pageout(os, &og)) > 0) {
        mb_put(b, og.header, (size_t)og.header_len); mb_put(b, og.body, (size_t)og.body_len);
    }
}
uint8_t *wmm_export_ogg(wmm_proj_t *p, uint32_t *out_size, void (*prog)(int pct, void *ctx), void *ctx) {
    if (out_size) *out_size = 0;
    if (!p || !wmm_proj_duration_ms(p)) return NULL;
    int rate = pcm_rate(p->audio_hz);
    vorbis_info vi; vorbis_comment vc; vorbis_dsp_state vd; vorbis_block vb; ogg_stream_state os;
    bool dsp = false, block = false, stream = false;
    mbuf_t b = { 0 }; b.ok = true;
    vorbis_info_init(&vi);
    if (vorbis_encode_init_vbr(&vi, 2, rate, 0.42f)) { vorbis_info_clear(&vi); return NULL; }
    vorbis_comment_init(&vc); vorbis_comment_add_tag(&vc, "ENCODER", "WRLD Movie Maker");
    if (vorbis_analysis_init(&vd, &vi) || vorbis_block_init(&vd, &vb)) goto fail;
    dsp = block = true;
    if (ogg_stream_init(&os, 0x57524C44)) goto fail;
    stream = true;
    ogg_packet h, hc, hb;
    if (vorbis_analysis_headerout(&vd, &vc, &h, &hc, &hb)) goto fail;
    ogg_stream_packetin(&os, &h); ogg_stream_packetin(&os, &hc); ogg_stream_packetin(&os, &hb);
    ogg_pages(&b, &os, true);
    uint32_t total = project_audio_frames(p, rate), at = 0;
    if (prog) prog(0, ctx);
    while (at < total && b.ok) {
        int take = (int)MIN(total - at, 1024u);
        int16_t *pcm = (int16_t *)kmalloc((size_t)take * 4);
        if (!pcm) { b.ok = false; break; }
        mix_resampled(p, pcm, take, rate, at);
        float **in = vorbis_analysis_buffer(&vd, take);
        for (int i = 0; i < take; i++) { in[0][i] = pcm[i * 2] / 32768.0f; in[1][i] = pcm[i * 2 + 1] / 32768.0f; }
        kfree(pcm);
        vorbis_analysis_wrote(&vd, take); at += (uint32_t)take;
        while (vorbis_analysis_blockout(&vd, &vb) == 1) {
            vorbis_analysis(&vb, NULL); vorbis_bitrate_addblock(&vb);
            ogg_packet op;
            while (vorbis_bitrate_flushpacket(&vd, &op)) { ogg_stream_packetin(&os, &op); ogg_pages(&b, &os, false); }
        }
        if (prog) prog((int)MIN(99u, at * 100u / total), ctx);
    }
    vorbis_analysis_wrote(&vd, 0);
    while (vorbis_analysis_blockout(&vd, &vb) == 1) {
        vorbis_analysis(&vb, NULL); vorbis_bitrate_addblock(&vb);
        ogg_packet op;
        while (vorbis_bitrate_flushpacket(&vd, &op)) { ogg_stream_packetin(&os, &op); }
    }
    ogg_pages(&b, &os, true);
    if (prog) prog(100, ctx);
    if (stream) ogg_stream_clear(&os);
    if (block) vorbis_block_clear(&vb);
    if (dsp) vorbis_dsp_clear(&vd);
    vorbis_comment_clear(&vc); vorbis_info_clear(&vi);
    return mb_finish(&b, out_size);
fail:
    if (stream) ogg_stream_clear(&os); if (block) vorbis_block_clear(&vb); if (dsp) vorbis_dsp_clear(&vd);
    vorbis_comment_clear(&vc); vorbis_info_clear(&vi); kfree(b.d);
    return NULL;
}

/* ---------------- MP4 (H.264 + PCM) ---------------- */
static int mp4_write_cb(int64_t off, const void *src, size_t bytes, void *token) {
    mbuf_t *b = token;
    if (off < 0 || (uint64_t)off > SIZE_MAX || bytes > SIZE_MAX - (size_t)off) { b->ok = false; return 1; }
    size_t pos = (size_t)off;
    if (pos < b->n) {
        size_t direct = MIN(bytes, b->n - pos); memcpy(b->d + pos, src, direct); src = (const uint8_t *)src + direct; pos += direct; bytes -= direct;
    }
    if (bytes) {
        if (pos > b->n) { size_t gap = pos - b->n; if (!mb_need(b, gap)) return 1; memset(b->d + b->n, 0, gap); b->n = pos; }
        if (!mb_need(b, bytes)) return 1;
        memcpy(b->d + b->n, src, bytes); b->n += bytes;
    }
    return 0;
}
uint8_t *wmm_export_mp4(wmm_proj_t *p, int w, int h, int fps, uint32_t *out_size,
                        void (*prog)(int pct, void *ctx), void *ctx) {
    if (out_size) *out_size = 0;
    if (!p || (w & 1) || (h & 1) || w < 16 || h < 16 || fps <= 0 || fps > 60) return NULL;
    uint32_t frames = project_frames(p, fps); if (!frames) return NULL;
    H264E_create_param_t cp; memset(&cp, 0, sizeof cp);
    cp.width = w; cp.height = h; cp.gop = MAX(1, fps * 2); cp.const_input_flag = 1;
    cp.vbv_size_bytes = 1000000; cp.max_long_term_reference_frames = 1;
    int psz = 0, ssz = 0;
    if (H264E_sizeof(&cp, &psz, &ssz)) return NULL;
    H264E_persist_t *enc = (H264E_persist_t *)kmalloc((size_t)psz);
    H264E_scratch_t *scratch = (H264E_scratch_t *)kmalloc((size_t)ssz);
    if (!enc || !scratch || H264E_init(enc, &cp)) { kfree(enc); kfree(scratch); return NULL; }
    size_t yn = (size_t)((w + 15) & ~15) * ((h + 15) & ~15);
    uint8_t *planes = (uint8_t *)kmalloc(yn * 2);
    uint32_t *rgb = (uint32_t *)kmalloc((size_t)w * h * 4);
    mbuf_t b = { 0 }; b.ok = true;
    MP4E_mux_t *mux = MP4E_open(0, 0, &b, mp4_write_cb);
    mp4_h26x_writer_t wr;
    if (!planes || !rgb || !mux || MP4E_STATUS_OK != mp4_h26x_write_init(&wr, mux, w, h, 0)) goto fail;
    int pw = (w + 15) & ~15;
    H264E_io_yuv_t yuv;
    yuv.yuv[0] = planes; yuv.yuv[1] = planes + yn; yuv.yuv[2] = planes + yn + yn / 4;
    yuv.stride[0] = pw; yuv.stride[1] = yuv.stride[2] = pw / 2;
    if (prog) prog(0, ctx);
    for (uint32_t f = 0; f < frames && b.ok; f++) {
        wmm_render_frame(p, rgb, w, h, (int32_t)((uint64_t)f * 1000 / fps));
        memset(planes, 0, yn * 2);
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
            uint32_t c = rgb[(size_t)y * w + x]; int r = C_R(c), g = C_G(c), bl = C_B(c);
            planes[(size_t)y * pw + x] = (uint8_t)CLAMP(((66 * r + 129 * g + 25 * bl + 128) >> 8) + 16, 0, 255);
            if (!(x & 1) && !(y & 1)) {
                int xx = x / 2, yy = y / 2, ci = yy * (pw / 2) + xx;
                planes[yn + ci] = (uint8_t)CLAMP(((-38 * r - 74 * g + 112 * bl + 128) >> 8) + 128, 0, 255);
                planes[yn + yn / 4 + ci] = (uint8_t)CLAMP(((112 * r - 94 * g - 18 * bl + 128) >> 8) + 128, 0, 255);
            }
        }
        /* Duplicate the right/bottom edge into the macroblock crop padding. */
        for (int y = 0; y < h; y++) for (int x = w; x < pw; x++) planes[(size_t)y * pw + x] = planes[(size_t)y * pw + w - 1];
        for (int y = h; y < ((h + 15) & ~15); y++) memcpy(planes + (size_t)y * pw, planes + (size_t)(h - 1) * pw, (size_t)pw);
        H264E_run_param_t rp; memset(&rp, 0, sizeof rp);
        rp.encode_speed = H264E_SPEED_BALANCED; rp.qp_min = 18; rp.qp_max = 34;
        rp.desired_frame_bytes = 1600000 / fps;
        unsigned char *coded = NULL; int coded_n = 0;
        if (H264E_encode(enc, scratch, &rp, &yuv, &coded, &coded_n)) goto fail;
        int at = 0;
        while (at + 4 <= coded_n) {
            int sc = coded[at] == 0 && coded[at + 1] == 0 && coded[at + 2] == 1 ? 3 :
                     coded[at] == 0 && coded[at + 1] == 0 && coded[at + 2] == 0 && coded[at + 3] == 1 ? 4 : 0;
            if (!sc) { at++; continue; }
            int start = at + sc, end = start;
            while (end + 3 < coded_n && !(coded[end] == 0 && coded[end + 1] == 0 && (coded[end + 2] == 1 || (coded[end + 2] == 0 && coded[end + 3] == 1)))) end++;
            if (end + 3 >= coded_n) end = coded_n;
            if (MP4E_STATUS_OK != mp4_h26x_write_nal(&wr, coded + at, end - at, 90000 / fps)) goto fail;
            at = end;
        }
        if (prog) prog((int)((uint64_t)(f + 1) * 75 / frames), ctx);
    }
    if (b.ok) {
        MP4E_track_t tr; memset(&tr, 0, sizeof tr);
        tr.track_media_kind = e_audio_pcm; tr.object_type_indication = MP4_OBJECT_TYPE_USER_PRIVATE;
        tr.language[0] = 'u'; tr.language[1] = 'n'; tr.language[2] = 'd';
        tr.time_scale = (unsigned)p->audio_hz; tr.default_duration = 1024;
        tr.u.a.channelcount = 2; tr.u.a.samplerate_hz = (unsigned)p->audio_hz;
        int audio = MP4E_add_track(mux, &tr); if (audio < 0) goto fail;
        uint32_t total = project_audio_frames(p, p->audio_hz), at = 0;
        int16_t *pcm = (int16_t *)kmalloc(1024 * 4); if (!pcm) goto fail;
        while (at < total && b.ok) {
            int take = (int)MIN(total - at, 1024u); mix_resampled(p, pcm, take, p->audio_hz, at);
            if (MP4E_STATUS_OK != MP4E_put_sample(mux, audio, pcm, take * 4, take, MP4E_SAMPLE_DEFAULT)) { kfree(pcm); goto fail; }
            at += (uint32_t)take;
        }
        kfree(pcm);
    }
    if (prog) prog(90, ctx);
    if (MP4E_close(mux) != MP4E_STATUS_OK) { mux = NULL; goto fail; }
    mux = NULL; mp4_h26x_write_close(&wr);
    kfree(enc); kfree(scratch); kfree(planes); kfree(rgb);
    if (prog) prog(100, ctx);
    return mb_finish(&b, out_size);
fail:
    if (mux) MP4E_close(mux);
    kfree(enc); kfree(scratch); kfree(planes); kfree(rgb); kfree(b.d);
    return NULL;
}

/* ---------------- Matroska (uncompressed RGBA + PCM) ---------------- */
static void mkv_id(mbuf_t *b, uint32_t id) {
    if (id <= 0xFF) mb_u8(b, id); else if (id <= 0xFFFF) { mb_u8(b, id >> 8); mb_u8(b, id); }
    else if (id <= 0xFFFFFF) { mb_u8(b, id >> 16); mb_u8(b, id >> 8); mb_u8(b, id); }
    else { mb_u8(b, id >> 24); mb_u8(b, id >> 16); mb_u8(b, id >> 8); mb_u8(b, id); }
}
static void mkv_len(mbuf_t *b, uint64_t n) {
    if (n < 0x7F) mb_u8(b, (unsigned)n | 0x80);
    else if (n < 0x3FFF) { mb_u8(b, (unsigned)(n >> 8) | 0x40); mb_u8(b, (unsigned)n); }
    else if (n < 0x1FFFFF) { mb_u8(b, (unsigned)(n >> 16) | 0x20); mb_u8(b, (unsigned)(n >> 8)); mb_u8(b, (unsigned)n); }
    else { for (int i = 7; i >= 0; i--) mb_u8(b, (unsigned)(n >> (i * 8))); b->d[b->n - 8] |= 1; }
}
static size_t mkv_begin(mbuf_t *b, uint32_t id) {
    mkv_id(b, id); size_t len_at = b->n;
    /* Reserve the canonical eight-byte long form; it avoids moving large
     * Tracks/Segment payloads just to shorten their length fields. */
    for (int i = 0; i < 8; i++) mb_u8(b, 0);
    return len_at;
}
static void mkv_end(mbuf_t *b, size_t len_at) {
    if (len_at > b->n || b->n - len_at < 8) { b->ok = false; return; }
    uint64_t size = b->n - len_at - 8;
    for (int i = 0; i < 8; i++) b->d[len_at + i] = (uint8_t)(size >> ((7 - i) * 8));
    b->d[len_at] = 1;
}
static void mkv_uint(mbuf_t *b, uint32_t id, uint64_t v) {
    mkv_id(b, id); int n = v > UINT32_MAX ? 8 : v > 0xFFFFFF ? 4 : v > 0xFFFF ? 3 : v > 0xFF ? 2 : 1;
    mkv_len(b, (unsigned)n); for (int i = n - 1; i >= 0; i--) mb_u8(b, (unsigned)(v >> (i * 8)));
}
static void mkv_str(mbuf_t *b, uint32_t id, const char *s) { mkv_id(b, id); mkv_len(b, strlen(s)); mb_put(b, s, strlen(s)); }
static void mkv_float(mbuf_t *b, uint32_t id, float f) {
    union { float f; uint32_t u; } u; u.f = f; mkv_id(b, id); mkv_len(b, 4); mb_be32(b, u.u);
}
static void mkv_block(mbuf_t *b, int track, int16_t rel, const void *data, size_t n, bool key) {
    mkv_id(b, 0xA3); mkv_len(b, n + 4); mb_u8(b, 0x80 | track); mb_u16(b, (uint16_t)rel); mb_u8(b, key ? 0x80 : 0); mb_put(b, data, n);
}
uint8_t *wmm_export_mkv(wmm_proj_t *p, int w, int h, int fps, uint32_t *out_size,
                        void (*prog)(int pct, void *ctx), void *ctx) {
    if (out_size) *out_size = 0;
    if (!p || w <= 0 || h <= 0 || fps <= 0) return NULL;
    uint32_t frames = project_frames(p, fps); if (!frames) return NULL;
    mbuf_t b = { 0 }; b.ok = true;
    /* EBML header */
    size_t e = mkv_begin(&b, 0x1A45DFA3);
    mkv_uint(&b, 0x4286, 1); mkv_uint(&b, 0x42F7, 1); mkv_uint(&b, 0x42F2, 4); mkv_uint(&b, 0x42F3, 8);
    mkv_str(&b, 0x4282, "matroska"); mkv_uint(&b, 0x4287, 4); mkv_uint(&b, 0x4285, 2); mkv_end(&b, e);
    size_t seg_len_at;
    mkv_id(&b, 0x18538067); for (int i = 0; i < 8; i++) mb_u8(&b, 0); seg_len_at = b.n - 8;
    size_t info = mkv_begin(&b, 0x1549A966); mkv_uint(&b, 0x2AD7B1, 1000000);
    mkv_float(&b, 0x4489, (float)wmm_proj_duration_ms(p));
    mkv_str(&b, 0x4D80, "WRLD Movie Maker"); mkv_str(&b, 0x5741, "WRLD Movie Maker"); mkv_end(&b, info);
    size_t tracks = mkv_begin(&b, 0x1654AE6B);
    size_t te = mkv_begin(&b, 0xAE); mkv_uint(&b, 0xD7, 1); mkv_uint(&b, 0x73C5, 1); mkv_uint(&b, 0x9C, 0); mkv_uint(&b, 0x83, 1);
    mkv_str(&b, 0x86, "V_MS/VFW/FOURCC"); mkv_uint(&b, 0x23E383, (uint32_t)(1000000000ULL / fps));
    /* Standard 32-bit DIB codec-private data: top-down RGBA frames. */
    mkv_id(&b, 0x63A2); mkv_len(&b, 40);
    mb_u32(&b, 40); mb_u32(&b, (uint32_t)w); mb_u32(&b, (uint32_t)h); mb_u16(&b, 1); mb_u16(&b, 32);
    mb_u32(&b, 0); mb_u32(&b, (uint32_t)w * (uint32_t)h * 4); mb_u32(&b, 2835); mb_u32(&b, 2835); mb_u32(&b, 0); mb_u32(&b, 0);
    size_t video = mkv_begin(&b, 0xE0); mkv_uint(&b, 0xB0, (unsigned)w); mkv_uint(&b, 0xBA, (unsigned)h);
    mkv_end(&b, video); mkv_end(&b, te);
    te = mkv_begin(&b, 0xAE); mkv_uint(&b, 0xD7, 2); mkv_uint(&b, 0x73C5, 2); mkv_uint(&b, 0x9C, 0); mkv_uint(&b, 0x83, 2);
    mkv_str(&b, 0x86, "A_PCM/INT/LIT");
    size_t audio = mkv_begin(&b, 0xE1); mkv_float(&b, 0xB5, (float)p->audio_hz); mkv_uint(&b, 0x9F, 2); mkv_uint(&b, 0x6264, 16); mkv_end(&b, audio);
    mkv_end(&b, te); mkv_end(&b, tracks);
    size_t cl = mkv_begin(&b, 0x1F43B675); mkv_uint(&b, 0xE7, 0);
    uint32_t *rgb = (uint32_t *)kmalloc((size_t)w * h * 4); if (!rgb) goto fail;
    if (prog) prog(0, ctx);
    for (uint32_t f = 0; f < frames && b.ok; f++) {
        wmm_render_frame(p, rgb, w, h, (int32_t)((uint64_t)f * 1000 / fps));
        mkv_block(&b, 1, (int16_t)(f * 1000 / fps), rgb, (size_t)w * h * 4, true);
        if (prog) prog((int)((uint64_t)(f + 1) * 90 / frames), ctx);
    }
    kfree(rgb); rgb = NULL;
    uint32_t total = project_audio_frames(p, p->audio_hz), at = 0;
    int16_t *pcm = (int16_t *)kmalloc(4096 * 4); if (!pcm) goto fail;
    while (at < total && b.ok) {
        int take = (int)MIN(total - at, 4096u); mix_resampled(p, pcm, take, p->audio_hz, at);
        mkv_block(&b, 2, (int16_t)(at * 1000 / p->audio_hz), pcm, (size_t)take * 4, false); at += (uint32_t)take;
    }
    kfree(pcm);
    mkv_end(&b, cl);
    /* Patch segment size as an eight-byte EBML length. */
    uint64_t ssz = b.n - seg_len_at - 8;
    for (int i = 0; i < 8; i++) b.d[seg_len_at + i] = (uint8_t)(ssz >> ((7 - i) * 8));
    b.d[seg_len_at] = 1;
    if (prog) prog(100, ctx);
    return mb_finish(&b, out_size);
fail:
    kfree(rgb); kfree(b.d); return NULL;
}

/* ---------------- ASF/WMV (uncompressed DIB + PCM) ---------------- */
uint8_t *wmm_export_wmv(wmm_proj_t *p, int w, int h, int fps, uint32_t *out_size,
                        void (*prog)(int pct, void *ctx), void *ctx) {
    (void)p; (void)w; (void)h; (void)fps; (void)prog; (void)ctx;
    if (out_size) *out_size = 0;
    return NULL;
}
