#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/ioctl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <X11/XKBlib.h>

#include "../port/doom_proto.h"

/* Doom keycodes (matching doomkeys.h) */
#define DK_RIGHTARROW   0xae
#define DK_LEFTARROW    0xac
#define DK_UPARROW      0xad
#define DK_DOWNARROW    0xaf
#define DK_STRAFE_L     0xa0
#define DK_STRAFE_R     0xa1
#define DK_USE          0xa2
#define DK_FIRE         0xa3
#define DK_ESCAPE       27
#define DK_ENTER        13
#define DK_TAB          9
#define DK_BACKSPACE    0x7f
#define DK_EQUALS       0x3d
#define DK_MINUS        0x2d
#define DK_RSHIFT       (0x80 + 0x36)
#define DK_RCTRL        (0x80 + 0x1d)
#define DK_RALT         (0x80 + 0x38)
#define DK_F1           (0x80 + 0x3b)
#define DK_F10          (0x80 + 0x44)

struct uf_stream_req {
	uint64_t user_buf;
	uint32_t len;
	uint32_t chunk_size;
};

#define UF_IOC_MAGIC        'U'
#define UF_IOC_STREAM_READ  _IOWR(UF_IOC_MAGIC, 1, struct uf_stream_req)
#define UF_IOC_STREAM_WRITE _IOWR(UF_IOC_MAGIC, 2, struct uf_stream_req)

#define MAX_M_CHUNK         120
#define STREAM_CHUNK        255
#define STAGE2_TEMP_ADDR    0x00400000u
#define LOAD_BLK_MAX        (1024u * 1024u)

static int cam_fd = -1;

static uint32_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)(ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL);
}

static void put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (v >> 24) & 0xff;
	p[1] = (v >> 16) & 0xff;
	p[2] = (v >> 8) & 0xff;
	p[3] = v & 0xff;
}

static uint32_t ror32(uint32_t v, int bits)
{
	return (v >> bits) | (v << (32 - bits));
}

static uint32_t calc_chk(const uint8_t *buf, size_t len)
{
	uint32_t c = 0;
	for (size_t i = 0; i < len; i++) {
		c ^= buf[i];
		c += (c << 3);
		c = ror32(c, 27);
	}
	return c;
}

static uint8_t *slurp_file(const char *path, size_t *out_len)
{
	FILE *f = fopen(path, "rb");
	long sz;
	uint8_t *buf;
	if (!f) {
		perror(path);
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (sz <= 0) {
		fclose(f);
		fprintf(stderr, "%s: empty\n", path);
		return NULL;
	}
	buf = malloc((size_t)sz);
	if (!buf || fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
		perror("fread");
		free(buf);
		fclose(f);
		return NULL;
	}
	fclose(f);
	*out_len = (size_t)sz;
	return buf;
}

static void tpdu_drain(int ms)
{
	struct pollfd p = { .fd = cam_fd, .events = POLLIN };
	uint8_t buf[512];
	while (poll(&p, 1, ms) > 0) {
		if (read(cam_fd, buf, sizeof(buf)) <= 0)
			break;
		ms = 5;
	}
}

static int wait_tsb(int ms)
{
	struct pollfd p = { .fd = cam_fd, .events = POLLIN };
	uint8_t buf[512];
	while (poll(&p, 1, ms) > 0) {
		int n = read(cam_fd, buf, sizeof(buf));
		if (n >= 4 && buf[2] == 0x80)
			return 0;
		if (n <= 0)
			break;
	}
	return -1;
}

static int hook_write_m(uint32_t addr, const uint8_t *data, size_t len)
{
	for (size_t off = 0; off < len; ) {
		uint8_t req[10 + MAX_M_CHUNK];
		size_t n = len - off;
		if (n > MAX_M_CHUNK)
			n = MAX_M_CHUNK;
		req[0] = 0x00;
		req[1] = 0x01;
		req[2] = 0xa0;
		req[3] = (uint8_t)(6 + n);
		req[4] = 0x01;
		req[5] = 'M';
		put_be32(req + 6, addr + (uint32_t)off);
		memcpy(req + 10, data + off, n);
		if (write(cam_fd, req, 10 + n) != (ssize_t)(10 + n))
			return -1;
		if (wait_tsb(500) < 0)
			return -1;
		off += n;
	}
	return 0;
}

static int hook_read_d(uint32_t addr, uint8_t *out, size_t len)
{
	uint8_t req[10] = { 0x00, 0x01, 0xa0, 0x06, 0x01, 'D' };
	uint8_t tc[5] = { 0x00, 0x01, 0x82, 0x01, 0x01 };
	uint8_t buf[1024];
	struct pollfd p = { .fd = cam_fd, .events = POLLIN };
	int got = 0;

	tpdu_drain(10);
	put_be32(req + 6, addr);
	if (write(cam_fd, req, sizeof(req)) != sizeof(req))
		return -1;
	if (wait_tsb(500) < 0)
		return -1;
	if (write(cam_fd, tc, sizeof(tc)) != sizeof(tc))
		return -1;

	while (got < (int)sizeof(buf)) {
		if (poll(&p, 1, 500) <= 0)
			break;
		int n = read(cam_fd, buf + got, sizeof(buf) - got);
		if (n <= 0)
			break;
		got += n;
		for (int i = 0; i + 10 + (int)len <= got; i++) {
			if (buf[i] == 0x83 && buf[i + 1] == 0x01 &&
			    buf[i + 2] == 0x01 && buf[i + 3] == 0x80 &&
			    buf[i + 4] == 0x02) {
				uint32_t echo = buf[i + 6] | (buf[i + 7] << 8) |
					(buf[i + 8] << 16) | ((uint32_t)buf[i + 9] << 24);
				if (echo != addr)
					continue;
				memcpy(out, buf + i + 10, len);
				return 0;
			}
		}
	}
	return -1;
}

static int hook_jump_j(uint32_t addr)
{
	uint8_t req[10] = { 0x00, 0x01, 0xa0, 0x06, 0x01, 'J' };
	tpdu_drain(10);
	put_be32(req + 6, addr);
	return write(cam_fd, req, sizeof(req)) == sizeof(req) ? 0 : -1;
}

static int stream_write(const void *buf, uint32_t len)
{
	struct uf_stream_req req = { (uintptr_t)buf, len, STREAM_CHUNK };
	if (ioctl(cam_fd, UF_IOC_STREAM_WRITE, &req) < 0) {
		perror("UF_IOC_STREAM_WRITE");
		return -1;
	}
	return 0;
}

static int stream_read(void *buf, uint32_t len)
{
	struct uf_stream_req req = { (uintptr_t)buf, len, STREAM_CHUNK };
	for (int tries = 0; tries < 5; tries++) {
		if (ioctl(cam_fd, UF_IOC_STREAM_READ, &req) == 0)
			return 0;
		if (errno != ETIMEDOUT)
			break;
	}
	perror("UF_IOC_STREAM_READ");
	return -1;
}

static int stage2_upload_region(const char *label, uint32_t base_addr,
				const uint8_t *data, size_t len)
{
	uint32_t t0 = now_ms();
	for (size_t off = 0; off < len; ) {
		uint32_t chunk = (uint32_t)(len - off);
		uint32_t cmd[3];
		uint32_t ack[2];
		uint32_t exp_chk;

		if (chunk > LOAD_BLK_MAX)
			chunk = LOAD_BLK_MAX;
		cmd[0] = STAGE2_CMD_LOAD;
		cmd[1] = base_addr + (uint32_t)off;
		cmd[2] = chunk;

		if (stream_write(cmd, sizeof(cmd)) < 0)
			return -1;
		if (stream_write(data + off, chunk) < 0)
			return -1;
		if (stream_read(ack, sizeof(ack)) < 0)
			return -1;

		exp_chk = calc_chk(data + off, chunk);
		if (ack[1] != chunk || ack[0] != exp_chk) {
			fprintf(stderr, "%s verify mismatch @0x%08x: got chk=%08x len=%u, exp chk=%08x len=%u\n",
				label, cmd[1], ack[0], ack[1], exp_chk, chunk);
			return -1;
		}
		off += chunk;
		printf("  %s: %zu / %zu B (chk OK)\n", label, off, len);
	}
	uint32_t dt = now_ms() - t0;
	printf("  %s done in %.2f s (%.1f KB/s)\n", label, dt / 1000.0,
	       dt ? (len / 1024.0) / (dt / 1000.0) : 0.0);
	return 0;
}

static int stage2_exec(uint32_t addr)
{
	uint32_t cmd[3] = { STAGE2_CMD_EXEC, addr, 0 };
	return stream_write(cmd, sizeof(cmd));
}

static int boot_stage2(const uint8_t *st2, size_t st2_len)
{
	uint8_t verify[236];
	uint8_t tc[5] = { 0x00, 0x01, 0x82, 0x01, 0x01 };
	uint8_t banner[4];
	int flags;

	printf("Cold-booting stage2_loader (%zu B) via firmware RAM hook...\n", st2_len);
	flags = fcntl(cam_fd, F_GETFL, 0);
	fcntl(cam_fd, F_SETFL, flags | O_NONBLOCK);
	tpdu_drain(20);

	if (write(cam_fd, tc, sizeof(tc)) == sizeof(tc))
		tpdu_drain(50);

	if (hook_write_m(STAGE2_TEMP_ADDR, st2, st2_len) < 0) {
		fprintf(stderr, "hook_write_m failed (is firmware RAM hook active?)\n");
		return -1;
	}
	for (size_t off = 0; off < st2_len; ) {
		size_t n = st2_len - off;
		if (n > 200) n = 200;
		if (hook_read_d(STAGE2_TEMP_ADDR + (uint32_t)off, verify, n) < 0 ||
		    memcmp(verify, st2 + off, n) != 0) {
			fprintf(stderr, "stage2 verify failed at +0x%zx\n", off);
			return -1;
		}
		off += n;
	}
	if (hook_jump_j(STAGE2_TEMP_ADDR) < 0) {
		fprintf(stderr, "hook_jump_j failed\n");
		return -1;
	}
	fcntl(cam_fd, F_SETFL, flags & ~O_NONBLOCK);
	if (stream_read(banner, 4) < 0)
		return -1;
	if (memcmp(banner, "DOOM", 4) != 0) {
		fprintf(stderr, "bad stage2 banner: %02x %02x %02x %02x\n",
			banner[0], banner[1], banner[2], banner[3]);
		return -1;
	}
	printf("Bare-metal stage2_loader active at 0x%08x!\n", STAGE2_ADDR);
	return 0;
}

static uint8_t map_keysym(KeySym ks)
{
	switch (ks) {
	case XK_Up: case XK_w: case XK_W:       return DK_UPARROW;
	case XK_Down: case XK_s: case XK_S:     return DK_DOWNARROW;
	case XK_Left: case XK_a: case XK_A:     return DK_LEFTARROW;
	case XK_Right: case XK_d: case XK_D:    return DK_RIGHTARROW;
	case XK_comma: case XK_q: case XK_Q:    return DK_STRAFE_L;
	case XK_period: case XK_e: case XK_E:   return DK_STRAFE_R;
	case XK_Control_L: case XK_Control_R:
	case XK_f: case XK_F:                   return DK_FIRE;
	case XK_space:                          return DK_USE;
	case XK_Shift_L: case XK_Shift_R:
	case XK_r: case XK_R:                   return DK_RSHIFT;
	case XK_Alt_L: case XK_Alt_R:           return DK_RALT;
	case XK_Return: case XK_KP_Enter:       return DK_ENTER;
	case XK_Escape:                         return DK_ESCAPE;
	case XK_Tab:                            return DK_TAB;
	case XK_BackSpace:                      return DK_BACKSPACE;
	case XK_equal: case XK_plus:            return DK_EQUALS;
	case XK_minus:                          return DK_MINUS;
	default:
		if (ks >= XK_0 && ks <= XK_9)
			return (uint8_t)('0' + (ks - XK_0));
		if (ks >= XK_F1 && ks <= XK_F10)
			return (uint8_t)(DK_F1 + (ks - XK_F1));
		if (ks == XK_y || ks == XK_Y) return 'y';
		if (ks == XK_n || ks == XK_N) return 'n';
		return 0;
	}
}

static int decode_rle(const uint8_t *src, uint32_t src_len, uint8_t *dst, uint32_t dst_len)
{
	uint32_t i = 0, o = 0;
	while (i < src_len && o < dst_len) {
		uint8_t c = src[i++];
		if (c < 128) {
			uint32_t n = c + 1u;
			if (i + n > src_len) n = src_len - i;
			if (o + n > dst_len) n = dst_len - o;
			memcpy(dst + o, src + i, n);
			i += n;
			o += n;
		} else {
			uint32_t n = 257u - c;
			if (i >= src_len) break;
			uint8_t v = src[i++];
			if (o + n > dst_len) n = dst_len - o;
			memset(dst + o, v, n);
			o += n;
		}
	}
	return (o == dst_len) ? 0 : -1;
}

static uint32_t scale_channel(uint8_t c, unsigned long mask)
{
	int shift = 0, bits = 0;
	uint32_t maxv;

	if (!mask)
		return 0;
	while (((mask >> shift) & 1UL) == 0)
		shift++;
	while ((mask >> (shift + bits)) & 1UL)
		bits++;
	maxv = (1u << bits) - 1u;
	return (((uint32_t)c * maxv + 127u) / 255u) << shift;
}

typedef struct {
	int i0, i1;
	uint16_t w;
} bl_coord_t;

static void build_bl_coords(bl_coord_t *out, int dst_n, int src_n)
{
	int max_fp8 = (src_n - 1) << 8;
	for (int d = 0; d < dst_n; d++) {
		int fp = ((2 * d + 1) * src_n * 128) / dst_n - 128;
		if (fp < 0) fp = 0;
		if (fp > max_fp8) fp = max_fp8;
		int i0 = fp >> 8;
		uint16_t w = (uint16_t)(fp & 255);
		int i1 = (i0 + 1 < src_n && w > 0) ? (i0 + 1) : i0;
		out[d].i0 = i0;
		out[d].i1 = i1;
		out[d].w = w;
	}
}

static inline uint32_t lerp_rgb_swar(uint32_t c0, uint32_t c1, uint32_t w)
{
	uint32_t iw = 256u - w;
	uint32_t rb = (((c0 & 0x00FF00FFu) * iw + (c1 & 0x00FF00FFu) * w) >> 8) & 0x00FF00FFu;
	uint32_t g  = (((c0 & 0x0000FF00u) * iw + (c1 & 0x0000FF00u) * w) >> 8) & 0x0000FF00u;
	return rb | g;
}

static void hscale_row_bilinear(const uint8_t *src, const uint32_t *pal32,
				const bl_coord_t *xc, uint32_t *dst_rgb, int dst_w)
{
	for (int x = 0; x < dst_w; x++) {
		uint32_t c0 = pal32[src[xc[x].i0]];
		uint16_t w = xc[x].w;
		dst_rgb[x] = w ? lerp_rgb_swar(c0, pal32[src[xc[x].i1]], w) : c0;
	}
}

static void save_ppm_view(const char *path, const uint8_t *idx, const uint32_t *pal,
			  int cur_w, int cur_h, int split_hud, int out_w, int out_h, int bilinear)
{
	FILE *f = fopen(path, "wb");
	if (!f) return;
	fprintf(f, "P6\n%d %d\n255\n", out_w, out_h);
	int split_y = split_hud ? ((out_h * 168) / 200) : out_h;
	bl_coord_t *xc_3d = malloc((size_t)out_w * sizeof(bl_coord_t));
	bl_coord_t *xc_hud = malloc((size_t)out_w * sizeof(bl_coord_t));
	bl_coord_t *yc_3d = malloc((size_t)split_y * sizeof(bl_coord_t));
	bl_coord_t *yc_hud = split_hud ? malloc((size_t)(out_h - split_y) * sizeof(bl_coord_t)) : NULL;
	uint32_t *r0 = malloc((size_t)out_w * sizeof(uint32_t));
	uint32_t *r1 = malloc((size_t)out_w * sizeof(uint32_t));
	build_bl_coords(xc_3d, out_w, cur_w);
	build_bl_coords(xc_hud, out_w, 320);
	build_bl_coords(yc_3d, split_y, cur_h);
	if (split_hud)
		build_bl_coords(yc_hud, out_h - split_y, 32);

	for (int y = 0; y < out_h; y++) {
		if (!bilinear) {
			const uint8_t *row_src;
			int row_w;
			if (split_hud && y >= split_y) {
				int sy = ((y - split_y) * 32) / (out_h - split_y);
				row_src = idx + cur_w * cur_h + sy * 320;
				row_w = 320;
			} else {
				int sy = (y * cur_h) / split_y;
				row_src = idx + sy * cur_w;
				row_w = cur_w;
			}
			for (int x = 0; x < out_w; x++) {
				uint32_t c = pal[row_src[(x * row_w) / out_w]];
				uint8_t rgb[3] = { (c >> 16) & 0xff, (c >> 8) & 0xff, c & 0xff };
				fwrite(rgb, 1, 3, f);
			}
			continue;
		}
		const uint8_t *base;
		const bl_coord_t *xc;
		bl_coord_t yc;
		int stride;
		if (split_hud && y >= split_y) {
			base = idx + cur_w * cur_h;
			stride = 320;
			xc = xc_hud;
			yc = yc_hud[y - split_y];
		} else {
			base = idx;
			stride = cur_w;
			xc = xc_3d;
			yc = yc_3d[y];
		}
		hscale_row_bilinear(base + yc.i0 * stride, pal, xc, r0, out_w);
		if (yc.w)
			hscale_row_bilinear(base + yc.i1 * stride, pal, xc, r1, out_w);
		for (int x = 0; x < out_w; x++) {
			uint32_t c = yc.w ? lerp_rgb_swar(r0[x], r1[x], yc.w) : r0[x];
			uint8_t rgb[3] = { (c >> 16) & 0xff, (c >> 8) & 0xff, c & 0xff };
			fwrite(rgb, 1, 3, f);
		}
	}
	free(r0); free(r1); free(xc_3d); free(xc_hud); free(yc_3d); free(yc_hud);
	fclose(f);
}

static void write_wav_hdr(FILE *f, uint32_t rate, uint32_t data_bytes)
{
	uint32_t riff_sz = 36u + data_bytes;
	uint32_t fmt_sz = 16u;
	uint16_t pcm_fmt = 1u;
	uint16_t chans = 1u;
	uint32_t byte_rate = rate * 2u;
	uint16_t block_align = 2u;
	uint16_t bits = 16u;
	uint8_t h[44];

	memcpy(h + 0, "RIFF", 4);
	memcpy(h + 4, &riff_sz, 4);
	memcpy(h + 8, "WAVE", 4);
	memcpy(h + 12, "fmt ", 4);
	memcpy(h + 16, &fmt_sz, 4);
	memcpy(h + 20, &pcm_fmt, 2);
	memcpy(h + 22, &chans, 2);
	memcpy(h + 24, &rate, 4);
	memcpy(h + 28, &byte_rate, 4);
	memcpy(h + 32, &block_align, 2);
	memcpy(h + 34, &bits, 2);
	memcpy(h + 36, "data", 4);
	memcpy(h + 40, &data_bytes, 4);
	fseek(f, 0, SEEK_SET);
	fwrite(h, 1, sizeof(h), f);
}

#define RX_MAX_PAYLOAD 96000u

int main(int argc, char **argv)
{
	const char *dev = "/dev/unicam_fast";
	const char *st2_path = "build/stage2_loader.bin";
	const char *doom_path = "build/doom.bin";
	const char *wad_path = NULL;
	const char *ppm_path = NULL;
	const char *wav_path = NULL;
	const char *audio_dev = NULL;
	int warm = 0, no_wad = 0, no_load = 0, headless = 0, auto_start = 0, no_audio = 0, bilinear = 1;
	double scale = 1.5;

	signal(SIGPIPE, SIG_IGN);

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--dev") && i + 1 < argc) dev = argv[++i];
		else if (!strcmp(argv[i], "--stage2") && i + 1 < argc) st2_path = argv[++i];
		else if (!strcmp(argv[i], "--doom") && i + 1 < argc) doom_path = argv[++i];
		else if (!strcmp(argv[i], "--wad") && i + 1 < argc) wad_path = argv[++i];
		else if (!strcmp(argv[i], "--scale") && i + 1 < argc) scale = atof(argv[++i]);
		else if (!strcmp(argv[i], "--nearest")) bilinear = 0;
		else if (!strcmp(argv[i], "--bilinear")) bilinear = 1;
		else if (!strcmp(argv[i], "--warm")) warm = 1;
		else if (!strcmp(argv[i], "--no-wad")) no_wad = 1;
		else if (!strcmp(argv[i], "--no-load")) no_load = 1;
		else if (!strcmp(argv[i], "--no-audio")) no_audio = 1;
		else if (!strcmp(argv[i], "--audio-dev") && i + 1 < argc) audio_dev = argv[++i];
		else if (!strcmp(argv[i], "--audio-wav") && i + 1 < argc) wav_path = argv[++i];
		else if (!strcmp(argv[i], "--auto-start")) auto_start = 1;
		else if (!strcmp(argv[i], "--headless") && i + 1 < argc) headless = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--ppm") && i + 1 < argc) ppm_path = argv[++i];
		else {
			fprintf(stderr, "Usage: %s [--dev /dev/unicam_fast] [--doom doom.bin] [--wad file.wad] [--stage2 stage2_loader.bin] [--warm] [--no-wad] [--no-load] [--no-audio] [--audio-dev hw:0,0] [--audio-wav out.wav] [--scale 1.5] [--bilinear|--nearest] [--auto-start] [--headless N] [--ppm out.ppm]\n", argv[0]);
			return 1;
		}
	}

	if (!wad_path)
		wad_path = (access("wad/doom1.wad", R_OK) == 0) ? "wad/doom1.wad"
			   : (access("private/wad/doom1.wad", R_OK) == 0) ? "private/wad/doom1.wad"
			   : "wad/doom1.wad";

	cam_fd = open(dev, O_RDWR);
	if (cam_fd < 0) {
		perror(dev);
		return 1;
	}

	if (!no_load) {
		if (!warm) {
			size_t st2_len;
			uint8_t *st2 = slurp_file(st2_path, &st2_len);
			if (!st2) return 1;
			if (boot_stage2(st2, st2_len) < 0) {
				free(st2);
				return 1;
			}
			free(st2);
		}
		if (!no_wad) {
			size_t wad_len;
			uint8_t *wad = slurp_file(wad_path, &wad_len);
			if (!wad) return 1;
			if (stage2_upload_region("WAD", WAD_LOAD_ADDR, wad, wad_len) < 0) {
				free(wad);
				return 1;
			}
			free(wad);
		}
		{
			size_t doom_len;
			uint8_t *doom = slurp_file(doom_path, &doom_len);
			if (!doom) return 1;
			if (stage2_upload_region("doom.bin", DOOM_LOAD_ADDR, doom, doom_len) < 0) {
				free(doom);
				return 1;
			}
			free(doom);
		}
		printf("Launching Doom bare-metal at 0x%08x...\n", DOOM_LOAD_ADDR);
		if (stage2_exec(DOOM_LOAD_ADDR) < 0)
			return 1;
	}

	Display *dpy = NULL;
	Window win = 0;
	GC gc = 0;
	XImage *ximg = NULL;
	Visual *vis = NULL;
	if (scale < 0.5) scale = 1.5;
	int win_w = (int)(320.0 * scale + 0.5);
	int win_h = (int)(200.0 * scale + 0.5);

	if (!headless) {
		dpy = XOpenDisplay(NULL);
		if (!dpy) {
			fprintf(stderr, "XOpenDisplay failed (set DISPLAY)\n");
			return 1;
		}
		int scr = DefaultScreen(dpy);
		vis = DefaultVisual(dpy, scr);
		int depth = DefaultDepth(dpy, scr);
		if (depth != 15 && depth != 16 && depth != 24 && depth != 32) {
			fprintf(stderr, "Unsupported X11 depth %d (need 15/16/24/32-bit TrueColor)\n", depth);
			return 1;
		}
		win = XCreateSimpleWindow(dpy, RootWindow(dpy, scr), 0, 0,
					  win_w, win_h, 0, 0, 0);
		XStoreName(dpy, win, "UniCam Bare-Metal DOOM (PCMCIA)");
		XSelectInput(dpy, win, ExposureMask | KeyPressMask | KeyReleaseMask | StructureNotifyMask);
		int det = 0;
		XkbSetDetectableAutoRepeat(dpy, True, &det);
		XMapWindow(dpy, win);
		gc = XCreateGC(dpy, win, 0, NULL);
		ximg = XCreateImage(dpy, vis, depth, ZPixmap, 0, NULL,
				    win_w, win_h, (depth <= 16) ? 16 : 32, 0);
		if (!ximg || (ximg->bits_per_pixel != 16 && ximg->bits_per_pixel != 32)) {
			fprintf(stderr, "Unsupported XImage bpp=%d\n", ximg ? ximg->bits_per_pixel : -1);
			return 1;
		}
		ximg->data = calloc((size_t)ximg->bytes_per_line * (size_t)win_h, 1);
		XFlush(dpy);
	}

	uint8_t *rx_payload = malloc(RX_MAX_PAYLOAD);
	uint8_t *idx_buf = calloc(320 * 200, 1);
	FILE *audio_pipe = NULL;
	FILE *wav_file = NULL;
	uint32_t wav_rate = 8000u;
	uint32_t wav_bytes = 0u;
	uint64_t total_aud_bytes = 0u;
	uint32_t pal32[256];
	uint32_t pal_x[256];
	uint32_t r_lut[256], g_lut[256], b_lut[256];
	memset(pal32, 0, sizeof(pal32));
	memset(pal_x, 0, sizeof(pal_x));
	if (vis) {
		for (int c = 0; c < 256; c++) {
			r_lut[c] = scale_channel((uint8_t)c, vis->red_mask);
			g_lut[c] = scale_channel((uint8_t)c, vis->green_mask);
			b_lut[c] = scale_channel((uint8_t)c, vis->blue_mask);
		}
	}

	if (wav_path) {
		wav_file = fopen(wav_path, "wb");
		if (!wav_file) {
			perror(wav_path);
			return 1;
		}
		write_wav_hdr(wav_file, wav_rate, 0u);
	}

	doom_cmd_pkt_t cmd;
	doom_fb_hdr_t hdr;
	uint32_t frames = 0, fps_t0 = now_ms(), fps_frames = 0;
	uint8_t toggle_mode = 0, want_reboot = 0;
	int cur_w = 320, cur_h = 200;

	for (;;) {
		memset(&cmd, 0, sizeof(cmd));
		cmd.magic = DOOM_CMD_MAGIC;
		cmd.cmd = DOOM_CMD_FRAME;
		cmd.host_ms = now_ms();

		if (dpy) {
			while (XPending(dpy) && cmd.n_keys < DOOM_MAX_KEYS) {
				XEvent ev;
				XNextEvent(dpy, &ev);
				if (ev.type == KeyPress || ev.type == KeyRelease) {
					KeySym ks = XLookupKeysym(&ev.xkey, 0);
					if (ev.type == KeyPress && ks == XK_F8) {
						bilinear ^= 1;
						continue;
					}
					if (ev.type == KeyPress && ks == XK_F9) {
						no_audio ^= 1;
						continue;
					}
					if (ev.type == KeyPress && ks == XK_F11) {
						toggle_mode = 1;
						continue;
					}
					if (ev.type == KeyPress && ks == XK_F12) {
						want_reboot = 1;
						continue;
					}
					uint8_t dk = map_keysym(ks);
					if (dk) {
						cmd.keys[cmd.n_keys].key = dk;
						cmd.keys[cmd.n_keys].pressed = (ev.type == KeyPress) ? 1 : 0;
						cmd.n_keys++;
					}
				}
			}
			if (want_reboot)
				cmd.cmd = DOOM_CMD_REBOOT;
			else if (toggle_mode) {
				cmd.cmd = DOOM_CMD_MODE;
				toggle_mode = 0;
			}
		} else if (auto_start) {
			static uint32_t last_enter_f = 0;
			if ((frames == 3 || frames == 6 || frames == 9 || frames == 12) &&
			    last_enter_f != frames) {
				cmd.keys[0].key = DK_ENTER;
				cmd.keys[0].pressed = 1;
				cmd.keys[1].key = DK_ENTER;
				cmd.keys[1].pressed = 0;
				cmd.n_keys = 2;
				last_enter_f = frames;
			}
		}

		if (no_audio)
			cmd.n_keys |= DOOM_NKEYS_MUTE;

		if (stream_write(&cmd, sizeof(cmd)) < 0)
			break;
		if (want_reboot) {
			printf("Sent DOOM_CMD_REBOOT to CAM -> stage2_loader ready for --warm reload.\n");
			break;
		}
		if (stream_read(&hdr, sizeof(hdr)) < 0)
			break;
		if (hdr.magic != DOOM_FB_MAGIC) {
			fprintf(stderr, "bad fb magic: 0x%04x\n", hdr.magic);
			break;
		}
		if (hdr.payload_len > RX_MAX_PAYLOAD) {
			fprintf(stderr, "bad payload_len: %u\n", hdr.payload_len);
			break;
		}
		if (hdr.payload_len > 0 && stream_read(rx_payload, hdr.payload_len) < 0)
			break;

		if (hdr.flags & DOOM_FLAG_ERR) {
			rx_payload[hdr.payload_len] = '\0';
			fprintf(stderr, "CAM I_Error: %s\n", (char *)rx_payload);
			break;
		}

		uint32_t aud_len = (hdr.flags & DOOM_FLAG_AUDIO) ? (uint32_t)hdr.aud_bytes : 0u;
		if (aud_len > hdr.payload_len) {
			fprintf(stderr, "bad aud_bytes=%u > payload_len=%u\n", aud_len, hdr.payload_len);
			break;
		}
		uint32_t off = 0;
		if (hdr.flags & DOOM_FLAG_HAS_PAL) {
			if (off + 768u + aud_len > hdr.payload_len) {
				fprintf(stderr, "truncated PAL payload\n");
				break;
			}
			for (int i = 0; i < 256; i++) {
				uint8_t r = rx_payload[off + i * 3 + 0];
				uint8_t g = rx_payload[off + i * 3 + 1];
				uint8_t b = rx_payload[off + i * 3 + 2];
				pal32[i] = ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
				if (vis) {
					pal_x[i] = scale_channel(r, vis->red_mask) |
						   scale_channel(g, vis->green_mask) |
						   scale_channel(b, vis->blue_mask);
				}
			}
			off += 768u;
		}
		if (hdr.flags & DOOM_FLAG_LOG) {
			uint32_t ll = hdr.payload_len - off - aud_len;
			if (ll > 0) {
				fwrite(rx_payload + off, 1, ll, stdout);
				fflush(stdout);
			}
			off += ll;
		}

		if (hdr.flags & DOOM_FLAG_HAS_FB) {
			int w = hdr.width, h = hdr.height;
			int split_hud = (hdr.flags & DOOM_FLAG_SPLIT_HUD) ? 1 : 0;
			uint32_t raw_bytes = split_hud ? (uint32_t)(w * h + 320 * 32)
						       : (uint32_t)(w * h);
			uint32_t fb_len = hdr.payload_len - off - aud_len;
			static uint8_t dec_buf[320 * 200];
			if (raw_bytes <= 320u * 200u) {
				cur_w = w;
				cur_h = h;
				if (hdr.flags & DOOM_FLAG_DELTA) {
					if (hdr.flags & DOOM_FLAG_RLE)
						decode_rle(rx_payload + off, fb_len, dec_buf, raw_bytes);
					else
						memcpy(dec_buf, rx_payload + off, (size_t)raw_bytes);
					for (uint32_t i = 0; i < raw_bytes; i++)
						idx_buf[i] ^= dec_buf[i];
				} else if (hdr.flags & DOOM_FLAG_RLE) {
					decode_rle(rx_payload + off, fb_len, idx_buf, raw_bytes);
				} else {
					memcpy(idx_buf, rx_payload + off, (size_t)raw_bytes);
				}
			}
			off += fb_len;
			frames++;
			fps_frames++;

			if (ppm_path && frames == (headless ? (uint32_t)headless : 1u))
				save_ppm_view(ppm_path, idx_buf, pal32, cur_w, cur_h, split_hud, win_w, win_h, bilinear);

			if (dpy) {
				static int *sx_lut_3d = NULL, *sx_lut_hud = NULL;
				static bl_coord_t *xc_3d = NULL, *xc_hud = NULL, *yc_3d = NULL, *yc_hud = NULL;
				static uint32_t *bl_r0 = NULL, *bl_r1 = NULL;
				static int lut_w = 0, lut_h = 0, lut_cur_w = 0, lut_cur_h = 0, lut_split = -1;
				int split_y = split_hud ? ((win_h * 168) / 200) : win_h;
				if (!sx_lut_3d || lut_w != win_w || lut_h != win_h) {
					free(sx_lut_3d); free(sx_lut_hud);
					free(xc_3d); free(xc_hud); free(yc_3d); free(yc_hud);
					free(bl_r0); free(bl_r1);
					sx_lut_3d = malloc((size_t)win_w * sizeof(int));
					sx_lut_hud = malloc((size_t)win_w * sizeof(int));
					xc_3d = malloc((size_t)win_w * sizeof(bl_coord_t));
					xc_hud = malloc((size_t)win_w * sizeof(bl_coord_t));
					yc_3d = malloc((size_t)win_h * sizeof(bl_coord_t));
					yc_hud = malloc((size_t)win_h * sizeof(bl_coord_t));
					bl_r0 = malloc((size_t)win_w * sizeof(uint32_t));
					bl_r1 = malloc((size_t)win_w * sizeof(uint32_t));
					for (int x = 0; x < win_w; x++)
						sx_lut_hud[x] = (x * 320) / win_w;
					build_bl_coords(xc_hud, win_w, 320);
					lut_w = win_w;
					lut_h = win_h;
					lut_cur_w = 0;
					lut_cur_h = 0;
					lut_split = -1;
				}
				if (lut_cur_w != cur_w) {
					for (int x = 0; x < win_w; x++)
						sx_lut_3d[x] = (x * cur_w) / win_w;
					build_bl_coords(xc_3d, win_w, cur_w);
					lut_cur_w = cur_w;
				}
				if (lut_cur_h != cur_h || lut_split != split_hud) {
					build_bl_coords(yc_3d, split_y, cur_h);
					if (split_hud && win_h > split_y)
						build_bl_coords(yc_hud, win_h - split_y, 32);
					lut_cur_h = cur_h;
					lut_split = split_hud;
				}

				if (bilinear) {
					int prev_y0 = -1, prev_y1 = -1, prev_zone = -1;
					uint32_t *cur0 = bl_r0, *cur1 = bl_r1;
					for (int y = 0; y < win_h; y++) {
						int zone = (split_hud && y >= split_y) ? 1 : 0;
						const uint8_t *base = zone ? (idx_buf + cur_w * cur_h) : idx_buf;
						int stride = zone ? 320 : cur_w;
						const bl_coord_t *xc = zone ? xc_hud : xc_3d;
						bl_coord_t yc = zone ? yc_hud[y - split_y] : yc_3d[y];
						if (zone != prev_zone) {
							prev_y0 = -1; prev_y1 = -1; prev_zone = zone;
						}
						if (yc.i0 != prev_y0) {
							if (yc.i0 == prev_y1) {
								uint32_t *tmp = cur0; cur0 = cur1; cur1 = tmp;
								prev_y0 = prev_y1; prev_y1 = -1;
							} else {
								hscale_row_bilinear(base + yc.i0 * stride, pal32, xc, cur0, win_w);
								prev_y0 = yc.i0;
							}
						}
						if (yc.w && yc.i1 != prev_y1) {
							hscale_row_bilinear(base + yc.i1 * stride, pal32, xc, cur1, win_w);
							prev_y1 = yc.i1;
						}
						if (ximg->bits_per_pixel == 16) {
							uint16_t *dst = (uint16_t *)(ximg->data + y * ximg->bytes_per_line);
							for (int x = 0; x < win_w; x++) {
								uint32_t c = yc.w ? lerp_rgb_swar(cur0[x], cur1[x], yc.w) : cur0[x];
								dst[x] = (uint16_t)(r_lut[(c >> 16) & 255u] | g_lut[(c >> 8) & 255u] | b_lut[c & 255u]);
							}
						} else {
							uint32_t *dst = (uint32_t *)(ximg->data + y * ximg->bytes_per_line);
							for (int x = 0; x < win_w; x++) {
								uint32_t c = yc.w ? lerp_rgb_swar(cur0[x], cur1[x], yc.w) : cur0[x];
								dst[x] = r_lut[(c >> 16) & 255u] | g_lut[(c >> 8) & 255u] | b_lut[c & 255u];
							}
						}
					}
				} else if (ximg->bits_per_pixel == 16) {
					for (int y = 0; y < win_h; y++) {
						uint16_t *dst = (uint16_t *)(ximg->data + y * ximg->bytes_per_line);
						const uint8_t *src;
						const int *sx;
						if (split_hud && y >= split_y) {
							int sy = ((y - split_y) * 32) / (win_h - split_y);
							src = idx_buf + cur_w * cur_h + sy * 320;
							sx = sx_lut_hud;
						} else {
							int sy = (y * cur_h) / split_y;
							src = idx_buf + sy * cur_w;
							sx = sx_lut_3d;
						}
						for (int x = 0; x < win_w; x++)
							dst[x] = (uint16_t)pal_x[src[sx[x]]];
					}
				} else {
					for (int y = 0; y < win_h; y++) {
						uint32_t *dst = (uint32_t *)(ximg->data + y * ximg->bytes_per_line);
						const uint8_t *src;
						const int *sx;
						if (split_hud && y >= split_y) {
							int sy = ((y - split_y) * 32) / (win_h - split_y);
							src = idx_buf + cur_w * cur_h + sy * 320;
							sx = sx_lut_hud;
						} else {
							int sy = (y * cur_h) / split_y;
							src = idx_buf + sy * cur_w;
							sx = sx_lut_3d;
						}
						for (int x = 0; x < win_w; x++)
							dst[x] = pal_x[src[sx[x]]];
					}
				}
				XPutImage(dpy, win, gc, ximg, 0, 0, 0, 0, win_w, win_h);
				XFlush(dpy);
			}

			uint32_t dt = now_ms() - fps_t0;
			if (dt >= 2000u) {
				double fps = (fps_frames * 1000.0) / dt;
				char title[128];
				snprintf(title, sizeof(title),
					 "UniCam DOOM %dx%d | %.1f fps | cam_ms=%u | tmr=%u/ms",
					 cur_w, cur_h, fps, hdr.cam_ms, hdr.dbg);
				if (dpy)
					XStoreName(dpy, win, title);
				printf("%s (last payload=%u B)\n", title, hdr.payload_len);
				fps_t0 = now_ms();
				fps_frames = 0;
			}

			if (headless && (int)frames >= headless) {
				printf("Headless capture complete: %u frames (%dx%d), cam_ms=%u, tmr=%u/ms, aud_bytes=%llu\n",
				       frames, cur_w, cur_h, hdr.cam_ms, hdr.dbg,
				       (unsigned long long)total_aud_bytes);
				break;
			}
		}
		if (aud_len > 0u) {
			uint32_t rate = hdr.aud_rate ? (uint32_t)hdr.aud_rate : 8000u;
			if (!no_audio && !audio_pipe && frames >= 4u) {
				char cmdbuf[256];
				if (audio_dev) {
					snprintf(cmdbuf, sizeof(cmdbuf),
						 "aplay -q -D %s -t raw -f S16_LE -c 1 -r %u -B 180000 -F 20000 -",
						 audio_dev, rate);
				} else {
					snprintf(cmdbuf, sizeof(cmdbuf),
						 "aplay -q -t raw -f S16_LE -c 1 -r %u -B 180000 -F 20000 -",
						 rate);
				}
				audio_pipe = popen(cmdbuf, "w");
				if (!audio_pipe) {
					perror("popen aplay");
				} else {
					/* Small 40 ms cushion to avoid startup underrun with minimal delay */
					static const int16_t prefill[640];
					uint32_t pf = (rate * 4u) / 100u;
					if (pf > 640u) pf = 640u;
					fwrite(prefill, 2, pf, audio_pipe);
				}
			}
			if (audio_pipe) {
				fwrite(rx_payload + off, 1, aud_len, audio_pipe);
				fflush(audio_pipe);
			}
			if (wav_file) {
				wav_rate = rate;
				fwrite(rx_payload + off, 1, aud_len, wav_file);
				wav_bytes += aud_len;
			}
			total_aud_bytes += aud_len;
			off += aud_len;
		}
		if (!(hdr.flags & DOOM_FLAG_HAS_FB)) {
			usleep(2000);
		}
	}

	if (audio_pipe) pclose(audio_pipe);
	if (wav_file) {
		write_wav_hdr(wav_file, wav_rate, wav_bytes);
		fclose(wav_file);
	}
	if (dpy) XCloseDisplay(dpy);
	close(cam_fd);
	free(rx_payload);
	free(idx_buf);
	return 0;
}
