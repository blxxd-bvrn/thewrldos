/* WRLD SENTINEL — AEGIS RIDGE
 * A true-3D, mid-poly alpine facility shooter drawn with the OS software 3D
 * pipeline. Every level is generated; the sentinels, five-weapon loadout,
 * pickups, tracers, rockets and particles are modelled procedurally. The
 * environment comes from the generated material atlas and sky matte. */
#include "arcade.h"
#include "audio.h"
#include "r3d.h"

extern void mouse_warp(int x, int y);

#define SVW 880
#define SVH 550
#define VW 640
#define VH 400
#define MW 17
#define MH 17
#define CELL 2.4f
#define WALLH 3.25f
#define EYE 1.62f
#define SE_LEVELS 3
#define MAXE 16
#define MAXBOLT 28
#define MAXPART 160
#define MAXPICK 16
#define MAXTRACER 12
#define NW 5
#define SE_MAXMESH 12
#define SE_MESH_MATS 9
#define SE_MESH_VBUF 6144

#define RH 0xFFFF4A2D
#define OR 0xFFF09B51
#define WH 0xFFFFFFFF
#define CY 0xFF62EEFA
#define GD 0xFFFFD76A
#define DK 0xFF15232B
#define ST 0xFF5A6C76
#define LT 0xFF9DB0B6

typedef struct { float x, z, y, vx, vy, vz, life, max, size; uint32_t col; int gravity; } se_part_t;
typedef struct { float x0,y0,z0, x1,y1,z1; int life, total; uint32_t col; } se_trace_t;
typedef struct { int kind; } se_unused_t;

typedef struct {
    float x, y, z;        /* cells x/z, metres altitude */
    float angle, phase;
    int type, hp, maxhp, cool, charge, dead, dead_ms, flash, wander_ms;
    int alert, repath_ms, strafe_ms, strafe_dir;
    float wx, wz;
} enemy_t;

typedef struct {
    float x, z;
    int kind;             /* 0 health, 1 shield, 2 ammunition, 3 core, 4 extraction lift */
    bool taken;
    float phase;
} pickup_t;

typedef struct {
    float x, y, z, vx, vy, vz;
    float damage;
    int life;
    uint32_t col;
} bolt_t;

typedef struct {
    float x, y, z, vx, vy, vz;
    int life;
} rocket_t;

typedef struct { float x, y, z, nx, ny, nz, u, v; uint32_t color; } se_mvert_t;
typedef struct { char name[20]; int nv, nt; uint32_t mats[SE_MESH_MATS]; se_mvert_t *v; uint32_t *idx; } se_mesh_t;
typedef struct { int count; se_mesh_t mesh[SE_MAXMESH]; uint8_t *raw; uint32_t raw_len; } se_meshes_t;

enum { SEA_MUSIC, SEA_SELECT, SEA_START, SEA_PISTOL, SEA_CARBINE, SEA_BREACHER, SEA_ARC,
       SEA_ROCKET, SEA_EXPLODE, SEA_ENEMY, SEA_CHARGE, SEA_RELOAD, SEA_SWAP, SEA_JUMP,
       SEA_HURT, SEA_PICKUP, SEA_CORE, SEA_SECTOR, SEA_OVER, SEA_HIT, SEA_FOOT, SEA_COUNT };
typedef struct {
    sound_t *snd[SEA_COUNT];
    int music_voice, rate;
    bool loaded;
} se_audio_t;

typedef struct {
    arcade_t a;
    se_audio_t audio;
    uint8_t map[MH][MW];
    bool keys[512];
    bool inv, mouse_down, ads, jump_req, mouse_ready;
    int last_mx, last_my;
    uint32_t rng;
    int level, diff, hp, maxhp, shield, maxshield, score, kills, cores;
    int weapon, next_weapon, switch_ms, reload_ms, reload_total, cooldown, cool_max;
    int flash_ms, fire_anim, hurt_ms, hitmarker_ms, killmarker_ms, msg_ms, intro_ms, step_ms, map_ms;
    int mags[NW], reserves[NW];
    float recoil_m, kick, bob_phase, step_acc, jump, vy;
    float px, pz, yaw, pitch;
    float pvx, pvz;            /* estimated player velocity in cells/s */
    bool portal_active;
    enemy_t enemies[MAXE]; int nenemies;
    pickup_t pickups[MAXPICK]; int npickups;
    bolt_t bolts[MAXBOLT];
    rocket_t rockets[6];
    se_trace_t tracers[MAXTRACER]; int tracer_head;
    se_part_t parts[MAXPART]; int part_head;
    canvas_t *view, *atlas_img, *sky_img, *bloom_a, *bloom_b, *fxaa;
    canvas_t mat[6];
    se_meshes_t meshes;
    char message[96]; uint32_t msg_col;
} sen_t;
static r3d_vertex_t mesh_vbuf[SE_MESH_VBUF];

static const struct {
    const char *name, *tag; int kind, mag, reserve, damage, delay, pellets, auto_fire, reload, icon;
    float spread, kick, splash;
} wdef[NW] = {
    { "VK-9 SIDEARM",      "SIDEARM",  0, 12, 48, 27, 285, 1, 0, 1250, 0, .003f, .023f, 0 },
    { "M7 CARBINE",        "CARBINE",  0, 30, 120, 18, 96, 1, 1, 1550, 1, .010f, .013f, 0 },
    { "BREACHER 12",       "BREACHER", 1, 6, 24, 13, 700, 9, 0, 1700, 2, .095f, .043f, 0 },
    { "ARC LANCE",         "ARC",      2, 5, 15, 74, 830, 1, 0, 1800, 3, .002f, .047f, 0 },
    { "HAILSTORM",         "LAUNCHER", 3, 2, 8, 150, 1120, 1, 0, 1950, 4, .008f, .057f, 3.2f },
};
static const char *sector_names[SE_LEVELS] = { "PUMP STATION", "CABLE GALLERY", "CONTROL TOWER" };

static float fabsf_(float x) { return x < 0 ? -x : x; }
static float maxf_(float a, float b) { return a > b ? a : b; }
static float minf_(float a, float b) { return a < b ? a : b; }
static float sqrt_(float x) { return r3d_sqrt(x); }
static float sin_(float x) { return r3d_sin(x); }
static float cos_(float x) { return r3d_cos(x); }
static float atan2_(float y, float x) {
    if (x == 0 && y == 0) return 0;
    float ax = fabsf_(x), ay = fabsf_(y), a = ay > ax ? ax / ay : ay / ax, a2 = a * a;
    float r = a * (0.9998660f + a2 * (-0.3302995f + a2 * (0.1801410f + a2 * (-0.0851330f + a2 * 0.0208351f))));
    if (ay > ax) r = 1.57079633f - r;
    if (x < 0) r = 3.14159265f - r;
    return y < 0 ? -r : r;
}
static float dir_delta(float a, float b) { while (a - b > 3.14159265f) a -= 6.2831853f; while (a - b < -3.14159265f) a += 6.2831853f; return a - b; }
static uint32_t rnd_seed(sen_t *s) { s->rng ^= s->rng << 13; s->rng ^= s->rng >> 17; s->rng ^= s->rng << 5; return s->rng; }
static int rnd_range(sen_t *s, int n) { return (int)(rnd_seed(s) % (uint32_t)MAX(1, n)); }
static float rnd_unit(sen_t *s) { return (rnd_seed(s) & 0xFFFF) / 65535.0f; }
static uint32_t shade(uint32_t c, int pct) {
    return (c & 0xFF000000u) | ((uint32_t)(((c >> 16) & 255) * pct / 100) << 16) |
           ((uint32_t)(((c >> 8) & 255) * pct / 100) << 8) | (uint32_t)((c & 255) * pct / 100);
}
/* Gameplay points are in continuous grid space: a cell's centre is i + 0.5. */
static float cellw(float c) { return (c - MW * 0.5f) * CELL; }
static float worldc(float w) { return w / CELL + MW * 0.5f; }
static float cell_iw(int i) { return (i - (MW - 1) * 0.5f) * CELL; }
static bool solid_cell(sen_t *s, int x, int z) { return x < 0 || z < 0 || x >= MW || z >= MH || s->map[z][x] != 0; }
static bool solid_at(sen_t *s, float x, float z) { return solid_cell(s, (int)x, (int)z); }
static bool can_stand(sen_t *s, float x, float z, float r) {
    return !solid_at(s, x - r, z - r) && !solid_at(s, x + r, z - r) && !solid_at(s, x - r, z + r) && !solid_at(s, x + r, z + r);
}

/* ---------------- generated art, loaded once with the window ---------------- */
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void load_meshes(sen_t *s) {
    uint32_t len = 0;
    uint8_t *data = vfs_read_file("C:\\WRLD\\Arcade\\sentinel-meshes.bin", &len);
    if (!data) return;
    if (len < 12 || memcmp(data, "W3DM", 4) || rd32(data + 4) != 1) { kfree(data); return; }
    uint32_t count = rd32(data + 8);
    if (count > SE_MAXMESH) { kfree(data); return; }
    uint32_t off = 12;
    for (uint32_t i = 0; i < count; i++) {
        if (off + 64 > len) goto mesh_fail;
        se_mesh_t *m = &s->meshes.mesh[i];
        memcpy(m->name, data + off, 19); m->name[19] = 0; off += 20;
        m->nv = (int)rd32(data + off); m->nt = (int)rd32(data + off + 4); off += 8;
        if (m->nv < 1 || m->nt < 1 || m->nv > 40000 || m->nt > 40000) goto mesh_fail;
        uint32_t total = 0;
        for (int k = 0; k < SE_MESH_MATS; k++) {
            m->mats[k] = rd32(data + off); off += 4;
            total += m->mats[k];
        }
        if (total != (uint32_t)m->nt) goto mesh_fail;
        uint64_t need = (uint64_t)off + (uint64_t)m->nv * 36 + (uint64_t)m->nt * 12;
        if (need > len) goto mesh_fail;
        m->v = (se_mvert_t *)(data + off); off += (uint32_t)m->nv * 36;
        m->idx = (uint32_t *)(data + off); off += (uint32_t)m->nt * 12;
        for (int t = 0; t < m->nt * 3; t++)
            if (m->idx[t] >= (uint32_t)m->nv) goto mesh_fail;
        s->meshes.count = (int)i + 1;
    }
    s->meshes.raw = data; s->meshes.raw_len = len;
    return;
mesh_fail:
    s->meshes.count = 0;
    s->meshes.raw = NULL; s->meshes.raw_len = 0;
    kfree(data);
}
static se_mesh_t *mesh_find(sen_t *s, const char *name) {
    for (int i = 0; i < s->meshes.count; i++)
        if (!strcmp(s->meshes.mesh[i].name, name)) return &s->meshes.mesh[i];
    return NULL;
}
static void load_art(sen_t *s) {
    s->atlas_img = arcade_art("sentinel", "materials.jpg");
    s->sky_img = arcade_art("sentinel", "sky.jpg");
    s->bloom_a = canvas_new(VW / 4, VH / 4);
    s->bloom_b = canvas_new(VW / 4, VH / 4);
    s->fxaa = canvas_new(VW, VH);
    if (s->atlas_img && s->atlas_img->w >= 3 && s->atlas_img->h >= 2) {
        int tw = s->atlas_img->w / 3, th = s->atlas_img->h / 2;
        for (int i = 0; i < 6; i++) {
            s->mat[i] = *s->atlas_img;
            s->mat[i].w = tw; s->mat[i].h = th;
            s->mat[i].px = s->atlas_img->px + (i % 3) * tw + (i / 3) * th * s->atlas_img->stride;
        }
    }
    load_meshes(s);
}
static canvas_t *material(sen_t *s, int i) { return s->atlas_img ? &s->mat[i] : NULL; }
/* ---------------- Sentinel's own night score and HD effects ---------------- */
static const char *const se_audio_files[SEA_COUNT] = {
    "sentinel-music.mp3", "sentinel-select.wav", "sentinel-start.wav",
    "sentinel-pistol.wav", "sentinel-carbine.wav", "sentinel-breacher.wav",
    "sentinel-arc.wav", "sentinel-rocket.wav", "sentinel-explode.wav",
    "sentinel-enemy.wav", "sentinel-charge.wav", "sentinel-reload.wav",
    "sentinel-swap.wav", "sentinel-jump.wav", "sentinel-hurt.wav",
    "sentinel-pickup.wav", "sentinel-core.wav", "sentinel-sector.wav",
    "sentinel-over.wav", "sentinel-hit.wav", "sentinel-foot.wav"
};
static sound_t *se_load_sound(const char *name) {
    char path[128], err[64];
    snprintf(path, sizeof path, "C:\\WRLD\\Arcade\\Audio\\%s", name);
    uint32_t len = 0;
    uint8_t *data = vfs_read_file(path, &len);
    if (!data) return NULL;
    sound_t *snd = sound_load(data, len, NULL, err, sizeof err);
    kfree(data);
    return snd;
}
static void se_audio_stop(sen_t *s) {
    if (s->audio.snd[SEA_MUSIC] && s->audio.music_voice >= 0)
        audio_voice_stop(s->audio.music_voice, s->audio.snd[SEA_MUSIC]);
    s->audio.music_voice = -1;
}
static void se_audio_clear(sen_t *s) {
    se_audio_stop(s);
    for (int i = 0; i < SEA_COUNT; i++) {
        if (s->audio.snd[i]) sound_free(s->audio.snd[i]);
        s->audio.snd[i] = NULL;
    }
    s->audio.loaded = false; s->audio.rate = 0;
}
static void se_audio_ensure(sen_t *s) {
    if (!audio_present()) return;
    se_audio_t *au = &s->audio;
    if (au->loaded && au->rate == audio_rate()) return;
    se_audio_clear(s);
    for (int i = 0; i < SEA_COUNT; i++) au->snd[i] = se_load_sound(se_audio_files[i]);
    au->music_voice = -1; au->rate = audio_rate(); au->loaded = true;
}
static void se_sfx(sen_t *s, int id, int level) {
    se_audio_ensure(s);
    se_audio_t *au = &s->audio;
    if (!au->loaded || id < 0 || id >= SEA_COUNT || !au->snd[id]) return;
    int gain = s->a.effects * 25 * level / 100;
    if (gain > 0) audio_play_volume(au->snd[id], gain);
}
static void se_audio_tick(sen_t *s, int ms) {
    (void)ms;
    if (!audio_present()) { se_audio_stop(s); return; }
    se_audio_ensure(s);
    se_audio_t *au = &s->audio;
    sound_t *mus = au->snd[SEA_MUSIC];
    if (!mus) return;
    int gain = s->a.music * 25;
    if (s->a.mode == ARC_PAUSE) gain = gain * 45 / 100;
    if (gain <= 0) { se_audio_stop(s); return; }
    if (au->music_voice < 0 || !audio_voice_active(au->music_voice, mus))
        au->music_voice = audio_play_volume(mus, gain);
    else
        audio_voice_volume(au->music_voice, mus, gain);
}
static void se_audio_event(void *data, int event) {
    sen_t *s = data;
    switch (event) {
    case ARC_SFX_SELECT: se_sfx(s, SEA_SELECT, 85); break;
    case ARC_SFX_START: se_sfx(s, SEA_START, 95); break;
    case ARC_SFX_FAIL: se_sfx(s, SEA_OVER, 90); break;
    case ARC_SFX_SUCCESS: se_sfx(s, SEA_SECTOR, 100); break;
    }
}
static void se_audio_tick_cb(void *data, int ms) { se_audio_tick(data, ms); }
static void se_audio_stop_cb(void *data) { se_audio_stop(data); }
static uint32_t col_mul(uint32_t c, uint32_t t) {
    if (t == 0xFFFFFFFFu) return c;
    return RGB(C_R(c) * C_R(t) / 255, C_G(c) * C_G(t) / 255, C_B(c) * C_B(t) / 255);
}
static void scene_light(r3d_t *r, float x, float y, float z, float amb, float diff) {
    float l = sqrt_(x * x + y * y + z * z);
    if (l > .0001f) { x /= l; y /= l; z /= l; }
    r->light[0] = x; r->light[1] = y; r->light[2] = z;
    r->ambient = amb; r->diffuse = diff;
}
static void mesh_draw(sen_t *s, r3d_t *r, const se_mesh_t *m, mat4 model, uint32_t emit_col, uint32_t tint, bool allow_light) {
    if (!m || m->nv < 1 || m->nt < 1) return;
    r->model = model;
    r->cull_back = false; r->bilinear = true; r->blend = false; r->alpha = 255;
    r->depth_test = true; r->depth_write = true;
    uint32_t start = 0;
    for (int mat = 0; mat < SE_MESH_MATS; mat++) {
        uint32_t nt = m->mats[mat];
        if (!nt) continue;
        const uint32_t *tri = m->idx + (size_t)start * 3;
        r->texture = mat < 6 ? material(s, mat) : NULL;
        r->lighting = allow_light && (mat < 6 || mat == 7);
        uint32_t done = 0;
        const uint32_t chunk_tris = SE_MESH_VBUF / 3;
        while (done < nt) {
            uint32_t chunk = MIN(nt - done, chunk_tris);
            int n = 0;
            for (uint32_t k = 0; k < chunk; k++) {
                const uint32_t *t = tri + (size_t)(done + k) * 3;
                for (int q = 0; q < 3; q++) {
                    const se_mvert_t *v = &m->v[t[q]];
                    uint32_t vc = (mat == 6) ? emit_col : (tint == 0xFFFFFFFFu ? v->color : col_mul(v->color, tint));
                    mesh_vbuf[n++] = (r3d_vertex_t){ v->x, v->y, v->z, v->u, v->v, v->nx, v->ny, v->nz, vc, 0 };
                }
            }
            r3d_triangles(r, mesh_vbuf, n);
            done += chunk;
        }
        start += nt;
    }
    r->lighting = false;
}

/* ---------------- vectors, camera and geometry helpers ---------------- */
static void camera_axes(sen_t *s, float *fx, float *fy, float *fz, float *rx, float *ry, float *rz, float *ux, float *uy, float *uz) {
    float sy = sin_(s->yaw), cy = cos_(s->yaw), sp = sin_(s->pitch), cp = cos_(s->pitch);
    *fx = sy * cp; *fy = sp; *fz = cy * cp;
    *rx = cy; *ry = 0; *rz = -sy;
    *ux = -sy * sp; *uy = cp; *uz = -cy * sp;
}
static float eye_y(sen_t *s) { return EYE + s->jump + sin_(s->bob_phase * 2) * .022f; }
static mat4 camera_matrix(sen_t *s) {
    float fx,fy,fz, rx,ry,rz, ux,uy,uz; camera_axes(s, &fx,&fy,&fz,&rx,&ry,&rz,&ux,&uy,&uz);
    float ex = cellw(s->px), ey = eye_y(s), ez = cellw(s->pz);
    mat4 m = m4_identity();
    m.m[0] = rx; m.m[4] = ry; m.m[8] = rz; m.m[12] = -(rx*ex + ry*ey + rz*ez);
    m.m[1] = ux; m.m[5] = uy; m.m[9] = uz; m.m[13] = -(ux*ex + uy*ey + uz*ez);
    m.m[2] = -fx; m.m[6] = -fy; m.m[10] = -fz; m.m[14] = fx*ex + fy*ey + fz*ez;
    m.m[15] = 1;
    return m;
}
static float fov_rad(sen_t *s) { return s->ads ? .93f : 1.21f; }
static float focal_px(sen_t *s) { float h = fov_rad(s) * .5f; return ((VH * .5f) * cos_(h)) / maxf_(.001f, sin_(h)); }
static bool project_point(sen_t *s, float x, float y, float z, float *sx, float *sy, float *depth) {
    float fx,fy,fz, rx,ry,rz, ux,uy,uz; camera_axes(s, &fx,&fy,&fz,&rx,&ry,&rz,&ux,&uy,&uz);
    float dx = x - cellw(s->px), dy = y - eye_y(s), dz = z - cellw(s->pz);
    float cz = dx*fx + dy*fy + dz*fz; if (cz <= .06f) return false;
    float cx = dx*rx + dy*ry + dz*rz, cy = dx*ux + dy*uy + dz*uz;
    float f = focal_px(s);
    *sx = VW * .5f + cx / cz * f; *sy = VH * .5f - cy / cz * f; *depth = cz;
    return true;
}
static void project_local(mat4 mvp, float x, float y, float z, float *sx, float *sy) {
    float a = mvp.m[0]*x + mvp.m[4]*y + mvp.m[8]*z + mvp.m[12];
    float b = mvp.m[1]*x + mvp.m[5]*y + mvp.m[9]*z + mvp.m[13];
    float w = mvp.m[3]*x + mvp.m[7]*y + mvp.m[11]*z + mvp.m[15];
    if (w < .001f) w = .001f;
    *sx = (a / w * .5f + .5f) * VW; *sy = (.5f - b / w * .5f) * VH;
}
static void se_glow(canvas_t *c, int cx, int cy, int radius, uint32_t col, int alpha) {
    if (radius < 1) radius = 1;
    for (int y = -radius; y <= radius; y++) for (int x = -radius; x <= radius; x++) {
        int d2 = x*x + y*y; if (d2 > radius*radius) continue;
        int al = alpha * (radius*radius - d2) / (radius*radius);
        blend_pixel(c, cx+x, cy+y, col, al);
    }
}
static void se_circle(canvas_t *c, int cx, int cy, int r, uint32_t col, int alpha) {
    if (r < 1) return;
    for (int y = -r; y <= r; y++) for (int x = -r; x <= r; x++) if (x*x + y*y <= r*r) blend_pixel(c, cx+x, cy+y, col, alpha);
}
static void se_ellipse(canvas_t *c, int cx, int cy, int rx, int ry, uint32_t col, int thick) {
    int steps = 40; int px = cx + rx, py = cy;
    for (int i = 1; i <= steps; i++) {
        float a = i * 6.2831853f / steps; int nx = cx + (int)(rx * cos_(a)), ny = cy + (int)(ry * sin_(a));
        draw_thick_line(c, px, py, nx, ny, thick, col); px = nx; py = ny;
    }
}
/* Local-space cuboid. Faces are pre-shaded so no per-vertex light is needed. */
static void box(r3d_t *r, float x, float y, float z, float hx, float hy, float hz, uint32_t col, canvas_t *tex, int bright) {
    r->texture = tex;
    int pct[6] = { 99, 66, 78, 78, 72, 102 }; /* +z, -z, +x, -x, -y, +y */
    static const float face[6][4][3] = {
        { {-1,-1, 1}, { 1,-1, 1}, { 1, 1, 1}, {-1, 1, 1} },
        { { 1,-1,-1}, {-1,-1,-1}, {-1, 1,-1}, { 1, 1,-1} },
        { { 1,-1, 1}, { 1,-1,-1}, { 1, 1,-1}, { 1, 1, 1} },
        { {-1,-1,-1}, {-1,-1, 1}, {-1, 1, 1}, {-1, 1,-1} },
        { {-1,-1,-1}, { 1,-1,-1}, { 1,-1, 1}, {-1,-1, 1} },
        { {-1, 1, 1}, { 1, 1, 1}, { 1, 1,-1}, {-1, 1,-1} },
    };
    static const float uv[4][2] = { {0,1}, {1,1}, {1,0}, {0,0} };
    for (int f = 0; f < 6; f++) {
        r3d_vertex_t q[4]; uint32_t fc = bright ? col : shade(col, pct[f]);
        for (int k = 0; k < 4; k++) {
            q[k] = (r3d_vertex_t){ x + face[f][k][0]*hx, y + face[f][k][1]*hy, z + face[f][k][2]*hz,
                                   uv[k][0], uv[k][1], 0, 0, 0, fc };
        }
        r3d_quad(r, q);
    }
}
/* Local-space octagonal prism along Z. */
static void cylinder_z(r3d_t *r, float x, float y, float z, float rx, float ry, float hz, uint32_t col, canvas_t *tex, int bright) {
    r->texture = tex;
    enum { N = 8 };
    for (int i = 0; i < N; i++) {
        float a0 = i * 6.2831853f / N + .3927f, a1 = (i + 1) * 6.2831853f / N + .3927f;
        float c0 = cos_(a0), s0 = sin_(a0), c1 = cos_(a1), s1 = sin_(a1);
        uint32_t fc = bright ? col : shade(col, 68 + (i == 1 || i == 2 ? 25 : i == 5 || i == 6 ? 8 : 0));
        r3d_vertex_t q[4] = {
            { x + rx*c0, y + ry*s0, z + hz, 0, 1, 0, 0, 0, fc },
            { x + rx*c1, y + ry*s1, z + hz, 1, 1, 0, 0, 0, fc },
            { x + rx*c1, y + ry*s1, z - hz, 1, 0, 0, 0, 0, fc },
            { x + rx*c0, y + ry*s0, z - hz, 0, 0, 0, 0, 0, fc },
        };
        r3d_quad(r, q);
    }
    uint32_t cap = bright ? col : shade(col, 84);
    for (int side = 0; side < 2; side++) {
        r3d_vertex_t tri[N*3]; int n = 0; float zz = z + (side ? hz : -hz);
        for (int i = 0; i < N; i++) {
            float a0 = i * 6.2831853f / N + .3927f, a1 = (i + 1) * 6.2831853f / N + .3927f;
            tri[n++] = (r3d_vertex_t){ x, y, zz, .5f, .5f, 0,0,0, cap };
            tri[n++] = (r3d_vertex_t){ x + rx*cos_(a0), y + ry*sin_(a0), zz, 0, 0, 0,0,0, cap };
            tri[n++] = (r3d_vertex_t){ x + rx*cos_(a1), y + ry*sin_(a1), zz, 1, 0, 0,0,0, cap };
        }
        r3d_triangles(r, tri, n);
    }
}
static void sub_model(r3d_t *out, r3d_t *base, mat4 local) { *out = *base; out->model = m4_mul(base->model, local); }

/* ---------------- particles, score and loadout ---------------- */
static void add_part(sen_t *s, float x, float y, float z, float vx, float vy, float vz, float size, int life, uint32_t col, int gravity) {
    se_part_t *p = &s->parts[s->part_head]; s->part_head = (s->part_head + 1) % MAXPART;
    p->x = x; p->y = y; p->z = z; p->vx = vx; p->vy = vy; p->vz = vz;
    p->size = size; p->life = p->max = (float)life; p->col = col; p->gravity = gravity;
}
static void burst(sen_t *s, float x, float y, float z, int count, uint32_t col, float speed, float size, int gravity) {
    for (int i = 0; i < count; i++) {
        float a = (rnd_seed(s) & 65535) * 6.2831853f / 65536.0f, b = ((rnd_seed(s) & 65535) / 65535.0f - .5f) * 3.14f;
        float sp = speed * (.25f + (rnd_seed(s) & 1023) / 1023.0f * .95f);
        add_part(s, x, y, z, cos_(a)*cos_(b)*sp, sin_(b)*sp + speed*.18f, sin_(a)*cos_(b)*sp,
                 size * (.6f + (rnd_seed(s) & 255) / 420.0f), 280 + rnd_range(s, 360), col, gravity);
    }
}
static void add_tracer(sen_t *s, float x0, float y0, float z0, float x1, float y1, float z1, uint32_t col, int life) {
    se_trace_t *t = &s->tracers[s->tracer_head]; s->tracer_head = (s->tracer_head + 1) % MAXTRACER;
    t->x0=x0; t->y0=y0; t->z0=z0; t->x1=x1; t->y1=y1; t->z1=z1; t->life=t->total=life; t->col=col;
}
static void add_score(sen_t *s, int n) { s->score += n; s->a.score = s->score; }
static void tell(sen_t *s, const char *text, uint32_t col, int ms) {
    strlcpy(s->message, text, sizeof s->message); s->msg_col = col; s->msg_ms = ms;
}
static void init_weapons(sen_t *s) {
    for (int i = 0; i < NW; i++) { s->mags[i] = wdef[i].mag; s->reserves[i] = wdef[i].reserve; }
    s->weapon = 1; s->next_weapon = 1; s->switch_ms = 0; s->reload_ms = 0; s->cooldown = 0;
}
static void start_reload(sen_t *s) {
    int w = s->weapon;
    if (s->reload_ms > 0 || s->mags[w] >= wdef[w].mag || s->reserves[w] <= 0) return;
    s->reload_total = s->reload_ms = wdef[w].reload; se_sfx(s, SEA_RELOAD, 80);
}
static void select_weapon(sen_t *s, int nw) {
    if (nw < 0 || nw >= NW || nw == s->next_weapon) return;
    s->next_weapon = nw; s->switch_ms = 210; s->reload_ms = 0; se_sfx(s, SEA_SWAP, 75);
}

static bool ray_wall_cells(sen_t *s, float ox, float oz, float dx, float dz, float maxd) {
    if (fabsf_(dx) < .00001f && fabsf_(dz) < .00001f) return maxd;
    int mx = (int)ox, mz = (int)oz; if (solid_cell(s, mx, mz)) return 0;
    float ddx = fabsf_(dx) < .00001f ? 1e20f : fabsf_(1.0f / dx), ddz = fabsf_(dz) < .00001f ? 1e20f : fabsf_(1.0f / dz);
    int sx = dx < 0 ? -1 : 1, sz = dz < 0 ? -1 : 1;
    float sdx = dx < 0 ? (ox - mx) * ddx : (mx + 1 - ox) * ddx;
    float sdz = dz < 0 ? (oz - mz) * ddz : (mz + 1 - oz) * ddz;
    float t = 0;
    for (int n = 0; n < 64; n++) {
        if (sdx < sdz) { t = sdx; sdx += ddx; mx += sx; } else { t = sdz; sdz += ddz; mz += sz; }
        if (t > maxd) return maxd;
        if (solid_cell(s, mx, mz)) return t;
    }
    return maxd;
}
static bool line_clear(sen_t *s, float x0, float z0, float x1, float z1) {
    float dx = x1-x0, dz = z1-z0, d = sqrt_(dx*dx + dz*dz); if (d < .001f) return true;
    return ray_wall_cells(s, x0, z0, dx/d, dz/d, d + .1f) >= d - .08f;
}
/* First step of a grid path from one continuous cell coordinate to another.
 * Sentinels use it when a wall hides the player, so they come around corners
 * instead of hovering at the wall. Returns false when already there or unreachable. */
static bool nav_next(sen_t *s, float fx, float fz, float tx, float tz, float *dx, float *dz) {
    int sx = CLAMP((int)fx, 0, MW - 1), sz = CLAMP((int)fz, 0, MH - 1);
    int gx = CLAMP((int)tx, 0, MW - 1), gz = CLAMP((int)tz, 0, MH - 1);
    if (solid_cell(s, gx, gz)) {
        bool found = false;
        for (int r = 1; r < 4 && !found; r++)
            for (int oz = -r; oz <= r && !found; oz++) for (int ox = -r; ox <= r && !found; ox++) {
                int nx = gx + ox, nz = gz + oz;
                if (nx > 0 && nz > 0 && nx < MW - 1 && nz < MH - 1 && !solid_cell(s, nx, nz)) { gx = nx; gz = nz; found = true; }
            }
        if (!found) return false;
    }
    if (sx == gx && sz == gz) return false;
    static const int ox[4] = { 1, -1, 0, 0 }, oz[4] = { 0, 0, 1, -1 };
    int prev[MW * MH], q[MW * MH], qh = 0, qt = 0;
    for (int i = 0; i < MW * MH; i++) prev[i] = -2;
    int si = sz * MW + sx, gi = gz * MW + gx;
    prev[si] = -1; q[qt++] = si;
    while (qh < qt) {
        int cur = q[qh++]; if (cur == gi) break;
        int cx = cur % MW, cz = cur / MW;
        for (int k = 0; k < 4; k++) {
            int nx = cx + ox[k], nz = cz + oz[k];
            if (nx < 1 || nz < 1 || nx >= MW - 1 || nz >= MH - 1 || solid_cell(s, nx, nz)) continue;
            int ni = nz * MW + nx;
            if (prev[ni] != -2) continue;
            prev[ni] = cur; q[qt++] = ni;
        }
    }
    if (prev[gi] == -2) return false;
    int c = gi;
    while (prev[c] != si && prev[c] >= 0) c = prev[c];
    if (prev[c] != si) return false;
    float rx = (c % MW + .5f) - fx, rz = (c / MW + .5f) - fz, len = sqrt_(rx * rx + rz * rz);
    if (len < .001f) return false;
    *dx = rx / len; *dz = rz / len;
    return true;
}
static void alert_near(sen_t *s, enemy_t *src, int ms) {
    for (int i = 0; i < s->nenemies; i++) {
        enemy_t *e = &s->enemies[i];
        if (e == src || e->dead) continue;
        float dx = e->x - src->x, dz = e->z - src->z;
        if (dx * dx + dz * dz < 81.0f) { e->alert = MAX(e->alert, ms); e->repath_ms = 0; }
    }
}
static void alert_gunfire(sen_t *s, int ms) {
    for (int i = 0; i < s->nenemies; i++) {
        enemy_t *e = &s->enemies[i]; if (e->dead) continue;
        float dx = e->x - s->px, dz = e->z - s->pz;
        if (dx * dx + dz * dz < 49.0f) { e->alert = MAX(e->alert, ms); e->repath_ms = 0; }
    }
}
static bool ray_sphere(float ox,float oy,float oz,float dx,float dy,float dz,float cx,float cy,float cz,float rad,float *out) {
    float ax=cx-ox, ay=cy-oy, az=cz-oz, tca=ax*dx+ay*dy+az*dz; if (tca < 0) return false;
    float d2 = ax*ax+ay*ay+az*az - tca*tca, r2=rad*rad; if (d2 > r2) return false;
    float t = tca - sqrt_(r2 - d2); if (t < 0) return false; *out = t; return true;
}

/* ---------------- level generation ---------------- */
static void add_pickup(sen_t *s, int x, int z, int kind) {
    if (s->npickups >= MAXPICK) return;
    s->pickups[s->npickups++] = (pickup_t){ x + .5f, z + .5f, kind, false, rnd_range(s, 628) / 100.0f };
}
static void level_new(sen_t *s) {
    memset(s->map, 1, sizeof s->map);
    for (int z = 0; z < MH; z++) for (int x = 0; x < MW; x++) {
        uint32_t r = rnd_seed(s);
        s->map[z][x] = (x == 0 || z == 0 || x == MW-1 || z == MH-1) ? (uint8_t)(1 + (r % 3)) : (uint8_t)(1 + r % 4);
    }
    int stack[MW * MH], sp = 0; bool seen[MH][MW]; memset(seen, 0, sizeof seen);
    stack[sp++] = MW + 1; seen[1][1] = true; s->map[1][1] = 0;
    static const int ddx[4] = { 2, -2, 0, 0 }, ddz[4] = { 0, 0, 2, -2 };
    while (sp) {
        int cur = stack[sp-1], cx = cur % MW, cz = cur / MW, opts[4], no = 0;
        for (int k = 0; k < 4; k++) { int nx = cx+ddx[k], nz = cz+ddz[k]; if (nx > 0 && nz > 0 && nx < MW-1 && nz < MH-1 && !seen[nz][nx]) opts[no++] = k; }
        if (!no) { sp--; continue; }
        int k = opts[rnd_range(s, no)], nx = cx+ddx[k], nz = cz+ddz[k];
        s->map[cz + ddz[k]/2][cx + ddx[k]/2] = 0; s->map[nz][nx] = 0; seen[nz][nx] = true; stack[sp++] = nz*MW + nx;
    }
    for (int i = 0; i < 28; i++) {
        int x = 1 + rnd_range(s, MW-2), z = 1 + rnd_range(s, MH-2);
        if ((x + z) & 1) s->map[z][x] = 0;
    }
    for (int i = 0; i < 3; i++) {
        int rx = 2 + rnd_range(s, MW-7), rz = 2 + rnd_range(s, MH-7);
        for (int z = rz; z < rz+3; z++) for (int x = rx; x < rx+3; x++) s->map[z][x] = 0;
    }
    int dist[MH][MW]; memset(dist, -1, sizeof dist);
    int q[MW*MH], qh = 0, qt = 0; dist[1][1] = 0; q[qt++] = MW + 1;
    static const int ax[4] = { 1,-1,0,0 }, az[4] = { 0,0,1,-1 };
    int far = MW + 1;
    while (qh < qt) {
        int c = q[qh++], x = c % MW, z = c / MW;
        for (int k = 0; k < 4; k++) { int nx = x+ax[k], nz = z+az[k]; if (nx >= 0 && nz >= 0 && nx < MW && nz < MH && !s->map[nz][nx] && dist[nz][nx] < 0) { dist[nz][nx] = dist[z][x] + 1; q[qt++] = nz*MW + nx; if (dist[nz][nx] > dist[far/MW][far%MW]) far = nz*MW + nx; } }
    }
    s->px = 1.5f; s->pz = 1.5f; s->jump = 0; s->vy = 0; s->yaw = !s->map[1][2] ? 1.5707963f : 0;
    s->pitch = 0; s->pvx = s->pvz = 0; s->cores = 0; s->portal_active = false; s->nenemies = 0; s->npickups = 0;
    memset(s->bolts, 0, sizeof s->bolts); memset(s->rockets, 0, sizeof s->rockets);
    memset(s->tracers, 0, sizeof s->tracers); memset(s->parts, 0, sizeof s->parts);
    add_pickup(s, far % MW, far / MW, 4);
    /* Three data cores in rooms away from the insertion point. */
    int cores_added = 0;
    for (int n = 0; n < 3; n++) {
        for (int tries = 0; tries < 300; tries++) {
            int x = 1 + rnd_range(s, MW-2), z = 1 + rnd_range(s, MH-2);
            if (s->map[z][x] || dist[z][x] < 8 || (x == far % MW && z == far / MW)) continue;
            bool unique = true; for (int j = 0; j < s->npickups; j++) if ((int)s->pickups[j].x == x && (int)s->pickups[j].z == z) unique = false;
            if (unique) { add_pickup(s, x, z, 3); cores_added++; break; }
        }
    }
    if (cores_added < 3) {
        for (int z = 1; z < MH - 1 && cores_added < 3; z++) for (int x = 1; x < MW - 1 && cores_added < 3; x++) {
            if (s->map[z][x] || dist[z][x] < 3) continue;
            bool unique = true; for (int j = 0; j < s->npickups; j++) if ((int)s->pickups[j].x == x && (int)s->pickups[j].z == z) unique = false;
            if (unique) { add_pickup(s, x, z, 3); cores_added++; }
        }
    }
    for (int n = 0; n < 5; n++) {
        for (int tries = 0; tries < 100; tries++) {
            int x = 1 + rnd_range(s, MW-2), z = 1 + rnd_range(s, MH-2);
            if (s->map[z][x] || dist[z][x] < 3) continue;
            bool unique = true; for (int j = 0; j < s->npickups; j++) if ((int)s->pickups[j].x == x && (int)s->pickups[j].z == z) unique = false;
            if (unique) { add_pickup(s, x, z, n < 2 ? 0 : n < 3 ? 1 : 2); break; }
        }
    }
    int want = MIN(MAXE, 4 + s->level * 2 + s->diff);
    for (int n = 0; n < want; n++) {
        for (int tries = 0; tries < 300; tries++) {
            int x = 1 + rnd_range(s, MW-2), z = 1 + rnd_range(s, MH-2);
            if (s->map[z][x] || dist[z][x] < 5) continue;
            bool clash = false; for (int j = 0; j < s->npickups; j++) if (s->pickups[j].kind == 4 && (int)s->pickups[j].x == x && (int)s->pickups[j].z == z) clash = true;
            if (clash) continue;
            int type = (s->level >= 2 && n == 0) || (n > 2 && rnd_range(s, 5) == 0) ? 1 : 0;
            enemy_t *e = &s->enemies[s->nenemies++];
            memset(e, 0, sizeof *e); e->x = x + .5f; e->z = z + .5f; e->type = type; e->maxhp = e->hp = type ? 260 : 92 + s->level * 14;
            e->phase = rnd_range(s, 628) / 100.0f; e->cool = 700 + rnd_range(s, 1200); e->angle = rnd_range(s, 628) / 100.0f;
            break;
        }
    }
    snprintf(s->message, sizeof s->message, "SECTOR %02d // %s", s->level, sector_names[(s->level-1) % SE_LEVELS]);
    s->msg_col = OR; s->msg_ms = 3000; s->intro_ms = 3400;
}

/* ---------------- player and weapons ---------------- */
static void hurt_player(sen_t *s, int amount) {
    if (s->a.mode != ARC_PLAY) return;
    if (s->shield > 0) { int absorb = MIN(s->shield, amount * 2 / 3); s->shield -= absorb; amount -= absorb; }
    s->hp -= amount; s->hurt_ms = 280; se_sfx(s, SEA_HURT, 95);
    if (s->hp <= 0) {
        s->hp = 0;
        snprintf(s->a.stats, sizeof s->a.stats, "Sector %d  /  %d kills  /  %d pts", s->level, s->kills, s->score);
        arcade_finish(&s->a, false);
    }
}
static void compact_enemies(sen_t *s) {
    int n = 0;
    for (int i = 0; i < s->nenemies; i++) {
        if (s->enemies[i].dead) continue;
        if (n != i) s->enemies[n] = s->enemies[i];
        n++;
    }
    s->nenemies = n;
}
static void damage_enemy(sen_t *s, int idx, int dmg, float hx, float hy, float hz) {
    if (idx < 0 || idx >= s->nenemies) return;
    enemy_t *e = &s->enemies[idx]; if (e->dead) return;
    e->hp -= dmg; e->flash = 150; e->alert = MAX(e->alert, 6000); e->repath_ms = 0; e->strafe_ms = 0;
    alert_near(s, e, 4000);
    s->hitmarker_ms = 130;
    se_sfx(s, SEA_HIT, 42);
    burst(s, hx, hy, hz, 5, 0xFFFFC46A, 2.5f, .035f, 1);
    if (e->hp <= 0) {
        /* Destroy the drone outright: its mesh stops drawing this frame and the
         * dead slot is compacted out of the active list at the end of the step. */
        e->dead = 1; e->dead_ms = 0; e->cool = 0; e->charge = 0;
        int reward = e->type ? 350 : 140; add_score(s, reward);
        s->kills++; s->killmarker_ms = 260;
        float ex = cellw(e->x), ez = cellw(e->z), ey = 1.78f + e->type * .20f;
        burst(s, ex, ey, ez, 30, OR, 4.4f, .078f, 1);
        burst(s, ex, ey, ez, 16, 0xFFFFE4A1, 5.6f, .046f, 1);
        burst(s, ex, ey, ez, 14, 0xFF30323A, 2.0f, .12f, -1);
        burst(s, ex, ey, ez, 8, 0xFF1B242A, 1.1f, .16f, 1);
        se_sfx(s, SEA_EXPLODE, 95);
    }
}
static void explode(sen_t *s, float x, float y, float z) {
    burst(s, x, y, z, 26, OR, 4.7f, .10f, 1); burst(s, x, y, z, 18, 0xFFFFDEA2, 5.8f, .06f, 1);
    burst(s, x, y, z, 16, 0xFF343A40, 1.6f, .16f, -1); se_sfx(s, SEA_EXPLODE, 95);
    for (int i = 0; i < s->nenemies; i++) {
        enemy_t *e = &s->enemies[i]; if (e->dead) continue;
        float dx = cellw(e->x) - x, dy = 1.8f - y, dz = cellw(e->z) - z, d = sqrt_(dx*dx+dy*dy+dz*dz);
        if (d < wdef[4].splash) {
            int dmg = (int)(wdef[4].damage * (1.0f - d / wdef[4].splash * .62f));
            if (dmg > 0) damage_enemy(s, i, dmg, x, y, z);
        }
    }
}
static void fire_weapon(sen_t *s) {
    if (s->a.mode != ARC_PLAY || s->cooldown > 0 || s->switch_ms > 0 || s->reload_ms > 0) return;
    int wi = s->weapon;
    if (s->mags[wi] <= 0) { if (s->reserves[wi] > 0) start_reload(s); else se_sfx(s, SEA_SELECT, 55); s->cooldown = 170; return; }
    s->mags[wi]--; s->cooldown = s->cool_max = wdef[wi].delay; s->flash_ms = 85;
    s->fire_anim = MIN(180, wdef[wi].delay / 2 + 40); s->kick = minf_(.26f, s->kick + wdef[wi].kick);
    s->pitch = minf_(.98f, s->pitch + wdef[wi].kick * .55f); s->recoil_m += wdef[wi].kick * .55f;
    float fx,fy,fz, rx,ry,rz, ux,uy,uz; camera_axes(s, &fx,&fy,&fz,&rx,&ry,&rz,&ux,&uy,&uz);
    float ox = cellw(s->px), oy = eye_y(s), oz = cellw(s->pz);
    float muzzle_fwd = .48f, muzzle_right = .19f, muzzle_up = -.16f;
    float mx = ox + fx*muzzle_fwd + rx*muzzle_right + ux*muzzle_up;
    float my = oy + fy*muzzle_fwd + ry*muzzle_right + uy*muzzle_up;
    float mz = oz + fz*muzzle_fwd + rz*muzzle_right + uz*muzzle_up;
    if (wdef[wi].kind == 3) {
        /* Rocket: a live projectile with splash. */
        float yaw = s->yaw + (rnd_unit(s)-.5f) * .015f, pitch = s->pitch + (rnd_unit(s)-.5f) * .015f;
        float sy = sin_(yaw), cy = cos_(yaw), sp = sin_(pitch), cp = cos_(pitch);
        for (int i = 0; i < 6; i++) if (s->rockets[i].life <= 0) {
            s->rockets[i] = (rocket_t){ mx, my, mz, sy*cp*15.5f, sp*15.5f, cy*cp*15.5f, 160 };
            break;
        }
        se_sfx(s, SEA_ROCKET, 100); alert_gunfire(s, 3000); return;
    }
    int pellets = wdef[wi].pellets;
    for (int p = 0; p < pellets; p++) {
        float jy = (rnd_unit(s) + rnd_unit(s) - 1.0f) * wdef[wi].spread;
        float jp = (rnd_unit(s) + rnd_unit(s) - 1.0f) * wdef[wi].spread;
        /* camera basis after a tiny yaw/pitch spread */
        float yaw = s->yaw + jy, pitch = s->pitch + jp;
        float sy = sin_(yaw), cy = cos_(yaw), sp = sin_(pitch), cp = cos_(pitch);
        float dx = sy * cp, dy = sp, dz = cy * cp;
        float hlen = sqrt_(dx*dx + dz*dz); if (hlen < .001f) hlen = .001f;
        float wallc = ray_wall_cells(s, s->px, s->pz, dx/hlen, dz/hlen, 18.0f);
        float maxt = minf_(32.0f, wallc * CELL / maxf_(.2f, cp));
        float best = maxt; int hit = -1;
        for (int i = 0; i < s->nenemies; i++) {
            enemy_t *e = &s->enemies[i]; if (e->dead) continue;
            float ex = cellw(e->x), ez = cellw(e->z), ey = 1.78f + e->type * .20f;
            float t;
            if (ray_sphere(ox, oy, oz, dx, dy, dz, ex, ey, ez, e->type ? .63f : .48f, &t) && t < best) {
                if (line_clear(s, e->x, e->z, s->px, s->pz)) { best = t; hit = i; }
            }
        }
        if (wdef[wi].kind == 2) {
            /* rail pierces up to three targets in order */
            int n = 0; float ts[4]; int ids[4];
            for (int i = 0; i < s->nenemies; i++) {
                enemy_t *e = &s->enemies[i]; if (e->dead) continue;
                float t; if (ray_sphere(ox,oy,oz,dx,dy,dz,cellw(e->x),1.78f+e->type*.20f,cellw(e->z),.62f,&t) && t < maxt && line_clear(s,e->x,e->z,s->px,s->pz)) {
                    if (n < 4) { int j = n++; while (j > 0 && ts[j-1] > t) { ts[j] = ts[j-1]; ids[j] = ids[j-1]; j--; } ts[j]=t; ids[j]=i; }
                }
            }
            for (int k = 0; k < n && k < 3; k++)
                damage_enemy(s, ids[k], wdef[wi].damage - k * 18, ox+dx*ts[k], oy+dy*ts[k], oz+dz*ts[k]);
            /* The beam keeps going through its targets and ends at the wall. */
            best = maxt;
            hit = n > 0 ? ids[0] : -1;
        } else if (hit >= 0) {
            damage_enemy(s, hit, wdef[wi].damage, ox+dx*best, oy+dy*best, oz+dz*best);
        }
        float ex = ox + dx*best, ey = oy + dy*best, ez = oz + dz*best;
        if (hit < 0 && best < maxt + .2f) burst(s, ex, ey, ez, 2, 0xFFFFD28A, 1.2f, .024f, 1);
        add_tracer(s, mx, my, mz, ex, ey, ez, wdef[wi].kind == 2 ? 0xFF7BF7FF : 0xFFFFD08A, wdef[wi].kind == 2 ? 160 : 70);
    }
    if (wdef[wi].kind == 1) se_sfx(s, SEA_BREACHER, 100);
    else if (wdef[wi].kind == 2) se_sfx(s, SEA_ARC, 100);
    else if (wi == 0) se_sfx(s, SEA_PISTOL, 92);
    else se_sfx(s, SEA_CARBINE, 92);
    alert_gunfire(s, 2400);
}
static void sentinel_reset(void *data) {
    sen_t *s = data; arcade_t *a = &s->a;
    s->rng = timer_ticks() ^ 0xA5E61D3Bu; s->diff = a->option;
    s->level = 1; s->hp = s->maxhp = 100; s->shield = s->maxshield = 60; s->score = 0; s->kills = 0;
    s->weapon = s->next_weapon = 1; s->reload_ms = s->switch_ms = s->cooldown = 0;
    s->flash_ms = s->fire_anim = s->hurt_ms = s->hitmarker_ms = s->killmarker_ms = s->map_ms = 0;
    s->recoil_m = s->kick = 0; s->bob_phase = s->step_acc = 0; s->jump = s->vy = 0; s->pvx = s->pvz = 0;
    s->inv = false; s->mouse_down = s->ads = false; s->mouse_ready = false;
    memset(s->keys, 0, sizeof s->keys);
    init_weapons(s); level_new(s);
    if (a->window) a->window->cursor = CURSOR_NONE;
    snprintf(a->stats, sizeof a->stats, "AEGIS RIDGE  /  sector 1  /  %s", a->option == 0 ? "Vigil" : a->option == 1 ? "Hardened" : "Nightmare");
}

/* ---------------- simulation ---------------- */
static bool enemy_move(sen_t *s, enemy_t *e, float mx, float mz, float dist) {
    float len = sqrt_(mx * mx + mz * mz); if (len < .0001f) return false;
    mx = mx / len * dist; mz = mz / len * dist;
    bool moved = false;
    if (can_stand(s, e->x + mx, e->z, .23f)) { e->x += mx; moved = true; }
    if (can_stand(s, e->x, e->z + mz, .23f)) { e->z += mz; moved = true; }
    return moved;
}
/* Find a point on or beside the player's body that has a clear wall-free ray
 * from the sentinel's actual firing position. In a one-cell corridor a ray to
 * the player's exact centre can clip a corner when either actor hugs a wall;
 * probing a few lateral offsets keeps narrow-hallway shots reliable without
 * letting plasma pass through solid walls. */
static bool clear_shot_aim(sen_t *s, enemy_t *e, float tx, float tz, float d, float *ax, float *az) {
    if (line_clear(s, e->x, e->z, tx, tz)) { *ax = tx; *az = tz; return true; }
    if (d < .05f) { *ax = tx; *az = tz; return true; }
    float inv = 1.0f / d, dx = (tx - e->x) * inv, dz = (tz - e->z) * inv;
    float px = -dz, pz = dx;
    static const float offs[6] = { .14f, -.14f, .26f, -.26f, .36f, -.36f };
    for (int k = 0; k < 6; k++) {
        float cx = CLAMP(tx + px * offs[k], .5f, MW - .5f), cz = CLAMP(tz + pz * offs[k], .5f, MH - .5f);
        if (line_clear(s, e->x, e->z, cx, cz)) { *ax = cx; *az = cz; return true; }
    }
    return false;
}
/* Wide perception test so sentinels still track and close in down shallow or
 * narrow hallways. Each offset is checked from the sentinel's centre toward
 * the player's offset body edge, and point-blank awareness is always granted. */
static bool enemy_line_of_sight(sen_t *s, enemy_t *e, float tx, float tz, float d) {
    float ax, az;
    if (clear_shot_aim(s, e, tx, tz, d, &ax, &az)) return true;
    if (d < .05f) return true;
    float inv = 1.0f / d, dx = (tx - e->x) * inv, dz = (tz - e->z) * inv;
    float px = -dz, pz = dx;
    static const float offs[4] = { .20f, -.20f, .36f, -.36f };
    for (int k = 0; k < 4; k++)
        if (line_clear(s, e->x + px * offs[k], e->z + pz * offs[k], tx, tz)) return true;
    return d < 1.65f;
}
static void update_enemies(sen_t *s, float dt, int ms) {
    for (int i = 0; i < s->nenemies; i++) {
        enemy_t *e = &s->enemies[i];
        if (e->dead) continue;
        if (e->flash > 0) e->flash -= ms;
        e->phase += dt * 1.6f;
        if (e->alert > 0) { e->alert -= ms; if (e->alert < 0) e->alert = 0; }
        if (e->strafe_ms > 0) e->strafe_ms -= ms;
        float dx = s->px - e->x, dz = s->pz - e->z, d = sqrt_(dx * dx + dz * dz);
        bool sees = d < 13.5f && enemy_line_of_sight(s, e, s->px, s->pz, d);
        float bolt_speed = e->type ? 13.5f : 11.5f;
        float tflight = MIN(1.6f, d * CELL / bolt_speed);
        float leadx = CLAMP(s->pvx * tflight * .55f, -1.2f, 1.2f);
        float leadz = CLAMP(s->pvz * tflight * .55f, -1.2f, 1.2f);
        if (sees) {
            bool fresh = e->alert <= 0;
            e->alert = MAX(e->alert, 3600);
            if (fresh) alert_near(s, e, 2400);
            float want = atan2_(dx + leadx, dz + leadz);
            e->angle += dir_delta(want, e->angle) * minf_(1.0f, dt * 6.0f);
            float sp = (e->type ? .62f : .92f) * dt * (s->diff == 2 ? 1.15f : s->diff == 0 ? .9f : 1.0f);
            float mx = 0, mz = 0; bool moving = false;
            float pmin = e->type ? 4.2f : 2.9f, pmax = e->type ? 8.6f : 6.4f;
            float nx = dx / maxf_(d, .05f), nz = dz / maxf_(d, .05f);
            if (e->strafe_ms <= 0) { e->strafe_ms = 650 + rnd_range(s, 900); e->strafe_dir = rnd_range(s, 2) ? 1 : -1; }
            if (d < pmin) {
                mx = -nx - nz * e->strafe_dir * .65f; mz = -nz + nx * e->strafe_dir * .65f; moving = true;
            } else if (d > pmax) {
                mx = nx - nz * e->strafe_dir * .35f; mz = nz + nx * e->strafe_dir * .35f; moving = true;
            } else {
                mx = -nz * e->strafe_dir; mz = nx * e->strafe_dir; moving = true;
            }
            /* A badly damaged drone backs off instead of trading shots point-blank. */
            if (e->hp * 4 < e->maxhp) { mx = mx * .5f - nx * .9f; mz = mz * .5f - nz * .9f; }
            if (moving && !enemy_move(s, e, mx, mz, sp)) { e->strafe_dir = -e->strafe_dir; e->strafe_ms = 550 + rnd_range(s, 500); }
            if (e->cool > 0) e->cool -= ms;
            if (e->cool <= 0) {
                if (e->charge <= 0) {
                    e->charge = MAX(260, (e->type ? 640 : 450) - s->diff * 25);
                    se_sfx(s, SEA_CHARGE, 60);
                }
                e->charge -= ms;
                if (e->charge <= 0) {
                    float ax = s->px, az = s->pz;
                    /* Never fire into a wall: require a clear centre-line ray from
                     * the sentinel to the player or a nearby point on the torso. */
                    if (!clear_shot_aim(s, e, s->px, s->pz, d, &ax, &az)) {
                        e->charge = 0;
                        e->cool = 160;
                    } else {
                        float ox = cellw(e->x), oy = 1.78f + e->type * .20f, oz = cellw(e->z);
                        float aimx = CLAMP(ax + leadx, .5f, MW - .5f), aimz = CLAMP(az + leadz, .5f, MH - .5f);
                        if (!line_clear(s, e->x, e->z, aimx, aimz)) { aimx = ax; aimz = az; }
                        float tx = cellw(aimx), ty = eye_y(s) - .26f, tz = cellw(aimz);
                        float bx = tx - ox, by = ty - oy, bz = tz - oz, bl = sqrt_(bx * bx + by * by + bz * bz); if (bl < .01f) bl = .01f;
                        float dirx = bx / bl, dirz = bz / bl;
                        float spawnx = ox + dirx * .34f, spawnz = oz + dirz * .34f;
                        if (solid_at(s, worldc(spawnx), worldc(spawnz))) { spawnx = ox; spawnz = oz; }
                        int count = e->type ? 2 : 1;
                        for (int k = 0; k < count; k++) for (int b = 0; b < MAXBOLT; b++) if (s->bolts[b].life <= 0) {
                            float spread = .022f + s->diff * .010f;
                            float oxk = e->type ? (k ? .022f : -.022f) : 0.0f;
                            float vx = dirx + oxk + (rnd_unit(s) - .5f) * spread * 2;
                            float vy = by / bl + (rnd_unit(s) - .5f) * spread;
                            float vz = dirz + (rnd_unit(s) - .5f) * spread * 2;
                            float vl = sqrt_(vx * vx + vy * vy + vz * vz); if (vl < .01f) vl = .01f;
                            s->bolts[b] = (bolt_t){ spawnx, oy, spawnz, vx / vl * bolt_speed, vy / vl * bolt_speed, vz / vl * bolt_speed,
                                                   (e->type ? 11.0f : 6.5f) * (1.0f + s->diff * .12f), 2200, e->type ? 0xFFFF6B3F : 0xFFFF8D4C };
                            break;
                        }
                        e->charge = 0;
                        e->cool = MAX(540, (e->type ? 1250 : 980) + rnd_range(s, 650) - s->diff * 90 - (int)(d * 20.0f));
                        se_sfx(s, SEA_ENEMY, 72);
                    }
                }
            }
        } else {
            e->charge = 0;
            if (e->cool > 0) e->cool -= ms * .35f; if (e->cool < 380) e->cool = 380;
            if (e->alert > 0) {
                /* Search: path around the maze toward where the player was heard or seen. */
                e->repath_ms -= ms;
                if (e->repath_ms <= 0) {
                    e->repath_ms = 420 + rnd_range(s, 320);
                    float nx, nz;
                    if (!nav_next(s, e->x, e->z, s->px, s->pz, &nx, &nz)) { nx = dx; nz = dz; }
                    e->wx = nx; e->wz = nz;
                }
                float sp = (e->type ? .52f : .92f) * dt * (s->diff == 2 ? 1.12f : 1.0f);
                if (!enemy_move(s, e, e->wx, e->wz, sp)) e->repath_ms = 0;
                if (fabsf_(e->wx) + fabsf_(e->wz) > .1f) e->angle += dir_delta(atan2_(e->wx, e->wz), e->angle) * minf_(1.0f, dt * 4.8f);
            } else {
                if (e->wander_ms <= 0) {
                    e->wander_ms = 900 + rnd_range(s, 1600);
                    static const int wx[4] = { 1, -1, 0, 0 }, wz[4] = { 0, 0, 1, -1 };
                    int k = rnd_range(s, 4); e->wx = (float)wx[k]; e->wz = (float)wz[k];
                } else e->wander_ms -= ms;
                if (e->wander_ms > 0) {
                    float speed = .34f * dt;
                    bool moved = enemy_move(s, e, e->wx, e->wz, speed);
                    if (!moved) e->wander_ms = 0;
                    if (fabsf_(e->wx) + fabsf_(e->wz) > .1f) e->angle += dir_delta(atan2_(e->wx, e->wz), e->angle) * minf_(1.0f, dt * 2.0f);
                }
            }
        }
    }
    compact_enemies(s);
}
static void update_objects(sen_t *s, int ms) {
    float dt = ms * .001f;
    float py = eye_y(s) - .30f;
    for (int b = 0; b < MAXBOLT; b++) {
        bolt_t *q = &s->bolts[b]; if (q->life <= 0) continue;
        float ox = q->x, oy = q->y, oz = q->z;
        q->x += q->vx * dt; q->y += q->vy * dt; q->z += q->vz * dt; q->life -= ms;
        float cx = worldc(q->x), cz = worldc(q->z);
        if (solid_at(s, cx, cz) || q->y < .05f || q->y > 5.0f) {
            burst(s, q->x, q->y, q->z, 5, q->col, 1.7f, .03f, 1); q->life = 0; continue;
        }
        /* Swept hit test against the player's torso cylinder so fast bolts cannot
         * tunnel past the target between simulation steps. */
        float ppx = cellw(s->px), ppz = cellw(s->pz);
        float sx = q->x - ox, sz = q->z - oz;
        float seg2 = sx * sx + sz * sz;
        float tt = seg2 > 1e-6f ? CLAMP(((ppx - ox) * sx + (ppz - oz) * sz) / seg2, 0.0f, 1.0f) : 1.0f;
        float hx = ox + sx * tt - ppx, hz = oz + sz * tt - ppz, hy = oy + (q->y - oy) * tt;
        float lo = s->jump + .18f, hi = EYE + s->jump + .38f;
        if (hx * hx + hz * hz < .42f * .42f && hy > lo && hy < hi) {
            burst(s, ppx + hx, hy, ppz + hz, 9, q->col, 2.4f, .036f, 1);
            hurt_player(s, MAX(4, (int)(q->damage + .5f))); q->life = 0;
            if (s->a.mode != ARC_PLAY) return;
        }
    }
    for (int r = 0; r < 6; r++) {
        rocket_t *q = &s->rockets[r]; if (q->life <= 0) continue;
        int sub = 3;
        bool blew = false;
        for (int k = 0; k < sub && !blew; k++) {
            q->x += q->vx * dt / sub; q->y += q->vy * dt / sub; q->z += q->vz * dt / sub;
            q->vy -= 1.1f * dt / sub;
            if (solid_at(s, worldc(q->x), worldc(q->z)) || q->y < .08f) { explode(s, q->x, q->y, q->z); blew = true; break; }
            for (int i = 0; i < s->nenemies; i++) {
                enemy_t *e = &s->enemies[i]; if (e->dead) continue;
                float dx = q->x - cellw(e->x), dy = q->y - (1.78f + e->type * .20f), dz = q->z - cellw(e->z);
                if (dx*dx + dy*dy + dz*dz < .55f) { explode(s, q->x, q->y, q->z); blew = true; break; }
            }
        }
        q->life--;
        if (q->life <= 0 && !blew) { explode(s, q->x, q->y, q->z); blew = true; }
        if (!blew) {
            add_part(s, q->x, q->y, q->z, q->vx*.06f + (rnd_unit(s)-.5f)*.4f, q->vy*.06f + .15f, q->vz*.06f + (rnd_unit(s)-.5f)*.4f, .08f, 320, 0xFF7C858A, -1);
            add_part(s, q->x, q->y, q->z, 0, 0, 0, .055f, 110, 0xFFFFB458, 0);
        }
        if (blew) q->life = 0;
    }
    (void)py;
    /* collectible fields: spin, glow, pickup. */
    for (int i = 0; i < s->npickups; i++) {
        pickup_t *p = &s->pickups[i]; if (p->taken) continue;
        p->phase += dt * (p->kind == 3 ? 1.9f : 2.5f);
        float dx = p->x - s->px, dz = p->z - s->pz, d2 = dx*dx + dz*dz;
        if (d2 > .60f) continue;
        if (p->kind == 0) { if (s->hp >= s->maxhp) continue; s->hp = MIN(s->maxhp, s->hp + 30); p->taken = true; tell(s,"TRAUMA KIT  +30",0xFF9BEF9D,1200); }
        else if (p->kind == 1) { if (s->shield >= s->maxshield) continue; s->shield = MIN(s->maxshield, s->shield + 30); p->taken = true; tell(s,"AEGIS CELL  +30",CY,1200); }
        else if (p->kind == 2) { p->taken = true; for (int w = 0; w < NW; w++) s->reserves[w] += MAX(2, wdef[w].reserve / 4); tell(s,"ORDNANCE CRATE  restocked",0xFFFFC56D,1200); }
        else if (p->kind == 3) {
            p->taken = true; s->cores++; add_score(s, 250); s->recoil_m = 0;
            burst(s, cellw(p->x), 1.15f, cellw(p->z), 24, GD, 3.4f, .06f, 1);
            char m[80]; snprintf(m, sizeof m, "DATA CORE  %d / 3%s", s->cores, s->cores >= 3 ? "  //  LIFT ONLINE" : "");
            tell(s, m, GD, 2000); se_sfx(s, SEA_CORE, 95);
            if (s->cores >= 3) { s->portal_active = true; add_score(s, 500); }
            continue;
        }
        else if (p->kind == 4) {
            if (!s->portal_active) { if (s->msg_ms <= 0) tell(s,"EXTRACTION LIFT LOCKED - recover 3 data cores",OR,1600); continue; }
            add_score(s, 1000 + s->level * 500);
            if (s->level >= SE_LEVELS) {
                snprintf(s->a.stats, sizeof s->a.stats, "Aegis Ridge secured  /  %d kills  /  %d pts", s->kills, s->score);
                arcade_finish(&s->a, true); return;
            }
            s->level++; level_new(s);
            s->hp = MIN(s->maxhp, s->hp + 25); s->shield = MIN(s->maxshield, s->shield + 20);
            for (int w = 0; w < NW; w++) s->reserves[w] += MAX(2, wdef[w].reserve / 4);
            s->portal_active = false; se_sfx(s, SEA_SECTOR, 100); return;
        }
        se_sfx(s, SEA_PICKUP, 85);
    }
}
static void sentinel_step(sen_t *s, int ms) {
    if (s->a.mode != ARC_PLAY || s->inv) return;
    float dt = ms * .001f;
    if (s->intro_ms > 0) s->intro_ms -= ms;
    if (s->msg_ms > 0) s->msg_ms -= ms;
    if (s->map_ms > 0) s->map_ms -= ms;
    if (s->flash_ms > 0) s->flash_ms -= ms;
    if (s->fire_anim > 0) s->fire_anim -= ms;
    if (s->hurt_ms > 0) s->hurt_ms -= ms;
    if (s->hitmarker_ms > 0) s->hitmarker_ms -= ms;
    if (s->killmarker_ms > 0) s->killmarker_ms -= ms;
    if (s->cooldown > 0) s->cooldown -= ms;
    if (s->switch_ms > 0) { s->switch_ms -= ms; if (s->switch_ms <= 0) { s->weapon = s->next_weapon; s->switch_ms = 0; } }
    if (s->reload_ms > 0) {
        s->reload_ms -= ms;
        if (s->reload_ms <= 0) {
            int w = s->weapon, need = wdef[w].mag - s->mags[w], take = MIN(need, s->reserves[w]);
            s->mags[w] += take; s->reserves[w] -= take; s->reload_ms = 0;
        }
    }
    if (s->kick > 0) s->kick = maxf_(0, s->kick - dt * 1.8f);
    if (s->recoil_m > 0) {
        float back = minf_(s->recoil_m, dt * .95f + .001f);
        s->pitch = maxf_(-.98f, s->pitch - back); s->recoil_m -= back;
    }
    if (s->a.mode != ARC_PLAY) return;
    /* keyboard look, WASD, sprint and jump */
    float look = (s->keys[KEY_RIGHT] - s->keys[KEY_LEFT]) * 1.85f * dt;
    s->yaw += look;
    s->pitch = CLAMP(s->pitch + (s->keys[KEY_UP] - s->keys[KEY_DOWN]) * 1.35f * dt, -.98f, .98f);
    if (s->yaw > 3.14159265f || s->yaw < -3.14159265f) { while (s->yaw > 3.14159265f) s->yaw -= 6.2831853f; while (s->yaw < -3.14159265f) s->yaw += 6.2831853f; }
    float fwd = s->keys['w'] - s->keys['s'], side = s->keys['d'] - s->keys['a'];
    float len = sqrt_(fwd*fwd + side*side); if (len > .01f) { fwd /= len; side /= len; }
    bool sprint = s->keys[KEY_LSHIFT] || s->keys[KEY_RSHIFT];
    float speed = (sprint ? 3.25f : 2.18f) * (s->ads ? .64f : 1.0f);
    float fx = sin_(s->yaw), fz = cos_(s->yaw), rx = cos_(s->yaw), rz = -sin_(s->yaw);
    float prev_px = s->px, prev_pz = s->pz;
    float vx = (fx * fwd + rx * side) * speed * dt, vz = (fz * fwd + rz * side) * speed * dt;
    float moved = 0;
    if (fabsf_(vx) + fabsf_(vz) > .0001f) {
        float nx = s->px + vx; if (can_stand(s, nx, s->pz, .25f)) { moved += fabsf_(nx - s->px); s->px = nx; }
        float nz = s->pz + vz; if (can_stand(s, s->px, nz, .25f)) { moved += fabsf_(nz - s->pz); s->pz = nz; }
        s->bob_phase += moved * 9.0f;
        s->step_acc += moved;
        if (s->step_acc > (sprint ? .42f : .55f)) { s->step_acc = 0; se_sfx(s, SEA_FOOT, 55); }
        if (s->keys[KEY_LSHIFT] || s->keys[KEY_RSHIFT]) {
            /* slight weapon sway while sprinting is included in the draw. */
        }
    }
    /* Smoothed player velocity (cells/s) lets sentinels lead their shots and
     * gives the HUD-level AI a sense of momentum without knowing input state. */
    { float iv = dt > .0001f ? 1.0f / dt : 0.0f, tvx = (s->px - prev_px) * iv, tvz = (s->pz - prev_pz) * iv;
      float vk = minf_(1.0f, dt * 10.0f);
      s->pvx += (tvx - s->pvx) * vk; s->pvz += (tvz - s->pvz) * vk; }
    if (s->jump_req) { if (s->jump <= 0) { s->vy = 3.0f; s->jump = .001f; se_sfx(s, SEA_JUMP, 72); } s->jump_req = false; }
    if (s->jump > 0) { s->vy -= 8.4f * dt; s->jump += s->vy * dt; if (s->jump <= 0) { s->jump = 0; s->vy = 0; } }
    /* automatic fire */
    if (wdef[s->weapon].auto_fire && (s->mouse_down || s->keys[KEY_LCTRL])) fire_weapon(s);
    update_enemies(s, dt, ms);
    update_objects(s, ms);
    compact_enemies(s);
    if (s->a.mode != ARC_PLAY) return;
    /* particles */
    for (int i = 0; i < MAXPART; i++) {
        se_part_t *p = &s->parts[i]; if (p->life <= 0) continue;
        p->x += p->vx * dt; p->y += p->vy * dt; p->z += p->vz * dt; p->life -= ms;
        if (p->gravity > 0) p->vy -= 3.6f * dt;
        else if (p->gravity < 0) { p->vx *= .97f; p->vz *= .97f; p->vy += .35f * dt; }
        else { p->vx *= .98f; p->vy *= .98f; p->vz *= .98f; }
    }
    for (int i = 0; i < MAXTRACER; i++) if (s->tracers[i].life > 0) s->tracers[i].life -= ms;
    /* count remaining threats for the objective strip */
    snprintf(s->a.stats, sizeof s->a.stats, "Sector %d  /  %d cores  /  %d kills  /  %d pts", s->level, s->cores, s->kills, s->score);
}
static void sentinel_update(void *data, int ms) {
    sen_t *s = data;
    if (s->a.mode != ARC_PLAY || s->inv) return;
    /* Keep real-time pace on slower software-rendered frames by splitting
     * long timer intervals into <=50 ms simulation steps. */
    int left = MIN(ms, 100);
    while (left > 0) {
        int step = MIN(left, 50);
        sentinel_step(s, step);
        left -= step;
        if (s->a.mode != ARC_PLAY || s->inv) break;
    }
}

/* ---------------- 3D scene ---------------- */
static uint32_t fog_tint(sen_t *s, uint32_t c, float x, float z) {
    float dx = x - cellw(s->px), dz = z - cellw(s->pz);
    float d = sqrt_(dx * dx + dz * dz);
    float t = (d - 9.0f) * .020f;
    if (t < 0) t = 0; if (t > .58f) t = .58f;
    int ti = (int)(t * 255.0f);
    const uint32_t f = 0x0E1A2B; /* midnight blue distance haze */
    return RGB(C_R(c) + (C_R(f) - C_R(c)) * ti / 255,
               C_G(c) + (C_G(f) - C_G(c)) * ti / 255,
               C_B(c) + (C_B(f) - C_B(c)) * ti / 255);
}
static void draw_sky(sen_t *s, canvas_t *view) {
    if (!s->sky_img) { gfx_clear(view, HEX(0x3b556d)); return; }
    canvas_t *im = s->sky_img; float focal = focal_px(s);
    float pitch_px = sin_(s->pitch) * focal;
    float horizon = VH * .5f + pitch_px;
    /* Seamless 360-degree panorama: per-pixel horizontal angles match the
     * perspective camera, so turning into the world pans the clouds together. */
    float yaw_u = (s->yaw / 6.2831853f) * im->w;
    int us[VW];
    for (int x = 0; x < VW; x++) {
        float ang = atan2_(x + .5f - VW * .5f, focal);
        int iu = (int)(yaw_u + (ang / 6.2831853f) * im->w) % im->w;
        if (iu < 0) iu += im->w;
        us[x] = iu;
    }
    const float horizon_src = .775f; /* mountain line in the generated 2:1 panorama */
    for (int y = 0; y < VH; y++) {
        float t = (y - horizon) / VH;
        int sy = (int)(im->h * (horizon_src + t * 1.14f));
        if (sy < 0) sy = 0; if (sy >= im->h) sy = im->h - 1;
        const uint32_t *src = im->px + sy * im->stride;
        uint32_t *dst = view->px + y * view->stride;
        for (int x = 0; x < VW; x++) dst[x] = src[us[x]] | 0xFF000000u;
    }
    /* cold midnight upper-sky falloff and a subtle blue moonlit horizon haze */
    for (int y = 0; y < VH / 4; y++) blend_rect(view, 0, y, VW, 1, HEX(0x030812), (VH / 4 - y) * 28 / VH);
    for (int k = 0; k < 18; k++) {
        int y = (int)horizon - 9 + k;
        if (y < 0 || y >= VH) continue;
        blend_rect(view, 0, y, VW, 1, HEX(0x2B4C68), 6 + (k > 9 ? 18 - k : k) / 2);
    }
}
static void draw_floor(sen_t *s, r3d_t *r) {
    r->texture = material(s, 3); r->model = m4_identity();
    for (int z = 0; z < MH; z++) for (int x = 0; x < MW; x++) {
        if (s->map[z][x]) continue;
        float x0 = cell_iw(x) - CELL*.5f, x1 = x0 + CELL, z0 = cell_iw(z) - CELL*.5f, z1 = z0 + CELL;
        uint32_t c0 = fog_tint(s, 0xFFBAC6D2, x0, z0), c1 = fog_tint(s, 0xFFAEBCD0, x1, z1);
        uint32_t c2 = fog_tint(s, 0xFFAEBCD0, x0, z1), c3 = fog_tint(s, 0xFFBAC6D2, x1, z0);
        r3d_vertex_t q[4] = {
            { x0, 0, z0, 0, 1, 0,1,0, c0 }, { x0, 0, z1, 0, 0, 0,1,0, c2 },
            { x1, 0, z1, 1, 0, 0,1,0, c1 }, { x1, 0, z0, 1, 1, 0,1,0, c3 },
        };
        r3d_quad(r, q);
    }
}
static canvas_t *wall_mat(sen_t *s, uint8_t m) {
    switch (m) { case 1: return material(s,0); case 2: return material(s,1); case 3: return material(s,2); default: return material(s,5); }
}
static void wall_face(sen_t *s, r3d_t *r, float ax,float az,float bx,float bz, float nx, float nz, uint32_t lo, uint32_t hi) {
    float y0 = 0, y1 = WALLH;
    uint32_t clo = fog_tint(s, lo, ax, az), chi = fog_tint(s, hi, ax, az);
    uint32_t clo2 = fog_tint(s, lo, bx, bz), chi2 = fog_tint(s, hi, bx, bz);
    r3d_vertex_t q[4] = {
        { ax,y0,az, 0,1, nx,0,nz, clo }, { bx,y0,bz, 1,1, nx,0,nz, clo2 },
        { bx,y1,bz, 1,0, nx,0,nz, chi2 }, { ax,y1,az, 0,0, nx,0,nz, chi },
    };
    r3d_quad(r, q);
}
static void draw_walls(sen_t *s, r3d_t *r) {
    r->model = m4_identity();
    r->lighting = true;
    for (int z = 0; z < MH; z++) for (int x = 0; x < MW; x++) {
        uint8_t m = s->map[z][x]; if (!m) continue;
        float x0 = cell_iw(x) - CELL*.5f, x1 = x0 + CELL, z0 = cell_iw(z) - CELL*.5f, z1 = z0 + CELL;
        uint32_t lo = 0xFFAAB6C2, hi = 0xFFE0DAD2;
        r->texture = wall_mat(s, m);
        if (z > 0 && !s->map[z-1][x]) wall_face(s, r, x0, z0, x1, z0, 0, -1, shade(lo, 86), shade(hi, 95));
        if (z < MH-1 && !s->map[z+1][x]) wall_face(s, r, x1, z1, x0, z1, 0, 1, lo, hi);
        if (x > 0 && !s->map[z][x-1]) wall_face(s, r, x0, z1, x0, z0, -1, 0, shade(lo, 90), shade(hi, 95));
        if (x < MW-1 && !s->map[z][x+1]) wall_face(s, r, x1, z0, x1, z1, 1, 0, shade(lo, 95), shade(hi, 98));
    }
    /* thin orange datum line along the base of each visible wall. */
    r->texture = NULL; r->lighting = false;
    for (int z = 0; z < MH; z++) for (int x = 0; x < MW; x++) {
        if (!s->map[z][x]) continue;
        float x0 = cell_iw(x) - CELL*.5f, x1 = x0 + CELL, z0 = cell_iw(z) - CELL*.5f, z1 = z0 + CELL;
        uint32_t c = 0xFFE59A59;
        #define BAND(ax,az,bx,bz) do { r3d_vertex_t v[4] = { {(ax),.12f,(az),0,1,0,1,0,c}, {(bx),.12f,(bz),1,1,0,1,0,c}, {(bx),.27f,(bz),1,0,0,1,0,c}, {(ax),.27f,(az),0,0,0,1,0,c} }; r3d_quad(r,v); } while(0)
        if (z > 0 && !s->map[z-1][x]) BAND(x0+.02f, z0-.016f, x1-.02f, z0-.016f);
        if (z < MH-1 && !s->map[z+1][x]) BAND(x1-.02f, z1+.016f, x0+.02f, z1+.016f);
        if (x > 0 && !s->map[z][x-1]) BAND(x0-.016f, z1-.02f, x0-.016f, z0+.02f);
        if (x < MW-1 && !s->map[z][x+1]) BAND(x1+.016f, z0+.02f, x1+.016f, z1-.02f);
        #undef BAND
    }
    /* emissive bulkhead strip lights; the bloom pass picks these up. */
    for (int z = 0; z < MH; z++) for (int x = 0; x < MW; x++) {
        if (!s->map[z][x]) continue;
        float x0 = cell_iw(x) - CELL*.5f, x1 = x0 + CELL, z0 = cell_iw(z) - CELL*.5f, z1 = z0 + CELL;
        uint32_t lc = ((x * 3 + z * 5 + s->level) & 3) == 0 ? 0xFFC2E7FF : 0xFFFFDFB0;
        #define LAMP(ax,az,bx,bz) do { r3d_vertex_t v[4] = { {(ax),2.42f,(az),0,1,0,1,0,lc}, {(bx),2.42f,(bz),1,1,0,1,0,lc}, {(bx),2.60f,(bz),1,0,0,1,0,lc}, {(ax),2.60f,(az),0,0,0,1,0,lc} }; r3d_quad(r,v); } while(0)
        if (z > 0 && !s->map[z-1][x] && ((x*17 + z*31 + s->level*13 + 3) % 9) == 0)
            LAMP(x0 + .38f, z0 - .025f, x1 - .38f, z0 - .025f);
        else if (z < MH-1 && !s->map[z+1][x] && ((x*17 + z*31 + s->level*13 + 5) % 9) == 0)
            LAMP(x1 - .38f, z1 + .025f, x0 + .38f, z1 + .025f);
        else if (x > 0 && !s->map[z][x-1] && ((x*17 + z*31 + s->level*13 + 7) % 9) == 0)
            LAMP(x0 - .025f, z1 - .38f, x0 - .025f, z0 + .38f);
        else if (x < MW-1 && !s->map[z][x+1] && ((x*17 + z*31 + s->level*13 + 11) % 9) == 0)
            LAMP(x1 + .025f, z0 + .38f, x1 + .025f, z1 - .38f);
        #undef LAMP
    }
}
static void draw_drone_box(sen_t *s, r3d_t *r, enemy_t *e) {
    r->lighting = false;
    float cx = cellw(e->x), cz = cellw(e->z), czbase = 1.78f + e->type * .20f;
    float bob = sin_(e->phase) * .075f; if (e->dead == 1) bob = -e->dead_ms * .003f;
    float sc = e->type ? 1.34f : 1.0f;
    mat4 base = m4_translate(cx, czbase + bob, cz);
    base = m4_mul(base, m4_rotate_y(e->angle));
    float roll = e->dead == 1 ? e->dead_ms * .004f : sin_(e->phase * 1.4f) * .07f;
    base = m4_mul(base, m4_rotate_z(roll));
    base = m4_mul(base, m4_scale(sc, sc, sc));
    r->model = base;
    uint32_t shell = e->flash > 0 ? 0xFFFFF4DE : (e->type ? 0xFFD8D2BF : OR);
    uint32_t trim = e->type ? 0xFF323D42 : 0xFFADBEC5;
    box(r, 0, .03f, 0, .42f, .22f, .34f, shell, material(s, 1), 0);
    box(r, 0, -.115f, .045f, .29f, .14f, .26f, trim, material(s, 2), 0);
    box(r, 0, -.16f, -.06f, .18f, .07f, .24f, 0xFF232C31, NULL, 0);
    for (int side = -1; side <= 1; side += 2) {
        box(r, side * .56f, .0f, .01f, .155f, .17f, .29f, trim, material(s, 2), 0);
        box(r, side * .56f, .02f, .28f, .13f, .135f, .07f, shell, NULL, 0);
        box(r, side * .56f, .205f, 0, .12f, .05f, .13f, 0xFF2B353C, NULL, 0);
        r3d_t p; sub_model(&p, r, m4_mul(m4_translate(side * .56f, .27f, 0), m4_rotate_y(e->phase * (e->dead ? 2 : 13))));
        box(&p, -.32f, 0, 0, .31f, .018f, .045f, 0xFF51616A, NULL, 0);
        box(&p, .32f, 0, 0, .31f, .018f, .045f, 0xFF51616A, NULL, 0);
        box(&p, 0, 0, -.32f, .045f, .018f, .31f, 0xFF51616A, NULL, 0);
        box(&p, 0, 0, .32f, .045f, .018f, .31f, 0xFF51616A, NULL, 0);
    }
    /* front gimbal ring and red cyclopean optic */
    box(r, 0, -.035f, .365f, .185f, .185f, .075f, 0xFF19252B, NULL, 0);
    box(r, 0, -.035f, .415f, .14f, .14f, .04f, 0xFF7E8F95, NULL, 0);
    uint32_t eye = e->flash > 0 ? 0xFFFFF4E0 : e->charge > 0 ? 0xFFFFE19F : 0xFFFF5B35;
    cylinder_z(r, 0, -.035f, .455f, .095f, .095f, .034f, eye, NULL, 1);
    if (e->type) {
        box(r, -.23f, .19f, .13f, .11f, .07f, .16f, 0xFF3A4449, NULL, 0);
        cylinder_z(r, -.23f, .19f, .30f, .055f, .055f, .025f, eye, NULL, 1);
        box(r, .23f, .19f, .13f, .11f, .07f, .16f, 0xFF3A4449, NULL, 0);
        cylinder_z(r, .23f, .19f, .30f, .055f, .055f, .025f, eye, NULL, 1);
    }
    box(r, 0, .25f, -.05f, .045f, .05f, .14f, 0xFF34434B, NULL, 0);
    box(r, 0, .31f, -.09f, .025f, .09f, .025f, 0xFF9BAEB3, NULL, 0);
    box(r, 0, -.28f, 0, .20f, .034f, .16f, e->dead ? 0xFF393E43 : 0xFF65E8F4, NULL, 1);
}
static void draw_pickups_box(sen_t *s, r3d_t *r) {
    r->lighting = false;
    r->model = m4_identity();
    for (int i = 0; i < s->npickups; i++) {
        pickup_t *p = &s->pickups[i]; if (p->taken || p->kind == 4) continue;
        float x = cellw(p->x), z = cellw(p->z), y = p->kind == 3 ? 1.08f + sin_(p->phase) * .1f : .68f + sin_(p->phase) * .06f;
        r->model = m4_mul(m4_translate(x, y, z), m4_rotate_y(p->phase));
        if (p->kind == 0) {
            box(r, 0, 0, 0, .20f, .17f, .15f, 0xFFE4E7DA, NULL, 0);
            box(r, 0, 0, .155f, .035f, .12f, .014f, 0xFFE85C45, NULL, 1);
            box(r, 0, 0, .155f, .12f, .035f, .014f, 0xFFE85C45, NULL, 1);
        } else if (p->kind == 1) {
            box(r, 0, 0, 0, .18f, .2f, .16f, 0xFF35576B, NULL, 0);
            box(r, 0, 0, .165f, .105f, .11f, .02f, CY, NULL, 1);
            box(r, 0, 0, .165f, .045f, .065f, .025f, 0xFFECFFFF, NULL, 1);
        } else if (p->kind == 2) {
            box(r, 0, 0, 0, .25f, .16f, .18f, 0xFFB77B45, material(s, 1), 0);
            box(r, 0, .17f, 0, .255f, .025f, .185f, 0xFF2A353B, NULL, 0);
            box(r, 0, 0, .19f, .12f, .035f, .02f, 0xFF2C373D, NULL, 0);
        } else {
            r->model = m4_mul(r->model, m4_rotate_z(p->phase * .7f));
            box(r, 0, 0, 0, .22f, .30f, .22f, GD, NULL, 0);
            box(r, 0, 0, 0, .14f, .37f, .14f, 0xFFFFF0AE, NULL, 1);
            box(r, 0, 0, 0, .31f, .13f, .31f, 0xFFF0A840, NULL, 0);
        }
    }
}
static void draw_drone(sen_t *s, r3d_t *r, enemy_t *e) {
    if (e->dead) return;
    float cx = cellw(e->x), cz = cellw(e->z);
    float vx = cx - cellw(s->px), vz = cz - cellw(s->pz);
    float dist2 = vx * vx + vz * vz;
    if (dist2 > 36.0f * 36.0f) return;
    if (dist2 > 2.0f && vx * sin_(s->yaw) + vz * cos_(s->yaw) < -0.8f) return;
    const se_mesh_t *m = mesh_find(s, e->type ? "drone_warden" : "drone_scout");
    if (!m) { draw_drone_box(s, r, e); return; }
    float cy = 1.78f + e->type * .20f;
    float bob = sin_(e->phase) * .075f;
    float sc = e->type ? 1.34f : 1.0f;
    mat4 base = m4_translate(cx, cy + bob, cz);
    base = m4_mul(base, m4_rotate_y(e->angle));
    base = m4_mul(base, m4_rotate_z(sin_(e->phase * 1.4f) * .07f));
    base = m4_mul(base, m4_scale(sc, sc, sc));
    scene_light(r, -.34f, .62f, -.70f, .26f, .72f);
    uint32_t emit = e->flash > 0 ? 0xFFFFF2DC : e->charge > 0 ? 0xFFFFDA92 : 0xFFFF5A30;
    mesh_draw(s, r, m, base, emit, 0xFFFFFFFFu, true);
    const se_mesh_t *rotor = mesh_find(s, "drone_rotor");
    if (rotor) {
        float rp = (float)(timer_ticks() & 0xFFFF) * .024f + e->phase * 7.0f;
        for (int side = -1; side <= 1; side += 2) {
            mat4 rm = m4_mul(base, m4_mul(m4_translate(side * .635f, .292f, .02f),
                                          m4_rotate_y(rp * (side > 0 ? 1.0f : -1.0f))));
            scene_light(r, -.34f, .62f, -.70f, .26f, .72f);
            mesh_draw(s, r, rotor, rm, 0, 0xFFFFFFFFu, true);
        }
    }
}
static void draw_pickups_3d(sen_t *s, r3d_t *r) {
    static const char *names[4] = { "pick_medkit", "pick_shield", "pick_ammo", "pick_core" };
    static const uint32_t emitc[4] = { 0xFFFF6150, 0xFF66F0FF, 0xFFFFB45C, 0xFFFFD062 };
    if (!mesh_find(s, names[3])) { draw_pickups_box(s, r); return; }
    for (int i = 0; i < s->npickups; i++) {
        pickup_t *p = &s->pickups[i]; if (p->taken || p->kind == 4) continue;
        const se_mesh_t *m = mesh_find(s, names[p->kind]); if (!m) continue;
        float x = cellw(p->x), z = cellw(p->z);
        float y = p->kind == 3 ? 1.08f + sin_(p->phase) * .1f : .68f + sin_(p->phase) * .06f;
        mat4 model = m4_translate(x, y, z);
        model = m4_mul(model, m4_rotate_y(p->phase));
        if (p->kind == 3) model = m4_mul(model, m4_rotate_z(p->phase * .7f));
        scene_light(r, -.32f, .64f, -.68f, .28f, .70f);
        mesh_draw(s, r, m, model, emitc[p->kind], 0xFFFFFFFFu, true);
    }
}
static void draw_world(sen_t *s, r3d_t *r) {
    scene_light(r, -.34f, .60f, -.72f, .22f, .64f);
    r->lighting = true;
    draw_floor(s, r); draw_walls(s, r);
    draw_pickups_3d(s, r);
    scene_light(r, -.34f, .62f, -.70f, .26f, .72f);
    r->lighting = true;
    for (int i = 0; i < s->nenemies; i++) if (!s->enemies[i].dead) draw_drone(s, r, &s->enemies[i]);
    r->model = m4_identity(); r->lighting = false;
}
static void draw_viewmodel_boxes(sen_t *s, canvas_t *view, r3d_t *world, float *muzzle_x, float *muzzle_y) {
    r3d_t g;
    if (!r3d_begin_with(&g, view, R(0, 0, VW, VH), world->depth, true)) return;
    g.cull_back = false; g.lighting = false; g.blend = false; g.bilinear = true; g.alpha = 255;
    g.proj = m4_perspective(s->ads ? .86f : .90f, (float)VW / VH, .025f, 4.0f);
    g.view_m = m4_identity();
    int wi = s->weapon;
    float bobx = sin_(s->bob_phase) * .009f, boby = fabsf_(sin_(s->bob_phase)) * .008f;
    float relT = s->reload_ms > 0 ? 1.0f - (float)s->reload_ms / s->reload_total : 0.0f;
    float dip = s->reload_ms > 0 ? sin_(relT * 3.14159265f) : 0.0f;
    float rec = s->fire_anim > 0 ? (float)s->fire_anim / 180.0f : 0.0f;
    float sw = s->switch_ms > 0 ? sin_((1.0f - s->switch_ms / 210.0f) * 3.14159265f) : 0.0f;
    float ads = s->ads ? 1.0f : 0.0f, gs = .72f;
    float gx = .30f + bobx - ads * .155f, gy = -.255f - boby + ads * .035f - dip * .20f - sw * .28f, gz = -.80f + rec * .040f;
    mat4 gm = m4_translate(gx, gy, gz);
    gm = m4_mul(gm, m4_rotate_x(-dip * .72f + s->kick * .16f + sw * .2f));
    gm = m4_mul(gm, m4_rotate_z(ads * .0f + dip * .24f));
    gm = m4_mul(gm, m4_scale(gs, gs, gs));
    g.model = gm;
    uint32_t steel = 0xFF536570, light = 0xFF8B9DA4, charcoal = 0xFF202D34, orange = 0xFFE19854, pale = 0xFFEADFCB, cyan = 0xFF66EDF6;
    float mx = 0, my = .03f, mz = -.95f;
    if (wi == 0) { /* VK-9 sidearm */
        box(&g, 0, .03f, -.12f, .052f, .072f, .19f, steel, material(s, 2), 0);
        box(&g, 0, .088f, -.13f, .043f, .022f, .18f, light, NULL, 0);
        box(&g, 0, .105f, .02f, .022f, .022f, .035f, cyan, NULL, 1);
        box(&g, 0, -.09f, .045f, .048f, .115f, .055f, charcoal, NULL, 0);
        box(&g, 0, -.13f, .085f, .052f, .04f, .075f, orange, NULL, 0);
        cylinder_z(&g, 0, .03f, -.38f, .032f, .032f, .095f, charcoal, NULL, 0);
        cylinder_z(&g, 0, .03f, -.468f, .042f, .042f, .018f, light, NULL, 0);
        box(&g, 0, -.03f, -.23f, .018f, .035f, .03f, pale, NULL, 0);
        mx = 0; my = .03f; mz = -.48f;
    } else if (wi == 1) { /* M7 pulse carbine */
        box(&g, 0, 0, -.09f, .065f, .082f, .31f, steel, material(s, 2), 0);
        box(&g, 0, .055f, -.20f, .072f, .04f, .18f, orange, material(s, 1), 0);
        box(&g, 0, .035f, -.46f, .042f, .045f, .24f, charcoal, NULL, 0);
        cylinder_z(&g, 0, .035f, -.70f, .035f, .035f, .12f, light, NULL, 0);
        box(&g, 0, .11f, -.13f, .07f, .025f, .045f, charcoal, NULL, 0);
        box(&g, 0, .13f, -.13f, .03f, .014f, .012f, cyan, NULL, 1);
        box(&g, 0, -.13f, -.14f, .045f, .105f, .075f, charcoal, NULL, 0);
        box(&g, 0, -.19f, -.17f, .04f, .06f, .04f, orange, NULL, 0);
        box(&g, 0, -.02f, .23f, .05f, .07f, .14f, charcoal, NULL, 0);
        box(&g, 0, .015f, .35f, .06f, .08f, .035f, steel, NULL, 0);
        box(&g, .075f, 0, -.17f, .015f, .035f, .085f, light, NULL, 0);
        mx = 0; my = .035f; mz = -.80f;
    } else if (wi == 2) { /* Breacher 12, twin barrels and pump */
        box(&g, 0, .02f, -.07f, .100f, .078f, .20f, orange, material(s, 1), 0);
        box(&g, 0, .0f, .19f, .065f, .075f, .16f, charcoal, NULL, 0);
        box(&g, 0, .04f, .36f, .07f, .085f, .045f, steel, NULL, 0);
        for (int sd = -1; sd <= 1; sd += 2) {
            cylinder_z(&g, sd * .043f, .06f, -.40f, .040f, .043f, .28f, charcoal, NULL, 0);
            cylinder_z(&g, sd * .043f, .06f, -.665f, .045f, .045f, .018f, light, NULL, 0);
        }
        box(&g, 0, -.02f, -.32f, .088f, .058f, .105f, 0xFF8A6847, NULL, 0);
        box(&g, 0, .10f, -.25f, .105f, .026f, .035f, charcoal, NULL, 0);
        box(&g, 0, -.105f, .02f, .048f, .10f, .058f, charcoal, NULL, 0);
        box(&g, 0, .002f, -.08f, .015f, .07f, .11f, orange, NULL, 0);
        mx = 0; my = .06f; mz = -.70f;
    } else if (wi == 3) { /* Arc Lance with twin rails and coils */
        box(&g, 0, .015f, -.06f, .078f, .072f, .28f, charcoal, material(s, 2), 0);
        box(&g, 0, .02f, -.33f, .072f, .055f, .20f, orange, NULL, 0);
        for (int sd = -1; sd <= 1; sd += 2) {
            box(&g, sd * .055f, .04f, -.62f, .022f, .022f, .25f, cyan, NULL, 1);
            cylinder_z(&g, sd * .055f, .04f, -.83f, .022f, .022f, .04f, light, NULL, 0);
        }
        for (int j = 0; j < 4; j++) box(&g, 0, .04f, -.42f - j * .115f, .095f, .075f, .024f, j & 1 ? charcoal : light, NULL, 0);
        box(&g, 0, .135f, -.20f, .045f, .05f, .14f, steel, NULL, 0);
        cylinder_z(&g, 0, .135f, -.34f, .045f, .045f, .016f, cyan, NULL, 1);
        box(&g, 0, -.10f, -.04f, .048f, .09f, .06f, charcoal, NULL, 0);
        box(&g, 0, -.015f, .25f, .062f, .077f, .035f, orange, NULL, 0);
        mx = 0; my = .04f; mz = -.89f;
    } else { /* Hailstorm launcher */
        cylinder_z(&g, 0, .015f, -.21f, .105f, .105f, .30f, charcoal, material(s, 2), 0);
        cylinder_z(&g, 0, .015f, -.53f, .132f, .132f, .048f, orange, NULL, 0);
        cylinder_z(&g, 0, .015f, -.578f, .087f, .087f, .012f, 0xFF0D171C, NULL, 0);
        cylinder_z(&g, 0, .015f, .10f, .088f, .088f, .028f, light, NULL, 0);
        box(&g, 0, .14f, -.05f, .045f, .045f, .17f, steel, NULL, 0);
        box(&g, 0, .19f, -.16f, .037f, .025f, .04f, cyan, NULL, 1);
        box(&g, 0, -.115f, -.00f, .048f, .105f, .064f, charcoal, NULL, 0);
        box(&g, -.125f, .005f, -.04f, .035f, .09f, .09f, 0xFFCC8A47, NULL, 0);
        box(&g, .11f, .10f, -.21f, .022f, .045f, .12f, light, NULL, 0);
        mx = 0; my = .015f; mz = -.595f;
    }
    mat4 mvp = m4_mul(g.proj, g.model);
    if (muzzle_x) project_local(mvp, mx, my, mz, muzzle_x, muzzle_y);
    if (s->reload_ms > 0) {
        /* magazine drop shadow shape during the central reload dip */
        float pr = sin_(relT * 3.14159265f);
        r3d_t mr = g; mr.model = m4_mul(g.model, m4_translate(0, -pr * .30f, .02f));
        box(&mr, 0, 0, 0, .036f, .075f, .045f, orange, NULL, 0);
    }
    /* weapon light accents: always-on diode pulse while ready, white when firing. */
    uint32_t gl = s->flash_ms > 0 ? 0xFFFFFAE5 : cyan;
    r3d_t m = g; m.model = m4_mul(g.model, m4_translate(-.04f, .095f, .10f));
    box(&m, 0, 0, 0, .012f, .012f, .016f, gl, NULL, 1);
}
static void draw_viewmodel(sen_t *s, canvas_t *view, r3d_t *world, float *muzzle_x, float *muzzle_y) {
    static const char *names[NW] = { "wpn_sidearm", "wpn_carbine", "wpn_breacher", "wpn_arc", "wpn_launcher" };
    static const float mus[NW][3] = { {0, .03f, -.48f}, {0, .035f, -.80f}, {0, .06f, -.70f}, {0, .04f, -.89f}, {0, .015f, -.595f} };
    const se_mesh_t *mesh = mesh_find(s, names[s->weapon]);
    if (!mesh) { draw_viewmodel_boxes(s, view, world, muzzle_x, muzzle_y); return; }
    r3d_t g;
    if (!r3d_begin_with(&g, view, R(0, 0, VW, VH), world->depth, true)) return;
    g.cull_back = false; g.lighting = false; g.blend = false; g.bilinear = true; g.alpha = 255;
    g.proj = m4_perspective(s->ads ? .86f : .90f, (float)VW / VH, .025f, 4.0f);
    g.view_m = m4_identity();
    float bobx = sin_(s->bob_phase) * .009f, boby = fabsf_(sin_(s->bob_phase)) * .008f;
    float relT = s->reload_ms > 0 ? 1.0f - (float)s->reload_ms / s->reload_total : 0.0f;
    float dip = s->reload_ms > 0 ? sin_(relT * 3.14159265f) : 0.0f;
    float rec = s->fire_anim > 0 ? (float)s->fire_anim / 180.0f : 0.0f;
    float sw = s->switch_ms > 0 ? sin_((1.0f - s->switch_ms / 210.0f) * 3.14159265f) : 0.0f;
    float ads = s->ads ? 1.0f : 0.0f, gs = .72f;
    float gx = .30f + bobx - ads * .155f, gy = -.255f - boby + ads * .035f - dip * .20f - sw * .28f, gz = -.80f + rec * .040f;
    mat4 gm = m4_translate(gx, gy, gz);
    gm = m4_mul(gm, m4_rotate_x(-dip * .72f + s->kick * .16f + sw * .2f));
    gm = m4_mul(gm, m4_rotate_z(ads * .0f + dip * .24f));
    gm = m4_mul(gm, m4_scale(gs, gs, gs));
    scene_light(&g, -.35f, .72f, .55f, .26f, .82f);
    uint32_t emit = s->flash_ms > 0 ? 0xFFFFF2D8 : s->weapon == 3 ? 0xFF7CF5FF : 0xFF66EEFA;
    mesh_draw(s, &g, mesh, gm, emit, 0xFFFFFFFFu, true);
    mat4 mvp = m4_mul(g.proj, gm);
    if (muzzle_x) project_local(mvp, mus[s->weapon][0], mus[s->weapon][1], mus[s->weapon][2], muzzle_x, muzzle_y);
    /* small ready lamp on the weapon body */
    g.lighting = false; g.texture = NULL;
    uint32_t gl = s->flash_ms > 0 ? 0xFFFFFAE5 : 0xFF66EDF6;
    r3d_t acc = g; acc.model = m4_mul(gm, m4_translate(-.04f, .095f, .10f));
    box(&acc, 0, 0, 0, .012f, .012f, .016f, gl, NULL, 1);
}

/* ---------------- view effects and HUD ---------------- */
static void draw_scene_fx(sen_t *s, canvas_t *view) {
    /* tracer beams over the scene (they can cross the view model). */
    for (int i = 0; i < MAXTRACER; i++) {
        se_trace_t *t = &s->tracers[i]; if (t->life <= 0) continue;
        float ax,ay,ad,bx,by,bd; if (!project_point(s,t->x0,t->y0,t->z0,&ax,&ay,&ad) || !project_point(s,t->x1,t->y1,t->z1,&bx,&by,&bd)) continue;
        int alpha = CLAMP(t->life * 220 / MAX(1,t->total), 35, 255);
        (void)alpha;
        draw_thick_line(view, (int)(ax+1), (int)ay, (int)(bx+1), (int)by, 3, shade(t->col, 48));
        draw_thick_line(view, (int)ax, (int)ay, (int)bx, (int)by, 2, t->col);
        if (t->total > 130) draw_thick_line(view, (int)ax, (int)ay, (int)bx, (int)by, 1, 0xFFFFFFFF);
    }
    /* enemy plasma and player rockets */
    for (int i = 0; i < MAXBOLT; i++) if (s->bolts[i].life > 0) {
        bolt_t *q = &s->bolts[i]; float x,y,d; if (!project_point(s,q->x,q->y,q->z,&x,&y,&d)) continue;
        int r = MAX(2, MIN(10, (int)(.17f * focal_px(s) / d)));
        se_glow(view, (int)x, (int)y, r*2+1, q->col, 120);
        se_circle(view, (int)x, (int)y, r, q->col, 235);
        se_circle(view, (int)x, (int)y, MAX(1,r/2), 0xFFFFF3D2, 250);
    }
    for (int r = 0; r < 6; r++) if (s->rockets[r].life > 0) {
        rocket_t *q = &s->rockets[r]; float x,y,d; if (!project_point(s,q->x,q->y,q->z,&x,&y,&d)) continue;
        int rr = MAX(3, MIN(11, (int)(.24f * focal_px(s) / d)));
        se_glow(view,(int)x,(int)y,rr*2,0xFFFF9A46,140); se_circle(view,(int)x,(int)y,rr,0xFFD8D7CA,255);
        se_circle(view,(int)x,(int)y+1,rr/2,0xFFFFC262,255);
    }
    /* pickups and the extraction lift as projected glyphs */
    for (int i = 0; i < s->npickups; i++) {
        pickup_t *p = &s->pickups[i]; if (p->taken) continue;
        if (p->kind != 4 && !line_clear(s, s->px, s->pz, p->x, p->z)) continue;
        if (p->kind == 4 && !line_clear(s, s->px, s->pz, p->x, p->z)) continue;
        float wx = cellw(p->x), wz = cellw(p->z), x,y,d;
        if (p->kind == 4) {
            float basey = 1.42f;
            if (!project_point(s, wx, basey, wz, &x, &y, &d)) continue;
            float rx = 150.0f / d, ry = 215.0f / d; if (rx < 4) rx = 4; if (ry < 6) ry = 6; if (rx > 170) rx = 170;
            uint32_t c1 = s->portal_active ? 0xFF72F8E0 : 0xFFE88A51;
            uint32_t c2 = s->portal_active ? 0xFFB9FFF1 : 0xFFC3573C;
            se_glow(view,(int)x,(int)y, (int)rx, c1, 36);
            se_ellipse(view,(int)x,(int)y,(int)rx,(int)ry,c2,3);
            se_ellipse(view,(int)x,(int)y,(int)(rx*.69f),(int)(ry*.69f),c1,2);
            se_ellipse(view,(int)x,(int)y,(int)(rx*.38f),(int)(ry*.38f),0xFFFFFFFF,1);
            /* rising portal motes */
            for (int k = 0; k < 5; k++) {
                float ay = sin_((timer_ticks() % 1800) / 400.0f + k * 1.3f);
                se_circle(view,(int)(x + (k-2)*rx*.27f), (int)(y + ay*ry*.58f), 2, c1, 220);
            }
        } else {
            float py = p->kind == 3 ? 1.1f : .69f;
            if (!project_point(s, wx, py, wz, &x, &y, &d)) continue;
            if (d > 24) continue;
            uint32_t c = p->kind == 0 ? 0xFFFF775B : p->kind == 1 ? CY : p->kind == 2 ? 0xFFFFB463 : GD;
            int r = MAX(2, MIN(15, (int)(.34f * focal_px(s) / d)));
            se_glow(view,(int)x,(int)y,r, c, 70);
            se_ellipse(view,(int)x,(int)y,r,r*.30f, c, 1);
        }
    }
    /* Charging optics glow shortly before a drone fires: a readable tell. */
    for (int i = 0; i < s->nenemies; i++) {
        enemy_t *e = &s->enemies[i]; if (e->dead || e->charge <= 0) continue;
        float wx = cellw(e->x) + sin_(e->angle) * .46f, wz = cellw(e->z) + cos_(e->angle) * .46f;
        float ey = 1.78f + e->type * .20f + sin_(e->phase) * .075f;
        float pxs, pys, pd;
        if (!project_point(s, wx, ey, wz, &pxs, &pys, &pd)) continue;
        int rad = MAX(3, MIN(22, (int)(.12f * focal_px(s) / pd)));
        se_glow(view, (int)pxs, (int)pys, rad, 0xFFFF7A45, 150);
        se_circle(view, (int)pxs, (int)pys, MAX(1, rad / 2), 0xFFFFE3AC, 230);
    }
    /* atmospheric particles, with a soft full-sprite halo for embers. */
    for (int i = 0; i < MAXPART; i++) {
        se_part_t *p = &s->parts[i]; if (p->life <= 0) continue;
        float x,y,d; if (!project_point(s,p->x,p->y,p->z,&x,&y,&d)) continue;
        if (x < -12 || x > VW+12 || y < -12 || y > VH+12) continue;
        int r = (int)(p->size * focal_px(s) / d); if (r < 1) r = 1; if (r > 9) r = 9;
        int al = CLAMP((int)(p->life * 255 / p->max), 0, 255);
        if (p->gravity >= 0) se_glow(view,(int)x,(int)y,r+1,p->col,al*75/255);
        se_circle(view,(int)x,(int)y,r,p->col,al);
    }
}
static void world_to_screen_pickup(sen_t *s, canvas_t *c, float wx, float wy, float wz, int *ox, int *oy, int *vis) {
    float x,y,d; *vis = project_point(s,wx,wy,wz,&x,&y,&d);
    if (*vis) { *ox = (int)(x * SVW / VW); *oy = (int)(y * SVH / VH); }
}
static void hud_panel(canvas_t *c, int x, int y, int w, int h, int cut) {
    /* Custom chamfered translucent plate. */
    int corner = cut;
    for (int j = 0; j < h; j++) {
        int inset = 0;
        if (j < corner) inset = corner - j;
        else if (j >= h - corner) inset = j - (h - corner - 1);
        blend_rect(c, x + inset, y + j, w - inset, 1, HEX(0x07151d), 184);
    }
    draw_thick_line(c, x + corner, y, x + w - 1, y, 1, HEX(0x71848a));
    draw_thick_line(c, x + w - 1, y + corner, x + w - 1, y + h - 1, 1, HEX(0x40565e));
    draw_thick_line(c, x, y + corner, x + corner, y, 2, OR);
}
static void draw_minimap(sen_t *s, canvas_t *c, int x, int y, int size) {
    hud_panel(c, x, y, size, size, 14);
    int cell = (size - 24) / MW, ox = x + (size - cell * MW) / 2, oy = y + (size - cell * MH) / 2;
    for (int z = 0; z < MH; z++) for (int mx = 0; mx < MW; mx++) {
        if (s->map[z][mx]) blend_rect(c, ox + mx*cell, oy + z*cell, cell-1, cell-1, HEX(0x60787d), 130);
        else if ((mx + z) & 1) blend_rect(c, ox + mx*cell, oy + z*cell, cell-1, cell-1, HEX(0x18363d), 170);
    }
    for (int i = 0; i < s->npickups; i++) {
        pickup_t *p = &s->pickups[i]; if (p->taken) continue;
        uint32_t col = p->kind == 4 ? (s->portal_active ? 0xFF6FF3D9 : HEX(0xD67954)) : p->kind == 3 ? GD : p->kind == 2 ? 0xFFFFAE5A : p->kind == 1 ? CY : 0xFF9CF08E;
        fill_circle(c, ox + (int)(p->x * cell), oy + (int)(p->z * cell), p->kind == 4 ? 4 : 2, col);
    }
    for (int i = 0; i < s->nenemies; i++) if (!s->enemies[i].dead) fill_circle(c, ox + (int)(s->enemies[i].x * cell), oy + (int)(s->enemies[i].z * cell), 2, HEX(0xff745d));
    int ppx = ox + (int)(s->px * cell), ppy = oy + (int)(s->pz * cell);
    draw_line(c, ppx, ppy, ppx + (int)(sin_(s->yaw) * 8), ppy + (int)(cos_(s->yaw) * 8), WHITE);
    fill_circle(c, ppx, ppy, 2, CY);
}
static void draw_radar(sen_t *s, canvas_t *c, int cx, int cy) {
    int r = 55;
    for (int y = -r; y <= r; y++) for (int x = -r; x <= r; x++) if (x*x + y*y <= r*r) blend_pixel(c, cx+x, cy+y, HEX(0x061b24), 184);
    draw_circle(c, cx, cy, r, HEX(0x6f8d95)); draw_circle(c, cx, cy, r*2/3, HEX(0x273e45)); draw_circle(c, cx, cy, r/3, HEX(0x273e45));
    draw_line(c, cx-r, cy, cx+r, cy, HEX(0x243f47)); draw_line(c, cx, cy-r, cx, cy+r, HEX(0x243f47));
    int sw = (int)((timer_ticks() / 24) % 360);
    for (int k = 0; k < 14; k++) { float a = (sw + k*2) * 1.745329e-2f; draw_line(c, cx, cy, cx + (int)(cos_(a)*r), cy + (int)(sin_(a)*r), mix(HEX(0x0e2a32), HEX(0x68edf3), k*18)); }
    float range = 11.0f;
    for (int i = 0; i < s->nenemies; i++) if (!s->enemies[i].dead) {
        float dx = s->enemies[i].x - s->px, dz = s->enemies[i].z - s->pz;
        float rx = dx*cos_(s->yaw) - dz*sin_(s->yaw), rz = dz*cos_(s->yaw) + dx*sin_(s->yaw);
        int px = cx + (int)(rx/range*r), py = cy + (int)(rz/range*r);
        if (px*px + py*py <= (r-2)*(r-2)) fill_circle(c, px, py, s->enemies[i].type ? 4 : 3, 0xFFFF745A);
    }
    pickup_t *lift = NULL; for (int i = 0; i < s->npickups; i++) if (s->pickups[i].kind == 4) lift = &s->pickups[i];
    if (lift) {
        float dx = lift->x - s->px, dz = lift->z - s->pz, rx = dx*cos_(s->yaw) - dz*sin_(s->yaw), rz = dz*cos_(s->yaw) + dx*sin_(s->yaw);
        int px = cx + (int)(rx/range*r), py = cy + (int)(rz/range*r);
        if (r*r - 100 > px*px + py*py) { draw_circle(c, px, py, 5, s->portal_active ? HEX(0x72f5de) : HEX(0xd77756)); fill_circle(c, px, py, 2, WHITE); }
    }
    fill_circle(c, cx, cy, 3, CY);
    draw_text(c, FONT_SMALL, cx - r + 3, cy + r - 14, "TAC", HEX(0x759b9d));
}
static void draw_weapon_panel(sen_t *s, canvas_t *c) {
    int x = SVW - 306, y = SVH - 112, w = 282, h = 88;
    hud_panel(c, x, y, w, h, 16);
    int wi = s->weapon, nw = s->next_weapon;
    char ammo[28]; snprintf(ammo, sizeof ammo, "%02d", s->mags[nw]);
    draw_text(c, FONT_UI_BOLD, x + 18, y + 13, wdef[nw].name, OR);
    const char *wstate = nw != wi ? "CHANGING" : s->reload_ms > 0 ? "RELOADING" : "READY";
    draw_text(c, arc_mono(11), x + w - 99, y + 16, wstate, (nw != wi || s->reload_ms > 0) ? OR : HEX(0x86b4b8));
    draw_text(c, font_sized(FAM_SANS, 37, true, false), x + 18, y + 30, ammo, s->mags[nw] ? WHITE : 0xFFFF6D52);
    int aw = text_width(font_sized(FAM_SANS, 37, true, false), ammo);
    snprintf(ammo, sizeof ammo, "/ %03d", s->reserves[nw]);
    draw_text(c, arc_mono(16), x + 26 + aw, y + 49, ammo, HEX(0xb8c8c9));
    /* weapon selector strip */
    for (int i = 0; i < NW; i++) {
        int bx = x + 146 + i * 25, by = y + 37;
        bool on = i == nw;
        fill_rect(c, bx, by, 19, 22, on ? OR : HEX(0x23353c));
        draw_text(c, arc_mono(12), bx + 5, by + 4, i == 0 ? "1" : i == 1 ? "2" : i == 2 ? "3" : i == 3 ? "4" : "5", on ? DK : HEX(0x92a9ac));
        if (s->mags[i] + s->reserves[i] == 0) blend_rect(c, bx, by, 19, 22, DK, 150);
    }
    if (s->reload_ms > 0) {
        int rw = (w - 34) * (s->reload_total - s->reload_ms) / MAX(1, s->reload_total);
        fill_rect(c, x + 18, y + h - 16, w - 36, 3, HEX(0x263c42)); fill_rect(c, x + 18, y + h - 16, rw, 3, OR);
    } else {
        int reserve = s->reserves[nw] + s->mags[nw]; const char *status = s->mags[nw] == 0 ? "EMPTY - R TO RELOAD" : s->mags[nw] <= wdef[nw].mag / 4 ? "LOW AMMUNITION" : "INVENTORY 1-5  /  Q E  /  WHEEL";
        draw_text(c, arc_mono(9), x + 18, y + h - 17, status, s->mags[nw] == 0 ? 0xFFFF8064 : HEX(0x7b989c));
        (void)reserve;
    }
}
static void draw_hud(sen_t *s, canvas_t *c) {
    /* low health and hit vignettes */
    if (s->hurt_ms > 0) {
        int a = s->hurt_ms * 110 / 280;
        blend_rect(c, 0, 0, SVW, 22, 0xFF8D241C, a); blend_rect(c, 0, SVH-22, SVW, 22, 0xFF8D241C, a);
        blend_rect(c, 0, 0, 20, SVH, 0xFF8D241C, a); blend_rect(c, SVW-20, 0, 20, SVH, 0xFF8D241C, a);
    }
    if (s->hp < 32 && s->a.mode == ARC_PLAY) {
        int a = 35 + (int)(sin_(timer_ticks() * .006f) * 24);
        blend_rect(c, 0, 0, SVW, 13, 0xFF741F1C, a); blend_rect(c, 0, SVH-13, SVW, 13, 0xFF741F1C, a);
        blend_rect(c, 0, 0, 13, SVH, 0xFF741F1C, a); blend_rect(c, SVW-13, 0, 13, SVH, 0xFF741F1C, a);
    }
    /* top-left operation plate */
    hud_panel(c, 24, 23, 290, 58, 16);
    fill_rect(c, 25, 25, 3, 41, OR);
    draw_text(c, arc_mono(10), 42, 31, "WRLD SENTINEL  //  AEGIS RIDGE", OR);
    char line[90]; snprintf(line, sizeof line, "SECTOR %02d  %s", s->level, sector_names[(s->level-1)%SE_LEVELS]);
    draw_text(c, arc_font(16), 42, 45, line, WHITE);
    int alive = 0; for (int i = 0; i < s->nenemies; i++) if (!s->enemies[i].dead) alive++;
    snprintf(line, sizeof line, "CORES %d/3   HOSTILES %02d", s->cores, alive);
    draw_text(c, arc_mono(10), 42, 68, line, s->cores >= 3 ? HEX(0xffdc73) : HEX(0xa5c1c4));
    /* radar */
    draw_radar(s, c, SVW - 94, 89);
    /* score right of op plate */
    snprintf(line, sizeof line, "%06d", s->score);
    draw_text(c, arc_mono(12), 335, 31, "SCORE", HEX(0x8ca8ab)); draw_text(c, arc_font(19), 335, 45, line, WHITE);
    /* lower-left vitals: layered hull + shield bars */
    int x = 24, y = SVH - 112;
    hud_panel(c, x, y, 280, 88, 16);
    fill_rect(c, x + 18, y + 16, 3, 19, 0xFFE76A55);
    draw_text(c, arc_mono(11), x + 29, y + 15, "BIOMETRIC", HEX(0x9dafb1));
    snprintf(line, sizeof line, "%03d", s->hp);
    draw_text(c, arc_font(27), x + 18, y + 27, line, s->hp < 32 ? 0xFFFF6F58 : WHITE);
    int bw = 180, by = y + 57;
    fill_rect(c, x + 18, by, bw, 6, HEX(0x223940));
    for (int k = 0; k < 10; k++) if (s->hp > k * 10) fill_rect(c, x + 18 + k * bw / 10, by, bw / 10 - 2, 6, k < 3 ? 0xFFD45647 : 0xFFCFE1D9);
    draw_text(c, arc_mono(10), x + 18, y + 68, "VITAL", HEX(0xa1b4b7));
    draw_text(c, arc_font(15), x + 110, y + 14, "SHIELD", HEX(0x8adbe5));
    snprintf(line, sizeof line, "%03d", s->shield);
    draw_text(c, arc_font(27), x + 128, y + 27, line, s->shield ? CY : HEX(0x637c82));
    fill_rect(c, x + 110, by, 153, 6, HEX(0x1a3139));
    fill_rect(c, x + 110, by, 153 * s->shield / s->maxshield, 6, CY);
    draw_text(c, arc_mono(10), x + 110, y + 68, "AEGIS", HEX(0x8ab4bc));
    /* weapon plate lower-right */
    draw_weapon_panel(s, c);
    /* crosshair and hit confirmation */
    int cx = SVW / 2, cy = SVH / 2;
    int gap = 6 + (int)(s->kick * 38) + (s->ads ? -2 : 0);
    uint32_t cc = s->hitmarker_ms > 0 ? 0xFFFFF0CF : s->ads ? 0xFFFFC784 : HEX(0xD1E9E5);
    int th = s->ads ? 1 : 2;
    draw_thick_line(c, cx-gap-5, cy, cx-gap+1, cy, th, cc); draw_thick_line(c, cx+gap, cy, cx+gap+6, cy, th, cc);
    draw_thick_line(c, cx, cy-gap-5, cx, cy-gap+1, th, cc); draw_thick_line(c, cx, cy+gap, cx, cy+gap+6, th, cc);
    fill_circle(c, cx, cy, 2, cc);
    if (s->hitmarker_ms > 0) {
        draw_thick_line(c, cx-9, cy-9, cx-4, cy-4, 2, 0xFFFFDCB1); draw_thick_line(c, cx+4, cy-4, cx+9, cy-9, 2, 0xFFFFDCB1);
        draw_thick_line(c, cx-9, cy+9, cx-4, cy+4, 2, 0xFFFFDCB1); draw_thick_line(c, cx+4, cy+4, cx+9, cy+9, 2, 0xFFFFDCB1);
    }
    if (s->killmarker_ms > 0) {
        draw_text(c, arc_mono(11), cx - 25, cy - 49, "NEUTRALIZED", 0xFFFF8A69);
    }
    /* contextual interaction prompt near extraction lift */
    for (int i = 0; i < s->npickups; i++) if (s->pickups[i].kind == 4) {
        float wx = cellw(s->pickups[i].x), wz = cellw(s->pickups[i].z), sx, sy, d;
        if (project_point(s, wx, 1.5f, wz, &sx, &sy, &d) && d < 21 && line_clear(s, s->px, s->pz, s->pickups[i].x, s->pickups[i].z)) {
            int fx = (int)(sx * SVW / VW), fy = (int)(sy * SVH / VH);
            if (fx > 25 && fx < SVW-25 && fy > 25 && fy < SVH-25) {
                const char *lab = s->portal_active ? "EXTRACTION LIFT" : "LIFT LOCKED";
                int tw = text_width(arc_mono(10), lab);
                blend_rect(c, fx - tw/2 - 6, fy - 127, tw + 12, 17, HEX(0x07151d), 200);
                draw_text(c, arc_mono(10), fx - tw/2, fy - 123, lab, s->portal_active ? 0xFF9AFFEA : OR);
            }
        }
    }
    /* mission banner */
    if (s->intro_ms > 0 && s->msg_ms > 0) {
        int tw = text_width(arc_font(23), s->message);
        int bx = (SVW - tw) / 2;
        blend_rect(c, 0, 110, SVW, 56, HEX(0x05131a), 130);
        hline(c, bx - 28, 124, tw + 56, OR); hline(c, bx - 28, 153, tw + 56, HEX(0x40565e));
        draw_text(c, arc_font(23), bx, 128, s->message, WHITE);
    } else if (s->msg_ms > 0) {
        int tw = text_width(arc_font(15), s->message);
        blend_rect(c, (SVW - tw)/2 - 14, 110, tw + 28, 27, HEX(0x05131a), 194);
        draw_text(c, arc_font(15), (SVW - tw)/2, 115, s->message, s->msg_col);
    }
    /* subtle film grain/frame corners */
    for (int i = 0; i < 5; i++) {
        int len = 25 - i*4;
        draw_line(c, 16+i, 16+i, 16+i+len, 16+i, HEX(0x81a4aa)); draw_line(c, 16+i, 16+i, 16+i, 16+i+len, HEX(0x81a4aa));
        draw_line(c, SVW-17-i, 16+i, SVW-17-i-len, 16+i, HEX(0x81a4aa)); draw_line(c, SVW-17-i, 16+i, SVW-17-i, 16+i+len, HEX(0x81a4aa));
    }
    if (s->inv) {
        /* inventory / field manual overlay */
        blend_rect(c, 0, 0, SVW, SVH, HEX(0x041017), 242);
        hud_panel(c, 37, 35, SVW - 74, SVH - 70, 22);
        draw_text(c, arc_mono(12), 64, 57, "FIELD INVENTORY  //  WRLD SENTINEL", OR);
        draw_text(c, arc_font(29), 64, 77, "LOADOUT", WHITE);
        draw_text(c, arc_mono(10), SVW - 246, 58, "TAB TO CLOSE", HEX(0xb0c5c7));
        for (int i = 0; i < NW; i++) {
            int yy = 132 + i * 55; bool active = i == s->weapon;
            fill_rect(c, 64, yy, 442, 47, active ? HEX(0x27414a) : HEX(0x102a32));
            fill_rect(c, 64, yy, active ? 5 : 2, 47, active ? OR : HEX(0x4f6d74));
            char idx[8]; snprintf(idx, sizeof idx, "0%d", i + 1); draw_text(c, arc_mono(13), 80, yy + 13, idx, active ? OR : HEX(0x99b3b7));
            draw_text(c, arc_font(16), 118, yy + 6, wdef[i].name, WHITE);
            draw_text(c, arc_mono(10), 118, yy + 27, wdef[i].tag, HEX(0x98b0b6));
            char a[40]; snprintf(a, sizeof a, "%02d / %03d", s->mags[i], s->reserves[i]);
            draw_text(c, arc_mono(15), 411, yy + 14, a, s->mags[i] ? WHITE : 0xFFFF7D62);
        }
        draw_minimap(s, c, 518, 112, 292);
        float px = 64, py = 434;
        draw_text(c, arc_font(14), px, py, "SECTOR BRIEF", OR);
        char line[120];
        snprintf(line, sizeof line, "Lift %s. Recover the three data cores from the alpine relay.", s->portal_active ? "ready" : "locked");
        draw_text(c, font_sized(FAM_SANS, 12, false, false), px, py + 21, line, HEX(0xc7d5d5));
        draw_text(c, arc_mono(9), px, py + 42, "WASD move   MOUSE look   LMB fire   RMB aim   R reload   SPACE jump", HEX(0x8faeb2));
        draw_text(c, arc_mono(9), px, py + 56, "1-5 / Q E / wheel   select weapon      TAB close loadout      M tactical map", HEX(0x8faeb2));
    } else if (s->keys['m'] || s->map_ms > 0) {
        draw_minimap(s, c, SVW - 278, 174, 240);
        draw_text(c, arc_mono(9), SVW - 274, 419, "TACTICAL MAP  //  M TO CLOSE", HEX(0x8faeb2));
    }
    if (s->a.mode == ARC_PLAY && !s->inv && s->intro_ms <= 0 && s->msg_ms <= 0 && s->flash_ms <= 0) {
        draw_text(c, arc_mono(9), 327, SVH - 23, "TAB  LOADOUT", HEX(0x6d8b90));
    }
}
static uint8_t se_tonemap[512];
static uint8_t se_vignette[VW * VH];
static int se_bx0[VW], se_bx1[VW], se_by0[VH], se_by1[VH];
static float se_bfx[VW], se_bfy[VH];
static bool se_post_ready;
static void post_init(void) {
    if (se_post_ready) return;
    for (int i = 0; i < 512; i++) {
        float x = (float)i / 255.0f * 1.18f;
        float y = (x * (2.51f * x + .03f)) / (x * (2.43f * x + .59f) + .14f);
        if (y < 0) y = 0; if (y > 1) y = 1;
        se_tonemap[i] = (uint8_t)(y * 255.0f + .5f);
    }
    for (int y = 0; y < VH; y++) for (int x = 0; x < VW; x++) {
        float dx = (x + .5f - VW * .5f) / (VW * .5f), dy = (y + .5f - VH * .5f) / (VH * .5f);
        float r2 = dx * dx + dy * dy;
        if (r2 > 2.0f) r2 = 2.0f;
        float v = 1.0f - .25f * r2 * .5f;
        se_vignette[y * VW + x] = (uint8_t)(v * 255.0f + .5f);
    }
    int bw = VW / 4, bh = VH / 4;
    for (int x = 0; x < VW; x++) {
        float fx = (x + .5f) / 4.0f - .5f;
        if (fx < 0) fx = 0; if (fx > bw - 1) fx = bw - 1;
        int x0 = (int)fx, x1 = x0 + 1 < bw ? x0 + 1 : x0;
        se_bx0[x] = x0; se_bx1[x] = x1; se_bfx[x] = fx - x0;
    }
    for (int y = 0; y < VH; y++) {
        float fy = (y + .5f) / 4.0f - .5f;
        if (fy < 0) fy = 0; if (fy > bh - 1) fy = bh - 1;
        int y0 = (int)fy, y1 = y0 + 1 < bh ? y0 + 1 : y0;
        se_by0[y] = y0; se_by1[y] = y1; se_bfy[y] = fy - y0;
    }
    se_post_ready = true;
}
static void bloom_blur_h(const canvas_t *src, canvas_t *dst) {
    static const int wts[7] = { 1, 6, 15, 20, 15, 6, 1 };
    int w = src->w, h = src->h;
    for (int y = 0; y < h; y++) {
        const uint32_t *srow = src->px + y * src->stride;
        uint32_t *drow = dst->px + y * dst->stride;
        for (int x = 0; x < w; x++) {
            int r = 0, g = 0, b = 0;
            for (int k = -3; k <= 3; k++) {
                int xx = x + k; if (xx < 0) xx = 0; if (xx >= w) xx = w - 1;
                uint32_t c = srow[xx];
                r += C_R(c) * wts[k + 3]; g += C_G(c) * wts[k + 3]; b += C_B(c) * wts[k + 3];
            }
            drow[x] = RGB(r >> 6, g >> 6, b >> 6);
        }
    }
}
static void bloom_blur_v(const canvas_t *src, canvas_t *dst) {
    static const int wts[7] = { 1, 6, 15, 20, 15, 6, 1 };
    int w = src->w, h = src->h;
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
        int r = 0, g = 0, b = 0;
        for (int k = -3; k <= 3; k++) {
            int yy = y + k; if (yy < 0) yy = 0; if (yy >= h) yy = h - 1;
            uint32_t c = src->px[yy * src->stride + x];
            r += C_R(c) * wts[k + 3]; g += C_G(c) * wts[k + 3]; b += C_B(c) * wts[k + 3];
        }
        dst->px[y * dst->stride + x] = RGB(r >> 6, g >> 6, b >> 6);
    }
}
static float fxaa_luma(uint32_t c) {
    return (C_R(c) * .299f + C_G(c) * .587f + C_B(c) * .114f) / 255.0f;
}
static uint32_t fxaa_sample(const canvas_t *v, float x, float y) {
    if (x < 0) x = 0; else if (x > VW - 1) x = VW - 1;
    if (y < 0) y = 0; else if (y > VH - 1) y = VH - 1;
    int x0 = (int)x, y0 = (int)y;
    float fx = x - x0, fy = y - y0;
    if (x0 >= VW - 1) { x0 = VW - 1; fx = 0; }
    if (y0 >= VH - 1) { y0 = VH - 1; fy = 0; }
    int x1 = x0 + 1, y1 = y0 + 1;
    if (x1 >= VW) x1 = VW - 1; if (y1 >= VH) y1 = VH - 1;
    uint32_t c00 = v->px[y0 * v->stride + x0], c10 = v->px[y0 * v->stride + x1];
    uint32_t c01 = v->px[y1 * v->stride + x0], c11 = v->px[y1 * v->stride + x1];
    float w00 = (1 - fx) * (1 - fy), w10 = fx * (1 - fy), w01 = (1 - fx) * fy, w11 = fx * fy;
    int r = (int)(C_R(c00) * w00 + C_R(c10) * w10 + C_R(c01) * w01 + C_R(c11) * w11 + .5f);
    int g = (int)(C_G(c00) * w00 + C_G(c10) * w10 + C_G(c01) * w01 + C_G(c11) * w11 + .5f);
    int b = (int)(C_B(c00) * w00 + C_B(c10) * w10 + C_B(c01) * w01 + C_B(c11) * w11 + .5f);
    return RGB(r, g, b);
}
static void post_fxaa(canvas_t *dst, canvas_t *srcbuf) {
    int stride = srcbuf->stride;
    memcpy(srcbuf->px, dst->px, (size_t)VW * VH * 4);
    for (int y = 0; y < VH; y++) for (int x = 0; x < VW; x++) {
        int idx = y * stride + x;
        uint32_t m = srcbuf->px[idx];
        float lm = fxaa_luma(m);
        float lnw = fxaa_luma(srcbuf->px[CLAMP(y - 1, 0, VH - 1) * stride + CLAMP(x - 1, 0, VW - 1)]);
        float lne = fxaa_luma(srcbuf->px[CLAMP(y - 1, 0, VH - 1) * stride + CLAMP(x + 1, 0, VW - 1)]);
        float lsw = fxaa_luma(srcbuf->px[CLAMP(y + 1, 0, VH - 1) * stride + CLAMP(x - 1, 0, VW - 1)]);
        float lse = fxaa_luma(srcbuf->px[CLAMP(y + 1, 0, VH - 1) * stride + CLAMP(x + 1, 0, VW - 1)]);
        float lmin = minf_(lm, minf_(minf_(lnw, lne), minf_(lsw, lse)));
        float lmax = maxf_(lm, maxf_(maxf_(lnw, lne), maxf_(lsw, lse)));
        if (lmax - lmin < .055f) { dst->px[y * dst->stride + x] = m; continue; }
        float dx = -((lnw + lne) - (lsw + lse));
        float dy = ((lnw + lsw) - (lne + lse));
        float dir_reduce = maxf_((lnw + lne + lsw + lse) * .03125f, .0078125f);
        float rcp = 1.0f / (minf_(fabsf_(dx), fabsf_(dy)) + dir_reduce);
        dx = CLAMP(dx * rcp, -8.0f, 8.0f); dy = CLAMP(dy * rcp, -8.0f, 8.0f);
        uint32_t a = fxaa_sample(srcbuf, x + dx * (1.0f / 3.0f - .5f), y + dy * (1.0f / 3.0f - .5f));
        uint32_t b = fxaa_sample(srcbuf, x + dx * (2.0f / 3.0f - .5f), y + dy * (2.0f / 3.0f - .5f));
        uint32_t rgbA = RGB((C_R(a) + C_R(b)) / 2, (C_G(a) + C_G(b)) / 2, (C_B(a) + C_B(b)) / 2);
        uint32_t c = fxaa_sample(srcbuf, x - dx * .25f, y - dy * .25f);
        uint32_t d = fxaa_sample(srcbuf, x + dx * .25f, y + dy * .25f);
        uint32_t rgbB = RGB(C_R(rgbA) / 2 + (C_R(c) + C_R(d)) / 4, C_G(rgbA) / 2 + (C_G(c) + C_G(d)) / 4, C_B(rgbA) / 2 + (C_B(c) + C_B(d)) / 4);
        float lb = fxaa_luma(rgbB);
        dst->px[y * dst->stride + x] = (lb < lmin || lb > lmax) ? rgbA : rgbB;
    }
}
static void post_process(sen_t *s) {
    post_init();
    canvas_t *v = s->view; if (!v) return;
    uint32_t *px = v->px; int stride = v->stride;
    canvas_t *ba = s->bloom_a, *bb = s->bloom_b;
    int bloom_ok = ba && bb && ba->w == VW / 4 && ba->h == VH / 4 && bb->w == VW / 4 && bb->h == VH / 4;
    if (bloom_ok) {
        int bw = VW / 4, bh = VH / 4;
        for (int y = 0; y < bh; y++) for (int x = 0; x < bw; x++) {
            int r = 0, g = 0, b = 0;
            for (int dy = 1; dy <= 3; dy += 2) for (int dx = 1; dx <= 3; dx += 2) {
                uint32_t c = px[(y * 4 + dy) * stride + x * 4 + dx];
                int lum = (C_R(c) * 54 + C_G(c) * 183 + C_B(c) * 19) >> 8;
                int mx = MAX(C_R(c), MAX(C_G(c), C_B(c)));
                int k = (lum + mx * 2) / 3 - 175;
                if (k > 0) {
                    if (k > 107) k = 107;
                    r += C_R(c) * k; g += C_G(c) * k; b += C_B(c) * k;
                }
            }
            ba->px[y * ba->stride + x] = RGB(MIN(255, r >> 8), MIN(255, g >> 8), MIN(255, b >> 8));
        }
        for (int pass = 0; pass < 3; pass++) {
            bloom_blur_h(ba, bb);
            bloom_blur_v(bb, ba);
        }
    }
    for (int y = 0; y < VH; y++) {
        uint32_t *row = px + y * stride;
        const uint8_t *vrow = se_vignette + y * VW;
        const uint32_t *br0 = NULL, *br1 = NULL;
        float bfy = 0;
        if (bloom_ok) {
            br0 = ba->px + se_by0[y] * ba->stride;
            br1 = ba->px + se_by1[y] * ba->stride;
            bfy = se_bfy[y];
        }
        for (int x = 0; x < VW; x++) {
            uint32_t c = row[x];
            int r = C_R(c), g = C_G(c), b = C_B(c);
            if (bloom_ok) {
                /* Bilinear bloom upsample: soft photographic halo instead of 4x4 blocks. */
                int x0 = se_bx0[x], x1 = se_bx1[x];
                float fx = se_bfx[x];
                uint32_t c00 = br0[x0], c10 = br0[x1], c01 = br1[x0], c11 = br1[x1];
                float w00 = (1 - fx) * (1 - bfy), w10 = fx * (1 - bfy), w01 = (1 - fx) * bfy, w11 = fx * bfy;
                int br = (int)(C_R(c00) * w00 + C_R(c10) * w10 + C_R(c01) * w01 + C_R(c11) * w11 + .5f);
                int bg = (int)(C_G(c00) * w00 + C_G(c10) * w10 + C_G(c01) * w01 + C_G(c11) * w11 + .5f);
                int bb = (int)(C_B(c00) * w00 + C_B(c10) * w10 + C_B(c01) * w01 + C_B(c11) * w11 + .5f);
                r += br; g += bg; b += bb;
            }
            if (r > 511) r = 511; if (g > 511) g = 511; if (b > 511) b = 511;
            r = se_tonemap[r]; g = se_tonemap[g]; b = se_tonemap[b];
            int lum = (r * 77 + g * 150 + b * 29) >> 8;
            int sh = 255 - lum;
            r += (lum >> 6) + (sh >> 8);
            g += (lum >> 7);
            b += (sh >> 5) - (lum >> 7);
            int vig = vrow[x];
            r = (r * vig) >> 8; g = (g * vig) >> 8; b = (b * vig) >> 8;
            if (r < 0) r = 0; else if (r > 255) r = 255;
            if (g < 0) g = 0; else if (g > 255) g = 255;
            if (b < 0) b = 0; else if (b > 255) b = 255;
            row[x] = RGB(r, g, b);
        }
    }
    /* Spatial-only FXAA: smooth edges without temporal accumulation, subpixel
     * jitter or ghosting; film grain was intentionally left out as well. */
    if (s->fxaa && s->fxaa->w == VW && s->fxaa->h == VH) post_fxaa(v, s->fxaa);
}
static void sentinel_draw(void *data, canvas_t *c) {
    sen_t *s = data;
    if (!s->view) s->view = canvas_new(VW, VH);
    if (!s->view) { gfx_clear(c, HEX(0x051017)); return; }
    draw_sky(s, s->view);
    r3d_t r; if (!r3d_begin(&r, s->view, R(0, 0, VW, VH))) { blit_scaled_alpha(c, R(0, 0, SVW, SVH), s->view, 255); draw_hud(s, c); return; }
    r.cull_back = false; r.lighting = false; r.blend = false; r.bilinear = true;
    r.proj = m4_perspective(fov_rad(s), (float)VW / VH, .06f, 46.0f);
    r.view_m = camera_matrix(s); r.model = m4_identity();
    draw_world(s, &r);
    float mx = VW * .70f, my = VH * .55f;
    draw_viewmodel(s, s->view, &r, &mx, &my);
    if (s->flash_ms > 0) {
        uint32_t fc = s->flash_ms > 45 ? 0xFFFFF4D2 : OR;
        int r1 = 7 + s->flash_ms / 8;
        se_glow(s->view, (int)mx, (int)my, r1 + 5, OR, 110);
        draw_thick_line(s->view, (int)mx, (int)my, (int)mx - r1*2, (int)my - r1, 3, fc);
        draw_thick_line(s->view, (int)mx, (int)my, (int)mx + r1, (int)my - r1*2, 3, fc);
        draw_thick_line(s->view, (int)mx, (int)my, (int)mx - r1, (int)my + r1*2, 3, fc);
        draw_thick_line(s->view, (int)mx, (int)my, (int)mx + r1*2, (int)my + r1/2, 3, fc);
        se_circle(s->view, (int)mx, (int)my, MAX(2, r1/2), 0xFFFFFAEA, 255);
    }
    draw_scene_fx(s, s->view);
    /* bloom, filmic tonemap, colour grade, vignette and grain, then scale up */
    post_process(s);
    blit_scaled_bilinear(c, R(0, 0, SVW, SVH), s->view, 255);
    draw_hud(s, c);
}

/* ---------------- input ---------------- */
static void recenter_mouse(sen_t *s) {
    window_t *w = s->a.window; if (!w) return;
    rect_t cr = wm_client_rect(w);
    mouse_warp(cr.x + cr.w / 2, cr.y + cr.h / 2);
    /* The next pointer event reports the centre of the view; measuring from
     * there keeps real motion instead of throwing away the first delta. */
    s->last_mx = SVW / 2; s->last_my = SVH / 2;
}
static void sentinel_key(void *data, int key, bool down) {
    sen_t *s = data;
    if (key >= 0 && key < 512) s->keys[key] = down;
    if (!down) return;
    if (key == KEY_TAB) {
        s->inv = !s->inv; s->mouse_down = false; s->ads = false;
        if (s->a.window) s->a.window->cursor = s->inv ? CURSOR_ARROW : CURSOR_NONE;
        s->mouse_ready = false;
        if (!s->inv) { memset(s->keys, 0, sizeof s->keys); recenter_mouse(s); }
        return;
    }
    if (s->inv) return;
    if (key >= '1' && key <= '5') select_weapon(s, key - '1');
    else if (key == 'q') select_weapon(s, (s->next_weapon + NW - 1) % NW);
    else if (key == 'e') select_weapon(s, (s->next_weapon + 1) % NW);
    else if (key == 'r') start_reload(s);
    else if (key == 'm') s->map_ms = s->map_ms > 0 ? 0 : 6000;
    else if (key == ' ' && s->a.mode == ARC_PLAY) s->jump_req = true;
    else if (key == KEY_LCTRL && !wdef[s->weapon].auto_fire) fire_weapon(s);
}
static void sentinel_mouse(void *data, int type, int x, int y, int btn) {
    sen_t *s = data;
    if (s->inv) return;
    if (type == ME_DOWN) {
        if (btn & MB_LEFT) {
            s->mouse_down = true;
            if (!s->mouse_ready) { s->mouse_ready = true; recenter_mouse(s); }
            fire_weapon(s);
        }
        if (btn & MB_RIGHT) { s->ads = true; if (!s->mouse_ready) { s->mouse_ready = true; recenter_mouse(s); } }
        if (btn & MB_MIDDLE) select_weapon(s, (s->next_weapon + NW - 1) % NW);
    } else if (type == ME_UP) {
        if (btn & MB_LEFT) s->mouse_down = false;
        if (btn & MB_RIGHT) s->ads = false;
    } else if (type == ME_WHEEL) {
        if (btn > 0) select_weapon(s, (s->next_weapon + NW - 1) % NW);
        else if (btn < 0) select_weapon(s, (s->next_weapon + 1) % NW);
    } else if (type == ME_MOVE) {
        if (!s->mouse_ready) { s->mouse_ready = true; recenter_mouse(s); return; }
        int dx = CLAMP(x - s->last_mx, -180, 180), dy = CLAMP(y - s->last_my, -180, 180);
        s->yaw += dx * .0021f; s->pitch = CLAMP(s->pitch - dy * .0019f, -.98f, .98f);
        if (s->yaw > 3.14159265f || s->yaw < -3.14159265f) { while (s->yaw > 3.14159265f) s->yaw -= 6.2831853f; while (s->yaw < -3.14159265f) s->yaw += 6.2831853f; }
        recenter_mouse(s);
    }
}
static void sentinel_release(void *data) {
    sen_t *s = data; memset(s->keys, 0, sizeof s->keys); s->mouse_down = false; s->ads = false; s->inv = false; s->mouse_ready = false;
    if (s->a.window) s->a.window->cursor = CURSOR_ARROW;
}
static void sentinel_free(void *data) {
    sen_t *s = data;
    se_audio_clear(s);
    canvas_free(s->view); canvas_free(s->atlas_img); canvas_free(s->sky_img);
    canvas_free(s->bloom_a); canvas_free(s->bloom_b); canvas_free(s->fxaa);
    kfree(s->meshes.raw);
    kfree(s);
}
static const arcade_game_t sentinel_game = {
    .id = ARC_SENTINEL, .width = SVW, .height = SVH, .icon = ICON_FPS, .tick_ms = 30,
    .name = "WRLD Sentinel", .asset = "sentinel", .best_key = "sentinel_best",
    .start = "Insert into Aegis Ridge",
    .hint = "AEGIS RIDGE: secure three sectors of the alpine power station. Recover three data cores per sector to power the extraction lift, fight or evade hovering sentinels, and use cover. Your five-weapon loadout has its own ammunition; any ammo crate restocks all five. You can jump over plasma, sprint, aim down sights and read the sector map in TAB.",
    .controls = { { "W A S D", "move / strafe" }, { "MOUSE", "look   LMB fire   RMB aim" },
                  { "1-5  Q / E  Wheel", "weapon inventory" }, { "R", "reload" },
                  { "SPACE   SHIFT", "jump   sprint" }, { "TAB   M", "loadout   tactical map" },
                  { "P / ESC", "pause" }, { "F2", "new operation" } },
    .option = "Threat", .choices = { "Vigil", "Hardened", "Nightmare" },
    .reset = sentinel_reset, .update = sentinel_update, .draw = sentinel_draw,
    .key = sentinel_key, .mouse = sentinel_mouse, .release = sentinel_release, .free = sentinel_free,
    .audio_tick = se_audio_tick_cb, .audio_stop = se_audio_stop_cb, .audio_event = se_audio_event
};
void sentinel_open(void) {
    sen_t *s = kzalloc(sizeof *s); if (!s) return;
    load_art(s);
    if (!arcade_open(&sentinel_game, s)) {
        canvas_free(s->atlas_img); canvas_free(s->sky_img);
        canvas_free(s->bloom_a); canvas_free(s->bloom_b); canvas_free(s->fxaa);
        kfree(s->meshes.raw); kfree(s);
    }
}
