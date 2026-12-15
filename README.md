# Sony DAR-1000ES Conversion Project

This project replaces the Sony DAR-1000ES front-panel and audio control with
two ESP32-S3 N16R8 boards. The controller drives the display and keypad; the
audio player handles internet radio, AirPlay, PCM I2S and S/PDIF. They exchange
station selections, status and meters over a 3.3 V UART.

The public firmware excludes the experimental Spotify Connect integration
pending license compatibility review. The `0.3.50-dev` application images
built from this publication branch were installed on both ESPs; their existing
SPIFFS filesystems were not replaced by that OTA update.

## Start here

- [Split architecture, wiring, controls, Wi-Fi and safety](15-split-setup-architecture.md)
- [PCB v2 design, fabrication settings and assembled-board photo](hardware/production-v2/README.md)
- [Keypad mapping](14-keypad-mapping.md) and [startup procedure](18-startup-procedure.md)
- [Display driver operating guide](13-screen-driver-operating-guide.md)

**Electrical safety:** Firmware cannot ensure safe Sony-side levels during
reset, loss of power or a fault. Verify external buffer-disable bias, isolation,
power sequencing and signal levels before connecting hardware. Never connect
USB power and Sony 5 V simultaneously without verified isolation/ORing. See
the safety section of the split guide before flashing or rewiring.
The supplied PCB v2 routes three display signals differently from the published
controller firmware; see its compatibility warning before use.

## Build and configure

Initialize submodules and use PlatformIO from the `firmware` directory:

```sh
git submodule update --init --recursive
cd firmware
pio run -e audio-player-s3
pio run -e split-controller-s3
pio run -e audio-player-s3 -t buildfs
pio run -e split-controller-s3 -t buildfs
```

Build the two firmware environments sequentially. Install the matching
firmware and matching SPIFFS filesystem on each board; the audio filesystem
includes the retained startup-sound asset, while the controller filesystem
includes its web pages. The controller does not request the startup sound.
When upgrading an older split installation, update the audio ESP first:
the `0.3.50-dev` controller requires its `filter_ready` status before
releasing the relay or unmuting. Initial installation or a partition-table change
requires an appropriate serial flash; confirm the target board and wiring first.
The [OTA notes](firmware/docs/reference/ota.md) describe update and filesystem
endpoints, but use the matching split image, not the upstream release.

Connect to the player's setup access point and open
`http://192.168.4.1/settings`, or use `/settings` at its network address.
The controller has its own troubleshooting AP and settings page. The player
syncs Wi-Fi settings to the controller over an unencrypted UART; the web UI is
also unauthenticated HTTP, so use a trusted network and protect physical access.
Each board has firmware OTA under its advanced system settings. An OTA app
update does not update SPIFFS or the partition table.

The controller starts a silent animation without waiting for audio, and the audio starts locally while
Wi-Fi connects in the background. After the animation, `Wifi connecting ...`
is displayed while the audio player reports Wi-Fi is disconnected. The last
successfully playing station is remembered; display mode and brightness are
not restored across reboot. The relay is released after at least one second
and fresh filter-ready status, then stays released through standby or a lost
audio link. Some keypad positions, electrical margins and long-term behavior remain
unverified; see the linked guides.

## Historical chapters and observations

The following version-specific notes document earlier standalone experiments;
they are retained as history and do not describe the current split wiring.

For current AHCT wiring, brightness calculations and radio operation, start
with the [screen-driver operating guide](13-screen-driver-operating-guide.md).
Shared STB on **both** TD chips corrected the earlier multiplexing corruption;
clean 22-matrix text and scrolling were observed. Firmware 0.3.28 includes
internet radio, explicitly authorized full-width NOW PLAYING, and source
channel/bitrate/playback/genre indicators.
Installed 0.3.29 adds selectable Option 1 stereo spectrum (11 real PCM frequency
bands per channel), verified with isolated TD-model captures and decoded
stereo/mono/silence fixtures; the user confirmed the bars at 0.75% brightness.
Version 0.3.30 adds MONO 1/2 bank labels while retaining actual-source STEREO
and fixes measured scan gaps with longer DMA batching. A connected camera
snapshot confirms all 22 bars and STEREO/MONO 1/MONO 2/TUNED at 0.75%
per-grid duty. User confirmation of residual flicker is still pending;
a still image cannot establish temporal stability.
Physical voltage/current validation remains outstanding.
Firmware 0.3.31 boots with the fixed AHCT v2 GPIO map. Display output still
starts stopped; the legacy profile remains an isolated-only runtime option.
Installed firmware 0.3.32 adds eight display modes and shared short-/long-press
controls for a future Display Mode button, with 0.25% / 0.5% / 0.75% DIM cycling.
All eight modes and DIM cycling were checked on the isolated ESP; after
reconnection, Equalizer was restored at 0.75% per-grid duty.

For current display control, start with the
[fixed-element guide](08-esp-display-driver-specification.md#6-fixed-element-control-guide)
and [generic 5x7 matrix guide](08-esp-display-driver-specification.md#7-generic-5x7-matrix-guide).
The [annotated reference comparison](media/display-reference-coverage.svg)
matches every functional symbol in the FL701 drawing to an observed command.
Element mapping is complete at that level. Clean full-screen multiplexing
has now been observed with shared STB; electrical validation remains outstanding.

The [complete display bitmap catalogue](10-display-bitmap-catalogue.md)
includes 5x7 pixel patterns and HEX values for uppercase/lowercase letters,
digits, punctuation, a music note and seven level bars.

1. [DAR-1000ES Conversion](01-conversion.md)
2. [DAR-1000ES Display Control](02-display-control.md)
3. [DAR-1000ES Sound Path](03-sound-path.md)
4. [DAR-1000ES Program and Keypad Baseline](04-program-and-keypad-baseline.md)
5. [Bus Capture Findings and Key Reports](05-bus-capture-findings.md)
6. [Direct Display driving](06-direct-display-driving.md)
7. [Audio Control Findings and Next-Step Plan](07-audio-control-findings-and-plan.md)
8. [ESP32 Display-Driver Specification](08-esp-display-driver-specification.md)
9. [Music Note Bitmap](09-music-note-bitmap.md)
10. [Display Bitmap Catalogue](10-display-bitmap-catalogue.md)
11. [Live ESP32 Display Driver and Validation](11-live-display-driver-and-validation.md)
12. [TD62C950RF Timing Revalidation](12-td62c950rf-timing-revalidation.md)
13. [Screen Driver Operating Guide](13-screen-driver-operating-guide.md)
14. [Keypad Mapping](14-keypad-mapping.md)
15. [Split-setup Architecture and Travel Demo](15-split-setup-architecture.md)

[Chapter 18: Startup Procedure](18-startup-procedure.md) distinguishes the
implemented animation and sound from remaining proposed behavior.

Images used by the chapters are stored in [`media/`](media/).

The [ESP32 firmware](firmware/README-DAR-1000ES.md) includes internet radio,
the opt-in display timing/NOW PLAYING profile and the preserved upstream license.

## Control Integration Options

1. **Reuse the original controls (partially characterized):** Investigate the parallel bus between the system controller and display/front-panel controller IC701 before bypassing the original control firmware. See the [internal bus protocol specification](SONY_DAR1000ES_Protocol_Spec.md) and [2026-11-02 capture findings](05-bus-capture-findings.md). Passive captures establish repeatable framing and key/display correlations, but masked bits, driver ownership and electrical assumptions still block reliable emulation.
2. **Direct display-driver control (optically mapped, driver experimental):** Captures at IC702/IC703 establish a 26-slot scan, 40 segment clocks and one grid clock per slot. Controlled one-hot tests now map all 770 matrix dots and all fixed functional elements shown in the reference. See the [operating guide](13-screen-driver-operating-guide.md), [element guide](08-esp-display-driver-specification.md) and [capture/validation history](06-direct-display-driving.md). Shared STB on both TD chips now gives clean full-width text and scrolling; electrical margins and current remain unverified. [DAR-1000ES Display Control](02-display-control.md) retains the original hardware proposal, not current wiring instructions.
