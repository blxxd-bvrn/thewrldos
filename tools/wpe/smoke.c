/* Minimal SDK gate: WPE must render HTML into a real shared-memory frame. */
#include <wpe/webkit.h>
#include <wpe/wpe-platform.h>
#include <wpe/headless/wpe-headless.h>

static GMainLoop *loop;
static gboolean got_frame;
static gboolean timeout(gpointer data) { (void)data; g_main_loop_quit(loop); return G_SOURCE_REMOVE; }
static void crashed(WebKitWebView *web, WebKitWebProcessTerminationReason reason, gpointer data) {
    (void)web; (void)data;
    g_printerr("WPE WebProcess terminated: %d\n", (int)reason);
    g_main_loop_quit(loop);
}
static void rendered(WPEView *view, WPEBuffer *buffer, gpointer data) {
    (void)view; (void)data;
    g_printerr("WPE frame arrived: %dx%d\n", wpe_buffer_get_width(buffer), wpe_buffer_get_height(buffer));
    const guint8 *pixels = NULL;
    gsize size = 0, stride = 0;
    if (WPE_IS_BUFFER_SHM(buffer)) {
        GBytes *bytes = wpe_buffer_shm_get_data(WPE_BUFFER_SHM(buffer));
        if (bytes) pixels = g_bytes_get_data(bytes, &size);
        stride = wpe_buffer_shm_get_stride(WPE_BUFFER_SHM(buffer));
    } else {
        GError *error = NULL;
        GBytes *bytes = wpe_buffer_import_to_pixels(buffer, &error);
        if (bytes) pixels = g_bytes_get_data(bytes, &size);
        stride = (gsize)wpe_buffer_get_width(buffer) * 4;
        g_clear_error(&error);
    }
    if (pixels && wpe_buffer_get_width(buffer) == 64 && wpe_buffer_get_height(buffer) == 64 && stride >= 64 * 4 && size >= stride * 64)
        got_frame = TRUE;
    else g_printerr("invalid WPE frame: wrong dimensions, stride or pixel data\n");
    g_main_loop_quit(loop);
}
int main(void) {
    GError *error = NULL;
    WPEDisplay *display = wpe_display_headless_new();
    if (!display || !wpe_display_connect(display, &error)) {
        g_printerr("WPE display failed: %s\n", error ? error->message : "unavailable");
        return 1;
    }
    WebKitWebView *web = WEBKIT_WEB_VIEW(g_object_new(WEBKIT_TYPE_WEB_VIEW, "display", display, NULL));
    g_signal_connect(web, "web-process-terminated", G_CALLBACK(crashed), NULL);
    WPEView *view = webkit_web_view_get_wpe_view(web);
    wpe_view_resized(view, 64, 64);
    wpe_view_map(view);
    g_signal_connect(view, "buffer-rendered", G_CALLBACK(rendered), NULL);
    loop = g_main_loop_new(NULL, FALSE);
    g_timeout_add_seconds(40, timeout, NULL);
    webkit_web_view_load_html(web, "<!doctype html><body style='background:#24a0ed'><h1>WPE smoke test</h1>", "about:blank");
    g_main_loop_run(loop);
    g_main_loop_unref(loop);
    g_object_unref(web);
    g_object_unref(display);
    if (!got_frame) { g_printerr("WPE smoke test failed: no valid shared-memory frame\n"); return 2; }
    g_print("WPE smoke test passed: 64x64 shared-memory frame rendered\n");
    return 0;
}
