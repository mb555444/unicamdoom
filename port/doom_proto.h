#ifndef DOOM_PROTO_H
#define DOOM_PROTO_H

#include <stdint.h>

/*
 * PCMCIA 0x0D400000 / /dev/unicam_fast wire protocol (little-endian).
 *
 * Host -> CAM command packet (fixed 32 bytes so CAM RX reads in one chunk):
 *   [0..1]  magic = 'D','M' (0x4D44)
 *   [2]     cmd:
 *             'F' = poll & request next frame (plus optional keys)
 *             'M' = cycle resolution mode (240x126+HUD / 320x200 / 160x100)
 *             'R' = reboot back to stage2 loader (0x007FF000)
 *   [3]     n_keys (0..12)
 *   [4..7]  host_ms (low 32 bits of host monotonic ms, useful for timing check)
 *   [8..31] key events: 12 x { uint8_t key, uint8_t pressed }
 */
#define DOOM_CMD_MAGIC   0x4D44u  /* "DM" LE */
#define DOOM_FB_MAGIC    0x4246u  /* "FB" LE */

#define DOOM_CMD_FRAME   'F'
#define DOOM_CMD_MODE    'M'
#define DOOM_CMD_REBOOT  'R'

#define DOOM_MAX_KEYS    12
#define DOOM_NKEYS_MASK  0x7Fu
#define DOOM_NKEYS_MUTE  0x80u /* bit 7 of n_keys: host has audio muted / --no-audio */

#define DOOM_FLAG_HAS_PAL 0x01u
#define DOOM_FLAG_HAS_FB  0x02u
#define DOOM_FLAG_RLE     0x04u
#define DOOM_FLAG_LOG     0x08u
#define DOOM_FLAG_DELTA     0x10u
#define DOOM_FLAG_AUDIO     0x20u
#define DOOM_FLAG_SPLIT_HUD 0x40u
#define DOOM_FLAG_ERR       0x80u

typedef struct __attribute__((packed)) {
	uint8_t key;
	uint8_t pressed;
} doom_key_ev_t;

typedef struct __attribute__((packed)) {
	uint16_t magic;
	uint8_t  cmd;
	uint8_t  n_keys;
	uint32_t host_ms;
	doom_key_ev_t keys[DOOM_MAX_KEYS];
} doom_cmd_pkt_t;

typedef struct __attribute__((packed)) {
	uint16_t magic;
	uint16_t flags;
	uint32_t seq;
	uint16_t width;
	uint16_t height;
	uint32_t payload_len;
	uint32_t cam_ms;
	uint32_t dbg;
	uint16_t aud_bytes;
	uint16_t aud_rate;
} doom_fb_hdr_t;

/*
 * Stage-2 bare-metal RAM loader protocol (after 'J' to 0x007FF000):
 *   1. CAM sends 4-byte ready banner: 'D','O','O','M'
 *   2. Host sends 12-byte req: [cmd:4][addr:4][len:4]
 *        cmd=1 (LOAD): Host streams `len` bytes; CAM stores to `addr` and
 *                      replies 8 bytes [xor32:4][len:4]
 *        cmd=2 (EXEC): CAM jumps to `addr` (never returns)
 *        cmd=3 (PEEK): CAM replies `len` bytes from `addr` (diag)
 */
#define STAGE2_ADDR      0x007FF000u
#define DOOM_LOAD_ADDR   0x00080000u
#define WAD_LOAD_ADDR    0x003D0000u
#define STAGE2_CMD_LOAD  1u
#define STAGE2_CMD_EXEC  2u
#define STAGE2_CMD_PEEK  3u

#endif /* DOOM_PROTO_H */
