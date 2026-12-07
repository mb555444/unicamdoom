// Bare-metal UniCam sound/music interface wired to port/mus_synth.c

#include <stdio.h>
#include <stdlib.h>

#include "config.h"
#include "doomfeatures.h"
#include "doomtype.h"

#include "i_sound.h"
#include "i_video.h"
#include "m_argv.h"
#include "m_config.h"
#include "m_misc.h"
#include "w_wad.h"
#include "z_zone.h"

#include "mus_synth.h"

int snd_samplerate = 8000;
int snd_cachesize = 4 * 1024 * 1024;
int snd_maxslicetime_ms = 28;
char *snd_musiccmd = "";

int snd_musicdevice = SNDDEVICE_GENMIDI;
int snd_sfxdevice = SNDDEVICE_SB;

static int snd_sbport = 0;
static int snd_sbirq = 0;
static int snd_sbdma = 0;
static int snd_mport = 0;

typedef struct {
    const void *data;
    int len;
} unicam_song_t;

static unicam_song_t g_song_slot;
static int g_music_enabled = 0;
static int g_sfx_enabled = 0;
static boolean g_use_sfx_prefix = true;

void I_InitSound(boolean use_sfx_prefix)
{
    boolean nosound, nosfx, nomusic;

    g_use_sfx_prefix = use_sfx_prefix;
    nosound = M_CheckParm("-nosound") > 0;
    nosfx = M_CheckParm("-nosfx") > 0;
    nomusic = M_CheckParm("-nomusic") > 0;
    g_sfx_enabled = (!nosound && !screensaver_mode && !nosfx) ? 1 : 0;
    g_music_enabled = (!nosound && !screensaver_mode && !nomusic) ? 1 : 0;
}

void I_ShutdownSound(void)
{
    sfx_stop_all();
    mus_stop();
    g_sfx_enabled = 0;
    g_music_enabled = 0;
}

int I_GetSfxLumpNum(sfxinfo_t *sfxinfo)
{
    char namebuf[9];

    if (!sfxinfo || !sfxinfo->name[0])
        return -1;
    if (sfxinfo->link)
        sfxinfo = sfxinfo->link;
    M_snprintf(namebuf, sizeof(namebuf), "%s%s",
               g_use_sfx_prefix ? "ds" : "", sfxinfo->name);
    return W_CheckNumForName(namebuf);
}

void I_UpdateSound(void)
{
}

void I_UpdateSoundParams(int handle, int vol, int sep)
{
    (void)sep;
    sfx_update_handle(handle, vol);
}

int I_StartSound(sfxinfo_t *sfxinfo, int channel, int vol, int sep)
{
    int lump;

    (void)sep;
    if (!g_sfx_enabled || !sfxinfo)
        return -1;
    if (sfxinfo->link)
        sfxinfo = sfxinfo->link;
    lump = sfxinfo->lumpnum;
    if (lump < 0)
        return -1;
    if (!sfxinfo->driver_data)
        sfxinfo->driver_data = W_CacheLumpNum(lump, PU_STATIC);
    if (!sfxinfo->driver_data)
        return -1;
    return sfx_start_dmx(channel, sfxinfo->driver_data,
                         (uint32_t)W_LumpLength(lump), vol);
}

void I_StopSound(int handle)
{
    sfx_stop_handle(handle);
}

boolean I_SoundIsPlaying(int handle)
{
    return sfx_is_handle_playing(handle) ? true : false;
}

void I_PrecacheSounds(sfxinfo_t *sounds, int num_sounds)
{
    (void)sounds;
    (void)num_sounds;
}

void I_InitMusic(void)
{
}

void I_ShutdownMusic(void)
{
    mus_stop();
}

void I_SetMusicVolume(int volume)
{
    mus_set_volume(volume);
}

void I_PauseSong(void)
{
    mus_pause(1);
}

void I_ResumeSong(void)
{
    mus_pause(0);
}

void *I_RegisterSong(void *data, int len)
{
    if (!g_music_enabled || data == NULL || len < 16)
        return NULL;
    g_song_slot.data = data;
    g_song_slot.len = len;
    return &g_song_slot;
}

void I_UnRegisterSong(void *handle)
{
    if (handle == &g_song_slot) {
        mus_stop();
        g_song_slot.data = NULL;
        g_song_slot.len = 0;
    }
}

void I_PlaySong(void *handle, boolean looping)
{
    if (!g_music_enabled || handle != &g_song_slot || g_song_slot.data == NULL)
        return;
    mus_start(g_song_slot.data, (uint32_t)g_song_slot.len, looping ? 1 : 0);
}

void I_StopSong(void)
{
    mus_stop();
}

boolean I_MusicIsPlaying(void)
{
    return mus_is_playing() ? true : false;
}

void I_BindSoundVariables(void)
{
    M_BindVariable("snd_musicdevice",   &snd_musicdevice);
    M_BindVariable("snd_sfxdevice",     &snd_sfxdevice);
    M_BindVariable("snd_sbport",        &snd_sbport);
    M_BindVariable("snd_sbirq",         &snd_sbirq);
    M_BindVariable("snd_sbdma",         &snd_sbdma);
    M_BindVariable("snd_mport",         &snd_mport);
    M_BindVariable("snd_maxslicetime_ms", &snd_maxslicetime_ms);
    M_BindVariable("snd_musiccmd",      &snd_musiccmd);
    M_BindVariable("snd_samplerate",    &snd_samplerate);
    M_BindVariable("snd_cachesize",     &snd_cachesize);
}
