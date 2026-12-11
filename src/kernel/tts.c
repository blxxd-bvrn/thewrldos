/* Native freestanding Text-to-Speech (TTS) engine for THE WRLD OS.
 *
 * Pipeline:
 *   1. Text normalizer (numbers, acronyms, punctuation pauses)
 *   2. English grapheme-to-phoneme (built-in word dictionary + context rules)
 *   3. Klatt-inspired 3-formant parallel resonator + frication synthesizer
 *      with Rosenberg glottal source, coarticulation, and intonation contour.
 *
 * Uses zero external math libraries so it builds identically on i686 and x86_64. */
#include "kernel.h"
#include "tts.h"
#include "fs.h"

tts_opts_t tts_settings = { TTS_VOICE_SAM, 100, 100, 90 };
bool tts_narrator = false;

static const char *const voice_names[TTS_VOICE_COUNT] = {
    "WRLD Sam (Default)",
    "WRLD Anna (High)",
    "WRLD Mike (Deep)",
    "WRLD Robot (Monotone)"
};

int tts_voice_count(void) { return TTS_VOICE_COUNT; }
const char *tts_voice_name(int v) { return v >= 0 && v < TTS_VOICE_COUNT ? voice_names[v] : voice_names[0]; }

/* ---------------- freestanding math helpers ---------------- */
#define TTS_PI 3.14159265358979323846
#define TTS_TWO_PI 6.28318530717958647692

static double tts_cos(double x) {
    while (x > TTS_PI) x -= TTS_TWO_PI;
    while (x < -TTS_PI) x += TTS_TWO_PI;
    double x2 = x * x;
    return 1.0 - x2 * (0.5 - x2 * (1.0 / 24.0 - x2 * (1.0 / 720.0 - x2 * (1.0 / 40320.0 - x2 / 3628800.0))));
}

static double tts_exp(double x) {
    if (x < -20.0) return 0.0;
    if (x > 20.0) x = 20.0;
    /* Range reduction: exp(x) = exp(x/16)^16 keeps |t| <= 1.25 for rapid convergence. */
    double t = x * 0.0625;
    double s = 1.0 + t * (1.0 + t * (0.5 + t * (1.0 / 6.0 + t * (1.0 / 24.0 + t * (1.0 / 120.0 + t / 720.0)))));
    s *= s; s *= s; s *= s; s *= s;
    return s;
}

/* ---------------- phoneme table ---------------- */
enum {
    PH_SIL = 0, PH_PAU,
    /* Vowels */
    PH_IY, PH_IH, PH_EH, PH_AE, PH_AA, PH_AO, PH_UH, PH_UW, PH_AH, PH_ER,
    /* Diphthongs */
    PH_EY, PH_AY, PH_OY, PH_AW, PH_OW,
    /* Liquids & glides */
    PH_L, PH_R, PH_W, PH_Y,
    /* Nasals */
    PH_M, PH_N, PH_NG,
    /* Fricatives */
    PH_F, PH_V, PH_TH, PH_DH, PH_S, PH_Z, PH_SH, PH_ZH, PH_HH,
    /* Stops & affricates */
    PH_P, PH_B, PH_T, PH_D, PH_K, PH_G, PH_CH, PH_JH,
    PH_COUNT
};

typedef struct {
    const char *sym;
    uint16_t f1, f2, f3;        /* target formants (Hz) */
    uint16_t b1, b2, b3;        /* formant bandwidths (Hz) */
    uint16_t f1_end, f2_end;    /* diphthong glide targets (0 = steady) */
    uint16_t fric_hz;           /* frication bandpass center (Hz) */
    uint8_t voice;              /* voicing gain 0..100 */
    uint8_t fric;               /* frication/aspiration gain 0..100 */
    uint8_t ms;                 /* nominal duration (ms) */
    uint8_t flags;              /* bit 0: vowel, bit 1: stop closure+burst */
} ph_desc_t;

#define PF_VOWEL 1
#define PF_STOP  2

static const ph_desc_t ph_tab[PH_COUNT] = {
    [PH_SIL] = { "_",   300, 1500, 2500, 120, 150, 200,    0,    0, 2000,   0,   0,  55, 0 },
    [PH_PAU] = { ".",   300, 1500, 2500, 120, 150, 200,    0,    0, 2000,   0,   0, 210, 0 },
    /* Vowels (standard American English adult male targets) */
    [PH_IY]  = { "IY",  280, 2250, 2900,  60,  90, 150,    0,    0,    0, 100,   0, 115, PF_VOWEL },
    [PH_IH]  = { "IH",  400, 1950, 2550,  65, 100, 160,    0,    0,    0, 100,   0,  85, PF_VOWEL },
    [PH_EH]  = { "EH",  550, 1800, 2500,  70, 110, 170,    0,    0,    0, 100,   0,  95, PF_VOWEL },
    [PH_AE]  = { "AE",  660, 1720, 2420,  80, 120, 180,    0,    0,    0, 100,   0, 120, PF_VOWEL },
    [PH_AA]  = { "AA",  730, 1100, 2450,  85, 110, 180,    0,    0,    0, 100,   0, 120, PF_VOWEL },
    [PH_AO]  = { "AO",  570,  840, 2410,  75, 100, 170,    0,    0,    0, 100,   0, 115, PF_VOWEL },
    [PH_UH]  = { "UH",  440, 1020, 2240,  70, 100, 160,    0,    0,    0, 100,   0,  90, PF_VOWEL },
    [PH_UW]  = { "UW",  310,  870, 2240,  65,  95, 160,    0,    0,    0, 100,   0, 120, PF_VOWEL },
    [PH_AH]  = { "AH",  520, 1300, 2450,  75, 110, 170,    0,    0,    0,  95,   0,  80, PF_VOWEL },
    [PH_ER]  = { "ER",  490, 1350, 1690,  75, 105, 135,    0,    0,    0, 100,   0, 115, PF_VOWEL },
    /* Diphthongs */
    [PH_EY]  = { "EY",  500, 1900, 2550,  70, 105, 160,  310, 2220,    0, 100,   0, 140, PF_VOWEL },
    [PH_AY]  = { "AY",  700, 1200, 2500,  80, 110, 170,  340, 2120,    0, 100,   0, 150, PF_VOWEL },
    [PH_OY]  = { "OY",  540,  860, 2420,  75, 100, 165,  330, 2120,    0, 100,   0, 150, PF_VOWEL },
    [PH_AW]  = { "AW",  700, 1200, 2450,  80, 110, 170,  380,  860,    0, 100,   0, 145, PF_VOWEL },
    [PH_OW]  = { "OW",  500,  920, 2400,  75, 100, 165,  330,  820,    0, 100,   0, 140, PF_VOWEL },
    /* Liquids & glides */
    [PH_L]   = { "L",   360, 1050, 2550,  75, 120, 200,    0,    0,    0,  82,   0,  70, 0 },
    [PH_R]   = { "R",   420, 1250, 1620,  75, 110, 150,    0,    0,    0,  84,   0,  70, 0 },
    [PH_W]   = { "W",   300,  650, 2200,  70, 100, 180,    0,    0,    0,  82,   0,  68, 0 },
    [PH_Y]   = { "Y",   280, 2200, 2950,  65, 100, 170,    0,    0,    0,  82,   0,  65, 0 },
    /* Nasals */
    [PH_M]   = { "M",   270,  950, 2200,  90, 180, 260,    0,    0,    0,  70,   0,  72, 0 },
    [PH_N]   = { "N",   270, 1450, 2350,  90, 180, 260,    0,    0,    0,  70,   0,  68, 0 },
    [PH_NG]  = { "NG",  270, 1850, 2400,  95, 190, 270,    0,    0,    0,  70,   0,  80, 0 },
    /* Fricatives */
    [PH_F]   = { "F",   350, 1300, 2400, 140, 220, 300,    0,    0, 3800,   0,  42,  82, 0 },
    [PH_V]   = { "V",   350, 1300, 2400, 130, 200, 280,    0,    0, 3400,  48,  26,  72, 0 },
    [PH_TH]  = { "TH",  380, 1500, 2500, 140, 220, 300,    0,    0, 4200,   0,  36,  82, 0 },
    [PH_DH]  = { "DH",  380, 1500, 2500, 130, 200, 280,    0,    0, 3600,  52,  22,  65, 0 },
    [PH_S]   = { "S",   350, 1650, 2650, 140, 220, 300,    0,    0, 5600,   0,  66,  92, 0 },
    [PH_Z]   = { "Z",   350, 1650, 2650, 130, 200, 280,    0,    0, 5200,  52,  44,  78, 0 },
    [PH_SH]  = { "SH",  350, 1900, 2600, 130, 200, 260,    0,    0, 2800,   0,  64,  96, 0 },
    [PH_ZH]  = { "ZH",  350, 1900, 2600, 120, 190, 250,    0,    0, 2700,  52,  42,  80, 0 },
    [PH_HH]  = { "HH",  480, 1450, 2450, 130, 180, 240,    0,    0, 1600,   0,  42,  65, 0 },
    /* Stops & affricates */
    [PH_P]   = { "P",   300,  900, 2200, 120, 180, 260,    0,    0, 1400,   0,  56,  72, PF_STOP },
    [PH_B]   = { "B",   280,  900, 2200, 110, 170, 250,    0,    0, 1200,  45,  22,  64, PF_STOP },
    [PH_T]   = { "T",   320, 1750, 2650, 120, 180, 260,    0,    0, 4200,   0,  62,  68, PF_STOP },
    [PH_D]   = { "D",   300, 1750, 2650, 110, 170, 250,    0,    0, 3600,  48,  24,  62, PF_STOP },
    [PH_K]   = { "K",   320, 1500, 2350, 120, 180, 260,    0,    0, 2400,   0,  60,  74, PF_STOP },
    [PH_G]   = { "G",   300, 1500, 2350, 110, 170, 250,    0,    0, 2100,  48,  22,  64, PF_STOP },
    [PH_CH]  = { "CH",  320, 1900, 2650, 120, 190, 260,    0,    0, 3200,   0,  68,  92, PF_STOP },
    [PH_JH]  = { "JH",  300, 1900, 2650, 110, 180, 250,    0,    0, 3000,  52,  40,  84, PF_STOP },
};

/* ---------------- English word dictionary ---------------- */
typedef struct { const char *word; const char *ph; } tts_dict_t;
static const tts_dict_t dict[] = {
    { "the", "DH AH" }, { "a", "AH" }, { "an", "AE N" }, { "and", "AE N D" },
    { "or", "AO R" }, { "of", "AH V" }, { "to", "T UW" }, { "in", "IH N" },
    { "is", "IH Z" }, { "it", "IH T" }, { "be", "B IY" }, { "are", "AA R" },
    { "was", "W AH Z" }, { "were", "W ER" }, { "for", "F AO R" }, { "on", "AA N" },
    { "with", "W IH DH" }, { "as", "AE Z" }, { "at", "AE T" }, { "by", "B AY" },
    { "from", "F R AH M" }, { "this", "DH IH S" }, { "that", "DH AE T" },
    { "these", "DH IY Z" }, { "those", "DH OW Z" }, { "you", "Y UW" },
    { "your", "Y AO R" }, { "we", "W IY" }, { "our", "AW ER" }, { "i", "AY" },
    { "me", "M IY" }, { "my", "M AY" }, { "he", "HH IY" }, { "she", "SH IY" },
    { "they", "DH EY" }, { "their", "DH EH R" }, { "have", "HH AE V" },
    { "has", "HH AE Z" }, { "do", "D UW" }, { "does", "D AH Z" }, { "not", "N AA T" },
    { "no", "N OW" }, { "yes", "Y EH S" }, { "ok", "OW K EY" }, { "okay", "OW K EY" },
    { "can", "K AE N" }, { "will", "W IH L" }, { "would", "W UH D" }, { "could", "K UH D" },
    { "should", "SH UH D" }, { "what", "W AH T" }, { "where", "W EH R" },
    { "when", "W EH N" }, { "who", "HH UW" }, { "why", "W AY" }, { "how", "HH AW" },
    { "all", "AO L" }, { "one", "W AH N" }, { "two", "T UW" }, { "three", "TH R IY" },
    { "four", "F AO R" }, { "five", "F AY V" }, { "six", "S IH K S" },
    { "seven", "S EH V AH N" }, { "eight", "EY T" }, { "nine", "N AY N" },
    { "zero", "Z IY R OW" }, { "ten", "T EH N" }, { "eleven", "IH L EH V AH N" },
    { "twelve", "T W EH L V" }, { "thirteen", "TH ER T IY N" }, { "fourteen", "F AO R T IY N" },
    { "fifteen", "F IH F T IY N" }, { "sixteen", "S IH K S T IY N" },
    { "seventeen", "S EH V AH N T IY N" }, { "eighteen", "EY T IY N" },
    { "nineteen", "N AY N T IY N" }, { "twenty", "T W EH N T IY" },
    { "thirty", "TH ER T IY" }, { "forty", "F AO R T IY" }, { "fifty", "F IH F T IY" },
    { "sixty", "S IH K S T IY" }, { "seventy", "S EH V AH N T IY" },
    { "eighty", "EY T IY" }, { "ninety", "N AY N T IY" },
    { "hundred", "HH AH N D R AH D" }, { "thousand", "TH AW Z AH N D" },
    /* OS & common interactive vocabulary */
    { "hello", "HH EH L OW" }, { "hi", "HH AY" }, { "welcome", "W EH L K AH M" },
    { "wrld", "W ER L D" }, { "world", "W ER L D" }, { "os", "OW EH S" },
    { "computer", "K AH M P Y UW T ER" }, { "system", "S IH S T AH M" },
    { "windows", "W IH N D OW Z" }, { "window", "W IH N D OW" },
    { "desktop", "D EH S K T AA P" }, { "start", "S T AA R T" },
    { "menu", "M EH N Y UW" }, { "file", "F AY L" }, { "files", "F AY L Z" },
    { "folder", "F OW L D ER" }, { "explorer", "IH K S P L AO R ER" },
    { "browser", "B R AW Z ER" }, { "internet", "IH N T ER N EH T" },
    { "notepad", "N OW T P AE D" }, { "wordpad", "W ER D P AE D" },
    { "paint", "P EY N T" }, { "calculator", "K AE L K Y AH L EY T ER" },
    { "media", "M IY D IY AH" }, { "player", "P L EY ER" },
    { "movie", "M UW V IY" }, { "maker", "M EY K ER" },
    { "music", "M Y UW Z IH K" }, { "video", "V IH D IY OW" },
    { "audio", "AO D IY OW" }, { "sound", "S AW N D" },
    { "speech", "S P IY CH" }, { "voice", "V OY S" }, { "text", "T EH K S T" },
    { "speak", "S P IY K" }, { "narrator", "N AE R EY T ER" },
    { "control", "K AH N T R OW L" }, { "panel", "P AE N AH L" },
    { "settings", "S EH T IH NG Z" }, { "theme", "TH IY M" },
    { "aero", "EH R OW" }, { "classic", "K L AE S IH K" },
    { "contrast", "K AA N T R AE S T" }, { "high", "HH AY" },
    { "dark", "D AA R K" }, { "light", "L AY T" }, { "blue", "B L UW" },
    { "white", "W AY T" }, { "black", "B L AE K" }, { "green", "G R IY N" },
    { "open", "OW P AH N" }, { "close", "K L OW Z" }, { "save", "S EY V" },
    { "delete", "D IH L IY T" }, { "search", "S ER CH" }, { "help", "HH EH L P" },
    { "ready", "R EH D IY" }, { "please", "P L IY Z" }, { "thank", "TH AE NG K" },
    { "thanks", "TH AE NG K S" }, { "error", "EH R ER" }, { "warning", "W AO R N IH NG" },
    { "complete", "K AH M P L IY T" }, { "done", "D AH N" },
    { "time", "T AY M" }, { "date", "D EY T" }, { "today", "T AH D EY" },
    { "clock", "K L AA K" }, { "memory", "M EH M ER IY" }, { "disk", "D IH S K" },
    { "network", "N EH T W ER K" }, { "connected", "K AH N EH K T IH D" },
    { "online", "AA N L AY N" }, { "offline", "AO F L AY N" },
    { "cpu", "S IY P IY Y UW" }, { "ram", "R AE M" }, { "usb", "Y UW EH S B IY" },
    { "pc", "P IY S IY" }, { "wav", "W EY V" }, { "mp3", "EH M P IY TH R IY" },
    { "good", "G UH D" }, { "morning", "M AO R N IH NG" }, { "afternoon", "AE F T ER N UW N" },
    { "evening", "IY V N IH NG" }, { "night", "N AY T" },
    { "people", "P IY P AH L" }, { "user", "Y UW Z ER" }, { "password", "P AE S W ER D" },
    { "login", "L AO G IH N" }, { "logoff", "L AO G AO F" },
    { "shutdown", "SH AH T D AW N" }, { "restart", "R IY S T AA R T" },
    { "sunday", "S AH N D EY" }, { "monday", "M AH N D EY" }, { "tuesday", "T UW Z D EY" },
    { "wednesday", "W EH N Z D EY" }, { "thursday", "TH ER Z D EY" },
    { "friday", "F R AY D EY" }, { "saturday", "S AE T ER D EY" },
    { "january", "JH AE N Y UW EH R IY" }, { "february", "F EH B Y UW EH R IY" },
    { "march", "M AA R CH" }, { "april", "EY P R AH L" }, { "may", "M EY" },
    { "june", "JH UW N" }, { "july", "JH UH L AY" }, { "august", "AO G AH S T" },
    { "september", "S EH P T EH M B ER" }, { "october", "AA K T OW B ER" },
    { "november", "N OW V EH M B ER" }, { "december", "D IH S EH M B ER" },
    { "am", "EY EH M" }, { "pm", "P IY EH M" },
    { "sam", "S AE M" }, { "anna", "AE N AH" }, { "mike", "M AY K" }, { "robot", "R OW B AA T" },
};

static const char *const letter_ph[26] = {
    "EY", "B IY", "S IY", "D IY", "IY", "EH F", "JH IY", "EY CH", "AY", "JH EY",
    "K EY", "EH L", "EH M", "EH N", "OW", "P IY", "K Y UW", "AA R", "EH S", "T IY",
    "Y UW", "V IY", "D AH B AH L Y UW", "EH K S", "W AY", "Z IY"
};

#define MAX_PHONEMES 1024
typedef struct {
    uint8_t id[MAX_PHONEMES];
    uint8_t stress[MAX_PHONEMES]; /* 0 normal, 1 stressed syllable, 2 rising question end */
    int n;
} ph_seq_t;

static void seq_add(ph_seq_t *q, uint8_t ph, uint8_t stress) {
    if (q->n < MAX_PHONEMES) { q->id[q->n] = ph; q->stress[q->n] = stress; q->n++; }
}

static int ph_from_sym(const char *s, int len) {
    for (int i = 0; i < PH_COUNT; i++) {
        if ((int)strlen(ph_tab[i].sym) == len && !strncasecmp(ph_tab[i].sym, s, len)) return i;
    }
    return -1;
}

static void seq_add_str(ph_seq_t *q, const char *syms, bool first_stress) {
    bool stressed = false;
    for (const char *p = syms; *p;) {
        while (*p == ' ') p++;
        if (!*p) break;
        const char *e = p;
        while (*e && *e != ' ') e++;
        int id = ph_from_sym(p, (int)(e - p));
        if (id >= 0) {
            uint8_t st = 0;
            if (first_stress && !stressed && (ph_tab[id].flags & PF_VOWEL)) { st = 1; stressed = true; }
            seq_add(q, (uint8_t)id, st);
        }
        p = e;
    }
}

static bool is_vowel_ch(char c) {
    return c == 'a' || c == 'e' || c == 'i' || c == 'o' || c == 'u' || c == 'y';
}

/* Rule-based English grapheme-to-phoneme fallback for words not in dict[]. */
static void word_to_phonemes(ph_seq_t *q, const char *w, int len) {
    char lw[64];
    if (len <= 0) return;
    if (len > 63) len = 63;
    bool all_upper = len >= 2 && len <= 4;
    bool has_vowel = false;
    for (int i = 0; i < len; i++) {
        char c = w[i];
        if (!(c >= 'A' && c <= 'Z')) all_upper = false;
        if (c >= 'A' && c <= 'Z') c += 32;
        lw[i] = c;
        if (is_vowel_ch(c)) has_vowel = true;
    }
    lw[len] = 0;

    /* 1. Built-in dictionary lookup */
    for (unsigned i = 0; i < ARRAY_LEN(dict); i++) {
        if (!strcmp(dict[i].word, lw)) { seq_add_str(q, dict[i].ph, true); return; }
    }
    /* 2. Short vowelless acronyms (e.g. "BMP", "PNG", "VGA", "HDD") spelled out */
    if (all_upper && !has_vowel) {
        for (int i = 0; i < len; i++) {
            if (lw[i] >= 'a' && lw[i] <= 'z') seq_add_str(q, letter_ph[lw[i] - 'a'], false);
        }
        return;
    }
    if (len == 1 && lw[0] >= 'a' && lw[0] <= 'z') {
        seq_add_str(q, letter_ph[lw[0] - 'a'], true);
        return;
    }

    /* Check silent trailing 'e' (makes preceding vowel long in CVCe patterns) */
    bool silent_e = len >= 3 && lw[len - 1] == 'e' && !is_vowel_ch(lw[len - 2]) &&
                    lw[len - 2] != 'l' && lw[len - 2] != 'r';
    int end = silent_e ? len - 1 : len;
    bool stressed = false;
    int i = 0;
    while (i < end) {
        char c = lw[i];
        char n1 = i + 1 < end ? lw[i + 1] : 0;
        char n2 = i + 2 < end ? lw[i + 2] : 0;
        char n3 = i + 3 < end ? lw[i + 3] : 0;

        /* Common multi-letter suffixes & trigraphs */
        if (c == 't' && n1 == 'i' && n2 == 'o' && n3 == 'n') { seq_add(q, PH_SH, 0); seq_add(q, PH_AH, 0); seq_add(q, PH_N, 0); i += 4; continue; }
        if (c == 's' && n1 == 'i' && n2 == 'o' && n3 == 'n') { seq_add(q, PH_ZH, 0); seq_add(q, PH_AH, 0); seq_add(q, PH_N, 0); i += 4; continue; }
        if (c == 'i' && n1 == 'g' && n2 == 'h') { seq_add(q, PH_AY, !stressed); stressed = true; i += 3; continue; }
        if (c == 'i' && n1 == 'n' && n2 == 'g' && i + 3 == end) { seq_add(q, PH_IH, 0); seq_add(q, PH_NG, 0); i += 3; continue; }
        if (c == 't' && n1 == 'c' && n2 == 'h') { seq_add(q, PH_CH, 0); i += 3; continue; }

        /* Digraph consonants */
        if (c == 's' && n1 == 'h') { seq_add(q, PH_SH, 0); i += 2; continue; }
        if (c == 'c' && n1 == 'h') { seq_add(q, PH_CH, 0); i += 2; continue; }
        if (c == 't' && n1 == 'h') { seq_add(q, i == 0 && (n2 == 'e' || n2 == 'a' || n2 == 'i' || n2 == 'o') ? PH_DH : PH_TH, 0); i += 2; continue; }
        if (c == 'p' && n1 == 'h') { seq_add(q, PH_F, 0); i += 2; continue; }
        if (c == 'w' && n1 == 'h') { seq_add(q, PH_W, 0); i += 2; continue; }
        if (c == 'n' && n1 == 'g') { seq_add(q, PH_NG, 0); i += 2; continue; }
        if (c == 'c' && n1 == 'k') { seq_add(q, PH_K, 0); i += 2; continue; }
        if (c == 'q' && n1 == 'u') { seq_add(q, PH_K, 0); seq_add(q, PH_W, 0); i += 2; continue; }
        if (c == 'k' && n1 == 'n' && i == 0) { seq_add(q, PH_N, 0); i += 2; continue; }
        if (c == 'w' && n1 == 'r' && i == 0) { seq_add(q, PH_R, 0); i += 2; continue; }

        /* Digraph vowels */
        uint8_t st = !stressed ? 1 : 0;
        if (c == 'e' && n1 == 'e') { seq_add(q, PH_IY, st); stressed = true; i += 2; continue; }
        if (c == 'e' && n1 == 'a') { seq_add(q, PH_IY, st); stressed = true; i += 2; continue; }
        if (c == 'o' && n1 == 'o') { seq_add(q, (n2 == 'k' || n2 == 'd') ? PH_UH : PH_UW, st); stressed = true; i += 2; continue; }
        if (c == 'a' && (n1 == 'i' || n1 == 'y')) { seq_add(q, PH_EY, st); stressed = true; i += 2; continue; }
        if (c == 'o' && (n1 == 'i' || n1 == 'y')) { seq_add(q, PH_OY, st); stressed = true; i += 2; continue; }
        if (c == 'o' && n1 == 'u') { seq_add(q, PH_AW, st); stressed = true; i += 2; continue; }
        if (c == 'o' && n1 == 'w') { seq_add(q, i + 2 == end ? PH_OW : PH_AW, st); stressed = true; i += 2; continue; }
        if (c == 'o' && n1 == 'a') { seq_add(q, PH_OW, st); stressed = true; i += 2; continue; }
        if (c == 'a' && (n1 == 'u' || n1 == 'w')) { seq_add(q, PH_AO, st); stressed = true; i += 2; continue; }
        if (c == 'i' && n1 == 'e') { seq_add(q, i + 2 == end ? PH_AY : PH_IY, st); stressed = true; i += 2; continue; }
        if (c == 'e' && n1 == 'w') { seq_add(q, PH_UW, st); stressed = true; i += 2; continue; }
        /* R-controlled vowels */
        if ((c == 'e' || c == 'i' || c == 'u') && n1 == 'r' && !is_vowel_ch(n2)) { seq_add(q, PH_ER, st); stressed = true; i += 2; continue; }
        if (c == 'a' && n1 == 'r' && !is_vowel_ch(n2)) { seq_add(q, PH_AA, st); seq_add(q, PH_R, 0); stressed = true; i += 2; continue; }
        if (c == 'o' && n1 == 'r' && !is_vowel_ch(n2)) { seq_add(q, PH_AO, st); seq_add(q, PH_R, 0); stressed = true; i += 2; continue; }

        /* Skip duplicate consonants */
        if (c == n1 && !is_vowel_ch(c)) { i++; continue; }

        /* Long vowel before silent final e */
        bool long_v = silent_e && i == end - 2;
        switch (c) {
        case 'a': seq_add(q, long_v ? PH_EY : (n1 == 'l' && n2 == 'l' ? PH_AO : PH_AE), st); stressed = true; break;
        case 'e': seq_add(q, long_v ? PH_IY : (i + 1 == end && len <= 3 ? PH_IY : PH_EH), st); stressed = true; break;
        case 'i': seq_add(q, long_v ? PH_AY : PH_IH, st); stressed = true; break;
        case 'o': seq_add(q, long_v || i + 1 == end ? PH_OW : PH_AA, st); stressed = true; break;
        case 'u': seq_add(q, long_v ? PH_UW : PH_AH, st); stressed = true; break;
        case 'y':
            if (i == 0) seq_add(q, PH_Y, 0);
            else { seq_add(q, i + 1 == end && len <= 3 ? PH_AY : PH_IY, st); stressed = true; }
            break;
        case 'b': seq_add(q, PH_B, 0); break;
        case 'c': seq_add(q, (n1 == 'e' || n1 == 'i' || n1 == 'y') ? PH_S : PH_K, 0); break;
        case 'd': seq_add(q, PH_D, 0); break;
        case 'f': seq_add(q, PH_F, 0); break;
        case 'g': seq_add(q, (n1 == 'e' || n1 == 'i' || n1 == 'y') ? PH_JH : PH_G, 0); break;
        case 'h': seq_add(q, PH_HH, 0); break;
        case 'j': seq_add(q, PH_JH, 0); break;
        case 'k': seq_add(q, PH_K, 0); break;
        case 'l': seq_add(q, PH_L, 0); break;
        case 'm': seq_add(q, PH_M, 0); break;
        case 'n': seq_add(q, PH_N, 0); break;
        case 'p': seq_add(q, PH_P, 0); break;
        case 'q': seq_add(q, PH_K, 0); break;
        case 'r': seq_add(q, PH_R, 0); break;
        case 's': seq_add(q, (i > 0 && i + 1 == end && (is_vowel_ch(lw[i - 1]) || lw[i - 1] == 'd' || lw[i - 1] == 'g' || lw[i - 1] == 'l' || lw[i - 1] == 'm' || lw[i - 1] == 'n' || lw[i - 1] == 'r')) ? PH_Z : PH_S, 0); break;
        case 't': seq_add(q, PH_T, 0); break;
        case 'v': seq_add(q, PH_V, 0); break;
        case 'w': seq_add(q, PH_W, 0); break;
        case 'x': seq_add(q, PH_K, 0); seq_add(q, PH_S, 0); break;
        case 'z': seq_add(q, PH_Z, 0); break;
        default: break;
        }
        i++;
    }
}

static void number_to_phonemes(ph_seq_t *q, uint32_t v) {
    static const char *const ones[] = {
        "zero", "one", "two", "three", "four", "five", "six", "seven", "eight", "nine",
        "ten", "eleven", "twelve", "thirteen", "fourteen", "fifteen", "sixteen", "seventeen", "eighteen", "nineteen"
    };
    static const char *const tens[] = { "", "", "twenty", "thirty", "forty", "fifty", "sixty", "seventy", "eighty", "ninety" };
    if (v >= 10000) {
        char buf[16];
        snprintf(buf, sizeof buf, "%u", v);
        for (const char *p = buf; *p; p++) {
            word_to_phonemes(q, ones[*p - '0'], (int)strlen(ones[*p - '0']));
            seq_add(q, PH_SIL, 0);
        }
        return;
    }
    if (v >= 1000) {
        uint32_t th = v / 1000;
        word_to_phonemes(q, ones[th], (int)strlen(ones[th]));
        word_to_phonemes(q, "thousand", 8);
        v %= 1000;
        if (!v) return;
    }
    if (v >= 100) {
        uint32_t h = v / 100;
        word_to_phonemes(q, ones[h], (int)strlen(ones[h]));
        word_to_phonemes(q, "hundred", 7);
        v %= 100;
        if (!v) return;
    }
    if (v >= 20) {
        word_to_phonemes(q, tens[v / 10], (int)strlen(tens[v / 10]));
        if (v % 10) word_to_phonemes(q, ones[v % 10], (int)strlen(ones[v % 10]));
    } else {
        word_to_phonemes(q, ones[v], (int)strlen(ones[v]));
    }
}

static void text_to_phonemes(ph_seq_t *q, const char *text) {
    q->n = 0;
    if (!text) return;
    const char *p = text;
    while (*p && q->n < MAX_PHONEMES - 8) {
        unsigned char ch = (unsigned char)*p;
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')) {
            const char *s = p;
            while ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || *p == '\'') p++;
            word_to_phonemes(q, s, (int)(p - s));
            seq_add(q, PH_SIL, 0);
        } else if (ch >= '0' && ch <= '9') {
            uint32_t v = 0;
            int digits = 0;
            while (*p >= '0' && *p <= '9') {
                if (digits < 9) v = v * 10 + (uint32_t)(*p - '0');
                digits++; p++;
            }
            number_to_phonemes(q, v);
            seq_add(q, PH_SIL, 0);
        } else if (ch == '?' || ch == '!' || ch == '.' || ch == ',' || ch == ';' || ch == ':' || ch == '\n') {
            if (ch == '?' && q->n > 0) {
                /* Mark the last few phonemes with rising intonation for questions. */
                for (int k = MAX(0, q->n - 4); k < q->n; k++) q->stress[k] = 2;
            }
            seq_add(q, ch == ',' || ch == ':' || ch == ';' ? PH_SIL : PH_PAU, 0);
            p++;
        } else {
            p++;
        }
    }
}

int tts_phonemes(const char *text, char *out, int cap) {
    if (out && cap > 0) out[0] = 0;
    ph_seq_t *q = kzalloc(sizeof *q);
    if (!q) return 0;
    text_to_phonemes(q, text);
    int n = q->n;
    if (out && cap > 1) {
        int o = 0;
        for (int i = 0; i < q->n && o < cap - 5; i++) {
            if (q->id[i] == PH_SIL) {
                if (o > 0 && out[o - 1] != ' ') out[o++] = ' ';
                continue;
            }
            if (q->id[i] == PH_PAU) {
                o += snprintf(out + o, cap - o, ". ");
                continue;
            }
            o += snprintf(out + o, cap - o, "%s ", ph_tab[q->id[i]].sym);
        }
        if (o > 0 && out[o - 1] == ' ') o--;
        out[o] = 0;
    }
    kfree(q);
    return n;
}

/* ---------------- 3-formant speech synthesizer ---------------- */
typedef struct {
    double a1, a2, gain;
    double y1, y2;
} res_t;

static void res_set(res_t *r, double freq, double bw, double sr) {
    if (freq < 60.0) freq = 60.0;
    if (freq > sr * 0.45) freq = sr * 0.45;
    if (bw < 30.0) bw = 30.0;
    double rad = tts_exp(-TTS_PI * bw / sr);
    r->a2 = -(rad * rad);
    r->a1 = 2.0 * rad * tts_cos(TTS_TWO_PI * freq / sr);
    r->gain = 1.0 - r->a1 - r->a2;
}

static inline double res_step(res_t *r, double x) {
    double y = r->gain * x + r->a1 * r->y1 + r->a2 * r->y2;
    r->y2 = r->y1;
    r->y1 = y;
    return y;
}

sound_t *tts_synthesize(const char *text, const tts_opts_t *opts, int sample_rate) {
    if (!text || !*text) return NULL;
    tts_opts_t o = opts ? *opts : tts_settings;
    o.voice = CLAMP(o.voice, 0, TTS_VOICE_COUNT - 1);
    o.rate = CLAMP(o.rate, 50, 200);
    o.pitch = CLAMP(o.pitch, 50, 200);
    o.volume = CLAMP(o.volume, 0, 100);
    if (sample_rate <= 0) sample_rate = audio_rate();
    if (sample_rate < 8000 || sample_rate > 96000) sample_rate = 48000;

    ph_seq_t *q = kzalloc(sizeof *q);
    if (!q) return NULL;
    text_to_phonemes(q, text);
    if (q->n == 0) { kfree(q); return NULL; }

    /* Voice profile: base fundamental frequency (F0) and vocal-tract scale */
    double base_f0 = 120.0, tract = 1.0;
    bool monotone = false;
    switch (o.voice) {
    case TTS_VOICE_ANNA:  base_f0 = 188.0; tract = 1.15; break;
    case TTS_VOICE_MIKE:  base_f0 =  92.0; tract = 0.91; break;
    case TTS_VOICE_ROBOT: base_f0 = 115.0; tract = 1.00; monotone = true; break;
    default:              base_f0 = 122.0; tract = 1.00; break;
    }
    base_f0 = base_f0 * (double)o.pitch / 100.0;
    if (base_f0 < 55.0) base_f0 = 55.0;
    if (base_f0 > 380.0) base_f0 = 380.0;

    /* Compute total frames (cap at 30 seconds to guard kernel heap). */
    uint32_t total_frames = 0;
    uint32_t max_frames = (uint32_t)sample_rate * 30u;
    for (int i = 0; i < q->n; i++) {
        uint32_t ms = (uint32_t)ph_tab[q->id[i]].ms * 100u / (uint32_t)o.rate;
        if (q->stress[i] == 1) ms = ms * 115u / 100u;
        if (ms < 18) ms = 18;
        uint32_t nf = (uint32_t)((uint64_t)ms * (uint32_t)sample_rate / 1000u);
        if (total_frames + nf > max_frames) { q->n = i; break; }
        total_frames += nf;
    }
    if (total_frames < 64) { kfree(q); return NULL; }

    sound_t *snd = kzalloc(sizeof *snd);
    if (!snd) { kfree(q); return NULL; }
    snd->pcm = kmalloc((size_t)total_frames * 4);
    if (!snd->pcm) { kfree(snd); kfree(q); return NULL; }
    snd->frames = total_frames;

    res_t r1 = { 0 }, r2 = { 0 }, r3 = { 0 }, rfr = { 0 };
    double sr = (double)sample_rate;
    double phase = 0.0;
    double cur_f1 = 450.0, cur_f2 = 1400.0, cur_f3 = 2450.0;
    double cur_b1 = 80.0, cur_b2 = 110.0, cur_b3 = 170.0;
    double cur_v = 0.0, cur_n = 0.0, cur_frhz = 3200.0;
    double prev_glottal = 0.0;
    uint32_t lfsr = 0xACE1u;
    double vol_scale = (double)o.volume / 100.0 * 14500.0;

    uint32_t out_pos = 0;
    uint32_t upd_step = MAX(1u, (uint32_t)sample_rate / 400u); /* update filter coeffs every ~2.5 ms */

    for (int pi = 0; pi < q->n && out_pos < total_frames; pi++) {
        const ph_desc_t *pd = &ph_tab[q->id[pi]];
        uint32_t ms = (uint32_t)pd->ms * 100u / (uint32_t)o.rate;
        if (q->stress[pi] == 1) ms = ms * 115u / 100u;
        if (ms < 18) ms = 18;
        uint32_t seg = (uint32_t)((uint64_t)ms * (uint32_t)sample_rate / 1000u);
        if (out_pos + seg > total_frames) seg = total_frames - out_pos;

        double f1a = pd->f1 * tract, f2a = pd->f2 * tract, f3a = pd->f3 * tract;
        double f1b = pd->f1_end ? pd->f1_end * tract : f1a;
        double f2b = pd->f2_end ? pd->f2_end * tract : f2a;
        double b1t = pd->b1, b2t = pd->b2, b3t = pd->b3;
        double frhzt = pd->fric_hz ? (double)pd->fric_hz * (0.7 + 0.3 * tract) : 3200.0;
        double vt = (double)pd->voice / 100.0;
        double nt = (double)pd->fric / 100.0;
        bool is_stop = (pd->flags & PF_STOP) != 0;

        for (uint32_t s = 0; s < seg; s++) {
            double frac = (double)s / (double)MAX(1u, seg);
            double tf1 = f1a + (f1b - f1a) * frac;
            double tf2 = f2a + (f2b - f2a) * frac;
            double tv = vt, tn = nt;

            /* Stops: quiet closure for first 58%, crisp release burst + aspiration in last 42% */
            if (is_stop) {
                if (frac < 0.58) {
                    tv = vt * 0.22;
                    tn = 0.0;
                } else {
                    double bf = (frac - 0.58) / 0.42;
                    tn = nt * (1.35 - 0.85 * bf);
                    tv = vt * (0.35 + 0.65 * bf);
                }
            }

            /* Coarticulation smoothing + periodic biquad coefficient update */
            if ((s % upd_step) == 0) {
                double alpha = (q->id[pi] == PH_SIL || q->id[pi] == PH_PAU) ? 0.35 : 0.28;
                cur_f1 += (tf1 - cur_f1) * alpha;
                cur_f2 += (tf2 - cur_f2) * alpha;
                cur_f3 += (f3a - cur_f3) * alpha;
                cur_b1 += (b1t - cur_b1) * alpha;
                cur_b2 += (b2t - cur_b2) * alpha;
                cur_b3 += (b3t - cur_b3) * alpha;
                cur_frhz += (frhzt - cur_frhz) * 0.45;
                cur_v += (tv - cur_v) * 0.32;
                cur_n += (tn - cur_n) * 0.35;
                res_set(&r1, cur_f1, cur_b1, sr);
                res_set(&r2, cur_f2, cur_b2, sr);
                res_set(&r3, cur_f3, cur_b3, sr);
                res_set(&rfr, cur_frhz, 650.0, sr);
            }

            /* Pitch contour: gentle phrase declination, stressed lift, question rise */
            double f0 = base_f0;
            if (!monotone) {
                double progress = (double)out_pos / (double)total_frames;
                f0 *= (1.06 - 0.14 * progress);
                if (q->stress[pi] == 1) f0 *= 1.09;
                else if (q->stress[pi] == 2) f0 *= (1.0 + 0.20 * frac);
            }

            /* Rosenberg-style smooth glottal pulse (rich warm harmonics, low buzz) */
            phase += f0 / sr;
            if (phase >= 1.0) phase -= 1.0;
            double g = 0.0;
            if (phase < 0.40) {
                double u = phase / 0.40;
                g = 0.5 * (1.0 - tts_cos(TTS_PI * u));
            } else if (phase < 0.56) {
                double u = (phase - 0.40) / 0.16;
                g = tts_cos(0.5 * TTS_PI * u);
            }
            /* Lip radiation differentiation (high-pass pre-emphasis) */
            double glottal = (g - prev_glottal) * 6.5;
            prev_glottal = g;

            /* LFSR white noise for fricatives & stop bursts */
            lfsr = (lfsr >> 1) ^ (-(lfsr & 1u) & 0xB400u);
            double noise = ((double)(int)(lfsr & 0xFFFFu) / 32768.0) - 1.0;

            double v_src = glottal * cur_v;
            double sig = res_step(&r1, v_src) * 0.56
                       + res_step(&r2, v_src) * 0.34
                       + res_step(&r3, v_src) * 0.16
                       + res_step(&rfr, noise * cur_n) * 0.52;

            /* Gentle soft-clipping limiter */
            if (sig > 1.2) sig = 1.2 + (sig - 1.2) * 0.2;
            else if (sig < -1.2) sig = -1.2 + (sig + 1.2) * 0.2;

            /* 10 ms fade-in / fade-out at utterance ends to avoid speaker click */
            double env = 1.0;
            uint32_t edge = (uint32_t)sample_rate / 100u;
            if (out_pos < edge) env = (double)out_pos / (double)edge;
            else if (total_frames - out_pos < edge) env = (double)(total_frames - out_pos) / (double)edge;

            int32_t samp = (int32_t)(sig * env * vol_scale);
            int16_t pcm16 = (int16_t)CLAMP(samp, -32767, 32767);
            snd->pcm[out_pos * 2] = pcm16;
            snd->pcm[out_pos * 2 + 1] = pcm16;
            out_pos++;
        }
    }
    snd->frames = out_pos;
    kfree(q);
    return snd;
}

/* ---------------- asynchronous playback & WAV export ---------------- */
static sound_t *active_snd;
static int active_voice = -1;

void tts_stop(void) {
    if (active_voice >= 0 && active_snd) audio_voice_stop(active_voice, active_snd);
    active_voice = -1;
    if (active_snd) { sound_free(active_snd); active_snd = NULL; }
}

bool tts_speaking(void) {
    if (active_voice >= 0 && active_snd && audio_voice_active(active_voice, active_snd)) return true;
    if (active_snd) { active_voice = -1; sound_free(active_snd); active_snd = NULL; }
    return false;
}

bool tts_speak(const char *text, const tts_opts_t *opts) {
    if (!text || !*text) return false;
    tts_stop();
    if (!audio_present()) return false;
    sound_t *s = tts_synthesize(text, opts, audio_rate());
    if (!s) return false;
    int v = audio_play(s);
    if (v < 0) { sound_free(s); return false; }
    active_snd = s;
    active_voice = v;
    return true;
}

static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

bool tts_save_wav(const char *path, const char *text, const tts_opts_t *opts) {
    if (!path || !*path || !text || !*text) return false;
    int rate = 44100;
    sound_t *s = tts_synthesize(text, opts, rate);
    if (!s || !s->frames) { sound_free(s); return false; }
    uint32_t data_bytes = s->frames * 4u;
    uint8_t *wav = kmalloc(44u + data_bytes);
    if (!wav) { sound_free(s); return false; }
    memcpy(wav + 0, "RIFF", 4); wr32(wav + 4, 36u + data_bytes);
    memcpy(wav + 8, "WAVEfmt ", 8);
    wr32(wav + 16, 16u); wr16(wav + 20, 1u); wr16(wav + 22, 2u);
    wr32(wav + 24, (uint32_t)rate); wr32(wav + 28, (uint32_t)rate * 4u);
    wr16(wav + 32, 4u); wr16(wav + 34, 16u);
    memcpy(wav + 36, "data", 4); wr32(wav + 40, data_bytes);
    memcpy(wav + 44, s->pcm, data_bytes);
    bool ok = vfs_write_file(path, wav, 44u + data_bytes) != NULL;
    kfree(wav);
    sound_free(s);
    return ok;
}

void tts_narrate(const char *text) {
    if (!tts_narrator || !text || !*text) return;
    tts_speak(text, &tts_settings);
}
