/*
 * Bare-metal doomgeneric platform backend for UniCam CAM (ARM7 @ ~88.5 MHz, 8 MiB SDRAM).
 *
 * Video: renders into Doom's 320x200 8-bit I_VideoBuffer (with 240x126 + full-res
 *        320x32 split HUD, 160x100, or 320x200 modes), PackBits/XOR-delta compresses,
 *        and streams frames + 8 kHz S16_LE PCM (FM MUS + 8-ch DMX SFX) over the
 *        0x0D400000 PCMCIA FIFO to the host X11 viewer.
 * Input: host X11 KeyPress/KeyRelease events arrive in DOOM_CMD_FRAME packets
 *        over 0x0D400000 RX FIFO and feed DG_GetKey().
 * Time:  hardware timer channel 0 (0x0C400010..18) self-calibrated against
 *        host_ms delivered in command packets.
 */
#include <stdint.h>
#include <string.h>

#include "doomgeneric.h"
#include "doomkeys.h"
#include "doomstat.h"
#include "i_video.h"
#include "r_main.h"
#include "doom_proto.h"
#include "mus_synth.h"

#define R32(a) (*(volatile uint32_t *)(a))

/* EN 50221 PCMCIA host interface */
#define CI_BASE    0x0D400000u
#define CI_IRQST   (CI_BASE + 0x08u)
#define CI_TX_LEN  (CI_BASE + 0x0Cu)
#define CI_RX_LEN  (CI_BASE + 0x10u)
#define CI_STATUS  (CI_BASE + 0x18u)
#define CI_FIFO    (CI_BASE + 0x20u)
#define CI_ST_RX   0x01u
#define CI_ST_TX   0x02u

/* Hardware 3-channel timer */
#define TMR_EN     0x0C400000u
#define TMR_STAT   0x0C400004u
#define TMR_IRQEN  0x0C400008u
#define TMR0_CTRL  0x0C400010u
#define TMR0_LOAD  0x0C400014u
#define TMR0_CNT   0x0C400018u

#define KEY_Q_CAP  128u

static doom_key_ev_t key_q[KEY_Q_CAP];
static uint32_t key_head, key_tail;

#define AUD_MAX_SAMPLES 3200u

static uint8_t  fb_work[320u * 200u] __attribute__((aligned(4)));
static uint8_t  fb_prev[320u * 200u] __attribute__((aligned(4)));
static uint8_t  pal_rgb[256u * 3u];
static uint8_t  tx_staging[768u + 320u * 200u + 8192u] __attribute__((aligned(4)));
static int16_t  aud_tmp[AUD_MAX_SAMPLES];

static uint8_t  aud_started;
static uint32_t aud_last_ms;
static uint32_t aud_frac_acc;
static uint8_t  host_muted;

static uint32_t render_seq;
static uint32_t sent_seq;
static uint32_t pal_dirty = 1;
static uint32_t force_keyframe = 1;
static uint8_t  res_mode = 2u; /* 0 = 320x200, 1 = 160x100, 2 = 240x126 + full 320x32 HUD */
volatile uint8_t unicam_res_mode = 2u;
volatile uint8_t unicam_in_wipe = 0u;
static uint16_t prev_fb_w, prev_fb_h;
static uint8_t  prev_split_hud;

static uint32_t last_hw_cnt;
static uint64_t hw_accum;
static uint32_t hw_ticks_per_ms = 15000u; /* calibrated against host_ms */
static uint32_t calib_host0, calib_hw0;
static uint32_t host_ms_last;
static uint8_t  calib_state;
static char     log_buf[2048];
static uint32_t log_len;

extern char __image_start[], __image_end[];
extern char __sram0_vma_start[], __sram0_vma_end[];
extern char __sram1_vma_start[], __sram1_vma_end[];
extern int detailLevel;
extern int screenblocks;

extern void _exit(int code);
extern uint32_t cp15_read_id(void);
extern volatile uint32_t cp15_probe_active;
static void poll_host(int wait_for_frame_req);

static uint64_t prof_last_draw_ticks;
static uint32_t prof_render_us, prof_pack_us, prof_tx_us;

static void timer_init(void)
{
	R32(TMR_EN) &= ~1u;
	R32(TMR_IRQEN) &= ~1u;
	R32(TMR_STAT) = 1u;
	R32(TMR0_CTRL) = 0u;           /* mode=0, prescale=0 */
	R32(TMR0_LOAD) = 0xFFFFFFFFu;
	R32(TMR0_CNT) = 0u;
	R32(TMR_EN) |= 1u;
	last_hw_cnt = R32(TMR0_CNT);
	hw_accum = 0;
}

static uint64_t hw_now_ticks(void)
{
	uint32_t cur = R32(TMR0_CNT);
	uint32_t diff = cur - last_hw_cnt;
	last_hw_cnt = cur;
	hw_accum += diff;
	return hw_accum;
}

static void ci_tx_bytes(const uint8_t *buf, uint32_t len)
{
	uint32_t off = 0;
	while (off < len) {
		uint32_t n = len - off;
		uint32_t i;
		if (n > 255u)
			n = 255u;
		while ((R32(CI_STATUS) & CI_ST_TX) == 0u)
			;
		R32(CI_TX_LEN) = n;
		for (i = 0; i < n; i++)
			R32(CI_FIFO) = buf[off + i];
		off += n;
	}
	while ((R32(CI_STATUS) & CI_ST_TX) == 0u)
		;
}

static void ci_rx_exact(uint8_t *buf, uint32_t len)
{
	uint32_t off = 0;
	while (off < len) {
		uint32_t avail, take, i;
		while ((R32(CI_STATUS) & CI_ST_RX) == 0u)
			;
		avail = R32(CI_RX_LEN);
		if (avail == 0u)
			continue;
		take = len - off;
		if (avail < take)
			take = avail;
		for (i = 0; i < take; i++)
			buf[off + i] = (uint8_t)R32(CI_FIFO);
		/* drain any extra trailing bytes in frame if packet was larger */
		for (i = take; i < avail; i++)
			(void)R32(CI_FIFO);
		off += take;
	}
}

/* Single-pass XOR-diff + word-aligned PackBits RLE (updates prev32 in place). */
static uint32_t packbits_xor_words(const uint32_t *cur32, uint32_t *prev32,
				   uint32_t nwords, uint8_t *dst)
{
	uint32_t wi = 0, o = 0;

	while (wi < nwords) {
		uint32_t c = cur32[wi];
		uint32_t d = c ^ prev32[wi];
		if (d == 0u) {
			uint32_t z = 1;
			while (wi + z < nwords && z < 32u) {
				uint32_t c2 = cur32[wi + z];
				if ((c2 ^ prev32[wi + z]) != 0u)
					break;
				z++;
			}
			dst[o++] = (uint8_t)(257u - (z * 4u));
			dst[o++] = 0u;
			wi += z;
		} else {
			uint32_t len_pos = o++;
			uint32_t l = 0;
			prev32[wi] = c;
			dst[o + 0] = (uint8_t)d;
			dst[o + 1] = (uint8_t)(d >> 8);
			dst[o + 2] = (uint8_t)(d >> 16);
			dst[o + 3] = (uint8_t)(d >> 24);
			o += 4u;
			l = 1;
			while (wi + l < nwords && l < 32u) {
				uint32_t c2 = cur32[wi + l];
				uint32_t p2 = prev32[wi + l];
				uint32_t d2 = c2 ^ p2;
				if (d2 == 0u)
					break;
				prev32[wi + l] = c2;
				dst[o + 0] = (uint8_t)d2;
				dst[o + 1] = (uint8_t)(d2 >> 8);
				dst[o + 2] = (uint8_t)(d2 >> 16);
				dst[o + 3] = (uint8_t)(d2 >> 24);
				o += 4u;
				l++;
			}
			dst[len_pos] = (uint8_t)(l * 4u - 1u);
			wi += l;
		}
	}
	return o;
}

static void key_push(uint8_t key, uint8_t pressed)
{
	uint32_t next = (key_head + 1u) & (KEY_Q_CAP - 1u);
	if (next == key_tail)
		return;
	key_q[key_head].key = key;
	key_q[key_head].pressed = pressed;
	key_head = next;
}

static void maybe_calibrate_timer(uint32_t host_ms)
{
	uint64_t ticks = hw_now_ticks();
	host_ms_last = host_ms;
	if (calib_state == 0u) {
		calib_host0 = host_ms;
		calib_hw0 = (uint32_t)ticks;
		calib_state = 1u;
	} else if (calib_state == 1u) {
		uint32_t dm = host_ms - calib_host0;
		if (dm >= 1000u && dm < 10000u) {
			uint32_t dh = (uint32_t)ticks - calib_hw0;
			uint32_t rate = dh / dm;
			if (rate >= 50u && rate <= 200000u)
				hw_ticks_per_ms = rate;
			else
				hw_ticks_per_ms = 0u; /* hw counter didn't advance: fallback to host_ms */
			calib_state = 2u;
		}
	}
}

static void send_frame_reply(void)
{
	doom_fb_hdr_t hdr;
	uint32_t payload_off = 0;
	uint16_t flags = 0;
	uint16_t w = (uint16_t)SCREENWIDTH;
	uint16_t h = (uint16_t)SCREENHEIGHT;
	uint8_t  split_hud = 0u;
	uint16_t aud_bytes = 0;
	uint16_t aud_rate = 0;

	if (res_mode == 2u && gamestate == GS_LEVEL && !automapactive &&
	    !menuactive && !unicam_in_wipe && viewwidth == 240) {
		if (viewheight == 126) {
			w = 240u;
			h = 126u;
			split_hud = 1u;
		} else if (viewheight == 150) {
			w = 240u;
			h = 150u;
		}
	} else if (res_mode == 1u) {
		w = 160u;
		h = 100u;
	}

	if (pal_dirty || palette_changed) {
		uint32_t i;
		for (i = 0; i < 256u; i++) {
			pal_rgb[i * 3u + 0u] = colors[i].r;
			pal_rgb[i * 3u + 1u] = colors[i].g;
			pal_rgb[i * 3u + 2u] = colors[i].b;
		}
		palette_changed = false;
		pal_dirty = 0;
		memcpy(tx_staging + payload_off, pal_rgb, 768u);
		payload_off += 768u;
		flags |= DOOM_FLAG_HAS_PAL;
	}

	if (I_VideoBuffer == NULL && log_len > 0u) {
		memcpy(tx_staging + payload_off, log_buf, log_len);
		payload_off += log_len;
		log_len = 0;
		flags |= DOOM_FLAG_LOG;
	} else if (render_seq == sent_seq && log_len > 0u) {
		memcpy(tx_staging + payload_off, log_buf, log_len);
		payload_off += log_len;
		log_len = 0;
		flags |= DOOM_FLAG_LOG;
	}

	if (I_VideoBuffer != NULL && render_seq != sent_seq) {
		const uint8_t *raw_ptr = I_VideoBuffer;
		uint32_t raw_len = split_hud ? ((uint32_t)w * (uint32_t)h + 320u * 32u)
					     : ((uint32_t)w * (uint32_t)h);
		uint32_t nwords = raw_len >> 2;
		uint32_t rle_len;
		uint64_t tp0 = hw_now_ticks();

		if (w != prev_fb_w || h != prev_fb_h || split_hud != prev_split_hud) {
			force_keyframe = 1u;
			prev_fb_w = w;
			prev_fb_h = h;
			prev_split_hud = split_hud;
		}

		if (split_hud) {
			uint32_t y;
			for (y = 0; y < 126u; y++)
				memcpy(fb_work + y * 240u, I_VideoBuffer + y * 320u, 240u);
			memcpy(fb_work + 240u * 126u, I_VideoBuffer + 168u * 320u, 320u * 32u);
			flags |= DOOM_FLAG_SPLIT_HUD;
			raw_ptr = fb_work;
		} else if (w == 240u && h == 150u) {
			uint32_t y;
			for (y = 0; y < 150u; y++)
				memcpy(fb_work + y * 240u, I_VideoBuffer + y * 320u, 240u);
			raw_ptr = fb_work;
		} else if (w == 160u && h == 100u) {
			uint32_t y, x;
			for (y = 0; y < 100u; y++) {
				const uint32_t *row32 = (const uint32_t *)(I_VideoBuffer + (y * 2u) * 320u);
				uint32_t *dst32 = (uint32_t *)(fb_work + y * 160u);
				for (x = 0; x < 40u; x++) {
					uint32_t w0 = row32[x * 2u];
					uint32_t w1 = row32[x * 2u + 1u];
					dst32[x] = (w0 & 0xFFu) | ((w0 >> 8) & 0xFF00u) |
						   ((w1 & 0xFFu) << 16) | ((w1 << 8) & 0xFF000000u);
				}
			}
			raw_ptr = fb_work;
		}

		if (force_keyframe) {
			memcpy(fb_prev, raw_ptr, raw_len);
			memcpy(tx_staging + payload_off, raw_ptr, raw_len);
			payload_off += raw_len;
			flags |= DOOM_FLAG_HAS_FB;
			force_keyframe = 0;
		} else {
			rle_len = packbits_xor_words((const uint32_t *)raw_ptr,
						     (uint32_t *)fb_prev, nwords,
						     tx_staging + payload_off);
			if (rle_len < raw_len) {
				payload_off += rle_len;
				flags |= DOOM_FLAG_HAS_FB | DOOM_FLAG_RLE | DOOM_FLAG_DELTA;
			} else {
				memcpy(tx_staging + payload_off, raw_ptr, raw_len);
				payload_off += raw_len;
				flags |= DOOM_FLAG_HAS_FB;
			}
		}
		{
			uint64_t tp1 = hw_now_ticks();
			uint32_t div = hw_ticks_per_ms ? (hw_ticks_per_ms / 1000u) : 15u;
			if (div == 0u) div = 1u;
			prof_pack_us = (uint32_t)((tp1 - tp0) / div);
		}
		sent_seq = render_seq;
	}

	if (!host_muted) {
		uint32_t sr = mus_sample_rate();
		uint32_t want_samples = 0u;
		if (!aud_started) {
			if (mus_is_playing() || sfx_any_playing()) {
				aud_started = 1u;
				aud_last_ms = host_ms_last;
				aud_frac_acc = 0u;
				want_samples = (60u * sr) / 1000u; /* low-latency initial prefill */
			}
		} else {
			uint32_t dm = host_ms_last - aud_last_ms;
			aud_last_ms = host_ms_last;
			if (dm > 200u)
				dm = 200u;
			if (dm > 0u) {
				uint32_t num = dm * sr + aud_frac_acc;
				want_samples = num / 1000u;
				aud_frac_acc = num % 1000u;
			}
		}
		if (want_samples > AUD_MAX_SAMPLES)
			want_samples = AUD_MAX_SAMPLES;
		if (want_samples > 0u) {
			uint32_t max_aud = (uint32_t)((sizeof(tx_staging) - payload_off) / 2u);
			if (want_samples > max_aud)
				want_samples = max_aud;
			if (want_samples > 0u) {
				mus_render(aud_tmp, want_samples);
				aud_bytes = (uint16_t)(want_samples * 2u);
				aud_rate = (uint16_t)sr;
				memcpy(tx_staging + payload_off, aud_tmp, aud_bytes);
				payload_off += aud_bytes;
				flags |= DOOM_FLAG_AUDIO;
			}
		}
	} else {
		aud_last_ms = host_ms_last;
	}

	hdr.magic = DOOM_FB_MAGIC;
	hdr.flags = flags;
	hdr.seq = render_seq;
	hdr.width = w;
	hdr.height = h;
	hdr.payload_len = payload_off;
	hdr.cam_ms = DG_GetTicksMs();
	hdr.dbg = hw_ticks_per_ms;
	hdr.aud_bytes = aud_bytes;
	hdr.aud_rate = aud_rate;

	{
		uint64_t tt0 = hw_now_ticks();
		ci_tx_bytes((const uint8_t *)&hdr, sizeof(hdr));
		if (payload_off > 0u)
			ci_tx_bytes(tx_staging, payload_off);
		{
			uint64_t tt1 = hw_now_ticks();
			uint32_t div = hw_ticks_per_ms ? (hw_ticks_per_ms / 1000u) : 15u;
			if (div == 0u) div = 1u;
			prof_tx_us = (uint32_t)((tt1 - tt0) / div);
		}
	}
}

static void poll_host(int wait_for_frame_req)
{
	doom_cmd_pkt_t cmd;

	while (wait_for_frame_req || (R32(CI_STATUS) & CI_ST_RX) != 0u) {
		uint32_t i;
		if (!wait_for_frame_req && (R32(CI_STATUS) & CI_ST_RX) == 0u)
			break;
		ci_rx_exact((uint8_t *)&cmd, sizeof(cmd));
		if (cmd.magic != DOOM_CMD_MAGIC)
			continue;
		maybe_calibrate_timer(cmd.host_ms);
		host_muted = (cmd.n_keys & DOOM_NKEYS_MUTE) ? 1u : 0u;
		cmd.n_keys &= DOOM_NKEYS_MASK;
		if (cmd.n_keys > DOOM_MAX_KEYS)
			cmd.n_keys = DOOM_MAX_KEYS;
		for (i = 0; i < cmd.n_keys; i++)
			key_push(cmd.keys[i].key, cmd.keys[i].pressed);

		if (cmd.cmd == DOOM_CMD_REBOOT) {
			_exit(0);
		} else if (cmd.cmd == DOOM_CMD_MODE) {
			res_mode = (uint8_t)((res_mode + 1u) % 3u);
			unicam_res_mode = res_mode;
			R_SetViewSize(screenblocks, (res_mode == 1u) ? 1 : 0);
			force_keyframe = 1u;
			sent_seq = render_seq - 1u;
			send_frame_reply();
			wait_for_frame_req = 0;
		} else if (cmd.cmd == DOOM_CMD_FRAME) {
			send_frame_reply();
			wait_for_frame_req = 0;
		}
	}
}

void DG_Init(void)
{
	uint32_t id;
	uint64_t ts0, ts1, tf0, tf1;
	volatile uint32_t *sdram_p = (volatile uint32_t *)0x00360000u;
	volatile uint32_t *sram_p = (volatile uint32_t *)0x0F000200u;
	uint32_t i, acc = 0;

	R32(CI_IRQST) = 0x3Fu;
	timer_init();
	unicam_res_mode = res_mode;
	cp15_probe_active = 1;
	id = cp15_read_id();
	cp15_probe_active = 0;

	ts0 = hw_now_ticks();
	for (i = 0; i < 10000u; i++) acc += sdram_p[i & 15u];
	ts1 = hw_now_ticks();
	tf0 = hw_now_ticks();
	for (i = 0; i < 10000u; i++) acc += sram_p[i & 15u];
	tf1 = hw_now_ticks();
	{
		extern int printf(const char *, ...);
		printf("UNICAM HW: CPU=ARM7TDMI ~88.5MHz (%s) sdram10k=%lu 0f00_10k=%lu\n",
		       (id == 0xDEAD0001u) ? "no CP15 cache/MMU" : "CP15 present",
		       (unsigned long)(ts1 - ts0),
		       (unsigned long)(tf1 - tf0));
		printf("UNICAM SRAM: SRAM0 0x0F000000 %lu/512B | SRAM1 0x0F000400 %lu/768B (exec=0x7373 mod 2K)\n",
		       (unsigned long)(__sram0_vma_end - __sram0_vma_start),
		       (unsigned long)(__sram1_vma_end - __sram1_vma_start));
		printf("UNICAM MEM: image=0x%08lx..0x%08lx bus0D=[%08lx,%08lx,%08lx,%08lx]\n",
		       (unsigned long)(uintptr_t)__image_start,
		       (unsigned long)(uintptr_t)__image_end,
		       (unsigned long)R32(0x0D000000u),
		       (unsigned long)R32(0x0D000004u),
		       (unsigned long)R32(0x0D000008u),
		       (unsigned long)R32(0x0D00000Cu));
		printf("UNICAM AV: video=%s->host upscale (F11=mode F5=detail) audio=8000Hz S16_LE (MUS+8ch SFX F9=mute)\n",
		       (res_mode == 2u) ? "240x126+320x32HUD" :
		       (res_mode == 1u) ? "160x100" : "320x200");
		(void)acc;
	}
	render_seq = 0;
	sent_seq = 0;
	pal_dirty = 1;
	force_keyframe = 1;
	prof_last_draw_ticks = hw_now_ticks();
	poll_host(0);
}

void DG_DrawFrame(void)
{
	uint64_t now = hw_now_ticks();
	uint32_t div = hw_ticks_per_ms ? (hw_ticks_per_ms / 1000u) : 15u;
	if (div == 0u) div = 1u;
	prof_render_us = (uint32_t)((now - prof_last_draw_ticks) / div);
	render_seq++;
	poll_host(0);
	if ((render_seq % 15u) == 0u) {
		extern int printf(const char *, ...);
		printf("PROF f=%lu m=%u(%dx%d) d=%d render=%luus pack=%luus tx=%luus sfx=%d tmr=%lu/ms\n",
		       (unsigned long)render_seq,
		       (unsigned)res_mode,
		       viewwidth, viewheight,
		       detailLevel,
		       (unsigned long)prof_render_us,
		       (unsigned long)prof_pack_us,
		       (unsigned long)prof_tx_us,
		       sfx_active_count(),
		       (unsigned long)hw_ticks_per_ms);
	}
	prof_last_draw_ticks = hw_now_ticks();
}

uint32_t DG_GetTicksMs(void)
{
	if (hw_ticks_per_ms == 0u) {
		poll_host(0);
		return host_ms_last;
	}
	return (uint32_t)(hw_now_ticks() / (uint64_t)hw_ticks_per_ms);
}

void DG_SleepMs(uint32_t ms)
{
	uint32_t start = DG_GetTicksMs();
	while ((uint32_t)(DG_GetTicksMs() - start) < ms)
		poll_host(0);
}

int DG_GetKey(int *pressed, unsigned char *key)
{
	poll_host(0);
	if (key_head == key_tail)
		return 0;
	*key = key_q[key_tail].key;
	*pressed = key_q[key_tail].pressed;
	key_tail = (key_tail + 1u) & (KEY_Q_CAP - 1u);
	return 1;
}

void DG_SetWindowTitle(const char *title)
{
	(void)title;
}

void unicam_report_error(const char *msg)
{
	doom_cmd_pkt_t cmd;
	doom_fb_hdr_t hdr;
	uint32_t mlen = 0;

	if (msg)
		mlen = (uint32_t)strlen(msg);
	if (mlen > 512u)
		mlen = 512u;

	for (;;) {
		ci_rx_exact((uint8_t *)&cmd, sizeof(cmd));
		if (cmd.magic != DOOM_CMD_MAGIC)
			continue;
		if (cmd.cmd == DOOM_CMD_REBOOT)
			_exit(0);
		hdr.magic = DOOM_FB_MAGIC;
		hdr.flags = DOOM_FLAG_ERR;
		hdr.seq = render_seq;
		hdr.width = 0;
		hdr.height = 0;
		hdr.payload_len = mlen;
		hdr.cam_ms = 0;
		hdr.dbg = 0;
		hdr.aud_bytes = 0;
		hdr.aud_rate = 0;
		ci_tx_bytes((const uint8_t *)&hdr, sizeof(hdr));
		if (mlen > 0u)
			ci_tx_bytes((const uint8_t *)msg, mlen);
	}
}

void unicam_log_write(const char *buf, int len)
{
	int i;
	for (i = 0; i < len; i++) {
		if (log_len < sizeof(log_buf))
			log_buf[log_len++] = buf[i];
	}
	if ((R32(CI_STATUS) & CI_ST_RX) != 0u)
		poll_host(0);
}

static void put_hex32(char *dst, uint32_t v)
{
	static const char hx[] = "0123456789ABCDEF";
	int i;
	dst[0] = '0';
	dst[1] = 'x';
	for (i = 0; i < 8; i++)
		dst[2 + i] = hx[(v >> (28 - i * 4)) & 0xFu];
}

void unicam_report_abort(uint32_t kind, uint32_t lr_val, uint32_t sp_val)
{
	char msg[64] = "ARM EXC ? lr=0x00000000 sp=0x00000000";
	msg[8] = (char)('0' + (kind & 7u));
	put_hex32(msg + 13, lr_val);
	put_hex32(msg + 27, sp_val);
	msg[37] = '\0';
	unicam_report_error(msg);
}

int main(void)
{
	static char *argv[] = { "doom", "-iwad", "MEMWAD", NULL };

	doomgeneric_Create(3, argv);
	for (;;) {
		doomgeneric_Tick();
		poll_host(0);
	}
}
