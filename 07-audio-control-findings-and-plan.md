# Audio control findings and next-step plan

The initial 2026-11-04 control captures were passive. Later ESP-driven tests
established a working 32 kHz analogue audio path and a relative attenuation
response; command semantics and full electrical limits remain unverified.
The initial wiring and analyser descriptions are historical snapshots.

## Scope and constraints

During this session the Sony displayed **No DSR**, with no working decoded
programme audio for testing attenuation changes. Startup control signals
could still be observed, but their effect on original programme audio could
not confirm command meanings.

The audio path is IC501 (CXD2560M digital filter) -> IC601 (CXD2562Q DAC) ->
original analogue output stage. Feeding the PCM input of IC501 remains the
preferred conversion route; bypassing IC501 is a fallback, not the next step.
See [Sound path](03-sound-path.md) for the architecture.

One analyser had been moved from the display drivers to the audio controls,
so these captures have **no simultaneous display data**. INIT was assigned
to a different ESP board from ATT/SHIFT/LATCH in that arrangement.
The older single-ESP GPIO table is a proposal, not a verified description
of current wiring. The completed display mapping does not resolve these
separate audio-command and electrical questions.

## Capture wiring and method

| Physical channel | Software/raw bit | Signal | User-confirmed board point |
|------------------|------------------|--------|----------------------------|
| CH1 | D0 / bit 0 | ATT | R504 |
| CH2 | D1 / bit 1 | SHIFT | R505 |
| CH3 | D2 / bit 2 | LATCH | R506 |
| CH4 | D3 / bit 3 | INIT | INIT connection; exact board point not recorded |

These are probe-point identifications, not independently established resistor
side or IC-pin continuity measurements. Maintain common logic ground.
The analyser sampled at **8 MHz / 125 ns** and stored one raw byte per sample.
The final four-channel startup capture is 30 seconds / 240 MB.

```sh
sigrok-cli --scan
sigrok-cli --driver fx2lafw --config samplerate=8m \
  --samples 240000000 --output-format binary \
  --output-file sony-att-shift-latch-init-startup.bin
```

The command assumes only one fx2lafw analyser is connected. Record before
switching on, then leave probes and controls untouched.

Earlier acquisitions had missing SHIFT/LATCH activity while contacts were
being improved. They are not evidence that the actual controller omitted
those signals. Subsequent clean startups reproduce the same serial bitstrings.

## Measured four-channel startup

Times below are seconds from the start of
`sony-att-shift-latch-init-startup.bin`, not from a measured supply threshold.
Before power-on, all four sampled inputs were LOW; unpowered logic readings
must not be treated as valid powered idle levels.

| Time | Observation |
|------|-------------|
| 4.415377 | SHIFT rises as the unit powers up; not counted as a command |
| 4.415656 | INIT rises and remains HIGH for the rest of the capture |
| 4.472885-4.541069 | LATCH is HIGH for about 68.184 ms, without a decoded SHIFT burst |
| 4.575348-4.576099 | 96 SHIFT rising edges; LATCH remains LOW |
| 5.224486-5.224568 | First short LATCH HIGH window, containing 16 SHIFT rising edges |
| 5.224600-5.224682 | Second short LATCH HIGH window, containing 16 SHIFT rising edges |
| 5.272306 onward | One initial 24-clock burst, then repeated alternating 24-clock patterns; no further LATCH transitions |

The first 96-clock burst starts about **159.692 ms after INIT rises**.
The first short LATCH window begins about **808.830 ms after INIT rises**.
These are observed delays in one recording, not established minimum timing
requirements. INIT's active polarity, destination(s), relation to stable audio
clocks and warm-reset behavior remain unverified. A single power-up rise does
not demonstrate a deliberate reset pulse.

### Two latched 16-clock transfers

An initial decoder grouped clock edges separated by less than 1 ms. That made
these two transfers look like one 32-clock group. Separating them using LATCH
reveals **two 16-clock windows**.

ATT bits below are sampled at SHIFT rising edges, in capture order. Hex values
are given in both interpretations so the bit-order assumption stays explicit.

| Transfer | ATT bitstring, first bit on the left | MSB-first interpretation | LSB-first interpretation |
|----------|--------------------------------------|--------------------------|--------------------------|
| First | `0011010000100010` | `0x3422` | `0x442C` |
| Second | `0000000000100000` | `0x0020` | `0x0400` |

LATCH is HIGH while each of these words shifts and falls after the final
clock. Its HIGH duration is about **82.1-82.3 us**, with about **31.75 us**
LOW between windows. The first clock follows LATCH rising by about 10.5 us;
the last clock precedes LATCH falling by about 7.4 us. The 16 clocks span
about 64 us (roughly 235 kHz average across 15 intervals).

This establishes observed framing, not the IC's specified sampling/latch edge.
Data can change near SHIFT falling edges; rising-edge decoding is more stable
in the repeated captures. Timing and actual input edge still need verification.

The second word's LSB-first value **0x0400** matches the candidate full-scale
value from the related CXD1244S documentation. That correlation does **not**
prove CXD2560M command semantics, register addressing or attenuation response.
The first word's meaning is unknown.

**The earlier 12-clock replay proposal is superseded:** the measured latched
windows contain 16 clocks. Do not send a guessed 12-bit attenuation command.

### Unlatched clock/data traffic

The repeated 96-clock startup bitstring is:

```text
001000101011000000000000000010000000000000000000000000011001101101000000000001111011011011110000
```

The first later 24-clock pattern is:

```text
001000101011000000000000
```

The two recurring 24-clock patterns are:

```text
000001000011011011110000
000001111011011011110000
```

In the final recording there are **189 complete 24-clock bursts**: one initial
pattern, then 94 of each recurring pattern. LATCH stays LOW during them.
They must not be interpreted as latched attenuation updates.

Shared clock/data wiring to another device is one possible explanation;
incorrect/incomplete net identification or another interface behavior remains
possible. **No DSR may explain unchanged audio settings, but does not by itself
explain the destination or meaning of this traffic.** Do not replay all captured
traffic indiscriminately.

### Opt-in audio-player replay build

The `audio-filter-replay-s3` profile enables experimental POST endpoints
`/api/audio/filter-startup` and `/api/audio/filter-word`, absent from
ordinary builds. Each requires
`{"confirm_muted":true}` and INIT already HIGH, and leaves INIT unchanged. The
firmware cannot verify that external audio is muted or disconnected; the endpoint
is unauthenticated, so use only on an isolated network. Never flash or invoke it
without separate operator approval.

The replay reproduces the observed initial LATCH window, 96-clock burst, two
16-clock transfers and first 24-clock burst, but not the recurring traffic.
Its delays run from the replay request, **not** from the earlier INIT edge.
Command effects, timing requirements and persistence across INIT changes are
unknown. GPIO errors cause an attempt to return ATT, SHIFT and LATCH LOW; this
cannot guarantee their physical levels if a GPIO operation fails.

The individual-word test also requires `bits` (12 or 16) and `value` (512 or
1024; 17452 is also accepted with 16 bits), and sends that value LSB-first in
one LATCH HIGH window. The first two values are **hypotheses borrowed from
another chip**; the third is the first captured 16-bit word. Their effects are
not known CXD2560M command specifications or guaranteed safe settings.

In this diagnostic profile only, PCM diagnostic mode 3 inverts the 16-bit
sign bit on the Sony PCM mirror after resampling. It is an experiment for a
possible binary-format mismatch, not a validated input format. It leaves the
optical stream unchanged. Mode 0 restores the ordinary format. Changing this
mode can produce large unexpected analogue output; keep external audio
disconnected or muted.

The separate `audio-filter-left-s3` diagnostic profile uses left-justified
PCM; `audio-filter-replay-s3` retains Philips framing for comparison. The
normal `audio-player-s3` profile now uses the experimentally validated
left-justified framing and automatically initializes the filter.

### Audio-player 1 kHz control experiment

With the external amplifier off, a 1 kHz stereo MP3 test stream playing and
INIT HIGH, CH1 measured analogue LINE OUT. The captured startup replay raised
the 1 kHz component substantially but did not remove the large harmonics.
An isolated-word experiment then sent 16-bit words LSB-first:

| Sequence | 1 kHz component | 6 kHz component |
|----------|-----------------|-----------------|
| Before any word | 0.054 V RMS | 0.068 V RMS |
| `0x442C` | 1.220 V RMS | 0.560 V RMS |
| `0x0400` | 1.220 V RMS | 0.560 V RMS |
| `0x0200` | 0.610 V RMS | 0.280 V RMS |
| `0x0400` | 1.220 V RMS | 0.560 V RMS |

The other measured harmonics also approximately halved with `0x0200` and
returned with `0x0400`. This is consistent with the related filter's
attenuation behavior **after** `0x442C`, not proof of the complete protocol
or the destination of every shared line. In a separate sequence following
startup replay, both 12-bit reference words produced near-silence and 16-bit
words later restored output. State and ordering therefore matter; do not
generalize a single word's effect across different preceding states.

The scope captured 80 ms at 62.5 MS/s with a 10x probe and 2 V/div; no ADC
rail clipping was detected in the isolated-word captures. The 1 kHz and
harmonic figures are spectral estimates; the high-frequency-inclusive output
also contained substantial energy outside those bands. The original source
and INIT LOW were restored after each experiment. The observed harmonic
scaling suggests the distortion may precede the controlled gain, but does not
identify the responsible IC or rule out other coupled effects.

With the `audio-filter-left-s3` build and the same tone, the standalone
`0x442C` word changed the output from a heavily distorted 0.673 V RMS
fundamental with a 0.249 V RMS third harmonic to a 0.275 V RMS fundamental
with a roughly 0.0004 V RMS third harmonic. Subsequent `0x0200` and `0x0400`
words approximately halved and restored the signal. Reducing the generated
tone from 0.125 to 0.001953 peak full scale reduced the fundamental from
0.275 V to 0.0046 V RMS, approximately as expected; digital silence was
quiet. These are scope-based estimates, not calibrated distortion figures.

With 1 kHz on one input and 2 kHz on the other, CH1 followed the right test
channel when the tones were swapped. The physical LINE OUT jack and the
unmeasured channel were not independently identified, so this does not prove
stereo wiring or channel order. The original radio stream also produced
unclipped CH1 output, but its audio quality was not independently assessed.
After testing, INIT LOW, PCM mode 0 and the original radio preset were
restored; the left-justified **diagnostic** build remains installed.

A subsequent listening check used the original radio preset with INIT HIGH,
`0x442C` followed by the half-level `0x0200` word, and PCM mode 0. CH1 showed
approximately 0.367 V RMS without scope clipping; the listener reported clean
radio audio. This did not independently verify both analogue channels.

With the same output and equal-amplitude test streams, measured fundamentals
at 250 Hz, 500 Hz, 4 kHz and 8 kHz were about 0.274-0.278 V RMS; 12 kHz was
0.183 V RMS. An offline run of the actual 28-tap, 48-to-32 kHz PCM resampler
showed gain of 0.663 at 12 kHz, consistent with the observed roll-off. The
32 kHz PCM path cannot reproduce frequencies above its 16 kHz Nyquist limit.

With the external amplifier muted, separate temporary diagnostic builds were
tested at 48 kHz and 44.1 kHz, using the same left-justified framing and
`0x442C`/`0x0400` control words. Neither produced a usable 1 kHz tone on CH1:
the measured fundamental was about 0.0001 V RMS at both rates. The 44.1 kHz
build used simple sample dropping, not a production-quality resampler; this
test does not establish the cause of the missing output. Restoring the 32 kHz
build and repeating the test produced 0.275 V RMS at 1 kHz and 0.183 V RMS
at 12 kHz. The Sony clock circuitry's behavior at the higher rates was not
measured, so additional clock investigation is needed before adopting them.
The original radio station and the experimentally observed full-relative-level
`0x0400` setting were restored. One CH1 radio capture measured about 1.30 V RMS
without scope clipping; that is not a calibrated line-level measurement.

### Automatic startup and measured clocks

The normal player sends two seconds of silence while clocks run, raises INIT,
sends approximately one more second of silence, then clocks `0x442C` and
`0x0400` LSB-first with LATCH HIGH. The words are separated by 20 ms. This
timing is a conservative implementation of the tested sequence, not a
manufacturer specification. Startup fails with INIT commanded LOW on detected
PCM or GPIO errors; GPIO errors cannot guarantee physical pin levels. No
unlatched capture traffic is replayed. Diagnostic profiles retain manual
startup for experiments.

After a firmware reboot, with no manual INIT or filter commands, CH1 measured
0.275 V RMS at 1 kHz and about 0.00017 V RMS at its third harmonic; the same
0.125-peak test stream produced 0.183 V RMS at 12 kHz. Only one analogue
channel and a limited time window were measured. The optical output remains
48 kHz; the Sony PCM path is 32 kHz. The audio ESP and Sony must power up
together: no independent power-good signal or hardware interlock is provided.
After a subsequent complete power cycle and automatic controller mute/relay
sequence, the listener reported clean radio audio. The scope was unavailable
for that final power-cycle check, so its analogue waveform was not measured.

With the probe correctly set to 10x, IC501 pin 17 MCLK measured 16.3841 MHz
and approximately 0-5.1 V; LRCKI measured 32,000.2 Hz. Their nearly 512:1
ratio showed no obvious relative-phase drift in roughly 12 seconds, not proof
of long-term lock. IC501 BCKI was 1.02401 MHz; its LRCKO and BCKO were
256.001-256.002 kHz and 8.19205 MHz respectively, matching the signals
observed at IC601 inputs. The Sony schematic connects IC601 pin 40 `512FSO`
to IC501 MCLK via R671. Some fast edges showed apparent -2.9 to +7 V
excursions; probe ringing versus real overshoot remains unresolved.

## Evidence and limits

| Capture prefix | Principal result |
|----------------|------------------|
| `sony-att-shift-latch-startup` | Initial 60-second attempt; SHIFT/LATCH not acquired |
| `sony-att-shift-latch-recheck2` | 96-clock burst observed after contact changes |
| `sony-att-shift-latch-clean-startup` | 60 seconds; matching 96/32-clock groups and 417 later 24-clock bursts |
| `sony-att-shift-latch-clean-startup2` | 30 seconds; identical startup bitstrings and 175 later 24-clock bursts |
| `sony-att-shift-improved-startup` | Improved SHIFT contact; identical startup bitstrings, 159 complete later 24-clock bursts and a final capture-truncated burst |
| `sony-att-shift-latch-init-startup` | 30 seconds; INIT included, two 16-clock LATCH windows resolved |

Raw `.bin`, decoded JSON and analysis scripts are retained locally, not
committed here. No PCM clocks/data, supply voltages, analogue output or mute
signals were captured simultaneously. These recordings cannot establish a
safe electrical interface, accepted PCM format or a working audio path.

## Next steps under the current constraints

### 1. Preserve the working hardware; finish the desk work

For this audio investigation, keep the original audio controllers connected;
no audio trace cutting or active ESP injection before the validation gates.
Use the schematic and the exact CXD2560M/CXD2562Q datasheets to trace
R504/R505/R506, INIT and any shared data/clock branches. Establish which sides
of the resistors are source and receiver, command format, input thresholds,
clocking and mute behavior. Cross-check the TD display-driver requirements
separately using [Direct Display driving](06-direct-display-driving.md).

**Exit condition:** a reviewed net map and explicit list of electrical/timing
requirements. Unknown command meanings stay marked unknown.

### 2. Make passive measurements that do not require a DSR programme

Measure logic supply and signal HIGH levels with suitable instruments; the
logic analyser cannot measure voltage or certify signal integrity.
If another capture is needed, target a concrete question rather than repeating
identical startups: inspect audio BCK/LRCK/DATA and any existing master clock,
or correlate the two LATCH windows with INIT and mute states.

One 8-channel analyser can keep ATT/SHIFT/LATCH/INIT on CH1-4 and use CH5-8 for
four selected audio clocks/data signals, provided their voltage levels and
the analyser's bandwidth are suitable. An 8 MHz recording cannot reliably
characterize fast MCLK; use a suitable scope or faster acquisition equipment.
No DSR may leave some clocks/data absent or idle, so absence does not prove a
format. Do not guess standard I2S merely from signal names.

**Exit condition:** enough clock/format evidence to configure a source, or a
clearly documented dependency on a datasheet or better measurement equipment.

### 3. Resolve the two-ESP startup arrangement before firmware drives anything

Keep ATT/SHIFT/LATCH together on their ESP. Moving INIT to that same ESP would
simplify ownership, but is not mandatory if the existing split is retained.
For a split design, define one startup coordinator and an explicit ready/
handshake mechanism; do not rely on two independent fixed boot delays.
Both boards need common ground and electrically safe interfaces.

On either ESP reboot or communication loss, prevent unexpected INIT changes
or partial commands and hold the audio path in a verified safe/muted state.
The exact INIT default cannot be selected until its polarity/function is
known. Neither board may drive an unpowered receiver through its inputs.

**Exit condition:** assigned signal ownership and a defined power-up, reset,
fault and shutdown state machine. Existing proposed GPIO tables must be
reconciled with the actual board assignments before implementation.

### 4. Build firmware and test its outputs without connecting them to Sony

Implement a configurable 16-bit control transfer capable of reproducing the
two measured bitstrings and LATCH windows. Treat these as captured patterns,
not proven volume commands. Compare ESP-generated waveforms with the analyser
while disconnected from the Sony inputs.

Prepare a low-level PCM test source only after the required clock/format is
known. Keep this audio task separate from display scanning so one can be
validated without destabilizing the other. The display prototype can likewise
be checked on the analyser using 26-slot test frames, with verified blanking
and fault behavior before any VFD connection.

**Exit condition:** repeatable standalone waveforms, safe boot/reset behavior,
and no uncontrolled output pulses.

### 5. Install a reversible, level-correct interface

After confirming voltage requirements, select suitable unidirectional buffers
(for example, 5 V-powered AHCT if its specifications match the measured
interface), output-enable defaults and power sequencing. Do not assume Sony
recognizes ESP 3.3 V HIGH, and never feed Sony 5 V outputs into ESP GPIO.
Do not use slow bidirectional I2C level-shifter modules for fast audio clocks.

Prefer removable links or lifting the identified source-side resistor ends
over cutting traces. Preserve relevant series resistors on the receiver side
and prevent contention with every original source being replaced.
This isolation requires an explicit hardware decision before proceeding.

**Exit condition:** verified isolation, levels and safe startup with buffers
disabled before enabling any ESP output into the receiver.

### 6. Validate audio using an ESP test tone, not a missing broadcast

With the required clocks and format established, supply a **low-level** test
tone through IC501's PCM input. Start with amplifier volume down and a verified
mute path; do not begin an audible test by assuming 0x0400 is safe full scale.
Follow the datasheet-supported initialization order rather than inventing a
sequence from the startup delays alone.

Check clock validity, mute states and analogue output progressively. This can
validate the conversion without a DSR signal once the original PCM source is
safely isolated. Only then test command effects, including attenuation, and
replace candidate interpretations with measured meanings.

If IC501 cannot be made to work after specific clock/format/control checks,
evaluate IC601 separately: its independent left/right data inputs make it a
different implementation, not a drop-in standard stereo DATA connection.

**Exit condition:** reproducible low-level analogue audio, controlled mute and
volume, and safe behavior across either ESP reboot and Sony power cycling.

## Immediate decision

The useful next work is **datasheet/net verification and firmware preparation**,
not another identical power-up or irreversible modification. Live replay and
trace isolation remain gated on the electrical and timing checks above.
