# Architecture

Receive-only firmware for the Radtel RT-880G (Artery AT32F423, 256 KB flash, 48 KB RAM, 240 x 320
LCD, two BK4819 receiver chips, 4 MB SPI flash). The same portable core runs on the radio and in a
Mac simulator.

    core/        portable C, no hardware access. Everything below talks to the board through core/hal.h
    port/sim/    Mac simulator: SDL window or --headless, fake receiver, console on a pty and on stdin
    port/rt880/  the radio: display, keys, BK4819, SPI flash, serial, sound, GPS, capture
    tools/       bluebonnet.py (backup, flash, codeplug, import), survey.py
    gui/         Mac control panel that talks to the radio's console
    codeplug/    zones and channels as TOML; core/gen/ holds generated sources (fonts, sounds, codeplug)

## Building and testing

    make sim            # build/sim
    make fw             # build/rt880/apx880.bin (must stay well under 246 KB)
    make test-p25cc test-imbe test-echo    # host tests of the decoders and the echo canceller (also run by the unittest suite)
    make test-p25cc test-p25vc test-p25p2 test-imbe    # host tests of the decoders (also run by the unittest suite)
    make sim fw BUILD=build/mine RADTEL_HOME=~/bluebonnet    # from another checkout

`RADTEL_HOME` is the checkout that holds `toolchain/`, `third_party/` and `.venv/` (they are not in
git). `BUILD` keeps your outputs apart from anyone else's. Both targets must build with no warnings
from `core/` or `port/`.

The simulator is the test bench. Run it headless and feed console commands on stdin:

    (sleep 0.3; echo "key green"; sleep 0.2; echo "shot /tmp/x.bmp"; echo get; echo quit) \
        | build/mine/sim --headless --store /tmp/store.bin

`key <name> [long|hold]` presses a key (0-9 star hash green red up down side1 side2 top ptt),
`shot FILE.bmp` saves the screen (convert with `sips -s format png`), `rx <MHz> [dBm]` / `rx off`
fakes a carrier, `get` prints the whole state on one line, `p25pcm` says what the P25 voice output has
played, `simcc <Hz>[,<Hz>...]|any` on which frequencies the P25 control recording is on the air (also
`SIM_CC_HZ`; elsewhere the sampler hears noise). `port/sim/sim_hw.c` adds `gps <NMEA>` (one sentence: a position for the GPS screen and for roaming),
`tone <hex word>` (e.g. `161f` = CTCSS 156.7, `2013` = DCS 023), `wxtone on|off`, `mdc <op> <arg> <id>`. Always pass your own `--store` file. The first
`key` press only dismisses the 2.5 s boot splash. Look at your screenshots: a screen is not done
until you have seen it render.

## Rules of the house

- **Transmit is GMRS voice only, and only through `core/tx.c` and `hal_tx_start()`.** No feature may key
  the radio any other way. Outside the transmit code in `port/rt880/bk4819.c`, register 0x30 only ever
  gets 0, 0x0200 or 0xBFF1, register 0x33 bits 2 and 3 stay 0 and register 0x36 stays 0x007F; PC15 and
  PB11 stay low always. The rules are in `core/tx.h`; how the stock firmware keys up, which the port
  reproduces, is in `docs/TRANSMIT_STOCK.md`. The amplifier enable and drive are chip registers that
  outlive a processor reset: `radio_hw_safe()` at power-on, `radio_tx_kill()` in the fault handlers and
  `radio_tx_guard()` in the 1 ms tick are what take a carrier down when the main loop cannot.
- **RAM is 48 KB, about 36 KB usable.** No frame buffer, no malloc, no big static arrays (ask yourself
  whether it needs more than 1 KB). No floating point in `core/` or `port/rt880/` (it pulls in 15 KB
  of library); no `printf("%f")`, `strtod`, `sscanf`. The one exception is the voice decoder in
  `core/imbe/`: single precision only (the processor's FPU does that; doubles would be emulated), no
  library calls, built with `-ffp-contract=off` so that the radio and the Mac compute the same bits.
  (The P25 equaliser's fit in `core/p25fe.c` is another: 17 unknowns by elimination, a few times a second.)
  (`echo_solve()` in `core/echo.c` is a second, small one under the same terms: a 16 x 16 system solved
  in the main loop a few times a second. Nothing an interrupt reaches may use the FPU.)
- **Nothing blocks.** `tick()` functions and key handlers return within a few milliseconds. The one
  exception is a deliberate, documented measurement (for example `radio_probe`).
- **Draw only what changed.** There is no frame buffer: every drawing call paints its own rectangle
  including the background (`gfx_text_box`, `ui_line`), so redrawing never flickers. Always use the
  theme colours `th->...`, never literals, so day and night both work. The panel is a TN LCD: pale
  tints and mid-greys look bad; use `th->fg`, `th->dim`, `th->rx`, `th->bar`.
- **One file, one owner.** Add files rather than editing shared ones. Object files are flattened into
  one directory, so every `.c` file name must be unique across `core/` and `port/rt880/`.
- Comments say why, not what. Match the style of the file next to yours.

## Extension points

**A screen** is one file that defines a `const screen_t` (see `core/ui.h`): `title`, `enter()`
(draw the body and call `ui_softkeys`), `key()`, and optionally `update(changed)`, `tick()`,
`leave()`. The framework draws the status row and alert bar, runs the display timer and the key lock,
and calls `ui_show()` / `ui_home()` to switch. Use `ui_line()` for text lines and `ui_list_t` for
scrolling lists. The body is y = 38..271. The softkey strip always means
**[green bar] [rocker] [red bar]**; red is normally "Exit" or "Back". `ui_zones.c` and `ui_info.c`
are short, complete examples; `ui_home.c` holds the softkey pages that open the other screens.

**A feature** is one file that defines a `const feature_t` (see `core/feature.h`): optional
`init()`, `tick()` and `console(line)`. `core/features.c` lists them.

**Hardware** is reached only through `core/hal.h`. The simulator implements all of it. In
`port/rt880/` the receiver extras live in `bk_features.c`, the GPS in `gps_uart.c`, raw audio capture
in `capture.c`; each has a `*_console()` hook for test commands. `board.h` exposes `bk1_read` /
`bk1_write`, `delay_ms`, `board_ticks`, `pin_cfg`, `flash_read`.

**P25 control channel.** `core/p25cc.c` is a streaming, integer-only decoder for a P25 Phase 1 trunking
control channel (trellis, CRC, grants, band plan) on top of the front end `core/p25fe.c` (frame sync,
symbol clock, equaliser, NID), which it shares with the voice-channel decoder; neither has hardware access.
Tested on the Mac by `make test-p25cc` (`build/p25cc_host FILE.u16` decodes a recording by hand).
`core/p25mon.c` holds the receiver on the channel and feeds the decoder from `hal_p25_read()`; the port
samples the receive audio in the background (`port/rt880/capture.c`: an ADC interrupt into a ring buffer;
the simulator replays `SIM_STREAM_FILE`, faster with `SIM_P25_SPEED=8`). `core/ui_p25.c` is the screen.

**P25 Phase 1 symbols: equaliser, tail, trim.** The front end reads each symbol through 16 taps a quarter
symbol apart, learned at the site being heard from every frame's sync and network ID (`p25fe.c`, "the
equaliser learns"), plus two things measured on 2026-11-26 (`tools/p25diag.py`, which traces every symbol
the firmware read next to what it turned out to be): **the tail**, because the radio's audio path is a
high-pass of about 120 Hz (the 300 Hz filter is off; a coupling capacitor or the chip's DC cancellation is
left), so each symbol misses 0.85^n of the n-th symbol before it, which is added back from the decided levels
with a weight learned alongside the taps; and **the trim**, the frame's offset followed by the symbols' own
decisions (Phase 2 trims each burst the same way). That high-pass was why Phase 1 read at half a level rms and
Phase 2 (whose equaliser can ignore the low frequencies) at a quarter. On the recordings (`tools/p25eval.py`
prints the whole table): a single-site system's voice 5.2 -> 0.27 % unusable and 1.71 -> 0.11 bits corrected per frame (the
second reading 0.00 and 0.00, as Phase 2), a simulcast system's 8.3 / 8.6 -> 7.8 / 7.7 %; the residual 0.54 -> 0.18 levels
rms. 480 bytes of flash, 176 of RAM. `tools/tests/test_p25tail.py` holds the figures and the safeguards.
Learning from the voice frames as well was built and measured (`p25vc.c`, `P25VC_LEARN`): no better, so not
built.

**P25 voice channel and trunk following.** `core/p25vc.c` reads a voice channel through the same front
end: the nine IMBE frames of every LDU as 88 bits and an error figure (de-interleave, Golay, Hamming, the
scrambling sequence), talkgroup and source from the link control, the encryption algorithm from the header
and the encryption sync (Reed-Solomon), the terminators. On a simulcast system (the one it was written
against) the eye wanders: inside a voice frame the front end follows the symbol clock (`follow()` in
`p25fe.c`), a frame that needs more than two corrections is read up to ten more ways (the baseline taken
out, the clock started elsewhere: `voice_done()`), a network ID lost to a fade is taken for the LDU that
must come there, and the system's end-of-call filler is handed over as silence. `make test-p25vc` holds it against the Python
reference; `tools/tests/p25vc_compare.py FILE.u16 ...` prints both decoders' results on recordings side by
side. `core/trunk.c` picks the call (a talkgroup of the selected channel, granted in the clear) and
`core/trunkrx.c` follows it: `p25mon_voice()` moves the receiver to the voice channel, frames are held until
the voice channel itself has said "algorithm 0x80" (never sound for an encrypted call), then (after the
call, the talkgroup having been quiet for 3 s, or at once when a visit fills the 1000-frame store) decoded one per
20 ms by `core/imbe/` into the port's voice output (`hal_p25_voice` / `hal_p25_pcm_write`: speaking while
the sampler runs; `port/rt880/p25_voice_stub.c` holds weak "cannot" versions until the radio's are linked
in, and the call is then followed silently), and the receiver returns to the control channel at the call's
end. A talkgroup just left is gone back to only on a sign of a new call: a full grant, an update naming
another channel, updates resuming after 3 s without any, or updates still coming 8 s later (the old call's
updates go on for seconds; `trunkrx.c`, "Coming back"). `trunk log on` prints a `!visit` line per visit,
with the phase, whether a grant or an update sent the radio and how long before it was tuned
(`tools/p25calls.py`). RAM: 3.1 KB for all of it (the IMBE decoder's state is 1.8 KB of that). The simulator runs the whole
loop from recordings: `SIM_STREAM_FILE` is the control channel, `SIM_VOICE_DIR` a folder of voice-channel
recordings played one after the other whenever the receiver is retuned, `SIM_P25_WAV` gets the sound
(`port/sim/sim_stream.c`); `tools/tests/test_trunkrx.py` does that with generated signals and with the
radio's own recordings, and `tools/tests/simrig.py CONTROL.u16 VOICE_DIR` by hand.

**P25 Phase 2 (TDMA) voice channels.** A grant on a band plan with two slots is followed the same way, with
`core/p25p2.c` in place of `p25vc.c` (`p25mon_voice_p2()`; the slot is the channel number modulo the slots,
`p25cc_chan_slot()`): H-DQPSK at 6000 symbols/s through the same discriminator, sample ring and equaliser
(`p25fe.c` now takes the equaliser as an argument: each phase has its own taps and learning state, and they
share one set of normal equations), 30 ms bursts found by their sync word and placed by every ISCH, the
superframe's slot count from the I-ISCH, DUID, descrambling (WACN, system ID, NAC from the control channel:
no following before the network status has been heard), the 4V / 2V voice bursts as 49-bit AMBE+2 frames,
the encryption sync, and the MAC PDUs of the SACCH and FACCH. It reports through `p25vc.h`'s structure and
frame callback, so `trunkrx.c`'s rules are one set; frames are stored in the same 12-byte entries with a
flag, and played through `core/imbe/` started with `ambe_init()` (`ambe_deq.c`: the half-rate dequantiser in
front of the same synthesiser, concealment included). Golay and Reed-Solomon (now with erasures) are in
`core/p25ecc.c` for both phases. `trunk p2 off` (or `-DTRUNK_P2=false`) leaves TDMA grants shown and counted,
as they were. Tested by `make test-p25p2` / `tools/tests/test_p25p2c.py` (the host build
`tools/tests/p25p2_host.c` against the Python prototype `tools/p25p2.py`, on generated calls and on the one
recording made through the radio), `test_imbe.py` (the codec against mbelib) and `test_trunkrx_p2.py` (the
whole loop in the simulator). 15.5 KB of flash, 0.5 KB of RAM. `docs/P25_PHASE2.md` has the study, the
measurements and what the first run on the radio still has to show: **not yet tried on a radio.**

**Roaming.** A channel flagged `CP_FLAG_TRUNK | CP_FLAG_ROAM` (0x80 | 0x40; the tool's `roam = true` zone,
"P25 NEARBY") belongs to no one system. The codeplug carries a site table (below); `core/roam.c` reads it in
place and tells `core/trunk.c` which control channel to be on, and `trunk.c` does the rest as on any trunked
channel, with every talkgroup wanted. Selecting the channel switches the GPS receiver on (and off again 10 s
after it is left, unless the GPS screen has it on). With a position (a fix no older than two minutes) the
candidates are the eight sites nearest to it, nearest first: integer equirectangular distance in units of
100 m, a 19-entry cosine table, 16 site records read per main-loop pass; a site that failed in the last five
minutes counts 40 km farther and one that decoded in the last quarter hour 10 km nearer (`core/roamstat.c`
remembers, in RAM), so untried sites go before failed ones at much the same distance and, when everything
near has failed, the walk reaches for the next sites out. They are ranked again after 1 km of movement, every
minute, after a round of the candidates in which nothing decoded, and when the site that decoded goes dead
(the walk then starts again from the first). The walk is: every control channel of the first site, then the
next site's; a channel is left after 6 s without a verified message (`DEAD_MS`, as on a fixed system), or
after 3 s if not one P25 frame was seen on it at all (`ROAM_QUIET_MS`), or at once if it decodes with a NAC
other than the one the table gives the site. A site that decodes is kept while it is among the first four
candidates; once it has dropped out it is left for the first as soon as no call is being received or played.
While nothing decodes, a new first site (or the first fix) restarts the walk there. Without a position every
site of the table takes its turn, starting with the last one that decoded (kept in the settings across
power-off: `app.roam_site`; the settings record grew by those two bytes, and the one before is still read).
`roam sites` lists, per site met since power-on (14 rows, the least used gives way): locks, seconds locked,
control messages and their best and worst rate per second, calls followed, Phase 1 and Phase 2 voice frames
and the unusable ones, TDMA or encrypted calls not followed, first and last time met (uptime), the distance
when last locked, the last failure; `tools/p25calls.py --sites` prints it as a table.
The talkgroup of a call is named if any zone of that site's system has it (the codeplug's channels are
searched 24 per pass; "TG n" until found, and if not). Grants on channels whose band plan says TDMA (Phase
2) are followed with the Phase 2 decoder (above), on any trunked channel; with `trunk p2 off`, or before the
network's identity is known, they are shown and counted (`tdma=` in `trunk`). RAM: 224 bytes, and 530 for
the per-site rows. Console: `roam` lists the candidates; `roam sites` the rows; `trunk` has `roam= site=
locked= cands= fix= dist=`.
`tools/tests/test_roam.py` runs all of it in the simulator.

**Codeplug.** One blob, little-endian (`core/codeplug.h`): header (36 bytes), zones (20), channels (32),
systems (64), then optionally the site table: 8 bytes (`"SITE"`, record count, record size 48) and one
48-byte record per site: name[16], latitude and longitude as int32 in 1e-5 degree, NAC (uint16, 0 = not
given), system index, RFSS, site number, control-channel count (bytes), two spare bytes, four control
channels in Hz (uint32). A codeplug with no sites has no table and is byte for byte what it was before;
firmware older than the table refuses a codeplug that has one (its length check) and falls back to the
built-in. In the TOML a system lists `site = [{ id, rfss, name, nac, lat, lon, control = [...] }, ...]`;
`bluebonnet` writes only the sites with a control channel in 18-660 or 840-1300 MHz (four at most) and says how
many it left out. `cp_site()`, `cp_n_sites()`, `cp_chan_at()` read records straight from the store.

**P25 voice decoder.** `core/imbe/imbe_dec.c` turns the 88 information bits of an IMBE frame (20 ms) into
160 samples of 8 kHz audio: mbelib's algorithm (`tools/imbe/mbelib/`, ISC licence, `core/imbe/COPYRIGHT`)
rewritten for the Cortex-M4F, state in a caller's `imbe_t` (1.8 KB), about 1 KB of stack. Its tables
(`imbe_tab.c`) come from mbelib's headers through `tools/mkimbetab.py`. `core/trunkrx.c` plays followed calls through it, and
because it plays a call after it was received, a frame that cannot be used (lost, or too many bit errors) is
not repeated as the standard has it but made from the last good frame and the next one (`imbe_conceal()`,
look-ahead of six frames; `-DTRUNKRX_CONCEAL_REPEAT` builds the standard's way). `tools/conceal_eval.py`
measures both against the truth on the recordings with their own loss patterns, `tools/tests/test_conceal.py`
holds the figures (`make test-conceal`), `tools/smooth_eval.py` is why the standard's adaptive smoothing is
not there; `imbe bench` (`core/imbe/imbe_bench.c`) decodes the 5 s of real frames in `imbe_vec.c`
(`tools/mkimbevec.py`) and reports cycles per frame, a checksum of the audio, and the stack used; `imbe
play` plays them through the sound-clip output. The port side is `hal_bench_*` / `hal_stack_*`
(`port/rt880/bench_port.c`: the cycle counter, and the capture buffer as memory, so not while the P25
monitor runs). `make test-imbe` (or the whole test suite) holds the decoder against unmodified mbelib and
knows the checksum `imbe bench` must print; `build/imbe_host cmp -o out FILE.vec` writes both decoders'
audio as WAV files.

**Speaking while sampling.** The speaker is fed from the same wire the P25 sampler listens on (PA5: ADC
input, DAC2 output, amplifier input, receiver output). `hal_p25_voice(true)` makes the running sampler play
as well: 8 kHz speech queued with `hal_p25_pcm_write()` is brought to 19200 Hz (`core/pcmup.c`, a 12/5
polyphase filter) and written to the DAC by the sampler's own interrupt, one code per ADC sample; the
receiver is turned down (BK4819 register 0x48) so its raw signal is only a hiss; and `core/echo.c` learns
the path from DAC code to ADC code and subtracts what we play from what we sample, so `hal_p25_read()`
still delivers the receiver alone (`port/rt880/capture.c`, "voice mode"). Sound clips are mixed in
meanwhile. `port/rt880/voice_cmd.c` has the experiment that measures it on the radio (`p25 echo`, `p25
taps`, `p25 dump`, `p25 voicecfg`); `make test-echo` runs both files against a model of the wire with the
real control-channel decoder (`tools/tests/echo_host.c`). Not yet tried on a radio.

**State** lives in `app` (`core/app.h`). Set `app_changed |= CH_...` when you change something a
screen shows; call `app_settings_changed()` after changing a persisted setting; `app_notice(text, ms)`
shows a line on the home screen. `app_select(zone, chan)` and `app_tune_direct(hz, mod, tone)` tune.

**Console** (`core/console.c`, 115200 baud, one command per line, replies start `ok` or `err`,
multi-line replies have rows starting `=` before the final `ok`, log lines start `#`, pushed events
start `!`): `ping`, `get`, `set <name> <value>`, `ls`, `ls <zone>`, `tune <MHz> [FM|NFM|AM] [tone]`,
`sel <zone> <chan>`, `key <name>`, `events on|off`, `alias <text>`, `play <n>`, `color <slot> <rrggbb>`,
`cp ...`; features add `watch`, `watch set <zone> <chan>`, `recent`, `recent clear`, `mdc`, `tonescan`,
`wxalert`, `wxalert test`, `gps`, `p25 [on [MHz]|off|stat|log on|off]`, `imbe [bench [n]|play]`; and on the radio `rx`, `bk <reg>`, `bkf ...` (tone scan, alert tone,
MDC diagnostics), `gpsraw`, `gpspower on|off`, `gpsbaud <n>`, `gpspin`, `cap`, `capstat`, `capflat`, `p25hw`,
`p25 echo [level] [vol] [nocancel] [sq<Hz>]`, `p25 taps`, `p25 dump`, `p25 voicecfg [name value]...`.
`wxalert`, `wxalert test`, `gps`, `p25 [on [MHz]|off|stat|p2|log on|off]`, `trunk [follow on|off|any] [p2 on|off] [log on|off]`, `roam`, `imbe [bench [n]|play]`; and on the radio `rx`, `bk <reg>`, `bkf ...` (tone scan, alert tone,
MDC diagnostics), `gpsraw`, `gpspower on|off`, `gpsbaud <n>`, `gpspin`, `cap`, `capstat`, `capflat`, `p25hw`.
`tools/p25scope.py` captures raw receive audio with `cap` and analyses it.

## Hardware facts (verified on the owner's radio)

- The USB-C socket is a serial port (CH340 cable, `/dev/cu.usbserial-2110`), not USB.
- The panel wants red and blue swapped (done in `port/rt880/board.c`).
- A mechanical antenna relay switches below 64 MHz and above 840 MHz: scan never crosses it.
- The BK4819 noise figure (register 0x65) reads about 74-81 on an empty VHF channel and 57-68 on UHF;
  the squelch opens a margin below a measured floor. AM squelch works on level above a measured floor.
- Sound clips play through DAC2 on PA5. `reference/` has the stock firmware notes' sources;
  `stock/RT880G_V1.14.bin` is the stock image (application at 0x08002800, Cortex-M4 Thumb).
