/* Cairo icons shared by the native WPE browser chrome. */
enum { IC_BACK, IC_FWD, IC_REFRESH, IC_STOP, IC_SEARCH, IC_STAR, IC_ADDFAV, IC_HOME, IC_PAGE, IC_TOOLS, IC_GLOBE, IC_LOCK, IC_DOC, IC_CLOSE, IC_FIND, IC_COUNT };
static void rgb(cairo_t *c, unsigned v, double a) { cairo_set_source_rgba(c, ((v >> 16) & 255) / 255.0, ((v >> 8) & 255) / 255.0, (v & 255) / 255.0, a); }
static void star_path(cairo_t *c, double cx, double cy, double r) {
    for (int i = 0; i < 10; i++) {
        double a = -M_PI / 2 + i * M_PI / 5, rr = i % 2 ? r * 0.45 : r;
        if (i == 0) cairo_move_to(c, cx + rr * cos(a), cy + rr * sin(a)); else cairo_line_to(c, cx + rr * cos(a), cy + rr * sin(a));
    }
    cairo_close_path(c);
}
static void draw_star(cairo_t *c, double cx, double cy, double r) {
    star_path(c, cx, cy, r);
    cairo_pattern_t *g = cairo_pattern_create_linear(0, cy - r, 0, cy + r);
    cairo_pattern_add_color_stop_rgb(g, 0, 1, 0.95, 0.55); cairo_pattern_add_color_stop_rgb(g, 1, 0.98, 0.70, 0.05);
    cairo_set_source(c, g); cairo_fill_preserve(c); cairo_pattern_destroy(g);
    rgb(c, 0xb87a00, 1); cairo_set_line_width(c, 1); cairo_stroke(c);
}
static void draw_arrow_head(cairo_t *c, double x, double y, double ang, double s) {
    cairo_move_to(c, x + s * cos(ang), y + s * sin(ang));
    cairo_line_to(c, x + s * cos(ang + 2.4), y + s * sin(ang + 2.4));
    cairo_line_to(c, x + s * cos(ang - 2.4), y + s * sin(ang - 2.4));
    cairo_close_path(c); cairo_fill(c);
}
static void draw_icon(cairo_t *c, int kind, double s) {
    cairo_set_line_cap(c, CAIRO_LINE_CAP_ROUND); cairo_set_line_join(c, CAIRO_LINE_JOIN_ROUND);
    double m = s / 2;
    switch (kind) {
    case IC_BACK: case IC_FWD: {
        double r = m - 1;
        cairo_arc(c, m, m, r, 0, 2 * M_PI);
        cairo_pattern_t *g = cairo_pattern_create_radial(m, m * 1.25, r * 0.2, m, m, r);
        cairo_pattern_add_color_stop_rgb(g, 0, 0.45, 0.78, 1.0); cairo_pattern_add_color_stop_rgb(g, 0.7, 0.11, 0.42, 0.80); cairo_pattern_add_color_stop_rgb(g, 1, 0.05, 0.25, 0.55);
        cairo_set_source(c, g); cairo_fill_preserve(c); cairo_pattern_destroy(g);
        rgb(c, 0x23446f, 1); cairo_set_line_width(c, 1); cairo_stroke(c);
        cairo_save(c); cairo_arc(c, m, m, r - 1, 0, 2 * M_PI); cairo_clip(c);
        cairo_pattern_t *h = cairo_pattern_create_linear(0, 0, 0, m);
        cairo_pattern_add_color_stop_rgba(h, 0, 1, 1, 1, 0.75); cairo_pattern_add_color_stop_rgba(h, 1, 1, 1, 1, 0.08);
        cairo_set_source(c, h); cairo_rectangle(c, 0, 0, s, m); cairo_fill(c); cairo_pattern_destroy(h); cairo_restore(c);
        double d = kind == IC_BACK ? -1 : 1, w = s * 0.24;
        cairo_set_line_width(c, s * 0.12); rgb(c, 0xffffff, 1);
        cairo_move_to(c, m - d * w, m); cairo_line_to(c, m + d * w * 0.2, m); cairo_stroke(c);
        cairo_move_to(c, m + d * w * 1.3, m); cairo_line_to(c, m + d * w * 0.05, m - w * 1.05); cairo_line_to(c, m + d * w * 0.05, m + w * 1.05); cairo_close_path(c); cairo_fill(c);
        break;
    }
    case IC_REFRESH: {
        cairo_set_line_width(c, s * 0.14); rgb(c, 0x2f9a2f, 1);
        double r = s * 0.32;
        cairo_arc(c, m, m, r, M_PI * 1.15, M_PI * 1.95); cairo_stroke(c);
        draw_arrow_head(c, m + r * cos(M_PI * 1.95), m + r * sin(M_PI * 1.95), M_PI * 0.45, s * 0.2);
        rgb(c, 0x1f7fd0, 1);
        cairo_arc(c, m, m, r, M_PI * 0.15, M_PI * 0.95); cairo_stroke(c);
        draw_arrow_head(c, m + r * cos(M_PI * 0.95), m + r * sin(M_PI * 0.95), M_PI * 1.45, s * 0.2);
        break;
    }
    case IC_STOP: case IC_CLOSE:
        cairo_set_line_width(c, kind == IC_STOP ? s * 0.17 : s * 0.13); rgb(c, kind == IC_STOP ? 0xd23a2a : 0x6b7a90, 1);
        cairo_move_to(c, s * 0.27, s * 0.27); cairo_line_to(c, s * 0.73, s * 0.73);
        cairo_move_to(c, s * 0.73, s * 0.27); cairo_line_to(c, s * 0.27, s * 0.73); cairo_stroke(c);
        break;
    case IC_SEARCH: case IC_FIND:
        cairo_arc(c, s * 0.42, s * 0.42, s * 0.24, 0, 2 * M_PI); rgb(c, 0xdcefff, 1); cairo_fill_preserve(c);
        cairo_set_line_width(c, s * 0.1); rgb(c, 0x1d4f8c, 1); cairo_stroke(c);
        cairo_set_line_width(c, s * 0.16); cairo_move_to(c, s * 0.6, s * 0.6); cairo_line_to(c, s * 0.84, s * 0.84); cairo_stroke(c);
        break;
    case IC_STAR: draw_star(c, m, m, s * 0.45); break;
    case IC_ADDFAV:
        draw_star(c, s * 0.42, s * 0.45, s * 0.4);
        cairo_set_line_width(c, s * 0.13); rgb(c, 0x2c9a2c, 1);
        cairo_move_to(c, s * 0.76, s * 0.55); cairo_line_to(c, s * 0.76, s * 0.95);
        cairo_move_to(c, s * 0.56, s * 0.75); cairo_line_to(c, s * 0.96, s * 0.75); cairo_stroke(c);
        break;
    case IC_HOME:
        cairo_move_to(c, s * 0.08, s * 0.5); cairo_line_to(c, m, s * 0.1); cairo_line_to(c, s * 0.92, s * 0.5); cairo_close_path(c);
        rgb(c, 0xd0482a, 1); cairo_fill_preserve(c); rgb(c, 0x7a2a16, 1); cairo_set_line_width(c, 1); cairo_stroke(c);
        cairo_rectangle(c, s * 0.2, s * 0.48, s * 0.6, s * 0.42); rgb(c, 0xf6f1e3, 1); cairo_fill_preserve(c); rgb(c, 0x7f7462, 1); cairo_stroke(c);
        cairo_rectangle(c, s * 0.42, s * 0.62, s * 0.17, s * 0.28); rgb(c, 0x3a6fb8, 1); cairo_fill(c);
        break;
    case IC_PAGE: case IC_DOC: {
        double x0 = s * 0.2, x1 = s * 0.8, y0 = s * 0.08, y1 = s * 0.92, f = s * 0.2;
        cairo_move_to(c, x0, y0); cairo_line_to(c, x1 - f, y0); cairo_line_to(c, x1, y0 + f); cairo_line_to(c, x1, y1); cairo_line_to(c, x0, y1); cairo_close_path(c);
        rgb(c, 0xffffff, 1); cairo_fill_preserve(c); rgb(c, 0x6d7f99, 1); cairo_set_line_width(c, 1); cairo_stroke(c);
        cairo_move_to(c, x1 - f, y0); cairo_line_to(c, x1 - f, y0 + f); cairo_line_to(c, x1, y0 + f); cairo_stroke(c);
        if (kind == IC_PAGE) { rgb(c, 0x8aa2c4, 1); for (int i = 0; i < 4; i++) { cairo_rectangle(c, x0 + 2, s * 0.38 + i * s * 0.13, (x1 - x0) - 4, 1); cairo_fill(c); } }
        else { cairo_arc(c, m, s * 0.58, s * 0.17, 0, 2 * M_PI); rgb(c, 0x3d8ee0, 1); cairo_fill(c); }
        break;
    }
    case IC_TOOLS:
        cairo_save(c); cairo_translate(c, m, m);
        for (int i = 0; i < 8; i++) { cairo_rotate(c, M_PI / 4); cairo_rectangle(c, -s * 0.08, -s * 0.46, s * 0.16, s * 0.2); }
        cairo_arc(c, 0, 0, s * 0.32, 0, 2 * M_PI);
        rgb(c, 0x6f7c8e, 1); cairo_fill(c);
        cairo_arc(c, 0, 0, s * 0.13, 0, 2 * M_PI); rgb(c, 0xf2f5f9, 1); cairo_fill(c);
        cairo_restore(c);
        break;
    case IC_GLOBE: {
        double r = m - 1;
        cairo_arc(c, m, m, r, 0, 2 * M_PI);
        cairo_pattern_t *g = cairo_pattern_create_radial(m * 0.7, m * 0.6, 1, m, m, r);
        cairo_pattern_add_color_stop_rgb(g, 0, 0.75, 0.9, 1); cairo_pattern_add_color_stop_rgb(g, 1, 0.12, 0.42, 0.78);
        cairo_set_source(c, g); cairo_fill(c); cairo_pattern_destroy(g);
        rgb(c, 0x4caf3a, 1);
        cairo_save(c); cairo_arc(c, m, m, r, 0, 2 * M_PI); cairo_clip(c);
        cairo_arc(c, s * 0.35, s * 0.38, s * 0.2, 0, 2 * M_PI); cairo_fill(c);
        cairo_arc(c, s * 0.68, s * 0.7, s * 0.17, 0, 2 * M_PI); cairo_fill(c);
        cairo_restore(c);
        cairo_arc(c, m, m, r, 0, 2 * M_PI); rgb(c, 0x1b4b85, 1); cairo_set_line_width(c, 1); cairo_stroke(c);
        break;
    }
    case IC_LOCK:
        cairo_set_line_width(c, s * 0.12); rgb(c, 0x8a6a1a, 1);
        cairo_arc(c, m, s * 0.42, s * 0.2, M_PI, 2 * M_PI); cairo_line_to(c, m + s * 0.2, s * 0.5);
        cairo_move_to(c, m - s * 0.2, s * 0.5); cairo_line_to(c, m - s * 0.2, s * 0.42); cairo_stroke(c);
        cairo_rectangle(c, s * 0.2, s * 0.48, s * 0.6, s * 0.42); rgb(c, 0xf0c040, 1); cairo_fill_preserve(c);
        rgb(c, 0x8a6a1a, 1); cairo_set_line_width(c, 1); cairo_stroke(c);
        break;
    }
}
static void icon_at(cairo_t *c, int kind, int x, int y, int size) {
    /* Each icon is independent: do not join the previous icon's arc to this one. */
    cairo_new_path(c);
    cairo_save(c); cairo_translate(c, x, y); draw_icon(c, kind, size); cairo_restore(c);
}
