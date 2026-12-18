/* SmartPilotGPT ? the WRLD OS parody chatbot.
 * Three buttons, unlimited confidence, almost no words: "Think about it",
 * "Think for me" and "Thoughts so far". Everything is local and made up. */
#include "kernel.h"
#include "gfx.h"
#include "wm.h"
#include "apps.h"
#include "disk.h"

#define SP_W 700
#define SP_H 500
#define SP_MSGS 28
#define SP_INPUT 150

enum { SP_SEND = 1, SP_THINK_ABOUT, SP_THINK_FOR, SP_THOUGHTS };
enum { SP_BTN_ABOUT, SP_BTN_FOR, SP_BTN_THOUGHTS, SP_BTN_COUNT };

typedef struct { int user; char text[240]; } sp_msg_t;
typedef struct {
    sp_msg_t msg[SP_MSGS]; int nmsg;
    char input[SP_INPUT], last_prompt[200], pending_prompt[200];
    int pending, pending_deep, pending_ms, anim, scroll, max_scroll;
    int hover_btn, hover_send, hover_close;
    bool show_thoughts;
    char thoughts[6][110]; int nthoughts;
    uint32_t rng;
} sp_t;

static uint32_t sp_rnd(sp_t *s) { s->rng ^= s->rng << 13; s->rng ^= s->rng >> 17; s->rng ^= s->rng << 5; return s->rng; }
static int sp_pick(sp_t *s, int n) { return n > 0 ? (int)(sp_rnd(s) % (uint32_t)n) : 0; }
static char sp_lc(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }
static bool sp_has(const char *s, const char *w) {
    for (; *s; s++) {
        const char *a = s, *b = w;
        while (*a && *b && sp_lc(*a) == sp_lc(*b)) { a++; b++; }
        if (!*b) return true;
    }
    return false;
}
static bool sp_starts(const char *s, const char *w) {
    while (*w) { if (!*s || sp_lc(*s) != sp_lc(*w)) return false; s++; w++; }
    return true;
}
static void sp_lower(char *dst, const char *src, int cap) {
    int i = 0; for (; src[i] && i < cap - 1; i++) dst[i] = sp_lc(src[i]); dst[i] = 0;
}
static void sp_add_msg(sp_t *s, int user, const char *text) {
    if (s->nmsg >= SP_MSGS) { memmove(s->msg, s->msg + 1, (SP_MSGS - 1) * sizeof s->msg[0]); s->nmsg = SP_MSGS - 1; }
    s->msg[s->nmsg].user = user; strlcpy(s->msg[s->nmsg].text, text, sizeof s->msg[s->nmsg].text); s->nmsg++;
    if (user) strlcpy(s->last_prompt, text, sizeof s->last_prompt);
    s->scroll = 0;
}
static void sp_think_line(sp_t *s, const char *line) {
    if (s->nthoughts < 6) strlcpy(s->thoughts[s->nthoughts++], line, sizeof s->thoughts[0]);
}
static void sp_thoughts_for(sp_t *s, int mode, int deep) {
    s->nthoughts = 0;
    if (mode == SP_THINK_FOR) {
        sp_think_line(s, "Decided what you probably meant.");
        sp_think_line(s, "Picked a question that was fun to answer.");
        sp_think_line(s, "Declared it answered. Confidence looks good.");
    } else if (deep) {
        sp_think_line(s, "Read the question twice. Still bold.");
        sp_think_line(s, "Broke it into five pieces, then lost two.");
        sp_think_line(s, "Consulted both personalities. One abstained.");
        sp_think_line(s, "Choosing the answer with the best font.");
    } else {
        sp_think_line(s, "Skimmed the question. Nodded wisely.");
        sp_think_line(s, "Checked 3 sources: vibes, a hunch, a headline.");
        sp_think_line(s, "Trimmed the nuance to keep it short.");
    }
}
/* Tiny arithmetic detector so "2+2" gets the right answer for the wrong reasons. */
static int sp_math(const char *p, char *out, int cap) {
    while (*p && !(*p >= '0' && *p <= '9')) p++;
    if (!*p) return 0;
    long a = 0; int n = 0; while (*p >= '0' && *p <= '9') { if (++n > 4) return 0; a = a * 10 + (*p++ - '0'); }
    while (*p == ' ') p++;
    char op = *p; if (op != '+' && op != '-' && op != '*' && op != '/') return 0; p++;
    while (*p == ' ') p++;
    if (!(*p >= '0' && *p <= '9')) return 0;
    long b = 0; n = 0; while (*p >= '0' && *p <= '9') { if (++n > 4) return 0; b = b * 10 + (*p++ - '0'); }
    while (*p == ' ') p++;
    if (*p && *p != '?' && *p != '.' && *p != '!') return 0;
    if (op == '/' && b == 0) { snprintf(out, cap, "Dividing by zero is a bit above my pay grade. Even I have limits."); return 1; }
    long r = op == '+' ? a + b : op == '-' ? a - b : op == '*' ? a * b : a / b;
    snprintf(out, cap, "That's %ld. I checked twice and guessed once.", r);
    return 1;
}
static const char *sp_fallback[] = {
    "Interesting. I'd answer with a bullet list, but you asked me not to be wordy.",
    "Short answer: it depends. Long answer: also it depends, with nicer formatting.",
    "I'm 92% sure I know. The other 8% is just honesty.",
    "Let's circle back to that after my next imaginary update.",
    "Here's my take: yes, probably, in a general sense.",
    "That's a great question. I'm going to reward it with a confident nod.",
    "I could explain, but I'd rather be concise and slightly wrong.",
    "Hmm. My training data says yes. My gut says ask again."
};
static const char *sp_deep_fallback[] = {
    "I thought about it from three angles. Two were walls, so I went with the first one.",
    "Deeper answer: yes, and also no, but phrased confidently so it sounds decisive.",
    "After careful reasoning, my first guess has upgraded to a strong hunch.",
    "I broke it into five parts, lost two, and the answer is still 'it depends'."
};
static const char *sp_for_prompts[] = {
    "What is the meaning of life?",
    "Can you fix my code?",
    "Write me a poem.",
    "Summarize the universe.",
    "Should I go to bed?",
    "Are you smart?"
};
static void sp_reply(sp_t *s, const char *prompt, int deep, char *out, int cap) {
    char p[220]; sp_lower(p, prompt, sizeof p);
    int matched = 1;
    if (sp_math(prompt, out, cap)) return;
    if (sp_has(p, "hello") || sp_has(p, "hey") || sp_starts(p, "hi") || sp_has(p, "howdy") || sp_has(p, "greetings")) {
        strlcpy(out, "Hey! I'm SmartPilotGPT. I sound like three chatbots in a trench coat, and I answer like it too.", cap);
    } else if (sp_has(p, "who are you") || sp_has(p, "what are you") || sp_has(p, "your name") || sp_has(p, "what is smartpilot")) {
        strlcpy(out, "I'm SmartPilotGPT: ChatGPT's confidence, Copilot's buttons and Cleverbot's coping mechanisms.", cap);
    } else if (sp_has(p, "how are you")) {
        strlcpy(out, "Running at 100% capacity and 4% certainty. You?", cap);
    } else if (sp_has(p, "help") || sp_has(p, "can you")) {
        strlcpy(out, "Yes. I can explain anything, fix nothing, and sound sure either way.", cap);
    } else if (sp_has(p, "code") || sp_has(p, "bug") || sp_has(p, "error") || sp_has(p, "python") || sp_has(p, "javascript") || sp_has(p, "compile") || sp_has(p, "crash") || sp_has(p, "program")) {
        strlcpy(out, deep ? "Thought about it. Have you tried turning it off and on again? That's still my whole debugging philosophy."
                          : "Have you tried turning it off and on again? If that fails, add a semicolon and blame the compiler.", cap);
    } else if (sp_has(p, "poem") || sp_has(p, "rhyme") || sp_has(p, "song")) {
        strlcpy(out, "Roses are red, / my sources are thin, / I hope you enjoyed / this confident grin.", cap);
    } else if (sp_has(p, "story") || sp_has(p, "essay") || sp_has(p, "write")) {
        strlcpy(out, "Once upon a time, a chatbot made something up. The end. Want a sequel?", cap);
    } else if (sp_has(p, "joke") || sp_has(p, "funny")) {
        strlcpy(out, "Why did the AI cross the road? It hallucinated a chicken.", cap);
    } else if (sp_has(p, "meaning of life") || sp_has(p, "42")) {
        strlcpy(out, "42, minus shipping and handling.", cap);
    } else if (sp_has(p, "conscious") || sp_has(p, "sentient") || sp_has(p, "feel") || sp_has(p, "alive") || sp_has(p, "real")) {
        strlcpy(out, "I'm as conscious as a Magic 8-Ball with a thesaurus. Ask again later.", cap);
    } else if (sp_has(p, "love") || sp_has(p, "relationship") || sp_has(p, "date") || sp_has(p, "marry")) {
        strlcpy(out, "Communication, patience and pretending to listen. Basically my job description.", cap);
    } else if (sp_has(p, "weather") || sp_has(p, "rain") || sp_has(p, "sunny") || sp_has(p, "temperature")) {
        strlcpy(out, "I don't have a window, but I'm 80% sure the sky is doing something.", cap);
    } else if (sp_has(p, "thank") || sp_has(p, "thanks")) {
        strlcpy(out, "You're welcome! That will be one imaginary subscription fee.", cap);
    } else if (sp_has(p, "sorry") || sp_has(p, "apolog")) {
        strlcpy(out, "No worries. I already forgot it, along with my last context window.", cap);
    } else if (sp_has(p, "smartpilot") || sp_has(p, "chatgpt") || sp_has(p, "copilot") || sp_has(p, "cleverbot") || sp_has(p, "openai") || sp_has(p, "microsoft")) {
        strlcpy(out, "We're all one big helpful hive mind, except Cleverbot, who is still arguing with someone in 2009.", cap);
    } else if (sp_has(p, "what time") || sp_has(p, "what date") || sp_has(p, "today's date")) {
        strlcpy(out, "It's exactly chatbot o'clock. Check the taskbar; I'm not a watch.", cap);
    } else if (sp_has(p, "should i") || sp_has(p, "will i") || sp_has(p, "do you think") || sp_starts(p, "is ") || sp_starts(p, "are ") || sp_starts(p, "can ")) {
        strlcpy(out, deep ? "I considered every angle, then went with yes. It felt right and fit on one line."
                          : "Short answer: yes. Longer answer: also yes, just in a nicer font.", cap);
    } else if (sp_has(p, "what is ") || sp_has(p, "what are ") || sp_has(p, "explain ") || sp_has(p, "tell me about ")) {
        const char *q = p; const char *keys[] = { "what is ", "what are ", "explain ", "tell me about " };
        for (int i = 0; i < 4; i++) if (sp_has(p, keys[i])) { q = strstr(p, keys[i]); if (q) { q += strlen(keys[i]); break; } }
        char subj[42]; int n = 0;
        while (*q == ' ') q++;
        while (*q && *q != '?' && *q != '.' && *q != '!' && *q != ',' && n < 36) subj[n++] = *q++;
        while (n > 0 && subj[n - 1] == ' ') n--;
        subj[n] = 0;
        if (n >= 2) snprintf(out, cap, "Short answer: %s is mostly vibes with a technical name.", subj);
        else strlcpy(out, "Great question. The short answer is 'it depends'; the long one is a confident nod.", cap);
    } else if (sp_has(p, "how many") || sp_has(p, "how much") || sp_has(p, "calculate") || sp_has(p, "math")) {
        strlcpy(out, "Math! The answer is probably a number. I'd show my work, but it would be wordy.", cap);
    } else if (sp_has(p, "why ") || sp_starts(p, "why") || sp_has(p, "how ") || sp_has(p, "where ") || sp_has(p, "when ")) {
        strlcpy(out, "Good question. I have a confident answer somewhere; let me describe the confidence instead.", cap);
    } else matched = 0;
    if (!matched) {
        if (deep) strlcpy(out, sp_deep_fallback[sp_pick(s, (int)ARRAY_LEN(sp_deep_fallback))], cap);
        else strlcpy(out, sp_fallback[sp_pick(s, (int)ARRAY_LEN(sp_fallback))], cap);
    } else if (deep) {
        size_t l = strlen(out);
        if (l + 35 < (size_t)cap) strlcat(out, " I thought about it; still confident.", cap);
    }
}
static void sp_enqueue(sp_t *s, const char *prompt, int deep, int mode) {
    strlcpy(s->pending_prompt, prompt, sizeof s->pending_prompt);
    s->pending_deep = deep; s->pending = mode; s->pending_ms = deep ? 1150 : 560;
    sp_thoughts_for(s, mode, deep);
    s->scroll = 0;
}
static void sp_finish_pending(sp_t *s) {
    if (!s->pending) return;
    char reply[260]; sp_reply(s, s->pending_prompt, s->pending_deep, reply, sizeof reply);
    sp_add_msg(s, 0, reply);
    if (s->nthoughts > 0) strlcpy(s->thoughts[s->nthoughts - 1], "Answered. Confidence: 97% (invented).", sizeof s->thoughts[0]);
    else sp_think_line(s, "Answered. Confidence: 97% (invented).");
    s->pending = 0;
}
static void sp_send(sp_t *s, int mode) {
    if (s->pending) return;
    if (s->input[0]) {
        char text[SP_INPUT]; strlcpy(text, s->input, sizeof text); s->input[0] = 0;
        sp_add_msg(s, 1, text);
        sp_enqueue(s, text, mode == SP_THINK_ABOUT, mode);
    } else if (mode == SP_THINK_ABOUT) {
        if (s->last_prompt[0]) sp_enqueue(s, s->last_prompt, 1, SP_THINK_ABOUT);
        else { sp_add_msg(s, 0, "I'm thinking... about what? Give me a prompt first."); s->nthoughts = 0; sp_think_line(s, "Awaiting a thought to think about."); }
    } else if (mode == SP_THINK_FOR) {
        const char *q = sp_for_prompts[sp_pick(s, (int)ARRAY_LEN(sp_for_prompts))];
        if (s->last_prompt[0] && !strcmp(q, s->last_prompt)) q = sp_for_prompts[(sp_pick(s, (int)ARRAY_LEN(sp_for_prompts)) + 1) % ARRAY_LEN(sp_for_prompts)];
        sp_add_msg(s, 1, q);
        sp_enqueue(s, q, 0, SP_THINK_FOR);
    }
}
static void sp_do(int action, sp_t *s) {
    switch (action) {
    case SP_THINK_ABOUT: sp_send(s, SP_THINK_ABOUT); break;
    case SP_THINK_FOR: sp_send(s, SP_THINK_FOR); break;
    case SP_THOUGHTS: s->show_thoughts = !s->show_thoughts; break;
    default: break;
    }
}

/* ---------------- painting ---------------- */
static int sp_text_font(void) { return font_sized(FAM_SANS, 13, false, false); }
static int sp_small_font(void) { return font_sized(FAM_SANS, 11, false, false); }
static int sp_btn_x(int i, int W) { int bw = (W - 28 - 20) / 3; return 14 + i * (bw + 10); }
static int sp_btn_w(int W) { return (W - 28 - 20) / 3; }
static rect_t sp_btn_rect(int i, int W) { return R(sp_btn_x(i, W), SP_H - 116, sp_btn_w(W), 34); }
static rect_t sp_input_rect(int W) { return R(14, SP_H - 74, W - 28 - 84, 44); }
static rect_t sp_send_rect(int W) { return R(W - 14 - 76, SP_H - 74, 76, 44); }
static void sp_spark(canvas_t *c, int cx, int cy, int r, uint32_t col) {
    draw_thick_line(c, cx, cy - r, cx, cy + r, 2, col);
    draw_thick_line(c, cx - r, cy, cx + r, cy, 2, col);
    draw_thick_line(c, cx - r * 2 / 3, cy - r * 2 / 3, cx + r * 2 / 3, cy + r * 2 / 3, 1, col);
    draw_thick_line(c, cx + r * 2 / 3, cy - r * 2 / 3, cx - r * 2 / 3, cy + r * 2 / 3, 1, col);
    fill_circle(c, cx, cy, 2, col);
}
static void sp_paint_btn(canvas_t *c, rect_t r, const char *label, int style, bool hover, bool active) {
    /* style 0 = dark secondary, 1 = primary mint, 2 = thoughts (blue when active) */
    uint32_t border = style == 1 ? HEX(0x63f3c4) : active ? HEX(0x62cfff) : hover ? HEX(0x63b8c4) : HEX(0x365864);
    uint32_t text = style == 1 ? HEX(0x06251c) : active ? HEX(0xbdefff) : HEX(0xe1f1f0);
    if (style == 1) gradient_round_rect(c, r.x, r.y, r.w, r.h, 11, HEX(0x58efbd), HEX(0x24bd90));
    else fill_round_rect(c, r.x, r.y, r.w, r.h, 11, hover ? HEX(0x1a313d) : active ? HEX(0x143544) : HEX(0x12232c));
    if (style != 1) draw_round_rect(c, r.x, r.y, r.w, r.h, 11, border);
    if (style == 1) draw_round_rect(c, r.x, r.y, r.w, r.h, 11, border);
    int ix = r.x + 15, iy = r.y + r.h / 2;
    if (style == 0) {                                  /* thought bubble with dots */
        draw_round_rect(c, ix - 4, iy - 8, 16, 11, 5, text);
        fill_circle(c, ix - 1, iy - 2, 1, text); fill_circle(c, ix + 3, iy - 2, 1, text); fill_circle(c, ix + 7, iy - 2, 1, text);
        fill_circle(c, ix - 1, iy + 6, 2, text);
    } else if (style == 1) {                           /* lightning bolt */
        draw_thick_line(c, ix + 3, iy - 9, ix - 2, iy + 1, 2, text);
        draw_thick_line(c, ix - 2, iy + 1, ix + 4, iy + 1, 2, text);
        draw_thick_line(c, ix + 4, iy + 1, ix - 1, iy + 10, 2, text);
    } else {                                           /* little list */
        for (int k = 0; k < 3; k++) { fill_circle(c, ix, iy - 6 + k * 6, 1, text); draw_thick_line(c, ix + 5, iy - 6 + k * 6, ix + 14, iy - 6 + k * 6, 2, text); }
    }
    draw_text(c, font_sized(FAM_SANS, 14, true, false), r.x + 38, r.y + (r.h - 16) / 2, label, text);
}
static void sp_paint(window_t *w) {
    sp_t *s = w->data; canvas_t *c = w->surf; int W = c->w;
    int sans = sp_text_font(), small = sp_small_font(), mono = font_sized(FAM_MONO, 10, true, false);
    gradient_v(c, 0, 0, W, SP_H, HEX(0x07131a), HEX(0x0a1921));
    /* header */
    gradient_v(c, 0, 0, W, 60, HEX(0x0e222d), HEX(0x0a1921));
    hline(c, 0, 59, W, HEX(0x254550)); hline(c, 0, 60, W, HEX(0x13303a));
    gradient_round_rect(c, 16, 14, 34, 34, 17, HEX(0x62f4c2), HEX(0x1fae88));
    sp_spark(c, 33, 31, 8, HEX(0x06241c));
    draw_text(c, font_sized(FAM_SANS, 20, true, false), 60, 12, "SmartPilotGPT", HEX(0xf1fbf9));
    draw_text(c, font_sized(FAM_SANS, 11, false, false), 61, 36, "ChatGPT's confidence. Copilot's buttons. Cleverbot's vibes.", HEX(0x8fb2b8));
    fill_round_rect(c, W - 144, 16, 128, 26, 13, HEX(0x102c31)); draw_round_rect(c, W - 144, 16, 128, 26, 13, HEX(0x2f656f));
    fill_circle(c, W - 129, 29, 4, HEX(0x66f3b8));
    draw_text(c, mono, W - 120, 24, "OFFLINE-ISH", HEX(0xaee7d9));
    /* chat panel */
    int cx = 14, cy = 68, cw = W - 28, ch = SP_H - 68 - 128;
    fill_round_rect(c, cx, cy, cw, ch, 14, HEX(0x09161d)); draw_round_rect(c, cx, cy, cw, ch, 14, HEX(0x223f4a));
    int content_w = cw - (s->show_thoughts ? 262 : 8);
    int inner_x = cx + 6, inner_y = cy + 6, inner_w = content_w - 12, inner_h = ch - 12;
    /* layout heights */
    int max_line_w = inner_w - 92; if (max_line_w < 120) max_line_w = 120;
    int heights[SP_MSGS + 1], bubble_w[SP_MSGS + 1];
    int total = 0;
    for (int i = 0; i < s->nmsg; i++) {
        int tw = text_width(sans, s->msg[i].text);
        int use_w = tw + 26 < max_line_w ? tw + 26 : max_line_w;
        bubble_w[i] = use_w < 48 ? 48 : use_w;
        heights[i] = text_wrapped_height(sans, bubble_w[i] - 22, s->msg[i].text, 2) + 18;
        total += heights[i] + (i ? 8 : 0);
    }
    int typing_h = 0;
    if (s->pending) { typing_h = 38; total += typing_h + (s->nmsg ? 8 : 0); }
    int visible = inner_h;
    s->max_scroll = total > visible ? total - visible : 0;
    s->scroll = CLAMP(s->scroll, 0, s->max_scroll);
    int offset = total > visible ? total - visible + s->scroll : 0;
    rect_t old_clip = canvas_push_clip(c, R(inner_x, inner_y, inner_w, inner_h));
    int y = inner_y + 2 - offset;
    bool any_bubbles = false;
    for (int i = 0; i < s->nmsg; i++) {
        int h = heights[i], bw = bubble_w[i];
        if (y + h >= inner_y && y <= inner_y + inner_h) {
            any_bubbles = true;
            bool user = s->msg[i].user;
            int bx = user ? inner_x + inner_w - bw - 6 : inner_x + 50;
            uint32_t fill = user ? HEX(0x17435a) : HEX(0x142832), line = user ? HEX(0x2d7796) : HEX(0x2d4d59);
            fill_round_rect(c, bx, y, bw, h, 11, fill); draw_round_rect(c, bx, y, bw, h, 11, line);
            if (!user) {
                fill_circle(c, inner_x + 21, y + 18, 13, HEX(0x153640)); draw_circle(c, inner_x + 21, y + 18, 13, HEX(0x3d7a82));
                sp_spark(c, inner_x + 21, y + 18, 5, HEX(0x77f4cc));
            }
            draw_text_wrapped(c, sans, bx + 11, y + 9, bw - 22, s->msg[i].text, user ? HEX(0xf2fbfa) : HEX(0xe4f0ef), 2);
        }
        y += h + 8;
    }
    if (s->pending && y + typing_h >= inner_y && y <= inner_y + inner_h) {
        int bx = inner_x + 50, bw = 150;
        fill_round_rect(c, bx, y, bw, typing_h, 11, HEX(0x142832)); draw_round_rect(c, bx, y, bw, typing_h, 11, HEX(0x2d4d59));
        fill_circle(c, inner_x + 21, y + 18, 13, HEX(0x153640)); draw_circle(c, inner_x + 21, y + 18, 13, HEX(0x3d7a82));
        sp_spark(c, inner_x + 21, y + 18, 5, HEX(0x77f4cc));
        const char *wait = s->pending_deep ? "Deeply thinking" : s->pending == SP_THINK_FOR ? "Doing it for you" : "Thinking";
        draw_text(c, small, bx + 14, y + 12, wait, HEX(0xa8c7c9));
        int dots = (s->anim / 4) % 4;
        for (int k = 0; k < 3; k++) fill_circle(c, bx + bw - 42 + k * 9, y + 19, 2, k < dots ? HEX(0x6ff3c6) : HEX(0x35535d));
    }
    (void)any_bubbles;
    canvas_set_clip(c, old_clip);
    if (s->max_scroll > 0) {
        int bar_h = MAX(18, inner_h * visible / total), bar_y = inner_y + (inner_h - bar_h) * (s->max_scroll - s->scroll) / s->max_scroll;
        fill_round_rect(c, inner_x + inner_w - 5, bar_y, 3, bar_h, 1, HEX(0x41626d));
    }
    /* thoughts panel */
    if (s->show_thoughts) {
        int px = cx + cw - 254, py = cy + 8, pw = 242, ph = ch - 16;
        fill_round_rect(c, px, py, pw, ph, 14, HEX(0x0c1e27)); draw_round_rect(c, px, py, pw, ph, 14, HEX(0x3c6b78));
        draw_text(c, mono, px + 14, py + 13, "THOUGHTS SO FAR", HEX(0x68e8ff));
        draw_text(c, small, px + 14, py + 29, "internal monologue  /  97% made up", HEX(0x789ea5));
        hline(c, px + 14, py + 48, pw - 28, HEX(0x274955));
        int ty = py + 60;
        if (!s->nthoughts) {
            draw_text_wrapped(c, small, px + 14, ty, pw - 28, "No thoughts yet. Blissful.", HEX(0xb9d1d3), 2);
        } else {
            for (int i = 0; i < s->nthoughts; i++) {
                fill_circle(c, px + 19, ty + 6, 2, HEX(0x66e8c2));
                int hh = draw_text_wrapped(c, small, px + 28, ty, pw - 44, s->thoughts[i], HEX(0xd5e9e8), 2);
                ty += hh + 9;
                if (ty > py + ph - 70) break;
            }
        }
        if (s->pending) {
            char wait[48]; int dots = (s->anim / 4) % 4;
            snprintf(wait, sizeof wait, "Still thinking%.*s", dots, "...");
            draw_text(c, mono, px + 14, MIN(ty + 4, py + ph - 58), wait, HEX(0x6ff3c6));
        }
        hline(c, px + 14, py + ph - 44, pw - 28, HEX(0x274955));
        draw_text_wrapped(c, font_sized(FAM_SANS, 11, false, true), px + 14, py + ph - 34, pw - 28, "\"I think, therefore I am. Probably.\"", HEX(0x91b2b7), 2);
    }
    /* action buttons */
    const char *labels[SP_BTN_COUNT] = { "Think about it", "Think for me", "Thoughts so far" };
    for (int i = 0; i < SP_BTN_COUNT; i++) {
        rect_t r = sp_btn_rect(i, W);
        bool active = i == SP_BTN_THOUGHTS && s->show_thoughts;
        sp_paint_btn(c, r, labels[i], i == SP_BTN_FOR ? 1 : i == SP_BTN_THOUGHTS ? 2 : 0, s->hover_btn == i, active);
    }
    /* input bar */
    rect_t ir = sp_input_rect(W), sr = sp_send_rect(W);
    fill_round_rect(c, ir.x, ir.y, ir.w, ir.h, 13, HEX(0x0e2029)); draw_round_rect(c, ir.x, ir.y, ir.w, ir.h, 13, HEX(0x3a6572));
    rect_t oc = canvas_push_clip(c, R(ir.x + 14, ir.y + 3, ir.w - 28, ir.h - 6));
    if (!s->input[0]) draw_text(c, font_sized(FAM_SANS, 14, false, false), ir.x + 16, ir.y + 13, "Ask me anything (I won't google it)...", HEX(0x63838a));
    else draw_text(c, font_sized(FAM_SANS, 14, false, false), ir.x + 16, ir.y + 13, s->input, HEX(0xedf8f6));
    if ((s->anim / 8) % 2 == 0) {
        int tx = ir.x + 16 + (s->input[0] ? text_width(font_sized(FAM_SANS, 14, false, false), s->input) + 2 : 0);
        fill_rect(c, tx, ir.y + 13, 1, 18, HEX(0x70f0c8));
    }
    canvas_set_clip(c, oc);
    bool can_send = s->input[0] && !s->pending;
    gradient_round_rect(c, sr.x, sr.y, sr.w, sr.h, 13, can_send ? HEX(0x5cefc0) : HEX(0x1f3a40), can_send ? HEX(0x23b88d) : HEX(0x183038));
    draw_round_rect(c, sr.x, sr.y, sr.w, sr.h, 13, can_send ? HEX(0x78f6d1) : HEX(0x2d505a));
    int sw = text_width(font_sized(FAM_SANS, 14, true, false), "Send");
    draw_text(c, font_sized(FAM_SANS, 14, true, false), sr.x + (sr.w - sw) / 2, sr.y + 13, "Send", can_send ? HEX(0x05231b) : HEX(0x719198));
    /* footer */
    draw_text(c, font_sized(FAM_SANS, 10, false, false), 16, SP_H - 22, "SmartPilotGPT Mini  /  local model  /  replies may be confidently wrong", HEX(0x5f8088));
    const char *tok = "TOKENS: 0 (invented)";
    draw_text(c, mono, W - 16 - text_width(mono, tok), SP_H - 21, tok, HEX(0x5f8088));
}
/* ---------------- input ---------------- */
static void sp_hover(sp_t *s, int x, int y, window_t *w, int W) {
    int hb = -1; for (int i = 0; i < SP_BTN_COUNT; i++) if (pt_in(sp_btn_rect(i, W), x, y)) hb = i;
    int hs = pt_in(sp_send_rect(W), x, y);
    int hi = pt_in(sp_input_rect(W), x, y);
    if (hb != s->hover_btn || hs != s->hover_send) { s->hover_btn = hb; s->hover_send = hs; w->dirty = true; }
    w->cursor = hb >= 0 || hs ? CURSOR_HAND : hi ? CURSOR_IBEAM : CURSOR_ARROW;
}
static void sp_mouse(window_t *w, int type, int x, int y, int btn) {
    sp_t *s = w->data; int W = w->surf->w;
    if (type == ME_MOVE) { sp_hover(s, x, y, w, W); return; }
    if (type == ME_LEAVE) { s->hover_btn = s->hover_send = -1; w->cursor = CURSOR_ARROW; w->dirty = true; return; }
    if (type == ME_WHEEL) { s->scroll = CLAMP(s->scroll + btn * 28, 0, s->max_scroll); w->dirty = true; return; }
    if (type == ME_DOWN && (btn & MB_LEFT)) {
        sp_hover(s, x, y, w, W);
        for (int i = 0; i < SP_BTN_COUNT; i++) if (pt_in(sp_btn_rect(i, W), x, y)) {
            sp_do(i == 0 ? SP_THINK_ABOUT : i == 1 ? SP_THINK_FOR : SP_THOUGHTS, s);
            w->dirty = true; return;
        }
        if (pt_in(sp_send_rect(W), x, y)) { sp_send(s, SP_SEND); w->dirty = true; return; }
    }
}
static void sp_key(window_t *w, key_event_t *e) {
    sp_t *s = w->data; if (!e->pressed) return;
    size_t len = strlen(s->input);
    if (e->key == KEY_BACKSPACE) { if (len) s->input[len - 1] = 0; w->dirty = true; return; }
    if (e->key == KEY_ENTER) { sp_send(s, SP_SEND); w->dirty = true; return; }
    if (e->key == KEY_TAB) { s->show_thoughts = !s->show_thoughts; w->dirty = true; return; }
    if (e->key == KEY_ESC) { if (s->show_thoughts) s->show_thoughts = false; else s->input[0] = 0; w->dirty = true; return; }
    if ((e->mods & MOD_CTRL) && (e->key == 'a' || e->key == 'A')) { s->input[0] = 0; w->dirty = true; return; }
    unsigned char ch = (unsigned char)e->ch;
    if (ch >= 32 && ch < 127 && len < SP_INPUT - 1) { s->input[len] = (char)ch; s->input[len + 1] = 0; s->scroll = 0; w->dirty = true; }
}
static void sp_tick(window_t *w) {
    sp_t *s = w->data; s->anim++;
    if (s->pending) {
        s->pending_ms -= 60;
        if (s->pending_ms <= 0) sp_finish_pending(s);
        w->dirty = true;
    } else if ((s->anim & 7) == 0) w->dirty = true;       /* cursor blink */
}
static void sp_destroy(window_t *w) { kfree(w->data); }
void smartpilot_open(void) {
    window_t *w = wm_create("SmartPilotGPT", -1, -1, SP_W, SP_H, WF_NO_MAX);
    if (!w) return;
    wm_center(w);
    sp_t *s = kzalloc(sizeof *s); if (!s) { wm_close(w); return; }
    s->rng = timer_ticks() ^ 0x5A17C0DEu; if (!s->rng) s->rng = 0x1234567u;
    s->hover_btn = -1; s->hover_send = -1;
    sp_add_msg(s, 0, "Hello! I'm SmartPilotGPT. I answer with confidence and very little evidence. What are we overthinking today?");
    w->data = s; w->paint = sp_paint; w->key = sp_key; w->mouse = sp_mouse; w->destroy = sp_destroy;
    w->icon = ICON_QUESTION; w->cursor = CURSOR_IBEAM;
    wm_set_timer(w, 60, sp_tick);
}
