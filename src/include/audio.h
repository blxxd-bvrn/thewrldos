#ifndef AUDIO_H
#define AUDIO_H
#include "kernel.h"

/* decoded sound: the mixer's rate (audio_rate()), 16-bit, stereo interleaved */
typedef struct { int16_t *pcm; uint32_t frames; } sound_t;

void audio_init(void);
void audio_rescan(void);                        /* re-scan the bus / refresh the endpoint list */
void audio_realtek_manual(bool on);             /* Realtek codec "manual mode" tickbox */
bool audio_present(void);
const char *audio_device_name(void);
const char *audio_controller_name(void);    /* HDA (virtual) when the kernel emulates one */
int audio_device_count(void);               /* playback endpoints the Sound page lists */
const char *audio_device_entry(int i);
bool audio_device_is_idle(int i);          /* a USB audio device listed but not playing yet */
int audio_device_active(void);
void audio_device_select(int i);            /* makes endpoint i the default */
void audio_diag(char *buf, int cap);        /* device, codec route, whether playback advances */
int audio_play(const sound_t *s);           /* voice number, or -1 */
int audio_play_volume(const sound_t *s, int volume);  /* volume 0..100 for this voice */
void audio_voice_volume(int v, const sound_t *s, int volume);
/* a stream of 16-bit stereo frames at audio_rate(), written as it is produced (/dev/dsp) */
int audio_stream_open(void);                 /* -1: no sound device */
int audio_stream_write(int id, const int16_t *pcm, int frames);   /* frames taken (what fits) */
int audio_stream_room(int id);               /* frames that would fit now */
int audio_stream_queued(int id);             /* frames written and not yet heard */
void audio_stream_close(int id);
void audio_stop_all(void);
int audio_rate(void);                        /* frames per second of a sound_t */
bool audio_voice_active(int v, const sound_t *s);
uint32_t audio_voice_position(int v, const sound_t *s);  /* frame being heard */
void audio_voice_seek(int v, const sound_t *s, uint32_t frame);
void audio_voice_pause(int v, const sound_t *s, bool paused);
void audio_voice_stop(int v, const sound_t *s);
bool audio_busy(void);
extern int audio_volume;                    /* 0..100 */
extern bool audio_muted;

/* The default format (Sound page, saved in wrld.ini): the sample rate and bit
 * depth the output plays. HD Audio and USB audio take it where the hardware
 * can, and the nearest format they have otherwise; the other cards keep their
 * one format. The mixer follows the rate the output ends up with. */
#define AUDIO_FMT_NRATES 9
#define AUDIO_FMT_NBITS 3
extern const int audio_fmt_rates[AUDIO_FMT_NRATES];   /* 8000 .. 96000 Hz */
extern const int audio_fmt_depths[AUDIO_FMT_NBITS];   /* 8, 16, 24 */
extern int audio_fmt_rate, audio_fmt_bits;
void audio_format_apply(void);              /* reconfigure the output for audio_fmt_* */
void audio_format_current(int *rate, int *bits);   /* what the output plays now */
const char *audio_format_note(void);        /* "" or why the output plays another format */
const char *audio_usb_problem(void);        /* "" or why a USB audio device is not playing */
const char *audio_device_key(void);         /* the selected endpoint, for wrld.ini */
void audio_device_select_key(const char *key);

/* a sound file in memory (WAV, AIFF, .au, FLAC, MP3, Ogg Vorbis), resampled for audio_play;
 * ext is a hint for formats without a signature and may be NULL */
sound_t *sound_load(const uint8_t *data, uint32_t len, const char *ext, char *err, int errcap);
void sound_free(sound_t *s);

/* files and system sounds */
#define SOUND_STARTUP  "C:\\WRLD\\Media\\WRLD Startup.flac"
#define SOUND_SHUTDOWN "C:\\WRLD\\Media\\WRLD Shutdown.flac"
extern bool system_sounds;                  /* play startup / shutdown sounds */
bool audio_play_file(const char *path, char *err, int errcap);
void audio_wait(uint32_t max_ms);           /* until everything has finished playing */

/* a USB audio device became the output (called by the USB audio driver) */
void audio_usb_ready(int rate, const char *name);
void audio_usb_seen(const char *name);      /* an audio device found but not playing, for the list */
void audio_usb_gone(void);                  /* the USB device was unplugged */
const char *audio_hint(void);               /* "" or advice about the sound card (not HD Audio, not playing) */
const char *audio_summary(void);            /* one line for the log-on screen */
/* pull mixed audio for the USB isochronous stream; 48 kHz, stereo interleaved */
int audio_usb_pull(int16_t *out, int frames);
#endif
