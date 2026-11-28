# Unicore `$CFG` protocol

The text command protocol of the Unicore UFirebird II family, which includes the
UC6580. The codec is `lib/furble/protocol/GpsUnicore.{h,cpp}` on top of the
shared seam in `lib/furble/protocol/GpsText.{h,cpp}`, the driver is
`src/FurbleGPSText.cpp`, and the simulator receiver is `sim/vendor_gnss.cpp`.

| Item | Value |
| :--- | :--- |
| Primary source | Unicore "UFirebird II Series Protocol Specification", UC-04-FB2 EN R1.5, November 2025. Cited as UC |
| Applicable parts | UC6580, UM670A, UM680A, UM681A (UC 3.2 page 26) |
| Codec | `lib/furble/protocol/GpsUnicore.h:17-28` |
| Plan | [388](../../plans/388-gnss-vendor-text.md) |

The driver's `$CFG` backend is compiled out of one profile:
`m5stack-core-debug` sets `FURBLE_GPS_TEXT=0` because its fixed OTA slot
cannot hold the full debug image, so that build reads NMEA from the part
and sends no configuration command. Every other build keeps it.

## Frame layout

| Offset | Size | Field | Citation |
| :--- | ---: | :--- | :--- |
| 0 | 1 | `$`, 0x24 | UC 3.1 page 24 |
| 1 | n | message name and comma-separated fields | UC 3.1 page 24 |
| 1+n | 1 | `*`, 0x2A | UC 3.1 page 24 |
| 2+n | 2 | checksum, two ASCII hex digits | UC 3.1 page 25 |
| 4+n | 1-2 | CR, LF, or both, the output always CR LF | UC 3.1 page 24 |

The checksum is the XOR of every character between `$` and `*`. An input
checksum is optional but is checked when present: a wrong one earns
`$FAIL,1` and the command is not executed (UC 3.1 page 25, 3.2 page 31). The
whole message is capped at 128 bytes (UC 3.1 page 24), which is
`GpsText::MAX_LINE` (`lib/furble/protocol/GpsText.h:52`). Unsigned integers are
decimal or hexadecimal with a leading `h` or `H` (UC 1.3 pages 3 and 4).

## Acknowledgements

| Reply | Meaning | Citation |
| :--- | :--- | :--- |
| `$OK` | the command executed | UC 3.2 Table 3-6, page 30 |
| `$FAIL,0` | wrong parameters | UC 3.2 Table 3-7, page 31 |
| `$FAIL,1` | wrong checksum | UC 3.2 Table 3-7, page 31 |
| nothing | an illegal command gets no reply at all | UC 3.2 page 31 |

**Neither `$OK` nor `$FAIL` names the command it answers.** That is why the seam
allows exactly one command in flight on a Unicore receiver and why a timed-out
acknowledgement is a real, if narrow, ambiguity (plan 388 section 12.12). A
command that carries data repeats its own name instead, such as `$PDTINFO` and
`$CFGSYS`.

## Identification

`$PDTINFO` (UC 3.2 Table 3-1 page 26) is sent with every identification window,
alongside the u-blox MON-VER poll and the Quectel `$PQTMVERNO` query. The reply
`$PDTINFO,<pdtName>,<config>,<hwVer>,<fwVer>,<PN>,<SN>` decides the Unicore
backend at once, and the driver reports the model, the constellation flag and
the firmware version through `gps text`.

## Commands furble sends

| Operation | Sentence | UC table, page | Notes |
| :--- | :--- | :--- | :--- |
| fix rate | `CFGNAV,<ms>,<ms>,` | 3.19, 43 | measRate must equal navRate or the receiver answers FAIL; furble sends 100 to 1000 ms |
| fix rate read | `CFGNAV` | 3.18, 43 | answered `$CFGNAV,<MeasRate>,<NavRate>,<DRNavRate>`; the read-back when the plan writes no mask |
| sentence rate | `CFGMSG,0,<id>,<rate>` | 3.10 to 3.12, 34-36 | ids 0 GGA, 1 GLL, 2 GSA, 3 GSV, 4 RMC, 5 VTG; rate 0 or 1 |
| constellation read | `CFGSYS` | 3.20, 44 | answered `$CFGSYS,<mask>`; first in the queue, then a one second quiet window so a trailing `$OK` cannot be credited to the write |
| constellation | `CFGSYS,h<mask>` | 3.20 and 3.21, 44-46 | sent straight after the read, before the rest of the plan, because it resets the receiver and an unsaved configuration does not survive a reset (Table 3-24 page 47); one second of quiet after it |
| save | `CFGSAVE` | 3.24, 47 | flash-version products only; the rail stays on for one second after it |
| dynamic model | `CFGDYN,1,<0 or 1>,0` | 3.3.20, Table 3-41, 58 | 0 Portable, 1 Static; Pedestrian and Vehicle have no counterpart |
| restart | `RESET,0,<mask>` | 3.5, 29-30 | h00 hot, h01 warm, hff cold, the one page 30 recommends over h85 |

`CFGPRT` and `CFGCLR` are not sent and have no builder: no setting asks for a
port change, and clearing the configuration would drop every setting at once.

`sysMask` bits the driver uses (UC 3.3 Table 3-21 pages 44 to 46):

| Bit | Signal | furble constant |
| ---: | :--- | :--- |
| 0 | GPS L1CA | `Unicore::SYS_GPS_L1CA` |
| 4 | BDS B1I | `Unicore::SYS_BDS_B1I` |
| 8 | GLONASS L1 | `Unicore::SYS_GLO_L1` |
| 12 | Galileo E1 | `Unicore::SYS_GAL_E1` |
| 16 | QZSS L1CA | `Unicore::SYS_QZSS_L1CA` |
| 20 | SBAS | `Unicore::SYS_SBAS` |
| 1-3, 5-7, 9, 13, 14, 17, 18, 28, 29 | the other bands of those constellations: GPS L2, L5, L1C; BDS B2b, B2a, B1C, B2I, B3I; GLONASS L2; Galileo E5b, E5a; QZSS L2, L5 | `Unicore::SYS_*_BANDS`, kept with their constellation, never added |
| any other | NavIC and the reserved bits | kept as the receiver reported them |

The mask is written in the document's own hexadecimal form, for example
`$CFGSYS,h100011` for GPS L1CA, BDS B1I and SBAS. The write replaces the whole
mask, every band included, and furble's settings name constellations, not bands.
So the driver reads `$CFGSYS` first and keeps every other band bit of each
constellation the setting leaves on, as the receiver reported it, and every bit
of a constellation furble has no setting for (`Unicore::system()`). A
dual-frequency part keeps both bands, the bands of a constellation that is
turned off go with it, and an L1 part is never handed a band it did not
report. With the default dual-frequency mask the same
setting is written `$CFGSYS,h100055`. A read that is not answered with a mask
leaves the write unsent and the constellation setting reported refused, because
writing blind would turn a dual-frequency part into an L1 one.

## The constellation rules

UC 3.3 page 46 states three dependencies that `Unicore::gnssSupported()`
(`lib/furble/protocol/GpsUnicore.h:217`) enforces:

- QZSS functions only when GPS is enabled.
- SBAS functions only when GPS or BDS is enabled.
- When L5 of several constellations is configured, each constellation must be
  enabled or disabled at the same time. furble only keeps L5 bits the receiver
  already reported, so it never makes the set less uniform than it was.

A mask that breaks a rule is refused before it is sent, and the driver logs it.

## What there is no command for

UC R1.5 contains **no standby, sleep or power-save command**. `GPS_PSM` is
therefore reported refused, the receiver keeps running for the whole duty cycle,
and `configureUnicore()` logs that once.

The dynamic platform model does exist: `$CFGDYN,mask,DynModel,StaticHoldThresh`
(UC 3.3.20, Table 3-41, page 58) takes DynModel 0 Portable or 1 Static, mask bit
0 selecting it. furble sends `$CFGDYN,1,0,0` for Portable and `$CFGDYN,1,1,0` for
Stationary, which are the two settings that map exactly. Pedestrian and Vehicle
have no documented counterpart and are reported refused rather than
approximated.

Both the standby refusal and a platform refusal are visible in `gps text`, in the
`refused:` line the Raw NMEA page renders, and in `gps.text.refused` in the
simulator, which is the point: a setting that does nothing says so.

## The read-back

A plan carries one cheap read whose answer tells whether the receiver runs it.
When the plan writes a mask, that read is the `CFGSYS` read above, and the L1
and SBAS bits of the answer (`Unicore::SYS_L1`) are compared with the plan's;
the other bands are the receiver's and are not checked. Otherwise it is the
`CFGNAV` read, whose `MeasRate` is compared with the planned interval (UC 3.3
Table 3-18 page 43). A read is answered by its value, never by a bare `$OK`.

The driver sends the read before every `$CFGSAVE` and on every wake that would
skip the plan because the flash already holds it. A value that differs, a
`$FAIL` or no answer means the part does not run the plan: it rebooted without a
rail edge between the plan and the save, or it was swapped for another unit
while the rail was off. The driver then forgets the plan and its saved copy and
sends the plan again, and the save waits for a read that matches, so factory
settings are never saved as the plan. `$PDTINFO` is sent again on every rail
wake, so a different product on the port is caught too. A plan whose every
command timed out, which no wake will resend in continuous mode, is retried
after `GPS::TEXT_RETRY_MS` (30 s), doubling up to `GPS::TEXT_RETRY_MAX` (3)
times. Those two values are furble's own.

The read-back is bounded per session, because neither document states what a
save keeps or how every part reports a getter. Two read-back failures in a row
that no refusal explains, or one refusal (of the read, or of the plan's own
write of the value it checks), turn the read-back off for the session: the
plan is then saved once without it and later wakes skip it, and `gps text`
prints `readback: off`. Two saves in a row that the next wake did not find
stop further saves for the session (`flash: stopped`), so the plan is applied
on every wake but the flash is not rewritten each time. Both limits are
furble's own values (`GPS::TEXT_CHECK_MISS_MAX`, `GPS::TEXT_SAVE_MISS_MAX`);
plan 388, fourth follow-up.

## The save path

`$CFGSAVE` writes the current configuration to flash (UC 3.3 Table 3-24 page 47).
"Do NOT power off the product within one second after entering the $CFGSAVE
command": a cut in that second may restore the factory settings. The save carries
`Unicore::SAVE_SETTLE_MS` (`lib/furble/protocol/GpsUnicore.h:123`), and the driver
holds the rail on for that long after every `$CFGSAVE` frame it sends, answered
or not (`src/FurbleGPSText.cpp:779`), on the duty path and on the blocking
shutdown path alike. The 1.5 s save budget stretches to cover a resent frame. A
product without flash refuses the command with `$FAIL,0`, and the driver records
that and does not retry it in the same session.

The same table says a configuration that is not saved "will not be effective
after the reset". So the driver saves once after a configuration the receiver
answered in full, and not again until the settings change. A rail wake boots the
part from that flash, so the plan, and the `CFGSYS` reset in it, is not resent
on every duty wake either. The driver trusts that only while it has evidence the
receiver kept its configuration (`GpsText::Ledger`): a `$RESET` it sent, a
degraded retry after a silent receiver and a new autobaud lock all forget it, and
the next configuration pass sends the plan again. A restart applies the plan
again at once, and a read-back that does not match forgets the saved copy too.

Every other path that drops the rail waits out the same second:
`Platform::powerOff()` and `Platform::powerOffUntil()` read the hold the save
publishes through `Platform::holdGpsRail()`. A power off sets its flag before
its teardown starts, and no save begins once it is set
(`Platform::gpsSaveAllowed()`); the wait for a save already on the wire is the
last step before the PMIC shutdown. The console `gps power off` is a rail
experiment and does not wait.

## Simulation

`seed gps_model unicore` puts `Sim::VirtualUnicore` on the port. It answers
`$PDTINFO`, acknowledges valid commands with `$OK`, refuses a mask that breaks a
rule or a `CFGNAV` whose two rates differ with `$FAIL,0`, answers `$FAIL,1` to a
bad checksum, answers the `CFGSYS` read with its mask and the `CFGNAV` read
with its rates, each followed by an `$OK` (an assumption: the document does not
say), comes back from a `$RESET` with what it
saved and nothing else, starts its mask at the
dual-frequency `h55155` of the document's example (an assumption: no default is
stated), refuses an L5 set that is not uniform, resets on a `CFGSYS` write,
keeps its saved settings across a rail cut and nothing else, counts a cut inside
a `CFGSAVE`'s second in `text.early_cuts` and loses its flash to it, and stays
silent for a command it does not know. `seed
gps_unicore_no_flash true` models a product without flash and `seed
gps_unicore_silent true` a part that answers nothing at all, which keeps the NMEA
backend. The `gps-text-*` actions in [docs/sim.md](../sim.md) mute it, deafen it,
reboot it silently or swap it; `gps-unicore-silent-reboot`, `gps-unicore-swap`
and `gps-unicore-retry` cover the read-back and the retry. Scenarios read its state through the `text.` query keys.

## Open rows

- Whether an empty `DRNavRate` field is accepted as "leave it alone" is not
  stated for a UC6580, only that the parameter is invalid for non-integrated
  products (UC 3.1 page 24, 3.3 page 43).
- Whether class 0 of `CFGMSG` also changes a second port the product may expose
  is not stated (UC 3.2 Table 3-12 page 36).
- No Unicore document in this tree describes a standby command, so "not
  supported" is a statement about UC R1.5, not about every Unicore firmware.
