# gui - control panel

A local web app for the radio's serial console. The owner drives it in the browser; an assistant
drives the same server with curl. Python standard library plus `pyserial` and `Pillow`; the page is
plain HTML/CSS/JS in `static/` (no build step, works offline).

    python gui/radiogui.py -p /dev/cu.usbserial-2110     # the radio
    python gui/radiogui.py -p sim                        # the simulator: follows build/sim_port across restarts
    python gui/radiogui.py                               # no port: choose one in the page (top right)
    python gui/radiogui.py --list                        # list serial ports

Options: `--http N` (default 8765), `--no-browser`. It serves http://127.0.0.1:8765 only, and
refuses requests that come from other web pages.

`radiogui.py` has one thread that owns the port. Every command is queued through it: it sends a
line, collects `=` rows until the `ok` / `err` line, files `#` lines in the log and treats `!` lines
(it sends `events on`) as status. When idle it polls `get` twice a second, and on the radio also the
read-only `rx` line, for the chart.

Link states: **connected**; **no answer** (port open, nothing replies: radio off or booting, retried
every second); **not connected** (port missing, retried every second). After a power cycle it picks
up again by itself and re-reads the zones.

The screen is the simulator's real pixels (`shot`, converted to PNG) twice a second. The radio
cannot send its screen, so there it is redrawn from the status and labelled as an approximation.

## HTTP API

Replies are JSON. POST bodies are JSON objects.

| | |
|---|---|
| `GET /api/state` | link, port, identity, `sim`, the parsed `get` line in `status` (plus `tone_word`, `tone_text`), `rxdiag` (radio), monitor summary |
| `POST /api/cmd` `{"line": "get"}` | any console command -> `{ok, reply, rows, log, ms}`; `error` when it failed. Optional `"timeout"` (s; default 3, `cp` 30). `{"lines": [...]}` runs several in order -> `{results: [...]}` |
| `GET /api/log?since=SEQ&limit=N&kinds=tx,rx,log,event,sys` | the scrolling log; pass the returned `seq` as `since` next time |
| `GET /api/events` | Server-Sent Events: `state`, `log`, `sample`, `hit`, `zones`, `p25`, `p25log` |
| `POST /api/key` `{"key": "green", "long": true}` | `key <name> [long]`; names: 0-9 star hash green red up down side1 side2 top ptt (`"hold": true` presses without releasing) |
| `POST /api/sel` `{"zone": 0, "chan": 3}` | select a channel (both count from 0) |
| `POST /api/tune` `{"mhz": 146.52, "mode": "FM", "tone": "100.0"}` | direct tune; tone is `"156.7"`, `"D023N"`, `"D023I"` or absent |
| `POST /api/set` `{"name": "scan", "value": 1}` | scan mon lock night muted light bright hang watch wxalert sql |
| `GET /api/zones[?refresh=1]` | zones with their channels, from `ls` |
| `GET /api/history?seconds=300` | chart samples: t, rssi, noise, floor, rx, bars, freq (radio: glitch) |
| `GET /api/screen.png` | the simulator's screen; 404 on the radio |
| `POST /api/monitor/start` `{"zones": [0, "FIRE"], "dwell": 0.15, "linger": 8, "passes": 0}` | sweep zones (index or name) and log squelch openings; `passes` 0 = until stopped |
| `POST /api/monitor/stop`, `GET /api/monitor` | stop; status and the openings so far |
| `GET /api/logs`, `GET /logs/NAME.csv` | activity CSV files (written to `gui/logs/`) |
| `GET /api/codeplug[?file=NAME.toml]` | the TOML files in `codeplug/`; with `file`, its text and a test build |
| `POST /api/codeplug/build` `{"file": "default.toml"}` | check that it builds: zones, channels, bytes |
| `POST /api/codeplug/push` `{"file": "default.toml", "backup": "backups/stock.bin"}` | runs `tools/bluebonnet.py codeplug push`; a real radio needs `backup` (its blank-region check is kept) |
| `GET /api/ports`, `POST /api/port` `{"port": "sim"}` | list ports; switch port |
| `GET /api/sounds` | sound numbers and names for `play <n>` |
| `POST /api/p25/start` `{"mhz": 851.3875, "talkgroups": "auto"}` | start the P25 follower on a control channel; `talkgroups` is `"auto"`, `""` (none) or a name from `files` below |
| `POST /api/p25/stop` | stop it and get the radio back; replies once the radio answers `ping` again |
| `GET /api/p25[?log=N&since=SEQ]` | the follower's state (below), the last N decoded messages (default 400) and the talkgroup CSV `files` |

    curl -s 127.0.0.1:8765/api/state
    curl -s -XPOST 127.0.0.1:8765/api/cmd -d '{"line":"key green"}'
    curl -s -XPOST 127.0.0.1:8765/api/cmd -d '{"lines":["sel 0 1","get"]}'
    curl -s 127.0.0.1:8765/api/screen.png -o screen.png          # simulator only

After a command that changes something, `/api/cmd` re-reads the status before it returns, so a
following `GET /api/state` is already current.

## Activity monitor

Turns the radio's own scan and monitor off, then steps through the chosen zones with `sel` and
reads `get` after `dwell` seconds. A channel that shows a carrier (noise 6 or more under the floor,
or signal bars, or any AM channel) gets up to 0.45 s more for the squelch to open, because the
firmware needs 0.2-0.3 s after a retune. While a channel is open it stays there (at most `linger`
seconds), then writes one CSV row: time, zone, channel, MHz, mode, tone, peak RSSI, peak bars,
lowest noise, floor, seconds open. Stopping puts the radio back on the channel it was on.

## P25 follower

The P25 tab follows a P25 Phase 1 trunked control channel live. The radio is only an FM receiver: it
streams its discriminator audio over the cable (console command `stream 19200 460800`, see
`port/rt880/capture.c`) and this Mac decodes it with `tools/p25live.py` / `tools/p25dec.py`.
`gui/p25follow.py` holds the follower; the same serial-owner thread runs it.

Start: `set scan 0`, `tune <MHz> FM`, `capflat on`, `stream`, then the link runs at 460800 baud. The
owner thread turns the bytes back into samples and hands them to a second process that decodes
0.64 s windows (pure Python, about a fifth of a core on an M-series Mac), so the web server stays
responsive. Stop (the button, `POST /api/p25/stop`, changing port, Ctrl-C, SIGTERM/SIGHUP, the
stream going quiet for 3 s, any error): one byte ends the stream, the link returns to 115200, `ping`
is retried until the radio answers, then `capflat off` and the channel and scan setting from before.
If the radio does not answer (switched off mid-stream) the link shows **no answer** and `capflat off`
is sent as soon as it does.

**While it runs the radio does nothing else**: screen, keys and console are frozen. `/api/state`
then has `"busy": "p25"`, the page shows "streaming to P25", and every request that needs the radio
(`/api/cmd`, `/api/key`, `/api/sel`, `/api/tune`, `/api/set`, `/api/monitor/start`,
`/api/codeplug/push`, `/api/screen.png`) fails at once with HTTP 409 and
`{"ok": false, "busy": "p25", "error": "P25 follower is running: ..."}`.

`GET /api/p25` and the `p25` event (once a second): `running`, `phase` (starting, streaming,
stopping, stopped), `error`, `seconds`, `audio_s`, `decoded_s`, `lost_blocks` (stream block markers
out of sequence: bytes lost on the cable), `lag_s` / `lag_max_s` (audio received but not yet
decoded; up to 0.7 s is normal), `behind`, `dropping`, `dropped_s`, `nac`, `wacn`, `sysid` (with
`_hex` twins), `rfss`, `site`, `cc_mhz` / `cc_chan` (the control channel as the system announces it),
`secondary`, `neighbours`, `rate` (verified messages per second, last 10 s), `rate_avg`, `messages`,
`crc_failed`, `types` (count per message type), `decoder_cpu` (% of a core), `tg_file`, `log_file`
and `talkgroups`: `tg`, `name`, `desc`, `tag`, `category`, `mode`, `grants` (grant and grant-update
messages), `calls` (granted again after 3 s of silence), `mhz`, `chan`, `source` (unit of the last
grant), `last` (Unix time on the air), `enc` (true once a GRP_V_CH_GRANT carried service-options bit
0x40, false when grants were seen and none did, null when only updates were seen), `active`
(granted or updated in the last 3 s). The `p25log` event carries new messages as they are decoded:
`seq`, `t`, `type`, `text`, `opcode`, `mfid`, and for grants `tg`, `names`, `enc`.

If decoding falls more than 5 s behind, audio is dropped (and counted in `dropped_s`) until it is
within 1 s again, so memory never grows.

Talkgroup names come from a RadioReference trunked-system talkgroup export (columns `Decimal`,
`Hex`, `Alpha Tag`, `Mode`, `Description`, `Tag`, `Category`; other spellings of the headings are
accepted) placed in `codeplug/` or `reference/radioreference/`. Every CSV there with a talkgroup
number column is offered; a single file named `*talkgroup*.csv` or `trs_tg_*.csv` is used by itself.

Every verified message is appended to `gui/logs/p25_<date>.jsonl` (`t`, `name`, `opcode`, `mfid`,
`text`, `fields`, `mhz`), served at `/logs/p25_<date>.jsonl`.

Testing without the radio: start the simulator with `SIM_STREAM_FILE=captures/some.u16` (a 19200 Hz
recording, little-endian uint16 ADC codes); its `stream` command replays the file in real time.

## Keys

0-9, `*`, `#`; arrow up/down = rocker; Left or Enter = green bar; Right or Esc = red bar; `[` `]` =
side 1 / 2; T = top orange; P = PTT. Hold for half a second, or add Shift, for a long press.
