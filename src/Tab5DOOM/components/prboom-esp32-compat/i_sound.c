/*
 * Sound for the M5Stack Tab5 port of PrBoom.
 *
 * Sound effects: the DMX lumps of the WAD (8-bit unsigned PCM, 11025 Hz for most), mixed in
 * software with the volume and stereo separation the engine asks for, as PrBoom's SDL
 * backend does. Music: the MUS lumps converted to MIDI and played by the OPL2 synth taken
 * from retro-go's prboom-go (itself from PrBoom+ and Chocolate Doom), with the instruments
 * of the WAD's GENMIDI lump.
 *
 * Output: the Tab5's ES8388 through the BSP, at 48 kHz / 16 bit / stereo, the setup of
 * M5Stack's own demo and the only one this BSP was tried with. The mixer and the synth run
 * at half that rate and every frame is written twice: Doom's samples are at 11 kHz, and the
 * OPL emulation costs in proportion to its rate.
 *
 * Everything is rendered by one task on core 1 (the game runs on core 0), started before
 * the engine (tab5_sound_hw_init). The engine's calls and that task share `snd_lock`.
 *
 * This program is free software; you can redistribute it and/or modify it under the terms
 * of the GNU General Public License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#include "config.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "z_zone.h"
#include "m_swap.h"
#include "i_sound.h"
#include "m_argv.h"
#include "m_misc.h"
#include "w_wad.h"
#include "lprintf.h"
#include "s_sound.h"
#include "sounds.h"
#include "doomdef.h"
#include "doomstat.h"
#include "doomtype.h"
#include "d_main.h"
#include "mus2mid.h"
#include "oplplayer.h"

/* After the engine's headers: doomtype.h declares false and true as an enum, which
 * cannot follow <stdbool.h>. */
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "bsp/m5stack_tab5.h"
#include "tab5_sound.h"

#define MIX_RATE        24000                /* mixer and synth */
#define OUT_REPEAT      2                    /* 48 kHz at the codec */
#define MIX_FRAMES      480                  /* 20 ms per pass */
#define MAX_CHANNELS    32                   /* snd_channels goes up to 32 (m_misc.c) */
#define SFX_HEADER      8                    /* format, rate, sample count */
#define SFX_PADDING     16                   /* DMX pads both ends of the samples */
#define VOLUME_STEPS    10                   /* speaker level: 0 (muted) .. 10 */
#define VOLUME_PER_STEP 10                   /* codec volume per step, 0..100; the game's sliders do the rest */

static const char *TAG = "doom_sound";

/* -1 = autodetect in the defaults table (m_misc.c): any non-zero value enables. */
int snd_card = 1;
int mus_card = 1;
int snd_samplerate = MIX_RATE;

typedef struct {
    const uint8_t *data;    /* first sample; NULL when the channel is free */
    uint32_t length;        /* samples */
    uint32_t pos;           /* 16.16 */
    uint32_t step;          /* 16.16, source samples per mixed frame */
    int left;               /* 0..127 */
    int right;
} mix_channel_t;

static mix_channel_t channels[MAX_CHANNELS];
static const uint8_t *sfx_lump[NUMSFX];     /* locked lumps, kept for the whole run */
static uint32_t sfx_lump_len[NUMSFX];

static SemaphoreHandle_t snd_lock;
static bsp_codec_config_t *codec;
static bool hw_ready;       /* codec and task up */
/* Speaker level, 0..VOLUME_STEPS, from the - and + keys. 0 at every boot: the board may be
 * switched on where sound is not welcome. At 0 the codec is muted and gets only zeros. */
static volatile int speaker_level;
static volatile bool held_silent;   /* tablet face down: zeros, whatever the level */
static bool sound_ready;    /* engine side initialised */
static bool music_ready;
static bool music_playing;

static int16_t music_buf[MIX_FRAMES * 2];
static int16_t out_buf[MIX_FRAMES * OUT_REPEAT * 2];

static inline int16_t clamp16(int v)
{
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

/* PrBoom's SDL backend: quadratic panning, separation 0..255 with 128 in the middle. */
static void set_params(mix_channel_t *c, int volume, int separation)
{
    int left;
    int right;

    if (volume < 0) volume = 0;
    if (volume > 127) volume = 127;
    separation += 1;
    left = volume - ((volume * separation * separation) >> 16);
    separation -= 257;
    right = volume - ((volume * separation * separation) >> 16);
    c->left = left < 0 ? 0 : (left > 127 ? 127 : left);
    c->right = right < 0 ? 0 : (right > 127 ? 127 : right);
}

static void mix_pass(void)
{
    bool music = music_ready && music_playing && snd_MusicVolume > 0;

    if (music) {
        opl_synth_player.render(music_buf, MIX_FRAMES);
    } else {
        memset(music_buf, 0, sizeof(music_buf));
    }

    for (int i = 0; i < MIX_FRAMES; i++) {
        int left = music_buf[2 * i];
        int right = music_buf[2 * i + 1];

        for (int ch = 0; ch < MAX_CHANNELS; ch++) {
            mix_channel_t *c = &channels[ch];
            if (!c->data) {
                continue;
            }
            uint32_t index = c->pos >> 16;
            if (index >= c->length) {
                c->data = NULL;
                continue;
            }
            /* -128..127 times 0..127, doubled: one sound at full volume is a full-scale
             * signal, as with the SDL backend's lookup table. */
            int sample = (int)c->data[index] - 128;
            left += (sample * c->left) << 1;
            right += (sample * c->right) << 1;
            c->pos += c->step;
        }

        int16_t l = clamp16(left);
        int16_t r = clamp16(right);
        for (int k = 0; k < OUT_REPEAT; k++) {
            out_buf[(i * OUT_REPEAT + k) * 2] = l;
            out_buf[(i * OUT_REPEAT + k) * 2 + 1] = r;
        }
    }
}

/* Peak of the mixed signal over METER_PASSES passes (5 s), logged when it is not silence:
 * proof in the serial log that sound is produced, even in a muted build. */
#define METER_PASSES    250

static void meter_pass(void)
{
    static int peak;
    static int passes;
    static int busy_passes;   /* passes with at least one sound effect playing */

    bool busy = false;
    for (int ch = 0; ch < MAX_CHANNELS; ch++) {
        if (channels[ch].data) {
            busy = true;
            break;
        }
    }
    busy_passes += busy;
    for (int i = 0; i < MIX_FRAMES * OUT_REPEAT * 2; i += OUT_REPEAT * 2) {
        int v = abs(out_buf[i]);
        if (v > peak) peak = v;
    }
    if (++passes == METER_PASSES) {
        if (peak > 0) {
            ESP_LOGI(TAG, "level: peak %d/32767, music %s, effects in %d/%d passes%s", peak,
                     music_playing ? "on" : "off", busy_passes, passes,
#ifdef TAB5_SOUND_MUTE
                     " (muted build: speaker gets silence)"
#else
                     ""
#endif
                     );
        }
        peak = 0;
        passes = 0;
        busy_passes = 0;
    }
}

static void sound_task(void *arg)
{
    bool write_failed = false;

    (void)arg;
    for (;;) {
        size_t written = 0;

        xSemaphoreTake(snd_lock, portMAX_DELAY);
        mix_pass();
        meter_pass();
        xSemaphoreGive(snd_lock);
        if (speaker_level == 0 || held_silent) {
            memset(out_buf, 0, sizeof(out_buf));
        }

        /* Blocks until the I2S driver has room: this is what paces the task. */
        esp_err_t err = codec->i2s_write(out_buf, sizeof(out_buf), &written, portMAX_DELAY);
        if (err != ESP_OK) {
            if (!write_failed) {
                ESP_LOGE(TAG, "codec write failed (%s); sound stays silent", esp_err_to_name(err));
                write_failed = true;
            }
            /* Never spin: without the driver's back-pressure this loop would starve core 1. */
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
}

void I_UpdateSoundParams(int handle, int volume, int seperation, int pitch)
{
    (void)pitch;
    if (!sound_ready || handle < 0 || handle >= MAX_CHANNELS) {
        return;
    }
    xSemaphoreTake(snd_lock, portMAX_DELAY);
    set_params(&channels[handle], volume, seperation);
    xSemaphoreGive(snd_lock);
}

void I_SetChannels(void)
{
}

int I_GetSfxLumpNum(sfxinfo_t *sfx)
{
    char namebuf[9];

    snprintf(namebuf, sizeof(namebuf), "ds%s", sfx->name);
    /* -1 when the WAD lacks the sound (the shareware has only its own): S_StartSound skips it. */
    return W_CheckNumForName(namebuf);
}

int I_StartSound(int id, int channel, int vol, int sep, int pitch, int priority)
{
    (void)pitch;
    (void)priority;

    if (!sound_ready || channel < 0 || channel >= MAX_CHANNELS || id <= 0 || id >= NUMSFX) {
        return -1;
    }

    if (!sfx_lump[id]) {
        int lump = S_sfx[id].lumpnum;
        if (lump < 0) {
            return -1;
        }
        /* Locked once and never released: the pointer must stay valid for the mixer. */
        sfx_lump_len[id] = (uint32_t)W_LumpLength(lump);
        sfx_lump[id] = W_LockLumpNum(lump);
    }

    const uint8_t *lump_data = sfx_lump[id];
    uint32_t lump_len = sfx_lump_len[id];
    if (!lump_data || lump_len <= SFX_HEADER) {
        return -1;
    }

    uint32_t rate = (uint32_t)lump_data[2] | ((uint32_t)lump_data[3] << 8);
    uint32_t count = (uint32_t)lump_data[4] | ((uint32_t)lump_data[5] << 8) |
                     ((uint32_t)lump_data[6] << 16) | ((uint32_t)lump_data[7] << 24);
    const uint8_t *samples = lump_data + SFX_HEADER;
    if (count > lump_len - SFX_HEADER) {
        count = lump_len - SFX_HEADER;
    }
    if (count > 2 * SFX_PADDING) {
        samples += SFX_PADDING;
        count -= 2 * SFX_PADDING;
    }
    if (rate == 0 || count == 0) {
        return -1;
    }

    xSemaphoreTake(snd_lock, portMAX_DELAY);
    mix_channel_t *c = &channels[channel];
    c->data = NULL;
    c->length = count;
    c->pos = 0;
    c->step = (uint32_t)(((uint64_t)rate << 16) / MIX_RATE);
    set_params(c, vol, sep);
    c->data = samples;
    xSemaphoreGive(snd_lock);

    return channel;
}

void I_StopSound(int handle)
{
    if (!sound_ready || handle < 0 || handle >= MAX_CHANNELS) {
        return;
    }
    xSemaphoreTake(snd_lock, portMAX_DELAY);
    channels[handle].data = NULL;
    xSemaphoreGive(snd_lock);
}

int I_SoundIsPlaying(int handle)
{
    if (!sound_ready || handle < 0 || handle >= MAX_CHANNELS) {
        return 0;
    }
    return channels[handle].data != NULL;
}

int I_AnySoundStillPlaying(void)
{
    for (int i = 0; i < MAX_CHANNELS; i++) {
        if (channels[i].data) {
            return true;
        }
    }
    return false;
}

void I_ShutdownSound(void)
{
}

/*
 * The codec, the I2S driver and the sound task, started from app_main before the engine.
 * They need internal RAM (DMA buffers, a task stack), and the engine's own start-up leaves
 * only the 32 KB reserve of it: asked for later, they would not fit.
 */
void tab5_sound_hw_init(void)
{
    if (hw_ready) {
        return;
    }

    snd_lock = xSemaphoreCreateMutex();
    if (!snd_lock) {
        ESP_LOGE(TAG, "no memory for the lock, sound disabled");
        return;
    }

    /* Speaker (ES8388) and microphone (ES7210) codecs, 48 kHz / 16 bit / stereo. The
     * speaker amplifier is already on: the I/O expander enables it at start-up. */
    bsp_codec_init();
    codec = bsp_get_codec_handle();
    if (!codec || !codec->i2s_write) {
        ESP_LOGE(TAG, "no codec, sound disabled");
        return;
    }
    codec->set_volume(0);
    if (codec->set_mute) {
        codec->set_mute(true);
    }
#ifdef TAB5_SOUND_MUTE
    ESP_LOGW(TAG, "muted build: sound is mixed and metered, the speaker only gets silence");
#else
    ESP_LOGI(TAG, "speaker muted at boot: + and - set the volume");
#endif

    if (xTaskCreatePinnedToCore(sound_task, "doom_sound", 12288, NULL, 6, NULL, 1) != pdPASS) {
        ESP_LOGE(TAG, "could not start the sound task, sound disabled");
        return;
    }
    hw_ready = true;
    ESP_LOGI(TAG, "codec ready: mixing at %d Hz, %d Hz at the codec", MIX_RATE, MIX_RATE * OUT_REPEAT);
}

void I_InitSound(void)
{
    if (sound_ready) {
        return;
    }
    if (!hw_ready) {
        lprintf(LO_WARN, "I_InitSound: no sound hardware, sound and music disabled\n");
        return;
    }

    /* The synth reads its instruments from the GENMIDI lump: no lump, no music. */
    xSemaphoreTake(snd_lock, portMAX_DELAY);
    if (W_CheckNumForName("GENMIDI") >= 0 && opl_synth_player.init(MIX_RATE)) {
        opl_synth_player.setvolume(snd_MusicVolume);
        music_ready = true;
    }
    xSemaphoreGive(snd_lock);

    sound_ready = true;
    lprintf(LO_INFO, "I_InitSound: sound effects on, music %s\n", music_ready ? "on" : "off (no OPL synth)");
}

void I_ShutdownMusic(void)
{
}

void I_InitMusic(void)
{
}

void I_PlaySong(int handle, int looping)
{
    if (!music_ready || !handle) {
        return;
    }
    xSemaphoreTake(snd_lock, portMAX_DELAY);
    opl_synth_player.play((const void *)(intptr_t)handle, looping);
    music_playing = true;
    xSemaphoreGive(snd_lock);
}

void I_PauseSong(int handle)
{
    (void)handle;
    if (!music_ready) {
        return;
    }
    xSemaphoreTake(snd_lock, portMAX_DELAY);
    opl_synth_player.pause();
    music_playing = false;
    xSemaphoreGive(snd_lock);
}

void I_ResumeSong(int handle)
{
    (void)handle;
    if (!music_ready) {
        return;
    }
    xSemaphoreTake(snd_lock, portMAX_DELAY);
    opl_synth_player.resume();
    music_playing = true;
    xSemaphoreGive(snd_lock);
}

void I_StopSong(int handle)
{
    (void)handle;
    if (!music_ready) {
        return;
    }
    xSemaphoreTake(snd_lock, portMAX_DELAY);
    opl_synth_player.stop();
    music_playing = false;
    xSemaphoreGive(snd_lock);
}

void I_UnRegisterSong(int handle)
{
    if (!music_ready || !handle) {
        return;
    }
    xSemaphoreTake(snd_lock, portMAX_DELAY);
    opl_synth_player.unregistersong((const void *)(intptr_t)handle);
    xSemaphoreGive(snd_lock);
}

int I_RegisterSong(const void *data, size_t len)
{
    uint8_t *mid = NULL;
    size_t midlen = 0;
    const void *song;

    if (!music_ready || !data || !len) {
        return 0;
    }

    /* Doom's music is in MUS format; the player wants MIDI. A lump that is already MIDI
     * fails the conversion and is given as it is. */
    xSemaphoreTake(snd_lock, portMAX_DELAY);
    if (mus2mid(data, len, &mid, &midlen, 64) == MUS_OK) {
        song = opl_synth_player.registersong(mid, midlen);
    } else {
        song = opl_synth_player.registersong(data, len);
    }
    xSemaphoreGive(snd_lock);
    free(mid);

    return (int)(intptr_t)song;
}

int I_RegisterMusic(const char *filename, musicinfo_t *song)
{
    (void)filename;
    (void)song;
    return 1;   /* no music files: S_ChangeMusic falls back to the lump */
}

void I_SetMusicVolume(int volume)
{
    if (!music_ready) {
        return;
    }
    xSemaphoreTake(snd_lock, portMAX_DELAY);
    opl_synth_player.setvolume(volume);
    xSemaphoreGive(snd_lock);
}

const char *tab5_sound_volume_step(int step)
{
    static char msg[32];

#ifdef TAB5_SOUND_MUTE
    (void)step;
    return "SOUND DISABLED IN THIS BUILD";
#else
    if (!hw_ready) {
        return "NO SOUND";
    }
    int level = speaker_level + step;
    if (level < 0) level = 0;
    if (level > VOLUME_STEPS) level = VOLUME_STEPS;
    if (level != speaker_level) {
        if (level == 0) {
            speaker_level = 0;      /* zeros first, then the codec */
            codec->set_volume(0);
            if (codec->set_mute) codec->set_mute(true);
        } else {
            codec->set_volume(level * VOLUME_PER_STEP);
            if (speaker_level == 0 && codec->set_mute) codec->set_mute(false);
            speaker_level = level;
        }
        ESP_LOGI(TAG, "speaker level %d/%d", level, VOLUME_STEPS);
    }
    if (level == 0) {
        return "SOUND MUTED";
    }
    snprintf(msg, sizeof(msg), "VOLUME %d/%d", level, VOLUME_STEPS);
    return msg;
#endif
}

int tab5_sound_level(void)
{
    return speaker_level;
}

void tab5_sound_hold(bool silent)
{
    held_silent = silent;
}
