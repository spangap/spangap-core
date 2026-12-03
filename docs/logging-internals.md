# Logging — internals

Maintainer reference for the log task. The [operator guide](logging.md) covers the
macros, levels, and CLI; this document is for changing the implementation. Source
[`src/log.cpp`](../esp-idf/src/log.cpp), header [`log.h`](../esp-idf/include/log.h).

## 1. What the module adds

- An ESP-IDF `vprintf` hook (`logVprintf`, installed with `esp_log_set_vprintf`)
  that captures everything the `ESP_LOGx` macros emit.
- A static DRAM ring buffer (`logRing`, `CONFIG_SPANGAP_LOG_RING`: 8192, 4096 without PSRAM) holding captured
  bytes until the log task drains and fans them out.
- A **log task**: an ITS server on `LOG_PORT_TCP` (8080, stream) and `LOG_PORT_DC`
  (1, packet), both bidirectional, each port `toSize = fromSize = 2048`. Inbox
  guard `itsServerInit(1600)`.
- Reformatting + ANSI colorization (`logReformat`, `colorizePreformatted`).
- An optional SD log file (an fs-worker stream handle) with level filtering and
  time-gated flush coalescing.
- Scrollback paste-back (`logPasteBack`): the tail of the log file replayed to a
  newly connected `log:1` consumer, deferred out of the connect handshake.
- Level management (`logApplyLevels` / `logSetGlobal` / `logSetTag`) over the
  `s.log.*` storage tree, with live subscriptions for `s.log.file.*` and
  `s.log.colors.*`.
- Message-prefix rules (`logRule`), the per-*line* counterpart to those per-tag
  levels — see below.

### Message-prefix rules

`logRule(prefix, level)` adds an entry to a fixed 12-slot list. A prefix
without a colon is matched against the start of each line's **message body**
(the text after the tag). A prefix **with** a colon is read as
`"tag: body-prefix"`: the tag must match exactly, and the remainder — possibly
empty — matches the body, so `"NimBLE: "` covers every tagged line of a chatty
library whose body prefixes differ per line. `level` is a
level letter — `'E'`/`'W'`/`'I'`/`'D'`/`'V'`, or `'N'` to drop the line. It exists
because a level is per tag, and the problem is usually one line: a library that
shouts a single expected condition at `E`, or repeats what the owning module
already reports itself. Silencing the tag to kill that line throws away
everything else it says. (The tag-form is for a library whose *every* line is
the problem yet whose warnings should keep their tag-level dial — unlike a
plain per-tag level, a demoted line can still be recovered per rule.)

Matching happens inside `logReformat`, so every sink — ring buffer, SD file,
serial — sees one decision, and it matches what you would read on screen rather
than a format string the caller can't see. Both of `logReformat`'s paths apply
the rules: the tagged one, and the continuation path a library reaches when it
splits its tag from its body (ESP wifi does, so the text a body rule matches on
arrives there). A tag-form rule can only match the tagged path — a
continuation line carries no tag to compare.

A demoted line is **re-filtered** against its tag's threshold (the global one for
a continuation line), because it only reached the hook by clearing its original
level: demoting below the level in force drops it, exactly as the library logging
it at the new level would have been dropped.
- The `log`, `logfile`, and `logrotate` CLI commands (`logRegisterCmds`).
- Default install (`logInstallDefaults`, versioned by `s.log.version`) seeding the
  `s.log` tree and a daily `logrotate 7` cron entry.

The CLI output-routing helpers (`itsCliWrite`, `cronCliWrite`, the `cliOut`
function pointer) and the serial console live in the CLI/serial code that pairs
with this module; their behavior is described in §4–§5 because the routing is one
system.

## 2. Capture and fan-out

`logVprintf` runs on whatever task called the `ESP_LOGx` macro. It formats into
one PSRAM-backed scratch block (so it never eats DRAM stack), writes the bytes
into `logRing` under a spinlock that serializes concurrent writers, and — while
the serial console is in log mode and a wire is live — mirrors the line straight
to `stdout` with a direct `fwrite`. The static DRAM ring means logging never
depends on the heap being intact, so a line about heap corruption still reaches
the wire.

Three things gate that work, because on an unattended node most of it has no
destination. `logSinkLive` and `logDrainWanted` are recomputed by the log task
once per pass and read by `logVprintf` on every line:

| Gate | Skipped when |
|---|---|
| The whole format-and-ring path | `!logSinkLive` **and** the ring is full (`logNowhereToGo`) |
| `xTaskNotifyGive(logTaskHandle)` | `!logDrainWanted` — no consumer and no log file, so the drain would decline to run |
| The direct `fwrite(stdout)` | `!logWireLive()` — not on CDC and pm reports no USB host |

`logSinkLive` is "a consumer, the log file, or a live console wire"; the ring is
the fourth sink and the reason the first gate needs the fullness test. While the
ring has space it holds the **boot window** — everything logged between the hook
being installed and the first consumer connecting — so lines are formatted into
it whether or not anyone is watching yet. Once it is full with nothing draining
it, `logRingWrite` would discard the bytes anyway, and formatting a line to
discard it is two heap buffers, a `vsnprintf`, a `logReformat`, a control-byte
scrub and a spinlock, for nothing.

Suppressed lines are counted in `logSuppressed`, and the count is reported as an
ordinary `warn()` on the pass where a sink reappears — deliberately not as a
ring marker, since the reader is as often the direct console echo, which the
drain never runs for. It is kept separate from `logRingDropped` because the two
say different things: *the writers outran the drain* and *there was nobody here
at all*. Both are emitted at the **end** of a pass, once the drain has emptied
the ring they go into; emitted ahead of the drain they would be dropped by the
very condition they exist to report. The `logRingDropped` marker additionally
waits for a consumer or the log file, since with nothing draining it would
re-count its own bytes as dropped on every pass.

Before anything is written, `logVprintf` folds the **terminal-state control
bytes** in the formatted line to `.`. A single `0x0E` (Shift Out) switches an
attached terminal to the DEC line-drawing charset, and from there every line the
device emits — other tasks', the timestamps, the prompt — renders as box glyphs
until something sends `0x0F`; it breaks xterm.js in the browser log view exactly
as it breaks a serial console. One stray byte from one straddle logging
something a stranger sent it takes out the whole log surface, at the moment logs
matter most. Kept through the filter: `\t` `\n` `\r`, `ESC` (our own colouring is
CSI SGR), and everything `>= 0x80`, because a log line is allowed to contain a
name. It is a **backstop** — a straddle rendering bytes off the network still
filters them at the source (rnsd's `logSafe`); by the time they reach here the
only thing left to do is make them harmless.

The log task drains the ring each loop pass, runs `logReformat` (timestamp +
level char + `[task]` prefix, color per `s.log.colors.*` for ANSI consumers), and
fans each line out to:

- **serial** — via `logVprintf`'s direct `fwrite(stdout)` (there is no ITS
  connection from serial to the log task);
- **plain-TCP** consumers on `LOG_PORT_TCP` (stream mode, `nc`-compatible, over
  spangap-net);
- **browser** consumers on `LOG_PORT_DC` (packet mode, one line per DataChannel
  message; `webrtc_task` forwards the `log:1` DataChannel here directly — the log
  task does no WebSocket upgrade);
- **the log file** if open (ANSI-stripped plain text).

Fan-out sends use `timeout = 0`; the per-port 2048-byte buffers absorb bursts and
a slow consumer drops bytes rather than stalling the log task. A consumer opts
into level coloring by sending a `log_connect_t{LOG_ANSI}` connect payload;
otherwise it gets an ANSI-stripped copy.

## 3. Bidirectional inbound

Both server ports accept inbound lines. A consumer on `log:1` or `LOG_PORT_TCP`
may write lines *to* the log task; `logSlotDrainInbound()` reads each slot
non-blocking every loop pass, splits on `\n`, and `logInboundLineOut()` fans each
complete line out to the file + every **other** consumer + serial — **never echoed
back to the source**.

Inbound lines bypass `logReformat` entirely (no `<ts>` / `[task]` / level char is
prepended), so the source stamps its own. An ANSI consumer gets the line as-is if
it already carries escapes, or `colorizePreformatted()` re-applies grey-on-timestamp
+ level color around a recognized level char; plain consumers and the file get an
ANSI-stripped copy. `lineLevel()` / `findLevelCharPos()` recognize a level with a
relaxed heuristic — a single `E`/`W`/`I`/`D`/`V` bounded by spaces or at line
start — so both the device's native `<ts> L [task] msg` and a free-form
`<ts> L Browser: msg` are colored correctly.

A line longer than `LOG_INBOUND_BUF` ends in **`...[cut]`** and the remainder is
swallowed to the newline: a line silently shortened is worse than a long one,
because the reader cannot tell a cut from the end of the message and the part a
browser puts last is usually the part that matters. The senders bound their own
lines too — see spangap-web, which caps the wire form in bytes at the single
door to the device.

The ANSI and plain copies of an inbound line are **static, not stack**. They sit
at the end of one chain on the log task's 6 KB: `logTaskFn`'s own buffers, then
the packet-sized temporary in `logSlotDrainInbound()`, then these two — four
kilobytes of buffer before any `snprintf` or `itsSend` has a frame of its own.
Nothing on the path recurses and only the log task reaches it, so one copy of
each is all that is needed.

## 4. CLI output routing

CLI command output does not go through the log fan-out; it is written back to the
issuing client over its ITS connection. The `cliOut` function pointer selects the
sink: `itsCliWrite` (a single `itsSend` loop — partial-send in stream mode for
TCP/serial, one packet per call in DataChannel mode) for an interactive client,
or `cronCliWrite` (routes the command's stdout through `info("cron: …")`) for a
cron-injected command. Cron **injects** each command into the CLI task with an
`info("cli: …")` echo before `cliProcess`, the same prefix `cliRunFile` uses.
LINE-mode clients get output only, no echo.

## 5. Serial console — log/CLI mode switch

The serial task is a stateful shuttle between the on-wire console (log output) and
the on-device CLI. While `serialInCli == false` (the default), `logVprintf`
mirrors every line to `stdout`; while `true` it suppresses that mirror so command
output and prompts are not tangled with live log lines. The four user-visible
transitions:

| Trigger | Visible effect | Mechanism |
|---------|----------------|-----------|
| Any key (not bare `\n`/`\r`) in log mode | `"CLI mode, hit return on prompt to return to log"`, blank line, `<host> $ ` | serial task `itsConnect`s `cli:1`, sets `serialInCli=true`, prints the banner, forwards the keystroke. The banner opens with a single `\r\n` (it starts at column 0, where each `\r\n` is a blank line of its own) and spells the prompt's `CLI_C_HOST` colour itself — it is the one prompt `cliWritePrompt` does not draw. |
| Bare `\n`/`\r` in log mode | `"Spangap console on serial cdc 0"` / `"… on serial jtag"`, `"Start typing to enter CLI"` | Enter is how a session is *left*, so it must not open one; the console names the transport it is on instead. Swallowing the key reads as an unresponsive terminal. |
| Empty return at the prompt | blank line, `"Resuming log"`, blank line, log resumes | line editor's empty-enter branch writes the banner over the CLI connection, then `itsDisconnect`s; the serial task sees the disconnect and stays silent. |
| Line ending in `;` | `\rResuming log\r\r`, command runs while logs already flow | line editor writes the overwrite banner, flips `serialInCli=false` *before* `cliProcess` so live log reaches the wire during the command, then sets `cliUsbSerialAutoResumeLog=true` to finalize the disconnect after draining. |
| Ctrl-C (`0x03`) on serial | blank line, `"Press Ctrl-] to exit monitor"`, blank line, log resumes | serial task intercepts `0x03` before forwarding, aborts the CLI line by `itsDisconnect`ing the handle, prints the hint via direct `printf`. No-op if already in log mode. |

**`serialInHandler` suppresses the same two mirrors** — `logVprintf`'s direct
`stdout` echo and the inbound-line echo in §3 — while a registered handler owns
the console port. It is a separate flag because `serialInCli` is cleared
mid-session by the trailing-`;` transition above, and because the port is then
carrying a client's protocol rather than a person's session: log text written
into that stream would corrupt it. The registry, the DTR-vs-`0xC0` attach
triggers, and the release paths are documented in
[cli-internals §3](cli-internals.md).

**`consoleWriteDead` suppresses them too**, for the window in which the console
is between USB transports and no wire can carry a write ([usb-console](usb-console.md)).
Only the direct-to-`stdout` mirrors are skipped: the ring, the log file and the
ITS consumers are unaffected, so nothing is lost from the log — whereas what a
dead-wire write queues is replayed, seconds late and truncated wherever the ring
wrapped, over the first output of whichever session attaches next.

TCP/WS CLI clients see none of this — they stay in CLI mode and just re-prompt on
empty enter; Ctrl-C is forwarded to the line editor as an ordinary byte (ignored).
The prompt is `<s.net.hostname> $ `, re-read every prompt so a `set
s.net.hostname=…` shows immediately; a one-shot TCP client keying off the prompt
should match a trailing `"$ "`, not the whole string.

## 6. Log file

The log file is an **ITS stream handle** (`logFile`), opened with
`fs_open_stream(path, "a", 16384, 4096)` — a 16 KB stream buffer that the fs
worker drains once 4 KB accumulate, so the log task never touches flash on its own
stack (its stack is PSRAM). Writes go through `itsSend(logFile, …)`
(`logFileWrite`), ANSI-stripped plain text. `logFileMsg` writes `"log file
opened"` / `"log file closed"` markers into the file itself. `s.log.file.level`
filters what is written per line (`logFileLevelMax`, parsed from the level word);
`s.log.file.interval` (seconds → `logFileIntervalMs`) drives `logFileFlush`, a
time-gated tail flush via `fs_stream_sync` that pushes the last sub-4 KB batch to
the card so a crash/power-loss window is bounded (`interval=0` leaves pure
size-batching). The task subscribes to `s.log.file.name`, `s.log.file.level`, and
`s.log.file.interval` and applies each live; a name change closes the old handle
and opens the new path (creating `s.log.dir` first).

`logFileOpen` refuses an `/sdcard/`-prefixed path when `sdAvailable()` is false —
one `warn`, then file logging stays off — rather than blocking on a doomed mount.

## 7. Scrollback paste-back

When a `log:1` consumer connects, `logDcConnect` defers paste-back **out of the
connect handshake** (a multi-KB read from the slow SD-backed file pushed through
the 2 KB connection buffer would stall the handshake past the client's connect
timeout and leak the server slot). It sets `pastePending`; the task loop runs
`logPasteBack` once the client is connected and draining, before the live fan-out
so history precedes live lines. The tail size is the DCEP `{"backlog":N}` bytes if
given, else `s.log.file.paste` KiB (default 48; `0` disables). The connect JSON
may also carry `{"ansi":0}` (on-device viewers, plain pipes) to receive the tail
and live lines with no colour escapes. The tail is read in one PSRAM buffer,
re-colored per level, and chunked on newline boundaries into ≤1500-byte ITS
sends.

## 8. Other work on the log task loop

The log task's loop also calls `pmPollUsb()` once per pass, which sets the loop's
own cadence: it blocks 1 s while WiFi is up and 5 s when it is down (the
battery-first case), because the USB presence poll is the only reason the loop
has a timeout at all — fan-out is notify-driven. See
[power-management-internals.md](power-management-internals.md).
and, when the debug Kconfig is enabled, hosts the heap-corruption hunt:
`CONFIG_SPANGAP_HEAP_INTEGRITY_POLL` runs `heap_caps_check_integrity` every
`CONFIG_SPANGAP_HEAP_INTEGRITY_POLL_MS`, and `CONFIG_SPANGAP_WATCH_ADDR` arms a
hardware store-watchpoint on both cores at startup. Both are off by default and
documented in [memory-internals.md](memory-internals.md).

## 9. Pitfalls

- **PSRAM-stack tasks must not `printf`.** Use the `err()`/`warn()`/`info()` /
  `dbg()`/`verb()` macros; `logVprintf` formats into a PSRAM scratch block, but a raw
  `printf` from a PSRAM-stack task can fault.
- **Code must not prefix the task name.** `logReformat` adds `[task]`; a
  hand-written prefix double-stamps.
- **The ring is static DRAM on purpose** — it must survive heap corruption so the
  crash that mentions it still gets logged. Don't move it to a heap allocation.
- **Inbound lines are not reformatted** — don't add a `[task]`/level prefix to
  them; the source owns its own formatting, and `colorizePreformatted` only
  re-colors what is already there.
- **The level applies globally** via `esp_log_level_set("*", …)`, so raising the
  global level to `debug`/`verbose` also unmutes ESP-IDF's internal component
  logs. Per-tag overrides set with `-` re-inherit the global level on apply.
</content>
