# Split-setup architecture

## Scope and current status

The target is two ESP32-S3 N16R8 development boards: a front-panel controller
and an audio receiver. The controller must also support portable interface
development without the Sony, keypad or audio ESP.

Firmware `0.3.50-dev` includes `audio-player-s3` and `split-controller-s3`
profiles. Both profiles have been installed on their respective ESPs. With
the Sony disconnected, the boards have exchanged status and presets over
UART; the controller acknowledged network settings, restarted and connected
to Wi-Fi. The controller now starts a live Now Playing scan automatically
at boot and commands U3/U4 enabled. A disconnected-screen capture showed 40
segment clocks and one grid clock per latch during the scan after a restart;
an earlier scan had missing segment clocks for an undetermined reason.
These observations do not verify electrical margins or display operation.
Radio playback is reported by the player. On 2026-12-13 the user reported
audible audio with the settings recorded below; the precise listening path
was not specified. Display electrical margins remain unverified.
S/PDIF DMA underrun observations have occurred; these counters alone do not
establish audible quality. On 2026-12-15 the user observed prompt, silent
startup on a power cycle; a controlled channel change showed the commanded
RELAY and D.MUTE levels remaining HIGH while A.MUTE changed. These commands
are not measurements of the electrical levels at the Sony.

The controller diagnostics pages and firmware are installed. With the Sony
disconnected, manual output interlocks, preview-only scanning and virtual
DISPLAY, CHECK and an unassigned preset were exercised; the scan was stopped
and all output commands returned LOW/disabled afterward.
The installed split-controller keypad mapping now matches nine observed
physical button positions; other positions are inferred. DISPLAY MODE and an
unassigned preset have been exercised, and isolated 6x9 keypad scanning is
configured to resume at boot. See [keypad observations](14-keypad-mapping.md).

The audio ESP's original complete flash was backed up before installation;
backups contain device data and must be kept private.

## Target division of responsibility

| Controller ESP | Audio ESP |
| --- | --- |
| Sony display scanning, brightness and display modes | Wi-Fi radio stream connection and MP3/AAC decoding |
| Physical keypad, presets and navigation | AirPlay receiver |
| Front-panel web interface and virtual keypad | Source arbitration between radio and AirPlay |
| Select a station and request playback over UART | Actual PCM playback and 48 kHz S/PDIF generation |
| Render received source/song information | Send station/song/source-device information |
| Render received VU and equalizer levels | Measure stereo VU and 22 combined L+R frequency bands |

```mermaid
flowchart LR
    buttons[Physical keypad or web controls] --> controller[Controller ESP]
    controller --> display[Sony display buffers and VFD]
    controller -->|Station selection| audio[Audio ESP]
    audio -->|Status, VU and spectrum| controller
    radio[Internet radio] --> audio
    airplay[Optional AirPlay source] --> audio
    audio --> outputs[S/PDIF, PCM I2S and control buffers]
    outputs --> sony[Sony audio circuitry]
```

The split controller forwards station selections rather than decoding a
second copy of the stream. Its new protocol is distinct from the older
diagnostic-only `audio-link-s3` profile.

Radio remains the boot default. New AirPlay playback takes over. Pausing keeps
AirPlay selected and silent; disconnecting it returns to radio. Selecting a
station explicitly returns to radio. Standby prevents source takeover.

The experimental Spotify Connect receiver is not included in the current
firmware. Previously stored credentials are not erased by this change.

## Audio board wiring

### Audible playback observation, 2026-12-13

The user reported that audio was playing after the controller's D.MUTE
command was changed from LOW to HIGH. The live controller reported U2
enabled, D.MUTE (GPIO6) HIGH, A.MUTE (GPIO4) LOW and RELAY (GPIO5) LOW.
These are firmware commands, not measured Sony-side levels. The user had
previously measured 0.9 V on D.MUTE when LOW; the measurement reference and
HIGH voltage were not recorded. U3 and U4 were also reported enabled for
the display scan, but are not established as necessary for audio.

The audio ESP reported radio playback with 48 kHz, 16-bit stereo Philips I2S
on GPIO17 (BCK), GPIO8 (LRCK) and GPIO18 (DATA), and S/PDIF on GPIO14.
Its firmware commands audio buffer enables U6/GPIO16 and U7/GPIO15 HIGH
after audio output initialization. The user observed red light from the
optical connector and previously measured 2.3 V at a U7 digital-output
point; the measurement method and exact pin were not recorded. Neither
observation alone establishes signal quality or which path produced the
heard audio. S/PDIF write errors were zero at the snapshot; the underrun
counter had recorded events, without establishing whether they were audible.

At controller boot U2 starts disabled and D.MUTE, A.MUTE and RELAY start
LOW. No sooner than one second after controller boot, a fresh status for the
current selection reporting that the audio ESP's filter initialization
succeeded allows U2 and then RELAY HIGH. D.MUTE goes HIGH while the audio
status remains fresh and out of standby, and A.MUTE goes HIGH only for
confirmed current playback. Channel selection or buffering lowers A.MUTE
without toggling RELAY or D.MUTE. Standby and a stale/lost link (3 seconds)
lower A.MUTE and D.MUTE, but RELAY remains HIGH once released, as requested;
it goes LOW again at controller initialization or abort. Manual commands may
be overridden by this policy. U2's LOW-control interlock is retained;
failed commands are logged and retried, with best-effort mute cleanup.
This intentionally no longer uses RELAY as protection for a lost link or
standby. The filter-ready status reports software initialization, not
measured Sony-side readiness.
These are output commands; physical levels, mute polarities and relay behavior
have not been independently measured.
Do not interpret the playback observation as validation of relay operation,
startup power sequencing, reset safety or electrical margins.

These production assignments supersede the earlier chip-4 bench mapping.
The inverted-enable firmware is installed on both ESPs. Older controller
firmware assumes the opposite polarity; its buffer status labels must not
be treated as physical enable states.

| Audio GPIO | Function | Current firmware behavior |
| --- | --- | --- |
| 4 | ATT | LOW idle; filter control data at startup |
| 5 | SHIFT | LOW idle; filter control clock at startup |
| 6 | LATCH | LOW idle; HIGH while startup words shift |
| 7 | INIT | LOW at boot, then HIGH during filter initialization |
| 15 | U7 digital audio output enable | LOW disabled at startup; HIGH after I2S setup |
| 16 | U6 control buffer enable | LOW disabled at startup; HIGH after I2S setup |
| 17 | BCKI | PCM I2S bit clock |
| 18 | DATA | PCM I2S data |
| 8 | LRCK | PCM I2S word select |
| 14 | S/PDIF out | Encoded digital audio |
| 38 | Onboard RGB LED | Playback indicator on DevKitC-1 v1.1 |

The audio player converts its 48 kHz PCM stream to 32 kHz, 16-bit stereo
left-justified PCM for the Sony; S/PDIF remains at 48 kHz. The tested
32 kHz path produces clean audio on the measured analogue channel. The
normal player automatically sends the measured filter-control words after
clocking silence. See [chapter 7](07-audio-control-findings-and-plan.md).

The MONO MODE key toggles the Sony analogue audio feed, returning to OFF
after either ESP reboots and the link synchronizes. The display briefly shows
`ANALOG ON` or `ANALOG OFF` after the audio ESP acknowledges the change.
OFF sends silent PCM while
keeping the Sony clocks and filter initialized; it does not power down the
analogue circuits. The 48 kHz optical S/PDIF output remains active.
The PCM worker cannot block S/PDIF; queue drops and PCM write failures are
reported as I2S write errors. `/api/radio` also separates queue, DMA,
resampling and reset errors. The unauthenticated `/api/audio/pcm-silence`
diagnostic selects normal output (mode 0), silent PCM without conversion
(mode 1), or silent PCM with conversion (mode 2); it resets to mode 0 on reboot.
The analogue OFF setting overrides these modes and continues to send silence.
The user confirmed LOW as the safe level for the four control signals and requested
both audio buffers enabled after output setup. The owner states that U6/U7
use inverting gates: GPIO LOW disables, HIGH enables. With the Sony isolated,
the owner measured both GPIOs at 3 V and both /OE pins at approximately 0.5 V
after audio initialization. Check the receiving chips' input limits; this
measurement does not establish margins. External bias must hold the actual
buffer enables disabled through reset and startup. The firmware assumes the
Sony and the audio ESP power up together; it has no independent Sony
power-good sensing or hardware interlock. Filter commands and INIT HIGH can
enable sound: begin with the amplifier muted or at minimum. The diagnostic
HTTP interface is unauthenticated and must only be used on a trusted network.

## Web interface

When the player has a Wi-Fi or Ethernet connection, `/` opens Now Playing.
Without either connection it redirects to `/settings`; the setup access point
uses `http://192.168.4.1/`. Separate `/presets` and `/airplay` pages provide
station controls and AirPlay status. The player can save and play presets
without a physical controller. Its AirPlay page can disconnect the current
sender and return to radio while keeping the receiver available. A sender may
connect again afterward. The split controller cannot yet send this command;
use the audio player's page.

The player shows AirPlay JPEG or PNG artwork up to 240 KiB when the sender
provides it. Radio streams may provide an HTTP(S) image URL in ICY
`StreamUrl`; ordinary station website URLs are not treated as cover art.
Otherwise the gold ES placeholder is shown. A simulated AirPlay sender has
exercised artwork and cancellation, and artwork has also been displayed from
a real sender. The effect of artwork on audio quality remains unverified.
The split controller does not transfer artwork over UART; use the audio
player's web page for artwork.

The split player suspends radio decoding while an AirPlay client is connected
and reuses its resampling filter when the audio format is unchanged. Artwork
remains enabled. `/api/radio` exposes AirPlay and output counters plus
`diag_*` playback timing fields. These timings are elapsed wall time, not CPU
usage, and reset on source or flush transitions. `spdif_dma_underruns` counts
output-starvation observations, including transitions; it is not a count of
audible dropouts. Playback has been observed without audible dropouts, but
occasional starvation observations remain under investigation.

The controller has its own diagnostic overview at `/` and audio telemetry at
`/now-playing`; with no controller Wi-Fi connection, `/` redirects to
`/settings`. Its Live button starts an ESP-side preview and disables U3/U4
before the scan begins. The virtual keypad has real actions for presets 1–16,
DISPLAY MODE and CHECK; unsupported buttons remain disabled. The preview
shows submitted matrix words and known indicators, not measured display pixels.
Virtual input requires the Sony-side wires to be disconnected and its heartbeat
stops its preview if the browser goes away.

Audio diagnostics show the latest accepted UART status, including AirPlay and
playback state, and a browser-local status-change log. An optional system log
connects directly from the browser to the player address supplied by the user.
Logs may contain sensitive information. Fresh playback status controls U2
and D.MUTE as described above.

## Controller production wiring

The split-controller build uses only the production profile; the older AHCT v2
profile remains available on the separate standalone/bench build.

| Controller GPIO | Function | Firmware behavior |
| --- | --- | --- |
| 4 / 5 / 6 | A.MUTE / RELAY / D.MUTE | LOW, user-confirmed safe startup levels |
| 7 / 15 / 16 | FLGDATA / FLGCLK / FLCLEAR | Display grid signals |
| 17 / 18 / 8 | FLSCLK / FLSTB / FLSDATA | Segment clock, display strobe and segment data |
| 9 / 10 | U4 / U3 display buffer enables | GPIO LOW disables through inverter; enabled for boot scan; disabled in preview |
| 11 | U2 control buffer enable | GPIO LOW disables through inverter; automatic or manual control with safe-LOW interlock |
| 1 / 2 | TCA8418 RESET / INT | RESET released open-drain; INT input, not interrupt-driven |
| 42 / 41 | TCA8418 SDA / SCL | Software I²C; user confirmed 3.3 V bus pull-ups |

FLSTB is shared by both display-driver chips. The TCA8418 RESET is active LOW
and requires an external pull-up to its supply; no reset pulse is generated.
The user confirmed LOW as the safe startup level for both mute signals and
relay OFF. U2 starts disabled. Enabling U2 requires all three control signals
LOW; disabling U2 also commands them LOW. HIGH on a control signal requires U2
enabled. Playback policy overrides manual D.MUTE commands, but not A.MUTE or
RELAY. Manual outputs persist if the browser disconnects. All reset to startup
values on reboot. They are unauthenticated over HTTP:
restrict access to a trusted network. Their output state is not measured.

With the Sony isolated, the owner measured controller GPIO9/10/11 at 0 V
and U4/U3/U2 /OE at 5 V when disabled, and GPIOs at 3 V and /OE pins at
0 V when enabled.
External bias must hold the actual U2/U3/U4 /OE pins HIGH (disabled) during
ESP reset, startup and power loss, accounting for the inverting gate.
Firmware cannot guarantee those intervals. The controller automatically
starts a hardware scan and enables U3/U4 during boot, without a hardware-ready
check. U3/U4 can also be enabled manually while stopped; hardware scans disable
them after stop or cleanup. The overview's preview keeps them disabled. These are
commanded states, not measured voltages, and neither software nor /OE gating
is a hardware fail-safe for a stalled CPU, floating downstream inputs, or
an illuminated VFD. Hardware blanking, correct clear/latch behavior, safe
levels, supply sequencing and isolated original drivers must be verified
before connecting the Sony. GPIO12–14 are used internally by display DMA
and must not be connected to Sony signals.

### Shared network setup

Configure Wi-Fi and the device name on the player. When the controller is
available, the player sends the saved Wi-Fi SSID and password and a controller
hostname derived from the player name with `-CRL` appended. Long names are
shortened to keep the suffix within the 31-character DHCP hostname limit.
The controller saves changed settings, acknowledges them, and restarts to
apply them; the player retries after either board restarts. The player's
settings page shows whether the controller has acknowledged the settings.
If the player has no Wi-Fi credentials, existing controller credentials are
left unchanged. The controller's separate `DAR-1000ES-Controller` access point
is for troubleshooting.

The inter-ESP UART protocol has a CRC, but is **not encrypted or authenticated**:
Wi-Fi credentials travel in plaintext over those wires. The existing setup web
page also uses HTTP. Use these only on a trusted local connection and protect
physical access. Both boards require compatible firmware. On the connected
boards, the controller acknowledged settings, restarted and reconnected; a
change to a different Wi-Fi network has not been tested.

## Inter-ESP UART

Use 3.3 V UART directly between ESP GPIOs:

| Connection | Wiring |
| --- | --- |
| Controller TX43 | Audio RX44 |
| Audio TX43 | Controller RX44 |
| Ground | Common ESP ground |
| Serial format | 115200 baud, 8 data bits, no parity, 1 stop bit |

Do not level-shift this link to 5 V. GPIO19/20 are reserved for native USB.
GPIO35-37 are unavailable on the octal-PSRAM N16R8 module. Verify whether a
particular development board's USB-to-UART bridge also drives header RX44;
a pinout drawing does not prove bridge isolation. Crossed TX/RX and common
ground are necessary, not evidence of working communication.

### Split audio protocol

The split profiles use bounded variable-length frames:

```text
A5 5B | version=1 | type | sequence:u32 LE | length:u16 LE | payload | CRC16:u16 LE
```

CRC16-CCITT uses polynomial `0x1021`, initial value `0xffff`, over the header
and payload. Payloads are limited to 1536 bytes. Station selection carries
the name and URL, is retried until acknowledged, and has a sequence used to
reject stale status and meter updates. Status carries playback metadata;
on-demand meter frames carry stereo VU and 22 combined L+R spectrum bands.
The controller clears stale state on link loss, and meter processing runs
outside the display scan. Status and preset traffic have been observed over
the physical link; meter output has not been validated against Sony hardware.

### Preset synchronization

The controller owns the 16 preset slots. After startup, the player retrieves
one slot at a time and continues polling for controller-side changes. An edit
made on the player is stored locally as pending, including deletions, and
retried until the controller confirms it has saved that exact value. Pending
edits survive a player restart and take precedence over controller values for
those slots; other slots follow the controller. A newer edit is not cleared by
an older acknowledgement. The presets page shows pending edits and whether the
controller has replied recently. Storage failures are reported rather than
silently discarding edits; available NVS space is shared with other settings.

Both boards need firmware supporting these preset messages. Host tests exercise
offline queuing, retries and stale responses. On the physical link, all 16
slots matched and a temporary player-side save and deletion were acknowledged
on the controller. Physical offline/reconnect reconciliation remains untested.

The separate legacy `audio-link-s3` diagnostic profile retains its original
PING/PONG/MAP protocol and old bench wiring. Its MAP command pulses GPIOs and
must never be used with Sony-side wires connected. It is not the production
audio-player profile.

## Preset announcement

The physical controller behavior already verified on 0.3.44 is:

1. Show `Preset X`: `Preset` in physical cells 4-9, blank cell 10, number in
   cells 11-12.
2. Animate loading until the selected station connects.
3. Show the connected station ID for approximately two seconds.
4. Return to the selected display mode.

An unassigned preset briefly shows `Unassigned` without changing stations.
Preset selection never starts stopped physical display output. Retain these
rules when connection information moves to the audio ESP.

## Portable controller / travel demo

Open the controller radio page and select **Travel demo / virtual DAR-1000ES
front panel**, or go directly to:

```text
http://<controller-ip>/screen?demo=1#travel-demo
```

All scripts are served by the controller; an audio board and Sony keypad
are not required. Use the controller's setup access point if the usual Wi-Fi
network is unavailable. Actual radio playback still requires network access;
the virtual panel does not invent stations, metadata or VU/spectrum levels.

The canvas renders all **22 physical 5x7 cells**: 770 matrix pixels from the
last frame successfully submitted to the real display scan driver, not from
browser-generated text. Slot 22 is the leftmost cell and slot 1 the rightmost;
pixel bit numbering matches the
[bitmap catalogue](10-display-bitmap-catalogue.md). The front-panel button
groups follow the Sony reference photograph: left power/program/check,
Display Mode beside the glass, category block below left, central
memory/block keys, the 6-column numeric block, and right Direct/Link/Fine keys.
This is a driver-frame preview, not a voltage/current, instantaneous grid
state or optical/flicker measurement. The canvas draws matrix pixels; all
26 raw output words, including fixed indicators and meter fields, are shown
below it. Captured waveform replay and manual pair probes are not recorded
as generated full-frame output.

First disconnect all Sony-side signal wires, disable buffer outputs and stop
physical screen/keypad scans. Confirm isolation, then select **Arm virtual
keypad input**. Page load and the `demo=1` URL never arm inputs automatically.
Real bench controls are hidden while this page owns an armed virtual session.

| Virtual control | Actual firmware behavior |
| --- | --- |
| DISPLAY MODE | Cycle information/VU/equalizer modes and OFF |
| Hold DISPLAY MODE for 1.2 seconds | Change DIM once while held; no extra short press |
| CHECK | Start Stereo VU only from OFF |
| Presets 1-16 | Select real saved presets using the same announcement/loading rules as physical keys |
| Categories, MUSIC/SPEECH, MEMORY, BLOCK, MHz/CLEAR, MONO MODE | Log mapped raw events; no firmware action is implemented yet |
| POWER, PROGRAM, DIRECT, LINK, FINE +/- | Disabled until physical mappings are verified |

Buttons resolve their TCA8418 codes from firmware `/api/keypad` bindings;
tooltips show the code and matrix row/column. Each switch sends a raw press
and release through the same debounce/hold dispatcher as the physical FIFO.
Quick clicks provide a minimum 120 ms pulse; debounce remains 60 ms. The
virtual input path skips physical I2C keypad polling while armed.

**DISPLAY/CHECK start real display GPIO scanning on the disconnected pins.**
The page shows the actual GPIO map reported by firmware: GDATA 2, GCLK 1,
CLEAR 40, STB 38, SDATA 21 and SCLK 39 for the current AHCT v2 profile.
Preset clicks select real stations. On the split controller they are sent
to the audio player; the original standalone controller uses local playback.
No browser-local dummy preset assignments or synthetic source state remain.

Virtual requests carry the current arm-session number. Physical keypad
configuration is rejected while virtual inputs are armed. Cancelling a
pointer or losing browser focus releases the switch without a short action.
**STOP / disarm**, explicitly disarming, or losing the heartbeat for more
than six seconds resets pending keys and stops the real display driver.

## Safety and deployment

Before flash/reset/rewiring: stop physical display output, hold buffer enables
at their verified disabled levels, switch Sony OFF and disconnect the
Sony-side signal wires. OFF alone does not prevent backfeeding through
enabled buffers. Verify U6/U7 enable polarity and provide external safe
reset/power-up bias before connecting the Sony; firmware GPIO configuration
is not a boot-time power-good interlock.

An ESP can run from an appropriate regulated 5 V header supply, but the Sony
rail's spare current and the development board's power path still need
verification. Do not parallel ordinary USB VBUS and external Sony 5 V without
verified isolation/ORing. Never put 5 V on an ESP GPIO.

Backups are device-specific; do not restore one board's full flash blindly
onto another.
