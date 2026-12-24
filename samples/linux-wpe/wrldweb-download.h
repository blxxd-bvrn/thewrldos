/* Download state for the native WRLD OS browser chrome.
 * The Linux process owns the WebKitDownload objects; the dialog, progress
 * bar and Run/Save/Cancel buttons are drawn by the OS (src/apps/wpechrome.c)
 * from the state exported through WRLDWIN_CHROME. */
typedef struct {
    WebKitDownload *dl;
    char *name, *host, *dest;
    guint64 size;
    int mode;                                  /* 0 undecided, 1 Run, 2 Save */
    gboolean used, visible, asking, done, failed;
    gint64 started;
    char error[192];
} wpe_dl_t;
static wpe_dl_t downloads[MAX_DL];
static wpe_dl_t *dl_current;

static void os_open(const char *linux_path) {
    int fd = open("/dev/wrld/window", O_RDWR | O_CLOEXEC); if (fd < 0) return;
    char b[512]; snprintf(b, sizeof b, "%s", linux_path);
    ioctl(fd, WRLDWIN_OPEN, b); close(fd);
}
static char *type_of(const char *name) {
    const char *dot = strrchr(name, '.');
    if (!dot || !dot[1]) return g_strdup("File");
    static const struct { const char *ext, *desc; } known[] = {
        { "exe", "Windows Application" }, { "msi", "Windows Installer Package" },
        { "msix", "Windows App Package" }, { "appx", "Windows App Package" },
        { "bat", "Windows Batch File" }, { "cmd", "Windows Command Script" },
        { "dmg", "macOS Disk Image" }, { "pkg", "macOS Installer Package" },
        { "mpkg", "macOS Installer Package" }, { "app", "macOS Application" },
        { "zip", "Compressed (zipped) Folder" },
        { "pdf", "PDF Document" }, { "txt", "Text Document" }, { "htm", "HTML Document" }, { "html", "HTML Document" },
        { "jpg", "JPEG Image" }, { "jpeg", "JPEG Image" }, { "png", "PNG Image" }, { "gif", "GIF Image" }, { "bmp", "Bitmap Image" },
        { "mp3", "MP3 Format Sound" }, { "wav", "Wave Sound" }, { "mp4", "MP4 Video" }, { "iso", "Disc Image File" },
        { "deb", "Debian Package" }, { "rpm", "RPM Package" }, { "appimage", "AppImage Application" },
        { "doc", "Microsoft Word Document" },
        { "docx", "Microsoft Word Document" }, { "rtf", "Rich Text Document" }, { "sh", "Shell Script" },
        { "nes", "NES ROM Image" }, { "gba", "Game Boy Advance ROM" }, { "gb", "Game Boy ROM" },
        { "gbc", "Game Boy Color ROM" }, { "a26", "Atari 2600 ROM Image" }, { "a52", "Atari 5200 ROM Image" },
        { "a78", "Atari 7800 ROM Image" }, { "col", "ColecoVision ROM Image" }, { "cv", "ColecoVision ROM Image" },
    };
    for (unsigned i = 0; i < G_N_ELEMENTS(known); i++) if (!g_ascii_strcasecmp(dot + 1, known[i].ext)) return g_strdup(known[i].desc);
    return g_strdup_printf("%s File", dot + 1);
}
static char *unique_destination(const char *dir, const char *name) {
    char *base = g_path_get_basename(name && *name ? name : "download");
    for (char *p = base; *p; p++) if (*p == '/' || *p == '\\' || *p == ':') *p = '_';
    char *stem = g_strdup(base), *ext = strrchr(stem, '.');
    if (ext) *ext++ = 0;
    for (int i = 0; i < 1000; i++) {
        char *candidate = i == 0 ? g_strdup(base) : ext ? g_strdup_printf("%s (%d).%s", stem, i, ext) : g_strdup_printf("%s (%d)", stem, i);
        char *path = g_build_filename(dir, candidate, NULL);
        g_free(candidate);
        if (!g_file_test(path, G_FILE_TEST_EXISTS)) { g_free(stem); g_free(base); return path; }
        g_free(path);
    }
    g_free(stem); g_free(base);
    return g_build_filename(dir, "download", NULL);
}
static gboolean on_dl_decide(WebKitDownload *dl, char *name, gpointer p) {
    (void)dl;
    wpe_dl_t *d = p;
    g_free(d->name); d->name = g_path_get_basename(name && *name ? name : "download");
    WebKitURIResponse *r = webkit_download_get_response(d->dl);
    const char *uri = r ? webkit_uri_response_get_uri(r) : webkit_uri_request_get_uri(webkit_download_get_request(d->dl));
    GUri *gu = uri ? g_uri_parse(uri, G_URI_FLAGS_NONE, NULL) : NULL;
    g_free(d->host); d->host = g_strdup(gu && g_uri_get_host(gu) ? g_uri_get_host(gu) : "this computer");
    if (gu) g_uri_unref(gu);
    d->size = r ? webkit_uri_response_get_content_length(r) : 0;
    d->asking = d->visible = TRUE; dl_current = d;
    chrome_sync();
    return TRUE;
}
static void dl_release(wpe_dl_t *d) {
    if (!d || !d->used) return;
    if (dl_current == d) dl_current = NULL;
    g_object_unref(d->dl); g_free(d->name); g_free(d->host); g_free(d->dest);
    memset(d, 0, sizeof *d);
    chrome_sync();
}
static void on_dl_finished(WebKitDownload *dl, gpointer p) {
    (void)dl;
    wpe_dl_t *d = p; if (d->failed) return;
    d->done = TRUE; d->asking = FALSE; d->visible = TRUE; dl_current = d;
    char *s = g_strdup_printf("Saved %s", d->name); set_status(s); g_free(s);
    if (d->mode == 1 && d->dest) { os_open(d->dest); d->visible = FALSE; dl_release(d); }
    chrome_sync();
}
static void on_dl_failed2(WebKitDownload *dl, GError *e, gpointer p) {
    (void)dl;
    wpe_dl_t *d = p;
    d->failed = TRUE; d->asking = FALSE;
    gboolean cancelled = e && g_error_matches(e, WEBKIT_DOWNLOAD_ERROR, WEBKIT_DOWNLOAD_ERROR_CANCELLED_BY_USER);
    d->visible = !cancelled && d->name != NULL; if (cancelled && dl_current == d) dl_current = NULL;
    snprintf(d->error, sizeof d->error, "%s", e ? e->message : "error");
    char *s = cancelled ? g_strdup("Download cancelled") : g_strdup_printf("Download failed: %s", e ? e->message : "error");
    set_status(s); g_free(s);
    if (cancelled) dl_release(d);
    chrome_sync();
}
static void on_download(WebKitNetworkSession *s, WebKitDownload *dl, gpointer u) {
    (void)s; (void)u;
    wpe_dl_t *d = NULL;
    for (int i = 0; i < MAX_DL; i++) if (!downloads[i].used) { d = &downloads[i]; break; }
    if (!d) {
        set_status("Close a completed download before starting another one.");
        webkit_download_cancel(dl); return;
    }
    memset(d, 0, sizeof *d); d->used = TRUE; d->name = g_strdup("download"); d->host = g_strdup("this computer"); d->size = 0;
    d->dl = g_object_ref(dl); d->started = g_get_monotonic_time(); dl_current = d;
    g_signal_connect(dl, "decide-destination", G_CALLBACK(on_dl_decide), d);
    g_signal_connect(dl, "finished", G_CALLBACK(on_dl_finished), d);
    g_signal_connect(dl, "failed", G_CALLBACK(on_dl_failed2), d);
    chrome_sync();
}
static void dl_init(void) {}
static int dl_active(void) { return dl_current && dl_current->visible; }
static void dl_choose(int mode) {
    wpe_dl_t *d = dl_current; if (!d) return;
    if (!mode) {                                  /* Cancel also works while a transfer is running */
        if (!d->done && !d->failed) webkit_download_cancel(d->dl);
        d->visible = FALSE; d->asking = FALSE; dl_current = NULL; chrome_sync(); return;
    }
    if (!d->asking) return;
    const char *dir = downloads_dir;              /* the user's Downloads folder, never a temp folder */
    g_mkdir_with_parents(dir, 0755);
    d->mode = mode; g_free(d->dest); d->dest = unique_destination(dir, d->name);
    d->asking = FALSE;
    webkit_download_set_destination(d->dl, d->dest);
    set_status(mode == 1 ? "Opening the file when the download finishes..." : "Downloading...");
    chrome_sync();
}
static void dl_open_file(void) {
    wpe_dl_t *d = dl_current; if (!d || !d->done || !d->dest) return;
    os_open(d->dest); d->visible = FALSE; dl_release(d);
}
static void dl_open_folder(void) {
    wpe_dl_t *d = dl_current; if (!d || !d->dest) return;
    char *dir = g_path_get_dirname(d->dest); os_open(dir); g_free(dir);
}
static void dl_close_dialog(void) {
    wpe_dl_t *d = dl_current; if (!d) return;
    if (!d->done && !d->failed && d->asking) { webkit_download_cancel(d->dl); d->visible = FALSE; dl_current = NULL; chrome_sync(); return; }
    if (!d->done && !d->failed) { webkit_download_cancel(d->dl); d->visible = FALSE; dl_current = NULL; chrome_sync(); return; }
    dl_release(d);
}
/* /mnt/c/Documents and Settings/User/Downloads/x -> C:\Documents and Settings\User\Downloads\x */
static void dl_win_path(const char *in, char *out, size_t cap) {
    if (!out || !cap) return;
    if (in && g_str_has_prefix(in, "/mnt/") && in[5] && in[6] == '/') {
        size_t o = 0;
        if (cap > 4) { out[o++] = g_ascii_toupper(in[5]); out[o++] = ':'; out[o++] = '\\'; }
        for (const char *p = in + 7; *p && o + 1 < cap; p++) out[o++] = *p == '/' ? '\\' : *p;
        out[o] = 0;
    } else snprintf(out, cap, "%s", in ? in : "");
}
static void dl_fill_state(struct wrldwin_chrome *st) {
    wpe_dl_t *d = dl_current && dl_current->visible ? dl_current : NULL;
    st->dl_active = d != NULL;
    if (!d) { st->dl_asking = st->dl_done = st->dl_failed = 0; return; }
    st->dl_asking = d->asking; st->dl_done = d->done; st->dl_failed = d->failed; st->dl_mode = d->mode;
    st->dl_size = d->size;
    st->dl_got = d->dl ? webkit_download_get_received_data_length(d->dl) : 0;
    double pr = d->done ? 1.0 : (d->dl ? webkit_download_get_estimated_progress(d->dl) : 0.0);
    if (pr < 0) pr = 0; if (pr > 1) pr = 1;
    st->dl_pct = (uint32_t)(pr * 100.0 + 0.5);
    snprintf(st->dl_name, sizeof st->dl_name, "%s", d->name ? d->name : "download");
    snprintf(st->dl_host, sizeof st->dl_host, "%s", d->host ? d->host : "this computer");
    char *tp = type_of(d->name ? d->name : "download");
    snprintf(st->dl_type, sizeof st->dl_type, "%s", tp); g_free(tp);
    dl_win_path(d->dest, st->dl_dest, sizeof st->dl_dest);
    snprintf(st->dl_error, sizeof st->dl_error, "%s", d->error);
}
static void dl_tick(void) {}
