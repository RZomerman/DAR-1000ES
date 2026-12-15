# DAR-1000ES v2 PCB

This is the supplied two-ESP board design and a photo of the assembled board.
The photo does not establish that the board exactly matches every feature of
this particular file revision.

![Assembled DAR-1000ES board](assembled-board.png)

**Compatibility warning:** The saved PCB and the published
`split-controller-s3` firmware assign the three segment-display signals to
different GPIOs:

| Signal | PCB v2 | Published firmware |
| --- | ---: | ---: |
| FLSTB | 17 | 18 |
| FLSDATA | 18 | 8 |
| FLSCLK | 8 | 17 |

Do not assume the files can be used together unchanged. Verify the actual
board revision, any rework and wiring, and the complete pinout before
connecting or flashing. No firmware or board changes were made to reconcile
this difference.

## Files and fabrication

Open `DAR-1000ES-v2.kicad_pro` in KiCad 10; the root schematic, interlock
sheet, PCB, local symbol and footprint libraries, library tables, and project
settings are included. `GPIO-and-interlock-v2.txt` documents the archived
board pinout and design assumptions; its firmware-status notes are historical.
Adafruit attribution and licensing are retained alongside the files.

The [JLCPCB prototype package](JLCPCB-Upload-20261123/) contains the latest
included Gerber/drill ZIP, order settings, manifest and DRC report. Its
manifest hashes match the included PCB, ZIP and all nine fabrication files.
The archived report records no DRC violations or unconnected items on
2026-11-23; the earlier schematic ERC report records 59 errors and five
warnings on 2026-11-20. These are historical reports, not a fresh KiCad run
or approval to fabricate. Re-run DRC/ERC and review all findings and layers.

## Safety and assembly

- J2 is **local 5 V input** (pin 1 +5 V, pin 2 GND); J12 is **Sony 5 V
  sense only** (pin 1 GND, pin 2 sense). The connectors can be interchanged
  physically; verify labels and polarity. Do not join the two supplies.
- USB/external-supply ORing is not provided. Do not connect USB power and
  local 5 V simultaneously without verified isolation.
- U10 is an MCP100-475DI/TO supervisor. Its outer leads must be pre-formed
  from 1.27 mm to the PCB's 2.54 mm pitch.
- Buffer-disable behavior, reset/brownout sequencing, carrier pinout,
  GPIO43/44 UART sharing, Sony-side levels, connectors and component ratings
  require independent verification. J11 S/PDIF is buffered logic, not an
  optical emitter or terminated coaxial output.

The archive calls this a prototype, not a functionally qualified production
release. See the [split architecture and safety guide](../../15-split-setup-architecture.md)
before working on connected hardware. The separate `pcb-redesign` directory
contains earlier design history.
