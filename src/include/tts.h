#ifndef TTS_H
#define TTS_H
/* Text-to-Speech (TTS): native freestanding formant speech synthesizer.
 * Converts English text to phonemes and synthesizes 16-bit stereo PCM audio
 * played through the kernel mixer (audio_play) or exported as WAV. */
#include "audio.h"

enum {
    TTS_VOICE_SAM,          /* default male voice (120 Hz) */
    TTS_VOICE_ANNA,         /* higher/brighter voice (185 Hz) */
    TTS_VOICE_MIKE,         /* deep baritone voice (92 Hz) */
    TTS_VOICE_ROBOT,        /* monotone robotic voice (115 Hz) */
    TTS_VOICE_COUNT
};

typedef struct {
    int voice;              /* TTS_VOICE_* */
    int rate;               /* speaking speed percent: 50..200 (default 100) */
    int pitch;              /* pitch percent: 50..200 (default 100) */
    int volume;             /* output volume percent: 0..100 (default 90) */
} tts_opts_t;

extern tts_opts_t tts_settings;
extern bool tts_narrator;   /* read focused window titles aloud */

int tts_voice_count(void);
const char *tts_voice_name(int voice);

/* Convert text into a readable phoneme string (returns phoneme count). */
int tts_phonemes(const char *text, char *out, int cap);

/* Synthesize stereo 16-bit PCM at sample_rate (or audio_rate() if <= 0).
 * Caller owns the returned sound_t and must free it with sound_free(). */
sound_t *tts_synthesize(const char *text, const tts_opts_t *opts, int sample_rate);

/* Speak text asynchronously through the audio mixer (replaces current speech). */
bool tts_speak(const char *text, const tts_opts_t *opts);
void tts_stop(void);
bool tts_speaking(void);

/* Export synthesized speech directly to a standard 16-bit stereo PCM WAV file. */
bool tts_save_wav(const char *path, const char *text, const tts_opts_t *opts);

/* Narrator helper: announces a UI label when tts_narrator is enabled. */
void tts_narrate(const char *text);

#endif
