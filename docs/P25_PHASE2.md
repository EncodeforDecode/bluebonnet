# P25 Phase 2 (TDMA) on the RT-880G: feasibility, prototype and firmware plan

Status, 2026-11-25 (evening): **built and proven on the Mac, not yet run on the radio.** A Phase 2 voice
channel has been recorded through the radio (section 5: it decodes without one corrected bit), the voice
codec, the burst decoder and the trunk following are in the firmware and pass in the simulator on that
recording; section 7 says what was built, what it measured and what the first run on the radio has to show.
Sections 1 to 6 are the study as it was written before the recording existed, with what the recording
settled marked in place.

**Verdict (of the study).** Probably yes. The air interface is fully decodable from a discriminator (the prototype does
it, on generated signals and on a real recording), the firmware cost is small (about 16 KB of flash,
under 1 KB of RAM, no more processor than Phase 1), and the radio's audio path as measured from its own
48 kHz captures passes enough of the signal at the present 19200 Hz. What is not known is what the
BK4819's channel filter does to a 9.8 kHz wide linear signal before the discriminator, and how much
signal it will take: the model says 4 to 5 dB more than Phase 1 C4FM (so roughly -94 dBm where Phase 1
works at -99), and the pessimistic reading of the audio path says 6 to 10 dB more. Confidence that
clear Phase 2 calls can be decoded on a strong signal: about 80 %. Confidence that it works at a
useful distance from a site: about 55 %. One capture settles most of it (section 5).

## 1. The air interface, for a receive-only voice decoder

Sources: boatbod/op25 (`op25/gr-op25_repeater/lib/p25p2_*.cc`, `apps/tdma/*.py`; GPL, read for layouts and
constants, no code taken), szechyjs/mbelib (`ambe3600x2450.c`; ISC), the Aeroflex/Viavi application note
"Understanding and Testing P25 Phase 2 TDMA", krakenrf/krakensdr_suite (`plugins/p25/tools/p25p2_gen.py`),
lwvmobile/dsd-fme, and one real recording (below). The TIA documents themselves (TIA-102.BBAB, BBAC, BBAD,
BABA-1) were not available; everything is second-hand except what the recording confirmed.
`tools/p25p2_tables.py` holds every constant with its source.

| Item | What | Confirmed by |
|---|---|---|
| Modulation, downlink | H-DQPSK: pi/4 DQPSK, 6000 symbols/s, 12 kbit/s, dibit 00 01 10 11 = phase step +1 +3 -1 -3 x pi/4 (the Phase 1 mapping). Uplink is H-CPM: not needed | Viavi note table 2; the recording |
| Transmit filter | abs(H(f)) = (1 + cos(pi f / 7200)) / 2 to 7200 Hz, i.e. h(t) = sinc(14400 t) / (1 - (14400 t)^2). Not a Nyquist filter at 6000 symbols/s | Viavi note (roll-off 1, "bandwidth 3600 Hz"), krakenrf's generator. **Not** checked against BBAB |
| Through a discriminator | the output summed over one symbol is the phase step: four levels, as C4FM. Between symbols the turning rate spikes on the +-3 steps (the carrier passes near zero) | `test_discriminator_sees_four_levels`; the recording |
| Burst | 30 ms, 180 dibits: 20 of ISCH, then 160: DUID dibits at 0, 37, 122, 159, payload between | op25; the recording |
| Superframe | 12 bursts, 360 ms. Logical channel 0 = timeslots 0 2 4 6 8 and its SACCH in 11; channel 1 = 1 3 5 7 9 and 10 | op25 |
| ISCH | S-ISCH = sync 0x575D57F7FF before timeslots 2 3 6 7 10 11; I-ISCH = (40,9,16) code word before the others: channel, location, free, ultraframe count | op25 (128 words, an affine code); the recording, which also shows an eighth information bit op25 does not list (set on LCCH slots; meaning unknown) |
| DUID | (8,4,4) code: 0 = 4V, 6 = 2V, 3 / 12 = SACCH scrambled / not, 9 / 15 = FACCH, 4 / 13 = LCCH | op25; the recording (3, 9, 13) |
| Scrambling | 4320 bits per superframe; 44-bit register x^44 + x^40 + x^35 + x^29 + x^24 + x^10 + 1 seeded from WACN (20) system (12) NAC (12) through a fixed linear map; DUID and ISCH are not scrambled | op25 `lfsr.py`, read not run; **the recording**: its scrambled SACCH and FACCH bursts pass Reed-Solomon and CRC with the system's own WACN 92715, system 1F8, NAC 02C and fail with any other |
| Voice bursts | 4V: four 72-bit frames + 4 hexbits of ESS-B; 2V: two frames + 28 hexbits of ESS-A. Sequence 4V 4V 4V 4V 2V = 18 frames per 360 ms | op25 |
| Voice frame | AMBE+2 half rate, 72 bits: Golay(24,12) on u0, Golay(23,12) on u1 XOR a 23-bit sequence seeded by u0, 25 bits unprotected; interleaved (18 x 4 table read by rows); 49 information bits | op25 `p25p2_vf.cc`; the bit order equals mbelib's `ambe_d[49]` |
| Encryption sync | ESS = algorithm (8), key (16), message indicator (72) under RS(44,16,29) over GF(64): data spread over the four 4V bursts, parity in the 2V. Also in MAC_PTT | op25 |
| Signalling | SACCH RS(52,30,23), FACCH RS(45,26,20), both the (63,35) code shortened and punctured, + CRC-12; LCCH the SACCH's code + CRC-16 | op25; the recording (176 of 176 bursts) |
| MAC PDUs | octet 0 = opcode (3 bits), offset (3). MAC_PTT (1): MI, algorithm, key, source, talkgroup. MAC_END_PTT (2): colour code, source, talkgroup. MAC_ACTIVE (4) / MAC_IDLE (3) / MAC_HANGTIME (6): messages, e.g. 0x01 group voice channel user (service options, talkgroup, source). MAC_SIGNAL (0): control messages + colour code | op25; the recording (MAC_SIGNAL, MAC_IDLE) |
| Grant to frequency and slot | channel number / slots of its identifier = carrier, remainder = slot (= logical channel); `core/p25cc.c` already divides | op25 trunking; RadioReference practice |

**Prior art from a discriminator.** dsd-fme decodes Phase 2 only from FM-demodulated audio (48 kHz, 8
samples per symbol, a plain four-level slicer on two samples, no matched filter) and its documentation
says the PSK path "require[s] really good signal"; DSDPlus does the same from a discriminator tap. SP5WWP
decodes TETRA (pi/4 DQPSK at 18000 symbols/s) through a BK4819's FM demodulator at 48 kHz and reports the
response "not completely flat, but can be equalized using a simple FIR filter"
(m17project.org, 2026-10-27). So the principle is established, on this very chip, at three times our symbol
rate, but with nothing said about sensitivity.

**Not confirmed:** BBAB's filter text; what a base station sends in the 21 dibits in the middle of a FACCH
burst (op25 skips them, the generator sends zeros); the ninth I-ISCH bit; the scrambler against op25's
output (only against the recording, which is the stronger test).
*Settled since by the radio's own recording of a statewide system's voice channel (section 7):* real 4V / 2V bursts, the
ESS, MAC_ACTIVE / MAC_HANGTIME / MAC_END_PTT, the scrambling with that system's own WACN BEE00, system 1A7 and the
site's NAC, two slots on a 12.5 kHz identifier, and the slot being the channel number modulo 2 (the call
granted channel 356B was on logical channel 1). Still unseen on a real signal: MAC_PTT (the recording
starts inside a call), an encrypted call, a FACCH's 21 middle dibits being anything in particular.

## 2. Does the radio's receive chain pass it? (`tools/p25p2_sim.py`)

### What the radio's own captures say

`captures/` already holds 48 kHz captures of the audio pin with the voice filters off. Their spectra
(`tools/data/audio_rt880_48k.json`), relative to 0.5-1.5 kHz:

| Hz | 2000 | 3000 | 4000 | 5000 | 6000 | 8000 | 10000 | 12000 |
|---|---|---|---|---|---|---|---|---|
| wide (`tune FM`) | -2.5 | -5.7 | -8.0 | -10.0 | -14.2 | -20.4 | -26.4 | -35.6 dB |
| narrow (`tune NFM`) | -3.6 | -8.0 | -11.5 | -14.0 | -23.6 | -44.6 | | |

The empty-channel capture and the control-channel captures give the same wide curve. It is an upper bound
on the audio path's loss (the discriminator's own noise spectrum and the IF filter are inside it). It is a
gentle slope, the kind an equaliser undoes, and it doubles as the anti-alias filter: at 19200 Hz what folds
back is 20 dB down.

**The equaliser file read as a channel.** `tools/data/eq_rt880_19k2.json` maps quarter-symbol means to
symbol values; dividing the symbol-long integrator it replaces by its response gives the channel it implies
(`p25p2.eq_inverse_response`): +12.6 dB at DC falling to 0 dB at 1.6 kHz, flat to 3 kHz, unknown above (the
signal it was fitted on has nothing there). That is a 12 dB low-frequency shelf which neither spectrum above
shows (a control channel through such a path would be 12 dB down at 1.5 kHz; it is 1.4 dB down), and no
model of signal and path tried in `p25p2_sim.py --eqcheck` reproduces it (sum of taps 0.23 on the radio;
0.7-0.9 for C4FM or CQPSK through the measured path). So the file describes the simulcast signal and the
path together, not the path alone. It is kept in the tables as the pessimistic model ("eq-inverse audio").

### The simulation

Modulator at 288 kHz, white noise, channel filter (4th-order Butterworth magnitude, no phase distortion:
**assumed**), limiter-discriminator, audio path, 12-bit ADC, then three receivers with timing given: the
plain symbol mean, 5 taps a symbol apart ("T"), and the firmware's 16 taps a quarter symbol apart ("T/4"),
fitted on a third of 15000 symbols and scored on the rest. Channel filter half-bandwidths: register 0x43 =
0x3028 selects "3.0 kHz, doubled" (or 3.5 in the newer table) = 6 or 7 kHz, and narrows to 3.4-4 kHz on a
weak signal (bits 11..9); 0x4048 selects 3.75-4 kHz. Whether those figures are half-bandwidths is a guess.

Eb/N0 (dB) needed for 2 % symbol errors, T/4 equaliser (in brackets: with a slicer that wraps at +-4 levels,
since a noise click is a whole turn = 8 levels):

| Chain | Signal | 19200 Hz | 24000 Hz | 28800 Hz | 36000 Hz |
|---|---|---|---|---|---|
| ideal (IF 9 kHz, flat, integrating ADC) | H-DQPSK | 13.3 (12.2) | 13.3 (12.3) | 13.3 (12.1) | 13.3 (12.1) |
| IF 9 kHz, measured audio | H-DQPSK | 13.3 (12.2) | 13.3 (12.3) | 13.3 (12.3) | 13.3 (12.3) |
| IF 7 kHz, measured audio | H-DQPSK | 11.9 (11.1) | 12.1 (11.6) | 12.1 (11.4) | 12.1 (11.5) |
| **IF 6 kHz, measured audio** | H-DQPSK | **11.4 (10.6)** | 11.5 (10.9) | 11.5 (10.7) | 11.5 (10.8) |
| IF 6 kHz, eq-inverse audio | H-DQPSK | 18.6 (19.0) | 14.2 (14.2) | 16.1 (16.1) | 13.4 (13.4) |
| IF 4 kHz, narrow audio | H-DQPSK | 9.0 (8.5) | 9.1 (8.9) | 9.0 (8.5) | 9.1 (8.9) |
| IF 3.4 kHz, measured audio | H-DQPSK | 8.5 (8.2) | 8.3 (8.2) | 8.4 (8.2) | 8.3 (8.2) |
| ideal | C4FM | 9.2 | 9.1 | 9.2 | 9.1 |
| **IF 6 kHz, measured audio** | C4FM | **8.0** | 8.0 | 8.1 | 8.0 |
| IF 6 kHz, eq-inverse audio | C4FM | 9.2 | 8.7 | 8.5 | 8.4 |
| IF 3.4 kHz, measured audio | C4FM | 7.5 | 7.5 | 7.5 | 7.5 |
| IF 6 kHz, measured audio | CQPSK (alpha 0.2) | 17.3 (15.5) | 17.1 (15.5) | 17.2 (15.5) | 17.3 (15.7) |

What it says:

1. **Bandwidth of the audio path: enough, if it is what the captures show.** With the measured response
   there is no error floor at any rate and the equalised receivers are indistinguishable from the ideal
   chain. The plain symbol mean is not enough (0.17 % floor at 19200 Hz, 3 dB worse at 2 %).
2. **Sample rate: 19200 Hz is enough with the measured path; 24000 Hz is the insurance.** The four rates
   differ by 0.1 dB. Only with the pessimistic audio model does the rate matter: 18.6 dB at 19200 Hz against
   14.2 at 24000 and 13.4 at 36000, and there the symbol-spaced equaliser fails outright at 19200 (5.9 %
   floor) while T/4 does not.
3. **A fractionally spaced equaliser is needed only in the bad case;** with the measured path T and T/4 are
   equal. The firmware has T/4 already, so it costs nothing to keep.
4. **Phase 2 needs more signal than C4FM: 3.4 dB in Eb/N0 through the same chain (11.4 against 8.0), 4.4 dB
   in power with its higher bit rate.** The cause is the discriminator, not the filters: the ideal chain
   shows the same gap (the carrier of a linear modulation dips, and noise clicks there). Anchored on Phase 1
   C4FM working at about -99 dBm, that puts Phase 2 at about -94.5 dBm; with the pessimistic audio model at
   -89 dBm at 19200 Hz and -93 at 24000. The wrap slicer is worth 0.8 dB.
5. **A narrower channel filter helps in the model** (8.5 dB at 3.4 kHz): less noise reaches the limiter and
   the equaliser removes the smear. This depends entirely on the assumed filter having no phase distortion;
   a real one may give this back. It is one `p25reg 43` experiment (section 5), and it means the weak-signal
   narrowing of 0x3028 is not obviously harmful.
6. The model's CQPSK needs 9 dB more than C4FM and has a floor (about 1 %): a raised cosine of roll-off 0.2
   winds the wrong way round on some +-3 steps. The radio's own Phase 1 site is such a signal, so if the
   -99 dBm figure was measured there, Phase 2 would by this model be the easier signal. I do not rely on
   that: the model of a simulcast transmitter is crude.

**Limits.** Gaussian noise before the limiter is the only impairment: no simulcast multipath, no adjacent
channel, no AFC, no phase distortion in the channel filter, no noise added after the discriminator. The
radio is about 20 dB short of what these Eb/N0 figures would give with a perfect front end, so its real
limit is something the model does not contain, and the relative figures above are only as good as the
assumption that the same thing limits both modes.

### The real recording through the radio's audio path

`P25_Phase_2_TDMA_CC.wav` (Signal Identification Wiki; FM-demodulated audio, 48 kHz content, 5.3 s of a
Phase 2 control channel) decodes 176 of 176 bursts with no Reed-Solomon correction. Passed through the
measured audio response (wide and narrow) and resampled without any other filter to 19200, 24000, 28800,
36000 and 48000 Hz at 12 bits, with and without a 0.4 % clock error: 176 of 176 in all 30 cases, still without one
corrected symbol; equalised symbol error 0.10-0.18 levels rms. That is a strong, clean signal, received
through somebody else's (wider) channel filter: it confirms items 1 and 2, not 4.

## 3. The prototype (`tools/p25p2.py`, `tools/p25p2_tables.py`)

`p25p2.py FILE --rate 19200 --wacn BEE00 --sysid 1A7 --nac <site NAC>` reads the radio's `.u16` captures
(or `.wav`): S-ISCH correlation in either polarity, symbol clock from the sync distances (+-2 %), 16-tap
T/4 equaliser fitted to the capture's own known symbols (ISCH, signalling bursts that passed their checks)
and a second pass with it, superframe position from the I-ISCH, DUID, descrambling, 4V/2V voice frames
(Golay, 49-bit frames out with `--frames`), ESS with missing bursts as erasures, SACCH/FACCH/LCCH with
Reed-Solomon (errors and erasures) and CRC, MAC PDUs (talkgroup, source, algorithm, key). The generator
(`build_call`, `generate`) makes a clear call on one logical channel and an encrypted one on the other,
through the chain model.

**Voice synthesis is not in it.** The 49-bit frames come out in mbelib's `ambe_d` order. Checked against
mbelib: `mbe_processAmbe2450Dataf` calls `mbe_decodeAmbe2450Parms` and then exactly what the IMBE path
calls (`mbe_spectralAmpEnhance`, `mbe_synthesizeSpeechf`); the differences are all in turning bits into
`w0`, `L`, voicing and log-magnitudes: a 120-entry pitch table (b0), a voicing codebook of 32 patterns over
8 bands (b1), a differential gain (b2, half the previous gain carried over), PRBA vectors by two codebooks
(b3: 512 x 3, b4: 128 x 4), four higher-order codebooks (b5-b8), prediction from the previous frame's
magnitudes with coefficient 0.65, and the b0 values 120-127 meaning erasure, silence and tone. So the claim
holds: `core/imbe`'s synthesiser is reusable as it is, behind a new dequantiser.

Tests: `tools/tests/test_p25p2.py`, 26 cases, 2 seconds (`.venv/bin/python -m unittest
tools/tests/test_p25p2.py`); `p25p2.py --selftest`, 9 checks. They include four bursts of the real
recording as hex (ISCH, DUID, scrambling, both Reed-Solomon codes, both CRCs against the real world),
generated calls at 19200 / 24000 / 36000 / 48000 Hz with noise (Eb/N0 14-16 dB), clock errors of +0.3 and
-0.8 %, a start in mid-burst, inverted polarity, the wrong NAC, noise and Phase 1 C4FM (nothing may decode).

## 4. Firmware plan

### Reused and new

| Piece | Reuse | New | Flash | RAM (static) |
|---|---|---|---|---|
| Front end | `p25fe.c`: ring, running correlation, 1/8-sample sync placement, gain and offset from the sync, T/4 equaliser, `follow()` | a second personality: 20-symbol sync, period 4.0 samples at 24000 Hz, fixed 180-symbol bursts with no NID, the ISCH handed to the user, its own 16 taps | 1.5 KB | 0.1 KB |
| Burst decoder `core/p25p2.c` | `golay23()`, GF(64) tables and `rs_decode()` of `p25vc.c` (to be shared, and widened to 28 roots with erasures) | I-ISCH (8 rows, 257 comparisons), DUID, scrambler (12 register states, one per timeslot), 4V/2V, ESS, ACCH, MAC parse, slot tracking | 4.5 KB | 0.35 KB |
| Vocoder `core/imbe/ambe_deq.c` | all of `imbe_dec.c` after the dequantiser; `imbe_t` | AMBE+2 dequantiser; tables as int16: 5.5 KB (PRBA 2048 values, HOC 288, pitch, gain, voicing) | 8 KB | 0 |
| Trunking | `trunk.c`, `trunkrx.c`, `p25mon.c`, `roam.c` | follow TDMA grants: frequency, slot, WACN / system / NAC to the decoder; queue format below | 1.5 KB | 0.05 KB |
| Console / UI | | `p25 p2 stat`, `P2` on the home screen | 0.5 KB | |
| **Total** | | | **about 16 KB** (13-19) of the 46 KB free | **about 0.5 KB** of the 6.4 KB free |

Measured sizes for scale: `p25fe.o` 4.2 KB, `p25vc.o` 4.2 KB, `imbe_dec.o` 5.8 KB, `imbe_tab.o` 9.1 KB.
Stack: the 28-root Reed-Solomon decoder needs about 250 bytes; the vocoder as today.

### Sample rate and filters

*(As planned before the recording. What was built stays at 19200 Hz, where the recording decodes without a
corrected bit, and has no baked-in file: built-in taps fitted to the recording, and learning. Section 7.)*

24000 Hz for Phase 2 (the timer divider is 2000, a multiple of 4: no trigger jitter). It makes a symbol 4
samples, as Phase 1 is at 19200 Hz, so the front end's boxes of four samples and one tap per sample carry
over unchanged, 8 kHz speech is brought up by exactly 3, and it is the cheap insurance of result 2. If the
capture of section 5 decodes as well at 19200 Hz, staying there is simpler still. Receiver: `tune FM`
(0x43 = 0x3028), voice filters off as now; the equaliser is fitted on the Mac from real captures
(`p25p2.py --save-eq`) and baked in as 16 integers, as for Phase 1.

### Processor

At 24000 Hz the sampling interrupt costs 70 cycles x 24000 = 3.5 % of 48 MHz (2.8 % today). The front end's
work per sample is the same as Phase 1's per sample, so 25 % more per second; the burst decoder is small
(two Golay words per voice frame, one Reed-Solomon word of 28 syndromes x 52 symbols, about 20000 cycles,
per signalling burst, at most 3 a superframe). The vocoder runs only while playing, after reception:
2.15 ms per 20 ms frame as measured for IMBE, and the AMBE dequantiser is lighter than IMBE's.
Speaking while sampling (`hal_p25_voice`) would cost 540 cycles x 24000 = 27 %; record-then-play does not
need it.

### Record-then-play

`trunkrx` stores 12 bytes a frame, 1000 frames. A half-rate frame is 49 bits = 7 bytes: stored in the same
12-byte entry (7 bytes, the flags byte unchanged, a spare flag bit saying "AMBE"), the queue code does not
change and holds the same 20 s; packed at 8 bytes it would hold 30 s in the same 12 KB. A logical channel
delivers 18 frames per 360 ms, in bursts of 4 every 60 ms and 2 with the 2V: the same 20 ms average, so
playback timing is as today. The error figure is the two Golay counts (0-6); "lost" marks a burst whose
DUID did not decode.

### Encryption

As today, nothing is played until the voice channel itself says "clear": the algorithm in MAC_PTT (0x80),
or the first ESS that decodes (360 ms into a call joined late), or failing both a MAC_ACTIVE whose service
options have the encryption bit clear. A call whose ESS says anything else is left and its talkgroup
avoided, by the existing `ENC_AVOID_MS`. The control channel's grant already carries the service options,
and `trunk.c` already skips grants marked encrypted.

### What the control channel hands over

`p25cc` has all of it: WACN and system ID (network status), NAC, the identifier table with slots per
carrier, and the grant's channel number. New is only passing `channel % slots` (the logical channel) and the
three seed values to the voice receiver, and not skipping the grant.

### Risks, ranked

1. **The BK4819's channel filter and AFC on a 9.8 kHz linear signal.** Unknown; the model assumes an
   undistorting filter. Could cost anything from nothing to everything. Settled by the capture.
2. **Sensitivity.** 4.4 dB short of Phase 1 by the model, 6-10 dB by the pessimistic one; the radio is
   already a weak receiver. Sites of a Phase 2 system the radio hears well on Phase 1 are the candidates.
3. **Simulcast.** Phase 2 from simulcast sites adds delay spread at a symbol 20 % shorter. The Phase 1
   experience (retries, clock following) says it is workable but costs frames.
4. **The equaliser file contradicts the measured spectrum** (section 2): something about the path is not
   understood. A Phase 2 capture gives a second, wider-band fit.
5. **Air-interface details only seen second-hand** (voice bursts, ESS, MAC_PTT on real signals; the FACCH
   gap). Low: op25 and others decode real systems with these layouts.
6. **AMBE+2 speech quality with frame loss**: 25 of 49 bits are unprotected, and one bad u0 loses the frame.
7. Flash and RAM: comfortable.

### Build order (each stage passes on the Mac before the next starts)

| Stage | What | Pass | State |
|---|---|---|---|
| 0 | The capture of section 5 | `p25p2.py` on it: at least 80 % of bursts with a valid DUID, signalling bursts through Reed-Solomon and CRC, voice frames with a mean Golay count under 1; else stop or try the other register values | **done**: `captures/p2/nac_tdma_1.u16`, every burst while the carrier is up, 130 voice frames with no bit corrected |
| 1 | Equaliser from real captures (`--save-eq`), 19200 against 24000 Hz | symbol error under 0.35 levels rms on captures left out of the fit; choose the rate | **19200 Hz stays** (0.27 levels rms on the capture it was fitted to; there is no second capture to leave out). The firmware does not take a file: it has built-in taps and learns (section 7) |
| 2 | `core/p25p2.c` + front-end personality, host build `tools/tests/p25p2_host.c` | bit-for-bit the Python decoder's bursts, MAC PDUs and 49-bit frames on the generated calls and on the real captures (as `p25vc_compare.py` does for Phase 1) | **done** (section 7) |
| 3 | AMBE dequantiser in `core/imbe`, held against unmodified mbelib (`ambe3600x2450.c` added to `tools/imbe/`, as `make test-imbe` does) | audio within the tolerance the IMBE test uses, on frames from real captures | **done** (section 7) |
| 4 | `trunk.c` / `trunkrx.c` in the simulator: `SIM_VOICE_DIR` with Phase 2 recordings | `test_trunkrx.py`-style: call followed, clear call played, encrypted call left, `tdma=` no longer counts skips | **done** (`tools/tests/test_trunkrx_p2.py`); `mem` is a radio command: not checked in the simulator |
| 5 | On the radio: `p25 p2` counters first, sound last | bursts and frames per second on a live call match the Mac decode of a simultaneous `stream` | **to do**: section 7, "The first run on the radio" |

## 5. The capture that settles it

*(Made on 2026-11-25 with `tools/p25cap.py`: `captures/p2/nac_tdma_1.u16`. What it shows is in section 7.
More of them, from other sites and at weaker levels, are what the open risks still need: `p25p2.py` and
`tools/tests/p25p2_compare.py` read any `nac_tdma_*.u16` the same way, the latter at 19200 Hz only, which
is what the firmware's decoder takes: a 38400 Hz recording has to be brought down first, as
`nac_tdma_1_19k2.u16` was.)*

One recording of a Phase 2 **voice** channel while a call is up, through the radio as it is
today:

    .venv/bin/python tools/p25live.py --tune <voice MHz> --seconds 60 --save captures/p2_voice_19k2.u16
    .venv/bin/python tools/p25p2.py captures/p2_voice_19k2.u16 --rate 19200 --wacn BEE00 --sysid 1A7 \
        --nac <NAC of the site> --save-eq captures/eq_p2.json --verbose

The frequency is that of any grant the `trunk` console line shows with `slots=2` (or the frequencies the
site lists as voice channels); a strong site, 60 s so that a call or two falls inside. `p25live.py` tunes
wide FM, switches the voice filters off and streams 19200 Hz, which is what the firmware would see. The
decoder prints bursts, DUID kinds, MAC PDUs and the voice frames' error counts; without the NAC it still
shows sync and DUIDs. What it answers: whether the channel filter passes H-DQPSK at all (risk 1), the real
symbol error after equalising, and whether 19200 Hz is enough.

Worth adding if that works badly, each one more run of the same two commands: `stream 24000 576000` on the console (the
rate question directly; `p25live.py` itself is fixed at 19200 Hz and would need its `RATE` changed to read it); and with the P25 monitor, `p25reg 43 3628` (weak-signal narrowing off) against
`p25reg 43 0028` and `p25reg 43 4048` (narrower: result 5).

## 6. Seen on the way: fewer lost frames on Phase 1

From the error correction of both phases and the simulation, ranked by expected gain for its cost:

1. **Wrap the slicer** (`dibit_of()` in `core/p25vc.c`; the NID's hard decisions in `p25fe.c`). On a
   CQPSK/LSM site a click or a wrong-way +-3 step reads 8 levels off: beyond +-5 levels the symbol is the
   opposite outer one, not the near one. The model gives CQPSK 1.8 dB at 2 % symbol errors and a quarter
   fewer errors on a clean signal (1.1 % to 0.8 %). A few bytes. Does nothing on true C4FM sites.
2. **Pick the first vector by what it does to the others** (`vectors_decode()`, `voice_done()`). u0 seeds
   the sequence that unscrambles c1-c6, so a wrong u0 costs the whole frame and shows as about 14
   corrections. When c0 needs 3 corrections or the frame comes out bad, try the Golay words nearest to c0
   with its least certain symbols flipped (the stored `y[]` say which) and keep the u0 whose other six
   vectors need the fewest corrections. This is where soft information pays even though soft Golay did not:
   the check is the frame itself. Perhaps a quarter of the frames now lost; 300 bytes and a few thousand
   cycles on bad frames only.
3. **Mix readings per vector** (`reading_try()`, `voice_done()`): the ten readings are compared as whole
   frames; taking each vector from the reading that corrects it best (same u0 required) recovers frames
   where no single reading is good throughout. Small code, no new state.
4. **Let the equaliser follow the site** (`eq_at()` in `core/p25fe.c`): a few LMS steps on the 24 sync and
   32 NID symbols of every frame, around the baked-in taps. The fixed taps leave 0.40 levels rms on the
   simulcast site; the residual there is the path changing, which a fixed filter cannot follow. The largest
   possible gain and the largest risk (it can diverge on a fade: bound it, and fall back). 0.6 KB, 32 bytes.
5. **The standard's own rule for which frames to repeat** (`P25VC_ERRS_BAD`, `UNUSABLE()` in
   `core/trunkrx.c`): mbelib and op25 repeat a frame when c0 needed 2 or more corrections *and* the total is
   10 + 40 x the error rate, not on the total alone; frames with 6-9 corrections confined to the Hamming
   vectors are speech with slightly wrong high harmonics, better than a repeat. Costs nothing; needs the
   per-vector count stored (the flags byte has room for c0's two bits).
6. **Hamming failures as Reed-Solomon erasures** (`words_decode()`, `rs_decode()`): doubles what the link
   control and encryption sync survive. No frames gained, but calls identified and cleared sooner.
7. **Try the narrower channel filter** (`p25reg 43 0028` or the 12.5 kHz value) on a C4FM site: 0.5 dB in
   the model, free to measure.

## 7. What is built (2026-11-25), and what it measured

Everything below ran on the Mac: host builds of the firmware's own files, and the firmware in the
simulator. Nothing was flashed.

### The recording

`captures/p2/nac_tdma_1.u16` (not in git): 25 s of 770.66875 MHz, the channel the control channel had just
granted talkgroup 20067 as 356B, sampled through the radio at 38400 Hz; `nac_tdma_1_19k2.u16` is the same
at the radio's 19200 Hz, and that is the file everything here uses. It holds the last 3.5 s of one call on
logical channel 1 (116 bursts: 130 voice frames = 2.6 s of speech, then MAC_HANGTIME for 0.7 s, then
MAC_END_PTT three times), logical channel 0 idle beside it, and after that 21 s of an empty channel. The
prototype reads the call without one corrected bit in any voice frame or signalling burst (equaliser
residual 0.27 levels rms); what it lists after the carrier has gone (126 more "voice frames", 5 to 6
corrected bits each) is noise whose DUID happened to pass. So risk 1 of section 4 is settled for a strong
signal: the BK4819's channel filter and AFC pass H-DQPSK, at 19200 Hz. Sensitivity (risk 2) and simulcast
(risk 3) are as open as they were: one recording, one site, one signal level.

### Stage A: the voice codec (`core/imbe/ambe_deq.c`, `ambe_tab.c`)

`ambe_init()` instead of `imbe_init()`, and `imbe_decode()` / `imbe_conceal()` take 49-bit AMBE+2 half-rate
frames (7 octets, mbelib's `ambe_d` order). The dequantiser is new (1.0 KB of code, 5.6 KB of tables from
mbelib's header through `tools/mkambetab.py`: pitch and gain as floats, the codebooks as 16-bit integers);
prediction, enhancement, synthesis, the repeat rule and the look-ahead concealment are `imbe_dec.c`'s,
which grew by 0.6 KB. The study's claim ("only the dequantiser differs") held, but for four details, all
in `decode_params()` / `decode_frame()` and all mbelib's: the predictor's weight is 0.65 whatever the
number of harmonics and the previous frame counts as flat below its first harmonic; an unvoiced harmonic's
amplitude is scaled by 0.2046 / sqrt(w0) (and 2^x is written exp(0.693 x)); a frame is repeated from 4
corrected bits on, not 6; and frames whose pitch field says "erasure" or "tone" give silence and a fresh
start at once. One more thing had to be added for concealment: AMBE sends each frame's gain as a
difference to half the last frame's, so a frame made by `imbe_conceal()` sets that gain from what it made.
**Tones are not synthesised** (mbelib does not either): a tone frame is 20 ms of silence.

Against unmodified mbelib (`tools/imbe/mbelib/ambe3600x2450.c`; `tools/tests/test_imbe.py`, six new cases):

| | real call (130 frames, 4771 harmonics) | random frames (6 x 300 - 400) |
|---|---|---|
| used / repeated / muted, number of harmonics, every voicing decision | identical | identical |
| fundamental | within 1.5e-8 | within 3e-8 |
| log2 amplitudes (the codebooks are 16 bits here) | within 0.0004 (0.002 dB) | within 0.0003 |
| samples, with mbelib's random numbers | SNR 63.9 dB, worst frame 53.0 dB, largest difference 3 of 32768 | segmental SNR at least 64.8 dB |
| sound, each with its own noise | log-spectral distance 2.5 dB; mbelib against itself with other random numbers: 2.6 dB | |

`tools/p25p2.py FILE ... --lch 1 --wav PREFIX` writes a call through both decoders; for the recording that
gave `captures/p2/nac_tdma_1_ours.wav` and `nac_tdma_1_mbelib.wav` (2.6 s, 8 kHz). By the numbers the call
should be fully intelligible: 130 of 130 frames used, none repeated, none muted, none with a corrected bit;
83 of the 130 carry sound above the comparison's silence threshold (the rest are the coder's quiet frames).
Nobody has listened yet. A frame of this call costs twice the built-in IMBE test frames on the Mac (6.7
against 3.2 microseconds; mbelib shows the same ratio: more unvoiced bands, each three oscillators), so
expect up to 4.5 ms per 20 ms frame on the radio where IMBE measured 2.15: not measured there.

### Stage B: the burst decoder (`core/p25p2.c`)

Streaming, a sample at a time, integer but for the equaliser's fit; its header comment is the description.
What it shares rather than repeats: the sample ring, the 16-tap quarter-symbol equaliser and all of its
learning are `p25fe.c`'s (which now takes an equaliser as an argument: Phase 1's and Phase 2's are two
96-byte states with their own taps and one set of normal equations between them; Phase 1's output is
unchanged, bit for bit, on 32 voice and 8 control recordings); Golay(23,12) and Reed-Solomon over GF(64)
moved from `p25vc.c` to `core/p25ecc.c`, the Reed-Solomon decoder now with erasures and 28 roots; and it
reports through `p25vc.h`'s structure and frame callback, so `trunkrx.c` has one set of rules.

Where it departs from the prototype, and why:
- **Every burst is placed by its own ISCH**, not only the half that start with the sync: once an I-ISCH
  has decoded its twenty symbols are known and are correlated like a sync. That gives every burst its own
  timing, gain and offset, and the clock a measurement from each burst to the next.
- **A sync must look like one.** Low-frequency noise correlates with the S-ISCH at 0.8 and better (the word
  is mostly high in its first half and low in its second), and an empty channel has plenty: the sync's
  three lone symbols must each lie on the other side of both neighbours, the twenty symbols must read as
  the word within 7 bits, and nothing of the payload is read, and the equaliser neither judged nor
  taught, before an I-ISCH with at most 3 wrong bits has said which timeslot it is. On the recording's 21 s
  of empty channel that leaves one false sync, dropped after three bursts, and not one frame.
- **A burst's kind must fit its timeslot** (voice or FACCH in a traffic slot, SACCH in the signalling
  slot): the DUID's code alone passes 56 % of noise.
- **The equaliser learns on the radio** from the S-ISCH, every I-ISCH that agreed with the slot count and
  the tail of every signalling burst that passed Reed-Solomon and CRC (448 known symbols a fit: 0.7 s),
  with Phase 1's safeguards (a fit on trial for 16 words, taken back if it reads worse; the built-in taps
  again after 8 ISCH in a row read worse than their code corrects) and one more: a burst whose ISCH reads
  better as plain symbol means is read that way. The built-in taps are what this decoder fitted to the
  recording, so they are one site's.
- MAC_HANGTIME does not end the visit (the channel is being held for a reply; whoever talks next is a new
  call that must say "clear" for itself); MAC_END_PTT does, and MAC_IDLE after voice.

On `nac_tdma_1_19k2.u16`, logical channel 1 (`tools/tests/p25p2_compare.py`, and `test_p25p2c.py`):

| | prototype (`tools/p25p2.py`) | firmware (`core/p25p2.c`) |
|---|---|---|
| voice frames of the call | 130, no bit corrected in any | 130, no bit corrected in any: the same frames, bit for bit, in order |
| "voice frames" after the carrier has gone | 126 (noise, mean 5.7 corrected bits) | 0 |
| MAC PDUs | MAC_ACTIVE 8, MAC_HANGTIME 10, MAC_END_PTT 3 | the same 21, octet for octet |
| encryption sync | 7 decoded (algorithm 0x80), 7 failed (noise) | 7 decoded, 0 failed |
| talkgroup / source | 20067 / 16777215 (the MAC_END_PTT's filler) | 20067 / 4165974 (the MAC_ACTIVE's) |
| symbol period | 3.2114 samples | 3.2114 |

Generated calls (the prototype's generator and channel model, 19200 Hz, Eb/N0 12 / 13 / 14 / 16 dB, five
seeds each, 108 frames a call): frames right 85.6 / 93.5 / 96.5 / 100 % with the equaliser learned, against
the prototype's 87.6 / 94.3 / 96.5 / 100 % (which fits clock and equaliser to the whole capture before it
reads it). Read cold, with the taps built in for the real radio, the model's channel costs the first second:
72 of 72 frames at 16 dB on the measured audio path, 51 of 72 on the narrow one, 72 of 72 on both once learned.
A clock 0.8 % off with no control channel to measure it is found from two syncs. Noise, slowly swinging
noise, Phase 1 C4FM and the wrong NAC decode to nothing that says "clear".

Cost. On the Mac, per sample: 13.7 ns in a call against `p25vc.c`'s 11.0 ns on a Phase 1 call of the same
3.44 s (1.25 times: the symbol rate's ratio), 17 ns against 14 ns on an empty channel (1.2 times). On the
ARM build (`arm-none-eabi-size`, -Os): `p25p2.o` 6.6 KB of code, `p25ecc.o` 1.7 KB (1.2 KB of it left
`p25vc.o`), 458 bytes of static RAM (the burst's 160 soft symbols, six scrambler states, the equaliser's
state and taps); stack 0.94 KB at the deepest (a signalling burst through the Reed-Solomon decoder),
measured with `-fstack-usage`.

### Stage C: the radio follows Phase 2 calls (`trunk.c`, `trunkrx.c`, `p25mon.c`)

A clear grant of a wanted talkgroup on a TDMA identifier is followed like any other: the frequency is the
identifier's base plus spacing times (channel number / slots), the logical channel is the channel number
modulo the slots (`p25cc_chan_slot()`; OP25 `trunking.py`, and the recording, whose grant 356B was slot 1).
`p25mon_voice_p2()` starts `p25p2.c` with the WACN and system ID of the network status and the NAC, so a
TDMA grant seen before the network status is counted (`tdma=`) and followed when it comes round again.
`trunkrx.c` stores the frames in the same 12-byte entries (7 octets and a flag bit, 0x20, saying AMBE),
holds them until the voice channel says "clear" (MAC_PTT's algorithm, else the superframe's ESS within
360 ms, else MAC_ACTIVE's service options after two failed ESS), leaves on anything else, on
MAC_END_PTT, or after 1.5 s without voice, and plays them through `ambe_init()` with the same
concealment and levelling. `trunk p2 off` (or `-DTRUNK_P2=false`) switches Phase 2 following off: such
calls are then shown and counted as before. `p25 p2` prints the decoder's counters; `trunk` has `p2=` and
`rxslot=`. The home screen is unchanged.

In the simulator (`tools/tests/test_trunkrx_p2.py`: a generated Phase 1 control channel of the recorded
system's identity, a two-slot identifier, a grant; the voice channel from a file):
- a generated clear call on slot 0 is followed, held, recorded to its MAC_END_PTT and played: 144 frames,
  the WAV sample for sample what `p25p2_host -o` makes of the same file;
- the odd channel number goes to slot 1, whose call is encrypted (algorithm 0x84, service options 0x40):
  left as encrypted, nothing played;
- a grant before the network status, and any grant with `trunk p2 off`, is counted and not followed;
- **the real recording**: followed on slot 1, 130 frames stored and played, the same samples as the host's.
Phase 1 is unchanged: its tests pass as they were (one, "a TDMA grant is not followed", now says `trunk p2
off` first).

The whole suite (`python -m unittest discover -s tools/tests`, with the recordings): 191 tests, all pass
(167 before: 6 new for the codec, 14 for the burst decoder, 4 for the following).

### Budgets

| | before | after | Phase 2 |
|---|---|---|---|
| flash (`apx880.bin`) | 206 624 | 222 144 | 15 520 bytes (the study said about 16 KB); 246 KB is the limit |
| static RAM (data + bss) | 45 280 | 45 788 | 508 bytes: `p25p2.c` 458, the equaliser as a structure in `p25fe.c` 25, the codec's gain and dequantiser pointer in `imbe_t` 8, flags and padding 17 |
| stack | 1.6 KB peak | | 0.94 KB below `p25p2_feed()`; the voice decoder as before |

### The first run on the radio: what is not proven

1. **Only one recording, of one site, at one (strong) level.** Sensitivity and simulcast are unmeasured;
   the built-in equaliser is that site's (the learning is there for the others, and is itself untried on
   the radio for Phase 2).
2. **The start of a call has never been seen for real**: MAC_PTT, and how soon after the grant voice
   begins. The decoder was made not to need it (ESS or MAC_ACTIVE say "clear" within a superframe).
3. **Timing of the visit.** The radio must retune, find a sync, and get an I-ISCH before the first burst
   is read: about 120 ms of signal by the decoder's rules. Whether `WAIT_MS` (1.5 s) and the grant's
   freshness leave room is the simulator's word only.
4. **CPU**: 1.25 times Phase 1's voice decoder by the Mac's count; on the radio that is 625 to 1125 cycles a
   sample if `p25mon.c`'s 500 to 900 for Phase 1 holds. Not measured; nor is the AMBE decoder's time per
   frame (above).
5. **Encrypted Phase 2 calls** were only generated. A real one that the grant called clear must be left:
   watch `encrypted=` and that nothing sounds.
6. **Hang time.** The visit now stays through MAC_HANGTIME (up to 1.5 s of silence): right if replies
   reuse the channel, 1.5 s of deafness per call if they do not.
7. The other logical channel's bursts are skipped, tones are silence, only the first message of a MAC PDU
   is read (a talkgroup that arrives as a later message is learned a superframe later).

Order for the first evening: `trunk log on`, a site with Phase 2 traffic, and read `p25 p2` after a
visit (bursts, syncs, ischs should be about 33, 17 and 17 a second; `ours` 17; `duidbad`, `macbad`, `esbad`
near 0), then `!visit` lines against a simultaneous Mac decode, then listen. `trunk p2 off` if it misbehaves.
