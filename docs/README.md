# furble documentation

Every page in this directory, grouped by what a reader is trying to do. The
reference pages are written from the source and cite `file:line`, so a claim can
be checked against the code that implements it.

Start at the top level [README](../README.md) for the product overview, or
[CONTRIBUTING](../CONTRIBUTING.md) for the build and gate workflow.

## Hardware

| Page | What it answers |
| :--- | :--- |
| [Supported hardware](supported-hardware.md) | Which boards, cameras and GNSS units furble supports, and what is untested. |
| [Component reference](components/README.md) | One page per part, with its support status, bus, address, registers, timing, error handling, and what only a datasheet can close. |
| [Board map](components/board-map.md) | Every pin, I2C address, bus setting, display policy and peripheral constant per board. |
| [Board verification](components/board-verification.md) | One row per board fact with the document, page and code line that settles it, and the measurement each open fact still needs. |
| [Panel controllers without an M5GFX class](components/st7796.md) | The ST7796 ([st7796](components/st7796.md)), RM67162 ([rm67162](components/rm67162.md)) and UC8253 e-paper ([uc8253](components/uc8253.md)) panel classes and the 466x466 CO5300 ([co5300](components/co5300.md)): geometry, rotations, flush alignment, clocks and cited init lists. |
| [Hardware catalog](hardware-catalog.md) | Buying guide and porting candidates. Not a support claim. |

## Protocols

| Page | What it answers |
| :--- | :--- |
| [Protocol reference](protocols/README.md) | Index of every wire protocol furble speaks. |
| [UBX](protocols/gnss-ubx.md) | Frames, message set, configuration keys, layers, power save. |
| [CASIC and PCAS](protocols/gnss-casic-pcas.md) | Frame layout, checksum quirk, `$PCAS` sentences, CFG-NAVX, ephemeris cache. |
| [NMEA](protocols/gnss-nmea.md) | Which sentences are parsed, talker mapping, date validation. |
| [Camera remotes](protocols/camera-remotes.md) | Advertisement matching, GATT services and command bytes per vendor. |
| [IR remote](protocols/ir-remote.md) | Nikon, Sony and Canon IR timings and the RMT configuration. |
| [MQTT](protocols/mqtt.md) | Topic tree, command payloads, state payloads, Home Assistant discovery, memory gates. |
| [Companion GATT](protocols/companion-gatt.md) | Service and characteristic UUIDs, every record layout, authentication, provisioning TLV. |
| [BLE HID](protocols/ble-hid.md) | Why there is no HID stack, and what is left to decide. |

## Using furble

| Page | What it answers |
| :--- | :--- |
| [Settings and controls](settings-and-controls.md) | Every setting and control, with defaults and constraints. |
| [Console commands](console-commands.md) | Every serial console command, its subcommands and its output. |
| [UI walkthrough](ui-walkthrough.md) | Every screen, with screenshots per panel size, error states and a coverage matrix. |
| [UI screenshot audit](ui/UI_AUDIT.md) | Screenshot-driven layout, contrast and empty-state findings with resolved and open items. |
| [WebUI and REST API](webui.md) | HTTPS server, memory budget, pressure handling, REST routes. |
| [Companion app](companion.md) | The phone app, its source priority and platform notes. |
| [Web installer](web-installer.md) | The browser flasher, its one-chip-family manifest, and the Pages gate. |
| [Boot timing](boot-timing.md) | Boot phases and the retained timeline. |
| [Crash diagnostics](crash-diagnostics.md) | Crash records, reset reasons and the report format. |

## Research and design

| Page | What it answers |
| :--- | :--- |
| [Camera research](camera-research/README.md) | Per-model firmware evidence and the protocol research trail. |
| [State machines](diagrams/state-machines.md) | Connection, mode, capture and recovery states. |
| [Pairing and security flows](diagrams/pairing-security-flows.md) | Advertisement, SMP, registration and recovery per family. |
| [Power research](power/README.md) | Power lanes, the datasheet register and the bench plan. |
| [Board-level document gaps](power/board-document-gaps.md) | Which supported and planned boards publish a schematic, what stands in when one does not, and what stays unproven. |

## Build, test and gates

| Page | What it answers |
| :--- | :--- |
| [Simulator](sim.md) | Scenario language, actions, seeds and the simulated hardware. |
| [Simulator coverage](sim-coverage.md) | What the simulator models and what it does not certify. |
| [Simulator memory profiler](sim-memory-profiler.md) | Heap seeding, gates and profile scenarios. |
| [Coverage](coverage.md) | Firmware line coverage floors and how they are measured. |
| [Stack budget](stack-budget.md) | Worst-case task stacks and the manifest. |
| [Reproducible builds](reproducible-builds.md) | Bit-reproducible image rules. |
| [CI action lock](ci-lock.md) | Pinned action versions. |
| [Android dependency lock](android-dependency-lock.md) | Pinned Android dependencies. |

## Wiki

The published GitHub wiki is generated by hand from [wiki/](wiki/README.md).
Update the in-repo copy first, then push the wiki separately.

## Related directories

| Path | Content |
| :--- | :--- |
| [plans/](../plans/README.md) | One numbered design or change record per planned pull request, plus the wire id reservation table. |
| [sim/](../sim/CLAUDE.md) | Simulator implementation rules. |

## Keeping this index true

A new page under `docs/` belongs in this index in the same pull request. The
per-directory `README.md` files are the indexes for `components/`, `protocols/`,
`power/`, `camera-research/` and `wiki/`, and each of those is linked from here.
