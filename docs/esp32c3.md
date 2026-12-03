# The ESP32-C3, and any chip without PSRAM

```
board straddle: target: esp32c3      → IDF_TARGET for the whole build
 ↓
sdkconfig.defaults.spangap.esp32c3   layered by IDF right after sdkconfig.defaults.spangap
 ↓
CONFIG_SPIRAM undefined (= n)        → SPANGAP_MEM_LEAN=y
 ↓
every size default in the "Memory profile" Kconfig sections drops to its lean value
```

The C3 is a single-core RISC-V chip with its own Wi-Fi and Bluetooth, no
pseudo-static RAM (PSRAM) and no USB On-The-Go controller. Everything the
platform allocates comes out of ~320 KB of internal SRAM that IRAM also lives
in. The S3 and P4 keep exactly the values they always had: every value moved or
made configurable defaults to its old figure whenever `CONFIG_SPIRAM=y`.

The chip profile goes through Kconfig rather than `#if TARGET`:

- **Memory** keys off `CONFIG_SPIRAM`. spangap-core's `SPANGAP_MEM_LEAN` (not
  user-visible) is set on a chip without PSRAM, except the host target, and the
  buffer, table and stack sizes across spangap-core, spangap-net and
  spangap-web default from it — see their Kconfig "Memory profile" sections.
  An S3 built without PSRAM gets the same lean profile.
- **Cores** key off `CONFIG_FREERTOS_UNICORE` / `portNUM_PROCESSORS`: a task
  pinned to a core the chip does not have floats instead, and the browser's
  activity monitor shows one CPU row when `sys.stats.cpu_pct.1` is absent.
- **USB** keys off `SOC_USB_OTG_SUPPORTED`: `SPANGAP_USB_CDC` depends on it.
  The console is the chip's USB-Serial-JTAG either way.
- **SD** keys off `SOC_SDMMC_HOST_SUPPORTED` and `SOC_SPI_PERIPH_NUM`: without
  an SD host the card is on SPI, and SPI3 is offered only where it exists.

`CONFIG_IDF_TARGET_ESP32C3` is used only where the difference really is the
chip — the defaults file, and power management's frequency range.

## What the lean profile changes

- **No deflate.** The deflate state is ~160 KB per compression, which the heap
  cannot spare, so `SPANGAP_STORAGE_GZIP` is off: storage JSON is written as
  plain `<name>`, structured-db stores as `<name>.db`, and the safe-mode backup
  is a `.tar`. Reads accept both forms; every write removes the form it did not
  write. A restore accepts a `.tar` or a `.tgz`. Inflate (~11 KB) stays.
- **TLS.** Outgoing records are capped at 2 KB; incoming stay at 16 KB, since
  browsers do not negotiate smaller ones, and DTLS (WebRTC) rules out mbedTLS's
  dynamic buffers. `SPANGAP_TLS_BUF_POOL` reserves one input-record buffer at
  boot, while the heap is still whole, and TLS listeners stop accepting while
  none is free; new connections wait in the listen backlog.
- **Connections.** Two web connections, two TCP relay clients, three CLI
  sessions, smaller ITS tables and stream buffers, and per-client relay
  buffers held only while a connection is open.
- **IRAM.** lwIP, the sleep paths, the Wi-Fi fast paths, ring buffers and the
  heap allocator stay in flash, and the image is optimised for size: IRAM is
  carved from the same SRAM as the heap.
- **Wi-Fi and lwIP buffers**, system task stacks and socket counts are
  trimmed in `sdkconfig.defaults.spangap.esp32c3`, each with its reason.

What fits is the spangap web UI — Wi-Fi, HTTPS and WebRTC — and a small
application. SSH, WireGuard, ACME, DuckDNS and UPnP are left out of a C3 build
(`-x` on the invocation).

## Detection and flashing

flashmon carries a C3 detector (`detect/spangap_detect_esp32c3.bin`) holding
the C3 boards' probes, and offers only images built for the chip it found.
`hw-tvbgone-v2r2` is the board; `tvbgone` the buildable.
