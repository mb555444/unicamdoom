#ifndef MUS_SYNTH_H
#define MUS_SYNTH_H

#include <stdint.h>

/* Start / stop / control non-blocking MUS synthesis into host-streamed PCM buffers. */
int mus_start(const void *mus_data, uint32_t mus_len, int looping);
void mus_stop(void);
void mus_pause(int paused);
void mus_set_volume(int vol); /* 0..127 */
int mus_is_playing(void);
uint32_t mus_sample_rate(void);

/* 8-channel DMX PCM SFX mixer resampled cleanly to 8000 Hz alongside MUS music. */
int sfx_start_dmx(int channel, const void *lump_data, uint32_t lump_len, int vol);
void sfx_stop_handle(int handle);
void sfx_update_handle(int handle, int vol);
void sfx_stop_all(void);
int sfx_is_handle_playing(int handle);
int sfx_any_playing(void);
int sfx_active_count(void);

/* Render `count` signed 16-bit mono PCM samples into `out` (MUS music + DMX SFX). */
uint32_t mus_render(int16_t *out, uint32_t count);

#endif
