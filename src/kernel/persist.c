/* The user's settings and the desktop: copying C:\WRLD\wrld.ini's values to the variables
 * the desktop, the network and the sound use (settings_apply, after settings_load) and back
 * (settings_capture, before settings_save). Everything else about installed-system
 * persistence (the write-back of C: to the system disk, finding the system partition at
 * boot, the settings store and wrld.ini itself, the account password) is in Rust:
 * rust/src/kernel/persistk.rs and rust/src/persist.rs. */
#include "kernel.h"
#include "disk.h"
#include "gfx.h"
#include "theme.h"
#include "wm.h"
#include "audio.h"
#include "tts.h"
#include "net.h"
#include "access.h"

void settings_apply(void);
void settings_capture(void);

/* account pictures are saved by name; the old four icon names map to the
 * first photograph so settings written before the change still load */
static int picture_from_name(const char *s, int def) {
    if (!s) return def;
    if (isdigit(s[0])) {
        int v = atoi(s);
        if (v >= 0 && v < user_picture_count) return v;
        if (v >= ICON_USER_FLOWER && v <= ICON_USER_MOUNTAIN) return 0;    /* older wrld.ini */
        return def;
    }
    if (!strcasecmp(s, "flower") || !strcasecmp(s, "planet") ||
        !strcasecmp(s, "fish") || !strcasecmp(s, "mountain")) return 0;
    if (!strcasecmp(s, "custom")) return user_picture_custom_exists() ? USER_PICTURE_CUSTOM : def;
    if (!strncasecmp(s, "avatar", 6)) {
        int v = atoi(s + 6) - 1;
        if (v >= 0 && v < user_picture_count) return v;
    }
    return def;
}
static const char *picture_name(int id) {
    static char b[16];
    if (id == USER_PICTURE_CUSTOM) return "custom";
    if (id < 0 || id >= user_picture_count) id = 0;
    snprintf(b, sizeof b, "avatar%d", id + 1);
    return b;
}
static int geti(const char *k, int def) { const char *v = settings_get(k); return v ? atoi(v) : def; }
void settings_apply(void) {
    const char *s;
    if ((s = settings_get("user")) && *s) strlcpy(user_name, s, sizeof user_name);
    if ((s = settings_get("computer")) && *s) strlcpy(computer_name, s, sizeof computer_name);
    strlcpy(user_password, settings_get("password") ? settings_get("password") : "", sizeof user_password);
    { extern bool adblock_enabled, adblock_zero_tolerance; adblock_enabled = geti("adblock", 1) != 0; adblock_zero_tolerance = geti("adblock_zero", 1) != 0; }
    net_apply_saved();                                   /* Network Connections: disabled, fixed address */
    { extern bool js_enabled, browser_show_images; js_enabled = geti("javascript", 1) != 0; browser_show_images = geti("images", 1) != 0; }
    fw_enabled = geti("fw_on", 0) != 0; fw_block_tcp = geti("fw_tcp", 1) != 0; fw_block_udp = geti("fw_udp", 1) != 0;
    fw_clear_ports(); { const char *fp = settings_get("fw_ports"); while (fp && *fp) { char *e; unsigned long v = strtoul(fp, &e, 10); if (v) fw_allow_port((uint16_t)v); fp = (*e == 0) ? e : e + 1; } }
    user_picture = picture_from_name(settings_get("picture"), user_picture);
    tz_offset_minutes = geti("tz", tz_offset_minutes);
    mouse_speed = geti("mouse_speed", mouse_speed);
    clock_24h = geti("clock24", clock_24h);
    show_seconds = geti("seconds", show_seconds);
    audio_volume = CLAMP(geti("volume", audio_volume), 0, 100);
    system_sounds = geti("sounds", system_sounds);
    audio_muted = geti("mute", audio_muted) != 0;
    /* Only a device the user explicitly picked is restored; old wrld.ini files
     * carry an auto-saved key without the flag and use the default output. */
    if (geti("sound_device_user", 0) != 0)
        audio_device_select_key(settings_get("sound_device"));
    audio_fmt_rate = geti("sound_rate", audio_fmt_rate);       /* and its default format */
    audio_fmt_bits = geti("sound_bits", audio_fmt_bits);
    audio_format_apply();
    const char *rs = settings_get("resolution");
    if (rs && video_can_set_mode()) { int rw = atoi(rs); const char *xx = strchr(rs, 'x'); int rh = xx ? atoi(xx + 1) : 0; if (rw && rh) gfx_set_resolution(rw, rh); }
    const char *th = settings_get("theme");
    dark_mode = !boot_safe_mode && geti("dark", dark_mode ? 1 : 0) != 0;
    theme_transparency = !boot_safe_mode && geti("transparency", theme_transparency ? 1 : 0) != 0;
    tts_settings.voice = CLAMP(geti("tts_voice", tts_settings.voice), 0, TTS_VOICE_COUNT - 1);
    tts_settings.rate = CLAMP(geti("tts_rate", tts_settings.rate), 50, 200);
    tts_settings.pitch = CLAMP(geti("tts_pitch", tts_settings.pitch), 50, 200);
    tts_settings.volume = CLAMP(geti("tts_volume", tts_settings.volume), 0, 100);
    tts_narrator = geti("tts_narrator", tts_narrator ? 1 : 0) != 0;
    access_load();
    theme_overrides_load();
    cursor_set_load(settings_get("cursor"));
    if (!boot_safe_mode && th) {
        int id = isdigit(th[0]) ? atoi(th) : style_find(th);    /* numbers: older wrld.ini */
        theme_sat = CLAMP(geti("saturation", 0), -100, 100); theme_light = CLAMP(geti("lightness", 0), -60, 60);
        if (id >= 0 && id < THEME_COUNT) theme_apply(id, geti("hue", 0));
    } else if (!boot_safe_mode) theme_apply(theme_id, geti("hue", 0));
    /* Icon Styler: preset plus per-icon custom pictures and global hue/saturation. */
    icon_custom_load_all();
    {
        int ih = geti("icon_hue", 0) % 360; if (ih < 0) ih += 360;
        icon_style_set(geti("icon_style", icon_style), ih, geti("icon_sat", 0));
    }
    wallpaper_fit = CLAMP(geti("wallpaper_fit", wallpaper_fit), 0, 2);
    sidebar_open = geti("sidebar", sidebar_open);
    sidebar_tiles = geti("side_tiles", sidebar_tiles);
    wm_animations = !boot_safe_mode && geti("animations", wm_animations ? 1 : 0) != 0;
    { extern bool accel3d; accel3d = !boot_safe_mode && geti("accel3d", accel3d ? 1 : 0) != 0; }
    { extern bool gpu_accel; gpu_accel = !boot_safe_mode && geti("gpu_accel", gpu_accel ? 1 : 0) != 0; }
    wm_animation_style = CLAMP(geti("window_anim", wm_animation_style), WINDOW_ANIM_NONE, WINDOW_ANIM_COUNT - 1);
    startmenu_animation = CLAMP(geti("start_anim", startmenu_animation), MENU_ANIM_NONE, MENU_ANIM_COUNT - 1);
    sidebar_slide = geti("sidebar_slide", sidebar_slide ? 1 : 0) != 0;
    sidebar_tile_fade = geti("tile_fade", sidebar_tile_fade ? 1 : 0) != 0;
    wm_effects_changed();
    if ((s = settings_get("wallpaper"))) {
        /* saved by name; a number is an older setting, from before "Your picture" sat just
         * before "(None)": that number was "(None)" */
        if (isdigit((unsigned char)s[0])) { int v = atoi(s); wallpaper_id = v == wallpaper_count - 2 ? wallpaper_count - 1 : v; }
        else for (int i = 0; i < wallpaper_count; i++) if (!strcasecmp(wallpaper_names[i], s)) wallpaper_id = i;
        if (wallpaper_id < 0 || wallpaper_id >= wallpaper_count || (wallpaper_id == WALLPAPER_CUSTOM && !wallpaper_custom_exists())) wallpaper_id = 0;
        shell_wallpaper_changed();
    }
}
void settings_capture(void) {
    char b[16];
    settings_set("user", user_name); settings_set("computer", computer_name);
    settings_set("picture", picture_name(user_picture));
    settings_set("theme", style_file(theme_id));
    if (video_can_set_mode()) { snprintf(b, sizeof b, "%dx%d", SCREEN_W, SCREEN_H); settings_set("resolution", b); }
    snprintf(b, sizeof b, "%d", theme_hue); settings_set("hue", b);
    snprintf(b, sizeof b, "%d", theme_sat); settings_set("saturation", b);
    snprintf(b, sizeof b, "%d", theme_light); settings_set("lightness", b);
    settings_set("wallpaper", wallpaper_id >= 0 && wallpaper_id < wallpaper_count ? wallpaper_names[wallpaper_id] : "");
    snprintf(b, sizeof b, "%d", icon_style); settings_set("icon_style", b);
    snprintf(b, sizeof b, "%d", icon_hue); settings_set("icon_hue", b);
    snprintf(b, sizeof b, "%d", icon_sat); settings_set("icon_sat", b);
    snprintf(b, sizeof b, "%d", wallpaper_fit); settings_set("wallpaper_fit", b);
    snprintf(b, sizeof b, "%d", sidebar_open ? 1 : 0); settings_set("sidebar", b);
    snprintf(b, sizeof b, "%d", sidebar_tiles); settings_set("side_tiles", b);
    settings_set("animations", wm_animations ? "1" : "0");
    { extern bool accel3d; settings_set("accel3d", accel3d ? "1" : "0"); }
    { extern bool gpu_accel; settings_set("gpu_accel", gpu_accel ? "1" : "0"); }
    snprintf(b, sizeof b, "%d", wm_animation_style); settings_set("window_anim", b);
    snprintf(b, sizeof b, "%d", startmenu_animation); settings_set("start_anim", b);
    settings_set("sidebar_slide", sidebar_slide ? "1" : "0"); settings_set("tile_fade", sidebar_tile_fade ? "1" : "0");
    snprintf(b, sizeof b, "%d", tz_offset_minutes); settings_set("tz", b);
    snprintf(b, sizeof b, "%d", mouse_speed); settings_set("mouse_speed", b);
    snprintf(b, sizeof b, "%d", clock_24h); settings_set("clock24", b);
    snprintf(b, sizeof b, "%d", show_seconds); settings_set("seconds", b);
    snprintf(b, sizeof b, "%d", audio_volume); settings_set("volume", b);
    snprintf(b, sizeof b, "%d", system_sounds); settings_set("sounds", b);
    settings_set("mute", audio_muted ? "1" : "0");
    /* sound_device/sound_device_user are written only when the user picks a
     * device in the Sound page; the periodic save must not freeze the current
     * output (or an automatically selected USB device) as a preference. */
    snprintf(b, sizeof b, "%d", audio_fmt_rate); settings_set("sound_rate", b);
    snprintf(b, sizeof b, "%d", audio_fmt_bits); settings_set("sound_bits", b);
    snprintf(b, sizeof b, "%d", dark_mode ? 1 : 0); settings_set("dark", b);
    settings_set("transparency", theme_transparency ? "1" : "0");
    snprintf(b, sizeof b, "%d", tts_settings.voice); settings_set("tts_voice", b);
    snprintf(b, sizeof b, "%d", tts_settings.rate); settings_set("tts_rate", b);
    snprintf(b, sizeof b, "%d", tts_settings.pitch); settings_set("tts_pitch", b);
    snprintf(b, sizeof b, "%d", tts_settings.volume); settings_set("tts_volume", b);
    settings_set("tts_narrator", tts_narrator ? "1" : "0");
    access_save();
    settings_set("cursor", cursor_set_active());
    settings_set("password", user_password);
    { extern bool adblock_enabled, adblock_zero_tolerance; settings_set("adblock", adblock_enabled ? "1" : "0"); settings_set("adblock_zero", adblock_zero_tolerance ? "1" : "0"); }
    { extern bool js_enabled, browser_show_images; settings_set("javascript", js_enabled ? "1" : "0"); settings_set("images", browser_show_images ? "1" : "0"); }
    settings_set("fw_on", fw_enabled ? "1" : "0"); settings_set("fw_tcp", fw_block_tcp ? "1" : "0"); settings_set("fw_udp", fw_block_udp ? "1" : "0");
    { char fp[64] = ""; int o = 0; for (int i = 0; i < fw_port_count() && o < (int)sizeof fp - 8; i++) o += snprintf(fp + o, sizeof fp - o, "%s%u", i ? "," : "", fw_port_at(i)); settings_set("fw_ports", fp); }
}
