/* Native WPE downloads: the security prompt and progress UI are drawn into
 * the browser window, so downloads need no GTK dialogs either. */
typedef struct {
    WebKitDownload *dl;
    char *name, *host, *dest;
    guint64 size;
    int mode;                                  /* 0 undecided, 1 Run, 2 Save */
    gboolean used, visible, asking, done, failed;
    gint64 started;
} wpe_dl_t;
static wpe_dl_t downloads[MAX_DL];
static wpe_dl_t *dl_current;

static void os_open(const char *linux_path) {
    int fd = open("/dev/wrld/window", O_RDWR | O_CLOEXEC); if (fd < 0) return;
    char b[512]; snprintf(b, sizeof b, "%s", linux_path);
    ioctl(fd, WRLDWIN_OPEN, b); close(fd);
}
static char *fmt_size(double b) {
    if (b >= 1024.0 * 1024 * 1024) return g_strdup_printf("%.2f GB", b / (1024.0 * 1024 * 1024));
    if (b >= 1024.0 * 1024) return g_strdup_printf("%.2f MB", b / (1024.0 * 1024));
    if (b >= 1024.0) return g_strdup_printf("%.0f KB", b / 1024.0);
    return g_strdup_printf("%.0f bytes", b);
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
    d->host = g_strdup(gu && g_uri_get_host(gu) ? g_uri_get_host(gu) : "this computer");
    if (gu) g_uri_unref(gu);
    d->size = r ? webkit_uri_response_get_content_length(r) : 0;
    d->asking = d->visible = TRUE; dl_current = d;
    invalidate();
    return TRUE;
}
static void dl_release(wpe_dl_t *d) {
    if (!d || !d->used) return;
    if (dl_current == d) dl_current = NULL;
    g_object_unref(d->dl); g_free(d->name); g_free(d->host); g_free(d->dest);
    memset(d, 0, sizeof *d);
}
static void on_dl_finished(WebKitDownload *dl, gpointer p) {
    (void)dl;
    wpe_dl_t *d = p; if (d->failed) return;
    d->done = TRUE; d->asking = FALSE; d->visible = TRUE; dl_current = d;
    char *s = g_strdup_printf("Saved %s", d->name); set_status(s); g_free(s);
    if (d->mode == 1 && d->dest) { os_open(d->dest); d->visible = FALSE; dl_release(d); }
    invalidate();
}
static void on_dl_failed2(WebKitDownload *dl, GError *e, gpointer p) {
    (void)dl;
    wpe_dl_t *d = p;
    d->failed = TRUE; d->asking = FALSE;
    gboolean cancelled = e && g_error_matches(e, WEBKIT_DOWNLOAD_ERROR, WEBKIT_DOWNLOAD_ERROR_CANCELLED_BY_USER);
    d->visible = !cancelled && d->name != NULL; if (cancelled && dl_current == d) dl_current = NULL;
    char *s = cancelled ? g_strdup("Download cancelled") : g_strdup_printf("Download failed: %s", e ? e->message : "error");
    set_status(s); g_free(s);
    if (cancelled) dl_release(d);
    invalidate();
}
static void on_download(WebKitNetworkSession *s, WebKitDownload *dl, gpointer u) {
    (void)s; (void)u;
    wpe_dl_t *d = NULL;
    for (int i = 0; i < MAX_DL; i++) if (!downloads[i].used) { d = &downloads[i]; break; }
    if (!d) {
        set_status("Close a completed download before starting another one.");
        webkit_download_cancel(dl); return;
    }
    memset(d, 0, sizeof *d); d->used = TRUE; d->name = g_strdup("download");
    d->dl = g_object_ref(dl); d->started = g_get_monotonic_time(); dl_current = d;
    g_signal_connect(dl, "decide-destination", G_CALLBACK(on_dl_decide), d);
    g_signal_connect(dl, "finished", G_CALLBACK(on_dl_finished), d);
    g_signal_connect(dl, "failed", G_CALLBACK(on_dl_failed2), d);
}
static void dl_init(void) {}
static int dl_active(void) { return dl_current && dl_current->visible; }
static void dl_choose(int mode) {
    wpe_dl_t *d = dl_current; if (!d || !d->asking) return;
    if (!mode) { webkit_download_cancel(d->dl); d->visible = FALSE; dl_current = NULL; invalidate(); return; }
    const char *dir = mode == 1 ? "/mnt/c/WRLD/Temp/Downloads" : downloads_dir;
    g_mkdir_with_parents(dir, 0755);
    d->mode = mode; d->dest = unique_destination(dir, d->name);
    d->asking = FALSE;
    webkit_download_set_destination(d->dl, d->dest);
    set_status(mode == 1 ? "Running the download when it finishes..." : "Downloading...");
    invalidate();
}
static rect dl_box(void) { return R((W - 470) / 2, MAX(40, (H - 290) / 2), 470, 290); }
static rect dl_button(int i) { rect b = dl_box(); return R(b.x + b.w - 92 * (4 - i), b.y + b.h - 38, 82, 25); }
static void dl_click(int x, int y) {
    wpe_dl_t *d = dl_current; if (!d) return;
    if (d->asking) {
        if (inside(dl_button(1), x, y)) dl_choose(1);
        else if (inside(dl_button(2), x, y)) dl_choose(2);
        else if (inside(dl_button(3), x, y)) dl_choose(0);
        return;
    }
    if (inside(dl_button(1), x, y) && d->done && d->dest) { os_open(d->dest); dl_release(d); }
    else if (inside(dl_button(2), x, y) && d->done && d->dest) {
        char *dir = g_path_get_dirname(d->dest); os_open(dir); g_free(dir); dl_release(d);
    } else if (inside(dl_button(3), x, y)) {
        if (!d->done && !d->failed) { webkit_download_cancel(d->dl); d->visible = FALSE; dl_current = NULL; }
        else dl_release(d);
    }
    invalidate();
}
static void dl_draw(cairo_t *c) {
    wpe_dl_t *d = dl_current; if (!d || !d->visible) return;
    rgb(c, 0x000000, 0.25); cairo_paint(c);
    rect b = dl_box(); panel(c, b, 0xece9d8, 0xece9d8, 0x555555);
    text_at(c, b.x + 16, b.y + 26, d->asking ? "File Download - Security Warning" : d->done ? "Download complete" : "File Download", 0x0b3ca0, 15, TRUE, b.w - 32);
    text_at(c, b.x + 16, b.y + 50, d->asking ? "Do you want to run or save this file?" : d->name, 0x111111, 12, TRUE, b.w - 32);
    char *size = d->size ? fmt_size(d->size) : NULL, *type = type_of(d->name);
    text_at(c, b.x + 18, b.y + 78, "Name:", 0x555555, 11, FALSE, 70); text_at(c, b.x + 92, b.y + 78, d->name, 0x0b3ca0, 11, FALSE, b.w - 110);
    char *type_line = size ? g_strdup_printf("%s, %s", type, size) : g_strdup(type);
    text_at(c, b.x + 18, b.y + 98, "Type:", 0x555555, 11, FALSE, 70); text_at(c, b.x + 92, b.y + 98, type_line, 0x111111, 11, FALSE, b.w - 110);
    text_at(c, b.x + 18, b.y + 118, "From:", 0x555555, 11, FALSE, 70); text_at(c, b.x + 92, b.y + 118, d->host, 0x111111, 11, FALSE, b.w - 110);
    g_free(size); g_free(type); g_free(type_line);
    if (d->asking) {
        text_at(c, b.x + 18, b.y + 146, "While files from the Internet can be useful, this file type can potentially harm", 0x333333, 11, FALSE, b.w - 36);
        text_at(c, b.x + 18, b.y + 163, "your computer. If you do not trust the source, do not run or save this software.", 0x333333, 11, FALSE, b.w - 36);
        text_at(c, b.x + 18, b.y + 188, "Programs and scripts run with your permissions. Only run a file from a site you know.", 0x666666, 10, FALSE, b.w - 36);
        button(c, dl_button(1), "Run", TRUE); button(c, dl_button(2), "Save", TRUE); button(c, dl_button(3), "Cancel", TRUE);
    } else {
        double got = webkit_download_get_received_data_length(d->dl), progress = d->done ? 1.0 : webkit_download_get_estimated_progress(d->dl);
        rect bar = R(b.x + 18, b.y + 145, b.w - 36, 18); panel(c, bar, 0xffffff, 0xffffff, 0x7a7a7a);
        rgb(c, 0x2ecc40, 1); cairo_rectangle(c, bar.x + 2, bar.y + 2, (bar.w - 4) * CLAMP(progress, 0, 1), bar.h - 4); cairo_fill(c);
        char *got_s = fmt_size(got), *total = d->size ? fmt_size(d->size) : NULL;
        char *line = d->failed ? g_strdup("The download could not be completed.") : total ? g_strdup_printf("%s of %s copied (%d%%)", got_s, total, (int)(progress * 100)) : g_strdup_printf("%s copied", got_s);
        text_at(c, b.x + 18, b.y + 183, line, 0x222222, 11, FALSE, b.w - 36);
        text_at(c, b.x + 18, b.y + 204, d->dest ? d->dest : "", 0x666666, 10, FALSE, b.w - 36);
        g_free(got_s); g_free(total); g_free(line);
        button(c, dl_button(1), "Open", d->done); button(c, dl_button(2), "Open Folder", d->done); button(c, dl_button(3), d->done || d->failed ? "Close" : "Cancel", TRUE);
    }
}
static void dl_tick(void) { if (dl_active() && !dl_current->asking) invalidate(); }
