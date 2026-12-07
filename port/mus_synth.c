#include "mus_synth.h"

#define MUS_SAMPLE_RATE  8000u
#define MUS_TICK_RATE    140u
#define MUS_MAX_VOICES   4u
#define MUS_CHANNELS     16u
#define MUS_PERC_CHAN    15u

enum {
	INST_DIST_GTR = 0,
	INST_OVER_GTR = 1,
	INST_BASS     = 2,
	INST_BRASS    = 3,
	INST_PAD      = 4,
	INST_DRUM_KICK  = 5,
	INST_DRUM_SNARE = 6,
	INST_DRUM_HAT   = 7,
	INST_DRUM_TOM   = 8
};

/* Precomputed 256-sample sine table (-127..127) locked in internal SRAM1 */
static const int8_t sin256[256] __attribute__((section(".sram1.rodata"), aligned(4))) = {
	   0,    2,    5,    8,   11,   14,   17,   20,   23,   26,   29,   32,   35,   38,   41,   44,
	  47,   50,   53,   56,   58,   61,   64,   66,   69,   71,   74,   76,   79,   82,   84,   86,
	  89,   91,   93,   94,   96,   99,  101,  102,  105,  106,  107,  109,  111,  112,  113,  115,
	 117,  118,  118,  119,  120,  122,  122,  123,  124,  124,  124,  125,  125,  125,  125,  125,
	 127,  125,  125,  125,  125,  125,  124,  124,  124,  123,  122,  122,  120,  119,  118,  118,
	 117,  115,  113,  112,  111,  109,  107,  106,  105,  102,  101,   99,   96,   94,   93,   91,
	  89,   86,   84,   82,   79,   76,   74,   71,   69,   66,   64,   61,   58,   56,   53,   50,
	  47,   44,   41,   38,   35,   32,   29,   26,   23,   20,   17,   14,   11,    8,    5,    2,
	   0,   -2,   -5,   -8,  -11,  -14,  -17,  -20,  -23,  -26,  -29,  -32,  -35,  -38,  -41,  -44,
	 -47,  -50,  -53,  -56,  -58,  -61,  -64,  -66,  -69,  -71,  -74,  -76,  -79,  -82,  -84,  -86,
	 -89,  -91,  -93,  -94,  -96,  -99, -101, -102, -105, -106, -107, -109, -111, -112, -113, -115,
	-117, -118, -118, -119, -120, -122, -122, -123, -124, -124, -124, -125, -125, -125, -125, -125,
	-127, -125, -125, -125, -125, -125, -124, -124, -124, -123, -122, -122, -120, -119, -118, -118,
	-117, -115, -113, -112, -111, -109, -107, -106, -105, -102, -101,  -99,  -96,  -94,  -93,  -91,
	 -89,  -86,  -84,  -82,  -79,  -76,  -74,  -71,  -69,  -66,  -64,  -61,  -58,  -56,  -53,  -50,
	 -47,  -44,  -41,  -38,  -35,  -32,  -29,  -26,  -23,  -20,  -17,  -14,  -11,   -8,   -5,   -2
};

static const uint16_t semitone_inc_oct0[12] = {
	67, 71, 75, 80, 84, 89, 95, 100, 106, 113, 119, 126
};

static uint32_t note_phase_inc(uint8_t note, int8_t bend)
{
	unsigned oct = note / 12u;
	unsigned semi = note % 12u;
	uint32_t inc = (uint32_t)semitone_inc_oct0[semi] << oct;
	if (bend != 0) {
		int32_t delta = ((int32_t)inc * (int32_t)bend) >> 10;
		inc = (uint32_t)((int32_t)inc + delta);
	}
	return inc;
}

static uint8_t gm_to_inst(uint8_t prog)
{
	if (prog == 30u || (prog >= 80u && prog <= 87u))
		return INST_DIST_GTR;
	if (prog >= 24u && prog <= 31u)
		return INST_OVER_GTR;
	if (prog >= 32u && prog <= 39u)
		return INST_BASS;
	if (prog >= 56u && prog <= 79u)
		return INST_BRASS;
	return INST_PAD;
}

typedef struct {
	uint8_t active;
	uint8_t releasing;
	uint8_t chan;
	uint8_t note;
	uint8_t inst;
	uint8_t vol;
	uint8_t mod_mult;
	uint8_t mod_fb;
	uint8_t mod_depth;
	uint8_t drive;
	uint16_t env;
	uint16_t mod_env;
	uint16_t decay;
	uint16_t mod_decay;
	uint32_t phase;
	uint32_t mod_phase;
	uint32_t inc;
	int16_t prev_mod;
} mus_voice_t;

typedef struct {
	const uint8_t *score;
	uint32_t score_len;
	uint32_t pos;
	uint32_t wait_ticks;
	uint32_t tick_acc;
	uint8_t chan_prog[MUS_CHANNELS];
	uint8_t chan_vol[MUS_CHANNELS];
	uint8_t chan_last_vol[MUS_CHANNELS];
	int8_t  chan_bend[MUS_CHANNELS];
	mus_voice_t v[MUS_MAX_VOICES];
	uint32_t lfsr;
	int16_t prev_noise;
	uint16_t sample_cnt;
} mus_state_t;

static void mus_note_off(mus_state_t *st, uint8_t chan, uint8_t note)
{
	unsigned i;
	for (i = 0; i < MUS_MAX_VOICES; i++) {
		if (st->v[i].active && st->v[i].chan == chan && st->v[i].note == note)
			st->v[i].releasing = 1u;
	}
}

static void mus_chan_off(mus_state_t *st, uint8_t chan)
{
	unsigned i;
	for (i = 0; i < MUS_MAX_VOICES; i++) {
		if (st->v[i].active && st->v[i].chan == chan)
			st->v[i].releasing = 1u;
	}
}

static void mus_note_on(mus_state_t *st, uint8_t chan, uint8_t note, uint8_t vol)
{
	unsigned i, slot = 0;
	uint16_t min_env = 0xFFFFu;
	mus_voice_t *v;

	for (i = 0; i < MUS_MAX_VOICES; i++) {
		if (!st->v[i].active) {
			slot = i;
			break;
		}
		if (st->v[i].env < min_env) {
			min_env = st->v[i].env;
			slot = i;
		}
	}

	v = &st->v[slot];
	v->active = 1u;
	v->releasing = 0u;
	v->chan = chan;
	v->note = note;
	v->vol = vol;
	v->env = 32768u;
	v->mod_env = 32768u;
	v->phase = 0u;
	v->mod_phase = 0u;
	v->prev_mod = 0;
	v->drive = 0u;
	v->mod_fb = 0u;
	v->mod_mult = 1u;
	v->mod_depth = 0u;

	if (chan == MUS_PERC_CHAN) {
		if (note == 35u || note == 36u) {
			v->inst = INST_DRUM_KICK;
			v->inc = 1600u;
			v->decay = 2200u;
			v->mod_decay = 2600u;
		} else if (note == 38u || note == 40u) {
			v->inst = INST_DRUM_SNARE;
			v->inc = 1550u;
			v->decay = 1700u;
			v->mod_decay = 2200u;
		} else if (note == 42u || note == 44u) {
			v->inst = INST_DRUM_HAT;
			v->inc = 0u;
			v->decay = 4200u;
			v->mod_decay = 4200u;
		} else if (note == 46u || note == 49u || note == 51u || note == 57u) {
			v->inst = INST_DRUM_HAT;
			v->inc = 0u;
			v->decay = 1100u;
			v->mod_decay = 1100u;
		} else {
			v->inst = INST_DRUM_TOM;
			v->inc = 1450u;
			v->decay = 1600u;
			v->mod_decay = 2000u;
		}
	} else {
		v->inst = gm_to_inst(st->chan_prog[chan]);
		v->inc = note_phase_inc(note, st->chan_bend[chan]);
		if (v->inst == INST_DIST_GTR) {
			v->mod_mult = 1u;
			v->mod_fb = 2u;
			v->mod_depth = 160u;
			v->mod_decay = 350u;
			v->decay = 160u;
			v->drive = 1u;
		} else if (v->inst == INST_OVER_GTR) {
			v->mod_mult = 2u;
			v->mod_fb = 3u;
			v->mod_depth = 100u;
			v->mod_decay = 420u;
			v->decay = 180u;
		} else if (v->inst == INST_BASS) {
			v->mod_mult = 2u;
			v->mod_fb = 3u;
			v->mod_depth = 140u;
			v->mod_decay = 900u;
			v->decay = 240u;
		} else if (v->inst == INST_BRASS) {
			v->mod_mult = 1u;
			v->mod_fb = 3u;
			v->mod_depth = 110u;
			v->mod_decay = 200u;
			v->decay = 140u;
		} else {
			v->mod_mult = 2u;
			v->mod_fb = 0u;
			v->mod_depth = 70u;
			v->mod_decay = 280u;
			v->decay = 150u;
		}
	}
}

__attribute__((noinline))
static int mus_step_tick(mus_state_t *st, int looping)
{
	if (st->wait_ticks > 0u) {
		st->wait_ticks--;
		return 1;
	}

	while (st->pos < st->score_len) {
		uint8_t ev = st->score[st->pos++];
		uint8_t last = ev & 0x80u;
		uint8_t type = (ev >> 4) & 0x07u;
		uint8_t chan = ev & 0x0Fu;

		if (type == 0u) {
			if (st->pos < st->score_len)
				mus_note_off(st, chan, st->score[st->pos++] & 0x7Fu);
		} else if (type == 1u) {
			if (st->pos < st->score_len) {
				uint8_t b = st->score[st->pos++];
				uint8_t note = b & 0x7Fu;
				uint8_t vol = st->chan_last_vol[chan];
				if ((b & 0x80u) && st->pos < st->score_len) {
					vol = st->score[st->pos++] & 0x7Fu;
					st->chan_last_vol[chan] = vol;
				}
				mus_note_on(st, chan, note, vol);
			}
		} else if (type == 2u) {
			if (st->pos < st->score_len) {
				int8_t bend = (int8_t)((int)st->score[st->pos++] - 128);
				unsigned i;
				st->chan_bend[chan] = bend;
				if (chan != MUS_PERC_CHAN) {
					for (i = 0; i < MUS_MAX_VOICES; i++) {
						mus_voice_t *v = &st->v[i];
						if (!v->active || v->chan != chan)
							continue;
						v->inc = note_phase_inc(v->note, bend);
					}
				}
			}
		} else if (type == 3u) {
			if (st->pos < st->score_len) {
				uint8_t sys = st->score[st->pos++] & 0x7Fu;
				if (sys >= 10u && sys <= 14u)
					mus_chan_off(st, chan);
			}
		} else if (type == 4u) {
			if (st->pos + 1u < st->score_len) {
				uint8_t ctrl = st->score[st->pos++] & 0x7Fu;
				uint8_t val = st->score[st->pos++] & 0x7Fu;
				if (ctrl == 0u)
					st->chan_prog[chan] = val;
				else if (ctrl == 3u)
					st->chan_vol[chan] = val;
			}
		} else if (type == 6u) {
			if (!looping)
				return 0;
			st->pos = 0u;
			break;
		} else {
			if (!looping)
				return 0;
			st->pos = 0u;
			break;
		}

		if (last) {
			uint32_t delay = 0u;
			while (st->pos < st->score_len) {
				uint8_t b = st->score[st->pos++];
				delay = (delay << 7) | (uint32_t)(b & 0x7Fu);
				if (!(b & 0x80u))
					break;
			}
			if (delay > 0u) {
				st->wait_ticks = delay - 1u;
				break;
			}
		}
	}
	if (st->pos >= st->score_len) {
		if (!looping)
			return 0;
		st->pos = 0u;
	}
	return 1;
}

static void mus_env_step(mus_state_t *st)
{
	unsigned i;
	for (i = 0; i < MUS_MAX_VOICES; i++) {
		mus_voice_t *v = &st->v[i];
		uint16_t step;
		if (!v->active)
			continue;
		step = v->releasing ? 2200u : v->decay;
		if (v->env <= step) {
			v->active = 0u;
			continue;
		}
		v->env = (uint16_t)(v->env - step);
		if (v->mod_env > v->mod_decay)
			v->mod_env = (uint16_t)(v->mod_env - v->mod_decay);
		else
			v->mod_env = 0u;
		if (v->inst == INST_DRUM_KICK && v->inc > 600u)
			v->inc -= 140u;
		else if (v->inst == INST_DRUM_TOM && v->inc > 480u)
			v->inc -= 75u;
	}
}

__attribute__((section(".sram1.text"), noinline, long_call))
static void mus_mix_fm_voice(mus_voice_t *v, uint32_t gain, int32_t *acc, uint32_t count);

__attribute__((section(".sram1.text"), noinline, optimize("O2")))
static void mus_mix_fm_voice(mus_voice_t *v, uint32_t gain, int32_t *acc, uint32_t count)
{
	uint32_t ph = v->phase;
	uint32_t mph = v->mod_phase;
	uint32_t inc = v->inc;
	uint32_t minc = inc * (uint32_t)v->mod_mult;
	int32_t prev = (int32_t)v->prev_mod;
	uint8_t fb = v->mod_fb;
	int32_t m_scale = (int32_t)v->mod_depth * (int32_t)(v->mod_env >> 8);
	uint8_t drive = v->drive;
	uint32_t k;

	for (k = 0u; k < count; k++) {
		int32_t fbt = fb ? (prev >> fb) : 0;
		uint32_t midx = ((mph >> 8) + (uint32_t)fbt) & 255u;
		int32_t mod = (int32_t)sin256[midx];
		int32_t mscaled = (mod * m_scale) >> 13;
		uint32_t cidx = ((ph >> 8) + (uint32_t)mscaled) & 255u;
		int32_t s = (int32_t)sin256[cidx];

		prev = mod;
		if (drive) {
			s = (s * 5) >> 2;
			if (s > 110)
				s = 110 + ((s - 110) >> 2);
			else if (s < -110)
				s = -110 + ((s + 110) >> 2);
		}
		ph += inc;
		mph += minc;
		acc[k] += (s * (int32_t)gain) >> 3;
	}
	v->phase = ph;
	v->mod_phase = mph;
	v->prev_mod = (int16_t)prev;
}

/* Voice-outer / sample-inner mixer (`count` <= 32) */
__attribute__((noinline, optimize("no-jump-tables")))
static void mus_mix_block(mus_state_t *st, int16_t *out, uint32_t count,
			  uint32_t vol_scale)
{
	int32_t acc[32];
	uint32_t k;
	unsigned i;

	for (k = 0u; k < count; k++)
		acc[k] = 0;

	for (i = 0; i < MUS_MAX_VOICES; i++) {
		mus_voice_t *v = &st->v[i];
		uint32_t gain;
		uint8_t inst;

		if (!v->active)
			continue;

		gain = ((uint32_t)v->vol * (uint32_t)st->chan_vol[v->chan]) >> 7;
		gain = (gain * (uint32_t)(v->env >> 7)) >> 8;
		if (gain == 0u)
			continue;
		inst = v->inst;

		if (inst <= INST_PAD) {
			mus_mix_fm_voice(v, gain, acc, count);
		} else if (inst == INST_DRUM_KICK || inst == INST_DRUM_TOM) {
			uint32_t ph = v->phase;
			uint32_t inc = v->inc;
			for (k = 0u; k < count; k++) {
				int32_t s = (int32_t)sin256[(ph >> 8) & 255u];
				ph += inc;
				acc[k] += (s * (int32_t)gain) >> 3;
			}
			v->phase = ph;
		} else if (inst == INST_DRUM_SNARE) {
			uint32_t ph = v->phase;
			uint32_t inc = v->inc;
			int32_t menv = (int32_t)(v->mod_env >> 8);
			uint32_t lfsr = st->lfsr;
			for (k = 0u; k < count; k++) {
				int32_t body = (int32_t)sin256[(ph >> 8) & 255u];
				int16_t noise;
				int32_t s;
				lfsr = (lfsr >> 1) ^ (-(int32_t)(lfsr & 1u) & 0xB400u);
				noise = (int16_t)((int32_t)(lfsr & 0xFFu) - 128);
				s = ((body * menv) >> 7) + (noise >> 1);
				ph += inc;
				acc[k] += (s * (int32_t)gain) >> 3;
			}
			v->phase = ph;
			st->lfsr = lfsr;
		} else {
			uint32_t lfsr = st->lfsr;
			int16_t pnoise = st->prev_noise;
			for (k = 0u; k < count; k++) {
				int16_t noise, hp;
				lfsr = (lfsr >> 1) ^ (-(int32_t)(lfsr & 1u) & 0xB400u);
				noise = (int16_t)((int32_t)(lfsr & 0xFFu) - 128);
				hp = (int16_t)(noise - pnoise);
				pnoise = noise;
				acc[k] += ((hp >> 1) * (int32_t)gain) >> 3;
			}
			st->lfsr = lfsr;
			st->prev_noise = pnoise;
		}
	}

	for (k = 0u; k < count; k++) {
		int32_t mix = acc[k];
		if (vol_scale < 127u)
			mix = (mix * (int32_t)vol_scale) >> 7;
		if (mix > 32767)
			mix = 32767;
		else if (mix < -32768)
			mix = -32768;
		out[k] = (int16_t)mix;
	}
}

/* --- non-blocking PCM buffer player ---------------------------------------
 * Steps the 140 Hz MUS sequencer and renders signed 16-bit mono PCM into
 * caller-provided buffers for host streaming over PCMCIA.
 */
static mus_state_t g_st;
static uint32_t    g_sr = MUS_SAMPLE_RATE;
static uint16_t    g_tick_left = 58u;
static int         g_active;
static int         g_looping = 1;
static int         g_paused;
static uint8_t     g_vol = 127u;

#define SFX_MAX_CHANS 8u

typedef struct {
	const uint8_t *samples;
	uint32_t len;
	uint32_t pos_fp16;
	uint32_t inc_fp16;
	uint32_t gen;
	uint8_t  vol;
	uint8_t  active;
} sfx_chan_t;

static sfx_chan_t g_sfx[SFX_MAX_CHANS];
static uint32_t g_sfx_gen = 1u;

int sfx_start_dmx(int channel, const void *lump_data, uint32_t lump_len, int vol)
{
	const uint8_t *raw = (const uint8_t *)lump_data;
	uint16_t fmt, sr;
	uint32_t cnt, skip;
	sfx_chan_t *c;

	if (channel < 0 || (uint32_t)channel >= SFX_MAX_CHANS || !raw || lump_len <= 8u)
		return -1;
	fmt = (uint16_t)(raw[0] | ((uint16_t)raw[1] << 8));
	sr  = (uint16_t)(raw[2] | ((uint16_t)raw[3] << 8));
	cnt = (uint32_t)raw[4] | ((uint32_t)raw[5] << 8) |
	      ((uint32_t)raw[6] << 16) | ((uint32_t)raw[7] << 24);
	if (fmt != 3u || sr < 4000u || sr > 48000u)
		return -1;
	if (cnt > lump_len - 8u)
		cnt = lump_len - 8u;
	skip = (cnt > 32u) ? 16u : 0u;
	cnt -= skip * 2u;
	if (cnt == 0u)
		return -1;

	if (vol < 0) vol = 0;
	else if (vol > 127) vol = 127;

	c = &g_sfx[channel];
	c->active = 0u;
	c->samples = raw + 8u + skip;
	c->len = cnt;
	c->pos_fp16 = 0u;
	c->inc_fp16 = ((uint32_t)sr << 16) / MUS_SAMPLE_RATE;
	c->vol = (uint8_t)vol;
	c->gen = g_sfx_gen++;
	c->active = 1u;
	return (int)((c->gen << 4) | (uint32_t)channel);
}

void sfx_stop_handle(int handle)
{
	unsigned ch;
	uint32_t gen;
	if (handle < 0)
		return;
	ch = (unsigned)handle & 0xFu;
	gen = (uint32_t)handle >> 4;
	if (ch < SFX_MAX_CHANS && g_sfx[ch].gen == gen)
		g_sfx[ch].active = 0u;
}

void sfx_update_handle(int handle, int vol)
{
	unsigned ch;
	uint32_t gen;
	if (handle < 0)
		return;
	ch = (unsigned)handle & 0xFu;
	gen = (uint32_t)handle >> 4;
	if (ch >= SFX_MAX_CHANS || g_sfx[ch].gen != gen)
		return;
	if (vol < 0) vol = 0;
	else if (vol > 127) vol = 127;
	g_sfx[ch].vol = (uint8_t)vol;
}

void sfx_stop_all(void)
{
	unsigned i;
	for (i = 0; i < SFX_MAX_CHANS; i++)
		g_sfx[i].active = 0u;
}

int sfx_is_handle_playing(int handle)
{
	unsigned ch;
	uint32_t gen;
	if (handle < 0)
		return 0;
	ch = (unsigned)handle & 0xFu;
	gen = (uint32_t)handle >> 4;
	if (ch >= SFX_MAX_CHANS)
		return 0;
	return (g_sfx[ch].active && g_sfx[ch].gen == gen) ? 1 : 0;
}

int sfx_any_playing(void)
{
	unsigned i;
	for (i = 0; i < SFX_MAX_CHANS; i++)
		if (g_sfx[i].active)
			return 1;
	return 0;
}

int sfx_active_count(void)
{
	unsigned i;
	int cnt = 0;
	for (i = 0; i < SFX_MAX_CHANS; i++)
		if (g_sfx[i].active)
			cnt++;
	return cnt;
}

static void sfx_mix_add(int16_t *out, uint32_t count)
{
	int32_t sfx_buf[128];
	uint32_t off = 0u;

	while (off < count) {
		uint32_t n = count - off;
		uint32_t k;
		unsigned i;
		int any = 0;
		if (n > 128u)
			n = 128u;
		for (k = 0u; k < n; k++)
			sfx_buf[k] = 0;
		for (i = 0u; i < SFX_MAX_CHANS; i++) {
			sfx_chan_t *c = &g_sfx[i];
			const uint8_t *src;
			uint32_t pos, end, inc;
			int32_t v;
			if (!c->active)
				continue;
			any = 1;
			src = c->samples;
			pos = c->pos_fp16;
			inc = c->inc_fp16;
			end = c->len;
			v = (int32_t)c->vol;
			for (k = 0u; k < n; k++) {
				uint32_t idx = pos >> 16;
				if (idx >= end) {
					c->active = 0u;
					break;
				}
				sfx_buf[k] += ((int32_t)src[idx] - 128) * v;
				pos += inc;
			}
			if (c->active)
				c->pos_fp16 = pos;
		}
		if (!any)
			break;
		for (k = 0u; k < n; k++) {
			int32_t m = (int32_t)out[off + k] + sfx_buf[k];
			if (m > 32767) m = 32767;
			else if (m < -32768) m = -32768;
			out[off + k] = (int16_t)m;
		}
		off += n;
	}
}

int mus_start(const void *mus_data, uint32_t mus_len, int looping)
{
	const uint8_t *raw = (const uint8_t *)mus_data;
	uint16_t score_len, score_start;
	unsigned i;

	g_active = 0;
	g_paused = 0;
	g_looping = looping ? 1 : 0;
	if (!raw || mus_len < 16u)
		return 0;
	if (raw[0] != 'M' || raw[1] != 'U' || raw[2] != 'S' || raw[3] != 0x1Au)
		return 0;
	score_len   = (uint16_t)(raw[4] | ((uint16_t)raw[5] << 8));
	score_start = (uint16_t)(raw[6] | ((uint16_t)raw[7] << 8));
	if ((uint32_t)score_start + (uint32_t)score_len > mus_len || !score_len)
		return 0;

	g_sr = MUS_SAMPLE_RATE;
	for (i = 0; i < sizeof(g_st); i++)
		((uint8_t *)&g_st)[i] = 0u;
	g_st.score = raw + score_start;
	g_st.score_len = score_len;
	g_st.lfsr = 0xACE1u;
	for (i = 0; i < MUS_CHANNELS; i++) {
		g_st.chan_vol[i] = 100u;
		g_st.chan_last_vol[i] = 100u;
	}

	g_tick_left = 58u;
	g_active = 1;
	return 1;
}

void mus_stop(void)
{
	g_active = 0;
	g_paused = 0;
}

void mus_pause(int paused)
{
	g_paused = paused ? 1 : 0;
}

void mus_set_volume(int vol)
{
	if (vol < 0)
		vol = 0;
	else if (vol > 127)
		vol = 127;
	g_vol = (uint8_t)vol;
}

int mus_is_playing(void)
{
	return g_active && !g_paused;
}

uint32_t mus_sample_rate(void)
{
	return g_sr ? g_sr : MUS_SAMPLE_RATE;
}

uint32_t mus_render(int16_t *out, uint32_t count)
{
	uint32_t done = 0u;
	uint32_t i;

	if (!out || count == 0u)
		return 0u;

	if (!g_active || g_paused || g_vol == 0u) {
		for (i = 0u; i < count; i++)
			out[i] = 0;
		sfx_mix_add(out, count);
		return count;
	}

	while (done < count) {
		uint32_t rem_tick = g_tick_left;
		uint32_t rem_env;
		uint32_t n = count - done;
		if (!g_active) {
			for (; done < count; done++)
				out[done] = 0;
			break;
		}
		if ((g_st.sample_cnt & 31u) == 0u)
			mus_env_step(&g_st);
		rem_env = 32u - (g_st.sample_cnt & 31u);
		if (n > rem_tick)
			n = rem_tick;
		if (n > rem_env)
			n = rem_env;
		mus_mix_block(&g_st, out + done, n, g_vol);
		done += n;
		g_st.sample_cnt += (uint16_t)n;
		g_st.tick_acc += n * MUS_TICK_RATE;
		g_tick_left = (uint16_t)(g_tick_left - n);
		if (g_tick_left == 0u) {
			g_st.tick_acc -= MUS_SAMPLE_RATE;
			g_tick_left = (g_st.tick_acc <= 20u) ? 58u : 57u;
			if (!mus_step_tick(&g_st, g_looping))
				g_active = 0;
		}
	}
	sfx_mix_add(out, count);
	return count;
}
