/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 The Bluebonnet authors */
/* Following a trunked call. trunk.c reads the control channel and calls trunkrx_follow() when a talkgroup
 * of interest is granted a voice channel in the clear; from then until the visit is over this module has
 * the receiver. What it does there is what tools/p25trunk.py does on the Mac:
 *
 *   WAIT   The receiver is on the voice channel (p25mon_voice) and p25vc.c is reading it. Nothing heard
 *          within WAIT_MS: the call was over before we came, or the channel is out of reach. Go back, and
 *          leave the talkgroup alone for a while whatever the control channel says.
 *   HOLD   Voice frames arrive. They are kept, not played, until the voice channel itself has said that
 *          the call is not encrypted (see "Encryption").
 *   PLAY   The frames go through the IMBE decoder (core/imbe) to the port's output, one frame per 20 ms.
 *   back   At the call's terminator (TDU), after HANG_MS without a voice frame, or when the link control
 *          names a talkgroup nobody asked for (the channel has been given to another call). The receiver
 *          returns to the control channel at once; the sound still queued plays out meanwhile (TAIL).
 *
 * Coming back. The grant updates of a call keep repeating for seconds after it has ended (in the owner's
 * log, 45 of 63 empty visits came a median 3.8 s after a visit to the same talkgroup had ended), so once a
 * visit is over its talkgroup is gone back to only on a sign of a new call: a full grant (opcode 0, for
 * Phase 1 and Phase 2 channels alike; the updates are opcodes 2 and 3) after we left; an update naming
 * another channel than the one we were on; updates that resume after QUIET_MS without any (the old call's
 * had stopped); or updates still coming TRAIL_MS after we left, whatever they say (a call whose grant we
 * missed lasts that long; the tail of an old one does not). The control channel is not read while we are
 * on a voice channel or playing, so a silence there proves nothing: that time counts as updates heard.
 * After nothing to hear, or an encrypted call, not even a grant brings us back for DEAD_AVOID_MS / ENC_AVOID_MS.
 *
 * Store full. Frames are played only from the control channel, and trunk.c goes to the next call as soon
 * as it is back, so with calls back to back the store grew from visit to visit and filled up on a voice
 * channel, where nothing could start playing it (423 frames dropped in a day's log, all at such times).
 * So a visit that fills the store is now left (TRUNKRX_FULL) and what was stored plays at once. That loses
 * the rest of the call being received; dropping the oldest frames, as before, lost as many, cut the start
 * off a call already stored, and began the playing (when the radio hears nothing) later. Leaving out
 * silent frames instead was not done: telling them apart means decoding them first, and pauses inside a
 * transmission are rarely more than a few frames.
 *
 * Encryption. Nothing is played before a header (HDU) or an LDU2 of this call has carried algorithm ID
 * 0x80, "clear": the grant's service options are not enough, because trunk.c remembers them per talkgroup
 * and an update carries none, so they can be those of the talkgroup's previous call. Joining a call that
 * is under way the first LDU2 ends within 360 ms; the frames heard until then (the queue's length at most) are
 * played once it has spoken, so no speech is lost, only delayed. Any other algorithm ID, or a link control
 * whose service options say "encrypted", ends the visit on the spot: what is held is thrown away, the
 * output is switched off, and the talkgroup is left alone for ENC_AVOID_MS. One exception, as in
 * p25voice.py: when two LDU2s in a row did not decode at all (and none has), a decoded link control
 * that says "not encrypted" is taken instead, the grant having said the same.
 * "Clear" is one call's word: a header, a silence of more than three LDUs or a change of talkgroup on the
 * channel starts a new call (p25vc.calls) and the holding again. What remains: a call whose terminator and
 * whose successor's header are both lost, on the same talkgroup within 0.6 s, encrypted where the first
 * was not, could sound for the 140 ms until its link control is in (and only if nothing was queued ahead
 * of it, since leaving empties the queue).
 *
 * Sound. Voice frames arrive about 20 ms apart, the IMBE decoder takes 2 ms for each, and the main loop
 * must never be away for long (the sampler's buffer holds 213 ms). So frames wait here as bits (12 bytes
 * each, not as 320 bytes of sound) and each pass of the main loop decodes at most one, keeping LEAD_MS of
 * sound queued in the port (hal_p25_pcm_write), which is what covers a slow pass; sound starts when
 * PRIME_FRAMES are waiting, so that it does not run dry between two frames. If the port cannot do
 * voice (hal_p25_voice() false) the call is followed and shown all the same, without sound and without
 * spending time on the decoder.
 *
 * Frames that cannot be used (never arrived, or too many errors to believe). The standard's answer is to
 * repeat the frame before, three times at most, then silence: what a decoder must do that plays a call
 * while it arrives. This one plays a call after it has arrived, so when such a frame's turn comes the
 * frames after it are already here: pump() finds the next usable one of the same transmission, at most
 * LOOK frames on, and imbe_conceal() makes the frames in between from the two (core/imbe/imbe_dec.c says
 * how, tools/conceal_eval.py how much nearer to the truth that is). No such frame in reach: the frame
 * before fades out. Built with -DTRUNKRX_CONCEAL_REPEAT it repeats as the standard does, for comparison.
 *
 * Phase 2. A call on a TDMA channel (trunkrx_follow() with a slot) is the same visit with the other decoder:
 * p25mon_voice_p2() and p25p2.c, which reports through the very structure and callback p25vc.c does (p25p2.h
 * says how: a MAC_PTT counts as a header, a voice burst as an LDU, the superframe's encryption sync as an
 * LDU2's, MAC_END_PTT as the terminator). So every rule above holds as written, with these readings: "clear"
 * comes from the MAC_PTT's algorithm or the first encryption sync that decodes (360 ms into a call joined
 * late), or after two that did not from a MAC_ACTIVE's service options; hang time on the channel does not end
 * the visit (HANG_MS does). The frames are 49 bits, kept in the same entries with Q_AMBE set, and played
 * through the same decoder started with ambe_init(): concealment and levelling as for Phase 1.
 *
 * RAM: the IMBE decoder's state (1.8 KB), one frame of sound (320 bytes), the frame queue (300 bytes). */
#include <stdio.h>
#include <string.h>
#include "app.h"
#include "console.h"
#include "hal.h"
#include "imbe/imbe_dec.h"
#include "loud.h"
#include "p25mon.h"
#include "p25vc.h"
#include "trunk.h"
#include "p25cc.h"
#include "roamstat.h"
#include "trunkrx.h"
#include "util.h"

#define WAIT_MS       1500          /* for the first voice on a channel just tuned */
#define HANG_MS       1500          /* without a voice frame before the call is given up */
#define TAIL_MS       1500          /* at most, for the queued sound to play out */
#define QUIET_MS      3000          /* a talkgroup's updates stopped this long: what comes next is a new call */
#define TRAIL_MS      8000          /* updates of a talkgroup still coming this long after we left it: a new call */
#define DEAD_AVOID_MS 5000          /* after a visit with nothing (or next to nothing) to hear: not even a grant */
#define ENC_AVOID_MS  10000         /* after an encrypted call */
#define HEARD_FRAMES  15            /* 0.3 s: less than this was nothing to hear */
#define LEAD_MS       60            /* sound kept queued in the port */
#define FRAME_MS      20
#define SIGNAL_MS     40            /* a voice frame within this: the call is being received (they come at most 27 ms apart) */
#define PRIME_FRAMES  3             /* frames wanted before sound starts: they arrive up to 27 ms apart */
/* Record first, play afterwards. On this radio the speaker hears the receiver whenever the receiver is
 * connected to the audio wire, and the sampler needs it connected: playing a call while receiving it puts
 * the raw signal in the speaker as loud static (tried at length on the radio, 2026-11-24). So a call is
 * received in silence, its voice frames (11 bytes per 20 ms) are kept here, and they are played once the
 * talkgroup has been quiet for PLAY_HOLD_MS (or the store is nearly full) with the receiver switched off the
 * wire (hal_p25_voice). While it plays the radio hears nothing; a reply that comes within the hold time is
 * recorded first and played in order. The next transmission on a dispatch talkgroup mostly comes 1-3 s
 * after the last, with a grant of its own, hence 3 s: at 1.5 s a reply's grant mostly came while the radio
 * was playing, deaf to it, and the reply was lost or joined late. */
#ifndef TRUNKRX_QUEUE
#define TRUNKRX_QUEUE 1000          /* (the tests build a smaller store) */
#endif
#define QUEUE         TRUNKRX_QUEUE /* frames: 20 s of speech, 12 KB */
#define FULL_MARGIN   8             /* the visit is left this many frames short of a full store (a pass feeds several) */
#define PLAY_HOLD_MS  3000          /* quiet for this long after the last voice frame: play what is stored */
#define PLAY_FULL     (QUEUE * 3 / 4)   /* ... or this much is stored and no call is being received */
#define Q_ERRS        0x0F          /* the frame's last byte: the error figure, and ... */
#define Q_AMBE        0x20          /* ... a Phase 2 frame: 49 bits for the AMBE+2 decoder, not 88 for IMBE */
#define Q_LOST        0x40          /* ... a frame that never arrived */
#define Q_FIRST       0x80          /* ... a new call begins here */
#define LOOK          6             /* frames ahead that a usable frame is looked for when one cannot be used */
#define AVOIDS        4
#define FIRST_FRAMES  50            /* the visit's first second, reported apart from the rest ("trunk log on") */

trunkrx_t trunkrx;

static struct {
    uint8_t  q[QUEUE][P25VC_BYTES + 1];
    uint16_t head, n;               /* the oldest frame, how many */
    uint16_t held;                  /* the newest this many are not to be played yet */
    bool     playback;              /* the store is being played: the receiver is off the wire, nothing is heard */
    bool     gap_done;              /* the pause between two transmissions has been played */
    uint32_t t_frame;               /* when the last voice frame was stored */
    bool     clear;                 /* this call has said it is not encrypted */
    bool     playing;               /* sound is queued in the port */
    bool     dec_ready, dec_ambe;   /* the voice decoder has been started, and for which codec */
    loud_t   loud;                 /* levels each transmission to one loudness */
    bool     voiced;                /* this visit has been counted as one with voice */
    uint16_t heard;                 /* voice frames of this visit that were (or will be) played */
    uint8_t  n1, b1;                /* the visit's first FIRST_FRAMES frames, and those of them that cannot be used */
    uint16_t seen_ends, seen_calls;
    uint32_t seen_frames;
    uint32_t t_tuned, t_voice, t_tail;
    uint32_t t_play, written;       /* the playout clock: frames written since it was started */
    uint16_t chan, lag_ms;          /* the visit: its channel word; the age of the message that sent us ... */
    bool     by_grant;              /* ... which was a full grant, not an update */
    struct { uint16_t tg, chan; uint32_t until, left, last; } avoid[AVOIDS];   /* until: not even a grant before; last: updates heard until */
    uint8_t  avoid_next;
    imbe_t   dec;
    int16_t  pcm[IMBE_SAMPLES];
} s;

const char *trunkrx_why(void)
{
    static const char *const why[] = { "none", "ended", "silence", "novoice", "encrypted", "othercall", "stopped", "tune", "full" };
    return trunkrx.why <= TRUNKRX_FULL ? why[trunkrx.why] : "?";
}

/* ---------------- talkgroups just left ---------------- */
/* Timed by the sample clock, which is what the control channel's messages are stamped with. hard_ms: for
 * this long not even a full grant brings us back. */
#define SAMPLES(ms) ((uint32_t)(ms) * (P25FE_RATE / 100u) / 10u)
static void avoid(uint16_t tg, uint32_t hard_ms)
{
    int i;
    for (i = 0; i < AVOIDS && s.avoid[i].tg != tg; i++) { }
    if (i == AVOIDS) { i = s.avoid_next; s.avoid_next = (uint8_t)((i + 1) % AVOIDS); }
    s.avoid[i].tg = tg;
    s.avoid[i].chan = s.chan;
    s.avoid[i].left = s.avoid[i].last = p25fe.samples;
    s.avoid[i].until = p25fe.samples + SAMPLES(hard_ms);
}

/* The control channel has not been read until now (a visit, the playing): for all we know, every talkgroup
 * we avoid had updates all along. */
static void deaf_until_now(void)
{
    for (int i = 0; i < AVOIDS; i++)
        if ((int32_t)(p25fe.samples - s.avoid[i].last) > 0) s.avoid[i].last = p25fe.samples;
}

bool trunkrx_avoiding(uint16_t tg, uint16_t chan, uint32_t granted, uint32_t seen)
{
    for (int i = 0; i < AVOIDS; i++) {
        if (s.avoid[i].tg != tg) continue;
        if ((int32_t)(p25fe.samples - s.avoid[i].until) < 0) return true;
        if ((granted && (int32_t)(granted - s.avoid[i].left) > 0) || chan != s.avoid[i].chan
            || (int32_t)(seen - s.avoid[i].left) > (int32_t)SAMPLES(TRAIL_MS) || (int32_t)(seen - s.avoid[i].last) > (int32_t)SAMPLES(QUIET_MS)) {
            s.avoid[i].tg = 0;                              /* a new call: nothing to avoid any more */
            return false;
        }
        if ((int32_t)(seen - s.avoid[i].last) > 0) s.avoid[i].last = seen;     /* the old call's updates, still coming */
        return true;
    }
    return false;
}

void trunkrx_forget(void)
{
    memset(s.avoid, 0, sizeof s.avoid);
}

/* ---------------- the frame queue ---------------- */
static uint8_t *q_at(unsigned i) { return s.q[(s.head + i) % QUEUE]; }

/* From p25vc_feed(), for every voice frame of the channel we are on. */
static void on_frame(const uint8_t *bits, int errs, bool first)
{
    if (!trunkrx_away()) return;
    if (s.n1 < FIRST_FRAMES) {                              /* does a visit start badly and then recover? */
        s.n1++;
        if (!bits || errs > 5) s.b1++;
    }
    /* a frame that never arrived keeps the timing of sound that is still queued; when nothing is, the
     * hole has already been heard as silence */
    if (!bits && !s.n && !s.playing) return;
    if (s.n == QUEUE) { trunkrx.dropped++; return; }        /* (visit() leaves before this) what is stored stays whole */
    uint8_t *e = q_at(s.n++);
    if (bits) memcpy(e, bits, P25VC_BYTES);
    else memset(e, 0, P25VC_BYTES);
    e[P25VC_BYTES] = (uint8_t)((errs > P25VC_ERRS_BAD ? P25VC_ERRS_BAD : errs) | (bits ? 0 : Q_LOST) | (first ? Q_FIRST : 0)
                               | (trunkrx.slot >= 0 ? Q_AMBE : 0));
    if (!s.clear) s.held++;
    else if (bits && s.heard < 0xFFFF) s.heard++;
    s.t_frame = hal_millis();
}

static void voice_off(void)
{
    if (trunkrx.audio) hal_p25_voice(false);
    trunkrx.audio = false;
    s.playing = s.playback = false;
    s.n = s.held = 0;
}

/* The sound ran dry. That is this module's doing (the counter says so) only while the call is still being
 * received: when the signal went first, there was nothing to play. */
static void underrun(uint32_t now)
{
    if (trunkrx.state == TRUNKRX_PLAY && (int32_t)(now - s.t_voice) < SIGNAL_MS) trunkrx.underruns++;
}

#define UNUSABLE(f) (((f) & Q_LOST) || ((f) & Q_ERRS) > 5)

#ifndef TRUNKRX_CONCEAL_REPEAT
/* The oldest frame cannot be used: how many frames on is the next one of its transmission that can, of
 * those that may be played? 0 = not within LOOK. */
static unsigned next_usable(void)
{
    unsigned have = (unsigned)(s.n - s.held);
    for (unsigned i = 1; i <= LOOK && i < have; i++) {
        uint8_t f = q_at(i)[P25VC_BYTES];
        if (f & Q_FIRST) break;
        if (!UNUSABLE(f)) return i;
    }
    return 0;
}
#endif

/* At most one frame per call: 2 ms of decoding (a frame made by look-ahead costs what a believed one does). */
static void pump(uint32_t now)
{
    if (s.n <= s.held) {                                    /* nothing that may be played */
        if (s.playing && (int32_t)(now - s.t_play) >= (int32_t)(s.written * FRAME_MS)) {
            s.playing = false;                              /* ... and the port has played all it had */
            underrun(now);
        }
        return;
    }
    if (!trunkrx.audio) {                                   /* no way to make sound: count the frames, skip the work */
        while (s.n > s.held) {
            uint8_t flags = q_at(0)[P25VC_BYTES];
            trunkrx.frames++;
            if ((flags & Q_ERRS) > 5) trunkrx.frames_bad++;
            s.head = (uint16_t)((s.head + 1) % QUEUE);
            s.n--;
        }
        return;
    }
    if (!s.playing) {
        s.playing = true;
        s.t_play = now;
        s.written = 0;
    }
    int32_t lead = (int32_t)(s.written * FRAME_MS) - (int32_t)(now - s.t_play);
    if (lead < 0) {                                         /* the port played its last sample before this frame was ready */
        underrun(now);
        s.t_play = now;
        s.written = 0;
        lead = 0;
    }
    if (lead >= LEAD_MS || hal_p25_pcm_space() < IMBE_SAMPLES) return;
    const uint8_t *e = q_at(0);
    uint8_t flags = e[P25VC_BYTES];
    /* The start of a transmission (the receiver has only just arrived) and its end (noise read as a last
     * block or two) are where unusable frames gather. Played, they are garble or dead air, and every
     * second of playback is a second of hearing nothing: cut them. */
    while (s.n > 1 && (flags & Q_FIRST) && UNUSABLE(flags)) {
        s.head = (uint16_t)((s.head + 1) % QUEUE);
        s.n--;
        trunkrx.trimmed++;
        q_at(0)[P25VC_BYTES] |= Q_FIRST;
        e = q_at(0);
        flags = e[P25VC_BYTES];
    }
    if (UNUSABLE(flags) && !(flags & Q_FIRST)) {
        unsigned run = 1;
        while (run < s.n && run < 60 && !(q_at(run)[P25VC_BYTES] & Q_FIRST) && UNUSABLE(q_at(run)[P25VC_BYTES])) run++;
        if (run == s.n || (run < 60 && (q_at(run)[P25VC_BYTES] & Q_FIRST))) {     /* bad to the end of the transmission */
            unsigned cut = run == s.n ? run - 1 : run;          /* the pump always leaves with a frame to look at */
            s.head = (uint16_t)((s.head + cut) % QUEUE);
            s.n = (uint16_t)(s.n - cut);
            trunkrx.trimmed += cut;
            e = q_at(0);
            flags = e[P25VC_BYTES];
        }
    }
    /* a hole of several lost frames is played as one: the listener waits for nothing */
    while (s.n > 1 && (flags & Q_LOST) && !(flags & Q_FIRST) && (q_at(1)[P25VC_BYTES] & Q_LOST)
           && !(q_at(1)[P25VC_BYTES] & Q_FIRST)) {
        s.head = (uint16_t)((s.head + 1) % QUEUE);
        s.n--;
        trunkrx.frames++;
        trunkrx.frames_bad++;
        e = q_at(0);
        flags = e[P25VC_BYTES];
    }
    /* a short pause where one transmission ends and the next begins, so that they can be told apart */
    if ((flags & Q_FIRST) && s.written && !s.gap_done) {
        memset(s.pcm, 0, sizeof s.pcm);
        hal_p25_pcm_write(s.pcm, IMBE_SAMPLES);
        s.written++;
        if (s.written % 6 == 0) s.gap_done = true;           /* about 0.1 s */
        return;
    }
    s.gap_done = false;
    if ((flags & Q_AMBE) && !P2_VOICE_ON()) {                /* Phase 2 voice off or not built in: silence, never decoded */
        memset(s.pcm, 0, sizeof s.pcm);
        s.head = (uint16_t)((s.head + 1) % QUEUE);
        s.n--;
        hal_p25_pcm_write(s.pcm, IMBE_SAMPLES);
        s.written++;
        return;
    }
    /* a transmission starts the voice decoder afresh, for its codec: the same decoder but for how a frame's
     * bits are read (core/imbe: imbe_init / ambe_init) */
    if ((flags & Q_FIRST) || !s.dec_ready || s.dec_ambe != !!(flags & Q_AMBE)) {
        s.dec_ambe = (flags & Q_AMBE) != 0;
#if PHASE2_VOICE
        if (s.dec_ambe) ambe_init(&s.dec); else
#endif
        imbe_init(&s.dec);
        s.dec_ready = true;
        loud_start(&s.loud);
    }
    int how;
#ifndef TRUNKRX_CONCEAL_REPEAT
    if (UNUSABLE(flags)) {
        unsigned ahead = next_usable();
        how = imbe_conceal(&s.dec, ahead ? q_at(ahead) : 0, (int)ahead, s.pcm);
    } else
#endif
        how = imbe_decode(&s.dec, e, flags & Q_ERRS, s.pcm);
    if (!app.voice_raw) loud_frame(&s.loud, s.pcm, IMBE_SAMPLES, !app.voice_soft);   /* every talker at the same level: the knob sets the volume */
    s.head = (uint16_t)((s.head + 1) % QUEUE);
    s.n--;
    trunkrx.frames++;
    if (how != IMBE_USED) trunkrx.frames_bad++;
    hal_p25_pcm_write(s.pcm, IMBE_SAMPLES);
    s.written++;
}

/* ---------------- the visit ---------------- */
static void set_state(uint8_t state)
{
    if (state == trunkrx.state) return;
    trunkrx.state = state;
    app_changed |= CH_NOTICE;
}

/* Back to the control channel. */
bool trunkrx_log;

static void leave(uint8_t why)
{
    uint32_t now = hal_millis();
    trunkrx.why = why;
    /* What the decoder made of this visit, for the Mac to collect (tools/p25calls.py). frames: received,
     * bad: of them not to be believed; lost: frames of LDUs that never arrived, which are not in frames;
     * heard: frames cleared for playing; n1, b1: the first second's frames (received or lost) and the
     * unusable ones among them; ph: 1 (FDMA) or 2 (TDMA); by: what sent us, g a full grant, u an update; lag:
     * ms from that message to the receiver being tuned. */
    if (trunkrx_log)
        console_printf("!visit tg=%u hz=%lu why=%u frames=%lu bad=%lu fec=%lu ldus=%u src=%lu ms=%lu lost=%lu heard=%u n1=%u b1=%u"
                       " ph=%u by=%c lag=%u\r\n",
                       trunkrx.tg, (unsigned long)trunkrx.hz, why, (unsigned long)p25vc.frames, (unsigned long)p25vc.bad,
                       (unsigned long)p25vc.fec, p25vc.ldus, (unsigned long)p25vc.src, (unsigned long)(now - s.t_tuned),
                       (unsigned long)p25vc.lost, s.heard, s.n1, s.b1, trunkrx.slot >= 0 ? 2u : 1u, s.by_grant ? 'g' : 'u', s.lag_ms);
    if (why != TRUNKRX_TUNE) roamstat_visit(trunkrx.slot >= 0, p25vc.frames + p25vc.lost, p25vc.bad + p25vc.lost);
    p25vc_on_frame = 0;
    s.n -= s.held;                                          /* what was never cleared is never played */
    s.held = 0;
    deaf_until_now();
    if (why == TRUNKRX_ENCRYPTED) {
        trunkrx.encrypted++;
        roamstat_skip();
        avoid(trunkrx.tg, ENC_AVOID_MS);
    } else if (why == TRUNKRX_FULL) {
        /* the call goes on: worth joining again once what was stored has been played */
    } else if (why == TRUNKRX_NO_VOICE || why == TRUNKRX_TUNE || s.heard < HEARD_FRAMES) {
        if (why == TRUNKRX_NO_VOICE) trunkrx.no_voice++;
        avoid(trunkrx.tg, DEAD_AVOID_MS);
    } else {
        avoid(trunkrx.tg, 0);
    }
    if (why != TRUNKRX_TUNE) p25mon_control();
    s.t_tail = now;
    set_state(TRUNKRX_OFF);                                 /* what is stored plays when the talkgroup has gone quiet */
}

bool trunkrx_follow(uint16_t tg, uint32_t hz, const char *name, int slot, uint16_t chan, uint16_t lag_ms, bool by_grant)
{
    uint32_t now = hal_millis();
    if (trunkrx_away() || s.playback) return false;
    trunkrx.tg = tg;
    trunkrx.hz = hz;
    trunkrx.slot = (int8_t)slot;
    s.chan = chan;
    s.lag_ms = lag_ms;
    s.by_grant = by_grant;
    trunkrx.src = 0;
    str_copy(trunkrx.name, name, sizeof trunkrx.name);
    s.clear = s.voiced = false;
    s.heard = 0;
    s.n1 = s.b1 = 0;
    s.seen_calls = 0;
    if (!(slot >= 0 ? p25mon_voice_p2(hz, (unsigned)slot) : p25mon_voice(hz))) {
        s.held = 0;
        leave(TRUNKRX_TUNE);
        return false;
    }
    trunkrx.followed++;
    roamstat_call();
    s.held = 0;                                             /* what a call before this one left is its own, and cleared */
    s.seen_frames = 0;
    s.seen_ends = 0;
    s.t_tuned = s.t_voice = now;
    p25vc_on_frame = on_frame;
    set_state(TRUNKRX_WAIT);
    return true;
}

unsigned trunkrx_stored(void) { return s.n; }

void trunkrx_rename(uint16_t tg, const char *name)
{
    if (trunkrx.tg == tg) str_copy(trunkrx.name, name, sizeof trunkrx.name);
}

void trunkrx_stop(void)
{
    if (trunkrx.state == TRUNKRX_OFF && !s.n) return;
    trunkrx.why = TRUNKRX_STOPPED;
    p25vc_on_frame = 0;
    voice_off();
    set_state(TRUNKRX_OFF);
}

static void visit(uint32_t now)
{
    if (trunkrx.state == TRUNKRX_WAIT) {
        if (p25vc.frames || p25vc.hdus) {
            s.t_voice = now;
            set_state(TRUNKRX_HOLD);
        } else {
            s.seen_ends = p25vc.ends;                       /* the end of the call that had the channel before: not ours */
            if ((int32_t)(now - s.t_tuned) > WAIT_MS) leave(TRUNKRX_NO_VOICE);
            return;
        }
    }
    if (p25vc.frames != s.seen_frames) { s.seen_frames = p25vc.frames; s.t_voice = now; }
    if (p25vc.calls != s.seen_calls) {
        /* a new call on the channel (a header, a long silence, another talkgroup): "clear" was the last
         * one's word. Hold again; what is queued already was the last call's and plays out */
        s.seen_calls = p25vc.calls;
        if (s.clear) { s.clear = false; set_state(TRUNKRX_HOLD); }
    }
    if ((p25vc.have & P25VC_TG) && p25vc.tg != trunkrx.tg) {
        /* another talkgroup has this channel: ours has ended, or the grant we came on was stale */
        char name[sizeof trunkrx.name];
        if (!trunk_wants(p25vc.tg, name, sizeof name)) { leave(TRUNKRX_OTHER); return; }
        trunkrx.tg = p25vc.tg;
        str_copy(trunkrx.name, name, sizeof trunkrx.name);
        app_changed |= CH_NOTICE;
    }
    if ((p25vc.have & P25VC_LC) && p25vc.src != trunkrx.src) { trunkrx.src = p25vc.src; app_changed |= CH_NOTICE; }
    bool clear = false;
    if ((p25vc.have & P25VC_LC) && (p25vc.opts & 0x40)) { leave(TRUNKRX_ENCRYPTED); return; }
    if (p25vc.have & P25VC_ALG) {
        if (p25vc.algid != P25VC_ALG_CLEAR) { leave(TRUNKRX_ENCRYPTED); return; }
        clear = true;
    } else if (p25vc.have & P25VC_LC) {
        clear = p25vc.es_bad >= 2 && !p25vc.es_ok;
    }
    if (clear && !s.clear) {
        s.clear = true;
        for (unsigned i = 0; i < s.held; i++)
            if (!(q_at(s.n - s.held + i)[P25VC_BYTES] & Q_LOST) && s.heard < 0xFFFF) s.heard++;
        s.held = 0;
        if (!s.voiced) trunkrx.voiced++;
        s.voiced = true;
        set_state(TRUNKRX_PLAY);                            /* recording: it is played afterwards */
    }
    if (p25vc.ends != s.seen_ends) { leave(TRUNKRX_ENDED); return; }
    if ((int32_t)(now - s.t_voice) > HANG_MS) { leave(TRUNKRX_SILENCE); return; }
    if (s.n >= QUEUE - FULL_MARGIN) leave(TRUNKRX_FULL);    /* play it now ("Store full" above) */
}

void trunkrx_tick(void)
{
    uint32_t now = hal_millis();
    if (trunkrx_away()) {
        if (!p25mon.on || !p25mon.voice_hz) { trunkrx_stop(); return; }    /* the receiver was taken for something else */
        visit(now);
        return;
    }
    if (s.playback) {
        pump(now);
        if (!p25mon.on || (!s.n && !s.playing)) {           /* all played (or the receiver was taken) */
            voice_off();
            p25cc_gap();                                    /* the decoder has been fed nothing useful meanwhile */
            deaf_until_now();
            set_state(TRUNKRX_OFF);
        }
        return;
    }
    if (s.n && p25mon.on && !p25mon.voice_hz
        && ((int32_t)(now - s.t_frame) > PLAY_HOLD_MS || s.n >= PLAY_FULL)) {
        trunkrx.audio = hal_p25_voice(true);                /* false: a port without sound; pump() then only counts */
        s.playback = true;
        s.playing = false;
        s.held = 0;
        set_state(TRUNKRX_TAIL);
    }
}
