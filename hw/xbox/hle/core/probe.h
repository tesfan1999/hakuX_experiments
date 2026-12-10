/*
 * hakuX HLE — debug probes on title code.
 *
 * HAKUX_HLE_PROBE="va[:n],va[:n]..." (hex VAs, at most 8; n default 16):
 * each time execution reaches va, the registers and the top eight stack
 * words are logged (hakuX-hle-probe) for the first n times and every
 * 1000th after, and the title's code runs on (set it through
 * debug.hakux.env).
 */
#ifndef HW_XBOX_HLE_CORE_PROBE_H
#define HW_XBOX_HLE_CORE_PROBE_H

#include <stdbool.h>
#include <stdint.h>

struct HleCpu;
struct NcFrame;

/* The probes the environment asks for (title start): how many. */
unsigned hle_probe_register(void);
/* Whether a probe is at va (the host hooks it). */
bool hle_probe_at(uint32_t va);
/* Execution reached a probe: the registers at it (eip the probe's VA). */
void hle_probe_hit(const struct HleCpu *c);
/* Run the guarded KOTOR XMV VLC helper replacement when enabled. */
bool hle_probe_xmv_vlc_fastpath(const struct HleCpu *c, struct NcFrame *f);
/* Replace KOTOR's guest WMV2 frame decoder when the native XMV player is ready. */
bool hle_probe_xmv_frame_fastpath(const struct HleCpu *c, struct NcFrame *f);

#endif
