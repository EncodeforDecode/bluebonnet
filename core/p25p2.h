/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* P25 Phase 2 (TDMA) voice channel decoder: receive-audio samples in; AMBE+2 half-rate voice frames (49 bits
 * and an error figure each, 18 per 360 ms), the talkgroup and source, the encryption algorithm and the end
 * of the call out, for ONE of the channel's two logical channels. Integer only (but for the equaliser's
 * learning, which is p25fe.c's), no hardware access. See p25p2.c.
 *
 * It is the Phase 2 twin of p25vc.c and reports the same way, so that trunkrx.c follows either kind of call
 * with one set of rules: the call being heard is in `p25vc` (p25vc.h says what each field means; here
 * hdus counts MAC_PTT, ldus voice bursts, lc_ok / lc_bad signalling bursts that passed their checks or did
 * not, es_ok / es_bad the encryption sync of each superframe), and every voice frame goes to p25vc_on_frame.
 * Nothing here makes sound: core/imbe/ does (ambe_init), and trunkrx.c decides whether to. */
#ifndef P25P2_H
#define P25P2_H
#include <stdbool.h>
#include <stdint.h>
#include "p25vc.h"

#define P25P2_BYTES     7           /* 49 bits: u0 (12), u1 (12), u2 (11), u3 (14), as imbe_decode() takes them after ambe_init() */
#define P25P2_ERRS_BAD  P25VC_ERRS_BAD      /* the error figure of a frame with more than 3 corrected bits: not to be believed */

typedef struct {
    /* since p25p2_start() */
    uint32_t bursts;                /* bursts read (30 ms each), both logical channels */
    uint32_t syncs;                 /* ... that began with the sync (S-ISCH), found by correlation */
    uint32_t ischs;                 /* ... that began with an information word (I-ISCH) that decoded */
    uint32_t ours;                  /* bursts of the wanted logical channel whose type (DUID) decoded */
    uint32_t duid_bad;              /* ... and whose type did not */
    uint32_t period;                /* samples per symbol, 16.16 */
    uint16_t level;                 /* signal size: ADC counts between two adjacent symbol levels, x8 */
    uint16_t eq_fits, eq_back;      /* the equaliser fitted again to the signal; fits taken back or the built-in taps loaded */
    uint8_t  slot;                  /* timeslot of the burst being read, 0..11; 0xFF: not known (yet) */
    uint8_t  lch;                   /* the wanted logical channel, 0 or 1 */
    bool     locked;                /* bursts are being followed */
} p25p2_t;
extern p25p2_t p25p2;

/* Take the receiver's samples (from whoever had the front end) for a Phase 2 voice channel and forget the
 * call. wacn, sysid, nac: the system's, from its control channel (they seed the scrambling: with the wrong
 * ones nothing but the unscrambled bursts decodes); lch: which of the two logical channels, 0 or 1 = the
 * grant's channel number modulo the slots of its identifier. */
void p25p2_start(uint32_t wacn, unsigned sysid, unsigned nac, unsigned lch);
void p25p2_feed(const int16_t *samples, int count);     /* as p25fe_feed: 19200 Hz, mid-scale taken off */
void p25p2_gap(void);                                   /* samples were lost before the next feed */

/* For the tests: the equaliser's taps (4.12; p25fe.h says what an equaliser is), and every burst as it is
 * done: its timeslot (0xFF unknown), what its ISCH was (0 nothing, 1 sync, 2 information word), its DUID
 * (-1: did not decode, or not read), where it began, and the MAC PDU if it carried one that passed its
 * checks (octets; 0 otherwise). */
extern int16_t p25p2_eq_taps[16];
int64_t p25p2_eq_dc(void);          /* its constant term, levels x 2^46 */
bool p25p2_eq_builtin(void);
extern void (*p25p2_on_burst)(int slot, int isch, int duid, uint32_t sample, const uint8_t *pdu, int octets);
#endif
