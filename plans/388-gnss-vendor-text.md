# 388 - Vendor text GNSS drivers: Quectel $PAIR/$PQTM and Unicore $CFG

Status: implemented. This plan lands the vendor text command seam
(`lib/furble/protocol/GpsText.{h,cpp}`), the two dialects behind it
(`GpsQuectel`, `GpsUnicore`), the `src/FurbleGPSText.cpp` backend of the GPS
driver, a virtual receiver per vendor in the simulator, host coverage, eight
simulator scenarios and the documentation.

Sources were read on 2026-11-27. Facts about this checkout were read at master
`b509486b`.

Numbering: the arbiter for plan numbers assigned 388 to this plan. 376 is taken
by the board-level documents PR, 377 to 384 by the plan renumbering PR, so the
free range starts above those. This plan was written as 367 and renamed to 388
before merge.

Tags on every claim:

- `[vendor: Q76]` Quectel "LC26G (AB)&LC76G&LC86G Series GNSS Protocol
  Specification", V1.1, 2022-12-20, status Released, 107 pages. Section and page
  of the form "Q76 2.3.9 page 38".
- `[vendor: Q29]` Quectel "LC29H Series&LC79H (AL) GNSS Protocol Specification",
  V1.2, 2023-06-20, status Released, 111 pages.
- `[vendor: UC]` Unicore "UFirebird II Series Protocol Specification",
  UC-04-FB2 EN R1.5, November 2025, applicable to UC6580, UM670A, UM680A and
  UM681A (UC 3.2 page 26).
- `[repo: P]` read in this checkout at the path named.
- `[inferred]` my conclusion, stated by no source.
- **UNVERIFIED** no readable document settles it. Collected in section 12.

Related: [366](366-gps-receiver-selection.md) (the receiver ranking this driver
makes true for two of its rows), [382](382-gnss-datasheet-verification.md) (the
document pass behind the CASIC and u-blox facts),
[321](implemented/321-ublox-m10-driver.md) (the backend split this one follows).

## 1. Why this exists

Two receivers furble's own hardware catalog lists were unconfigurable: the
Quectel LC76G and LC29H speak `$PAIR` and `$PQTM`, and the Unicore UC6580 speaks
`$CFG`. Until now furble read their NMEA output and left every setting alone, so
the rate, the constellation mask, the NMEA sentence set, the standby policy and
save-on-shutdown all silently did nothing on those parts. A user who bought one
got a receiver that fixed, and no control over it.

That is the failure mode this repository treats as a defect: a setting that does
nothing, with no message saying so. The goal is therefore not only "make the
commands work": it is that every setting furble already offers either takes
effect on these parts or is reported as refused, with the reason.

## 2. What furble drove before this PR

| Dialect | Identification | Configuration | In this checkout |
| :--- | :--- | :--- | :--- |
| `$PCAS` text plus CASIC binary | autobaud ladder | `$PCAS01`, `$PCAS02`, `$PCAS03`, `$PCAS04`, `$PCAS11`, `$PCAS12` | `lib/furble/protocol/GpsCasic.{h,cpp}`, hardware verified on the AT6668 |
| UBX | MON-VER poll | CFG-VALSET, CFG-VALGET, CFG-RST, RXM-PMREQ, UPD-SOS | `lib/furble/protocol/GpsUbx.{h,cpp}`, `src/FurbleGPSUbx.cpp`, simulator verified |
| NMEA | none | none | TinyGPSPlus over the demultiplexer |
| `$PAIR` and `$PQTM` | none | none | this PR |
| `$CFG` | none | none | this PR |

## 3. The seam

One abstraction owns what every NMEA-shaped vendor command protocol shares, and
each vendor supplies the parts that differ. `lib/furble/protocol/GpsText.h`:

| Concern | Owner | Interface |
| :--- | :--- | :--- |
| framing | seam | `frame(body)` builds `$` body `*` XX CR LF |
| checksum | seam | `checksum(body)`, the XOR between `$` and `*` |
| reply parse | seam | `parse(line)` splits the name, the fields, the checksum verdict and the terminator |
| prefix routing | seam | `prefix()` tells the demultiplexer whether a `$` line is a vendor line |
| ack matching | seam plus dialect table | `match(line, command)` returns a `Verdict` |
| timeout and retry | seam | `Session`, one command in flight, three attempts, one second each |
| command bodies | dialect | `GpsQuectel`, `GpsUnicore` |
| planner | dialect | `Quectel::plan(request)`, `Unicore::plan(request)` |

### 3.1 Why a dialect enum instead of an interface

A virtual `VendorProtocol` with two subclasses would cost a vtable plus an
allocated object in an image that is already 512 bytes of headroom away from its
DRAM budget (section 8). The two vendors differ in a name table, an
acknowledgement shape and a set of command bodies, not in behaviour: every step
of the state machine is the same. So the dialect is a value
(`GpsText::Dialect`) and the differences are data plus two switches, matching
`Ubx::plan()` rather than an object graph.

### 3.2 The acknowledgement shapes are not the same

This is the part that makes one seam worth having and also the part that must
not be glossed over:

| | Quectel | Unicore |
| :--- | :--- | :--- |
| acknowledgement | `$PAIR001,<CommandID>,<Result>` | `$OK` |
| refusal | `$PAIR001,<id>,<Result>` with result 2, 3, 4 or 5 | `$FAIL,<code>` |
| names the command? | yes, the first field is the packet id | **no**, neither `$OK` nor `$FAIL` carries an identifier |
| data reply | the command name repeats, for example `$PQTMSAVEPAR,OK` | the command name repeats, for example `$PDTINFO,...` |

A Quectel ack is safely matched by id: an ack for another packet id is not a
verdict at all (`Verdict::NONE`). A Unicore `$OK` cannot be matched that way, so
the seam relies on the driver's existing one-command-in-flight rule and says so
in the header. That is a real property of the protocol, not a simplification:
UC 3.2 pages 30 and 31 define the two responses without any command name.

Result codes, Q76 2.3.1 page 32 and Q29 2.4.1 pages 51 to 52:

| Result | Meaning | Verdict |
| ---: | :--- | :--- |
| 0 | command sent successfully | `ACKED` |
| 1 | being processed, wait | `PENDING`, which does not spend an attempt |
| 2 | sending failed | `NACKED` |
| 3 | command id not supported | `UNSUPPORTED` |
| 4 | parameter error, out of range, or checksum error | `PARAM` |
| 5 | MNL service busy | `BUSY` |

Unicore error codes, UC 3.2 page 31: 0 is a rejected parameter (`PARAM`), 1 is a
checksum the receiver refused (`BAD_REPLY`).

## 4. Quectel: the command table

All commands are `$` sentences with the checksum of Q76 2.1 Table 3 pages 11 and
12. The PAIR frame is `$PAIR<PacketType>[,<Data>]<Checksum><CR><LF>` (Q76 2.3
page 32, Q29 2.4 page 51).

| Operation | Command | Q76 section, page | Q29 section, page | Notes |
| :--- | :--- | :--- | :--- | :--- |
| identification | `$PQTMVERNO` | 2.4.5, 99-100 | 2.3.1, 33 | reply `$PQTMVERNO,<VerStr>,<BuildDate>,<BuildTime>` |
| save PQTM settings | `$PQTMSAVEPAR` | 2.4.3, 98 | 2.3.2, 34 | reply `,OK` or `,ERROR,<code>` |
| restore defaults | `$PQTMRESTOREPAR` | 2.4.4, 98 | 2.3.3, 35 | not sent by the driver |
| message rate | `$PQTMCFGMSGRATE,W,PQTMEPE,<n>,2` | 2.4.1, 96-97 | 2.3.5, 36-37 | only PQTMEPE on LC76G |
| fix rate | `$PAIR050,<ms>` | 2.3.9, 38 | 2.4.9, 57 | 100 to 1000 ms; LC76G (PA)/(PB) refuse it (Q76 note 2 page 38) |
| NMEA sentence rate | `$PAIR062,<type>,<n>` | 2.3.12, 40-41 | 2.4.13, 61 | types 0 to 9; LC29H (BA, CA, DA, EA) accept types 0 to 5 and rate 0 or 1 only |
| constellation | `$PAIR066,<GPS>,<GLO>,<GAL>,<BDS>,<QZSS>,0` | 2.3.15, 43-44 | 2.4.15, 63-65 | reboots the GNSS engine on LC76G; refused on LC29H (BA, CA, DA, EA) (Q29 note 4 page 65) |
| navigation mode | `$PAIR080,<mode>` | 2.3.23, 50-51 | 2.4.23, 72 | Q76: 0 normal, 1 fitness, 5 drone, 7 swimming; Q29 adds 4 stationary and 9 bike (see the follow-up) |
| sleep lock | `$PAIR382,1` | 2.3.30, 56 | 2.4.31, 80 | required before `$PAIR003` if the port must still answer |
| SBAS | `$PAIR410,<0/1>` | 2.3.34, 60 | 2.4.35, 84 | not supported in fitness or swimming mode |
| GNSS off | `$PAIR003` | 2.3.3, 34 | 2.4.3, 53 | |
| GNSS on | `$PAIR002` | 2.3.2, 34 | 2.4.2, 52 | sent after a refused rail cut; an LC86G has no `$PAIR002` (Q76 2.3.2 note page 34) and takes `$PAIR004` |
| save navigation data | `$PAIR511` | 2.3.44, 67-68 | 2.4.45, 93 | above 1 Hz the GNSS must be off first |
| save settings | `$PAIR513` | 2.3.45, 68-69 | 2.4.46, 94 | same rule |
| backup mode | `$PAIR650,<s>` | 2.3.46, 69 | 2.4.47, 95 | 0, or 10 s to 62208000 s |
| baud rate | `$PAIR864,0,0,<baud>` | 2.3.56, 78 | 2.4.53, 100-101 | 9600 to 921600; reboot required |
| restart | `$PAIR004` / `$PAIR005` / `$PAIR006` | 2.3.4 to 2.3.6, 34-36 | 2.4.4 to 2.4.6, 54-55 | hot, warm, cold |

### 4.1 The constellation rule, and the two-of-three gap

Q76 2.3.15 note 2 page 44 lists the combinations the LC76G family supports: GPS
alone, GPS plus QZSS, GPS plus GLONASS, GPS plus GLONASS plus QZSS, GPS plus
Galileo, GPS plus Galileo plus QZSS, GPS plus BDS, GPS plus BDS plus QZSS, the
full GPS plus GLONASS plus Galileo plus BDS, and that set plus QZSS. **GPS plus
GLONASS plus Galileo is not in the list, and neither is GPS plus Galileo plus
BDS.** `Quectel::gnssSupported()` therefore accepts zero, one or three of the
non-GPS systems and refuses two, and the driver logs the refusal instead of
sending a combination the receiver's own document does not list.

### 4.2 The standby boundary

`$PAIR650,<Second>` takes 0 (no timer) or 10 to 62208000 s (Q76 2.3.46 page 69,
Q29 2.4.47 page 95). furble's duty ladder is 5, 10 and 15 s. **5 s is inside the
undocumented gap**, so `Quectel::standby()` refuses it, `configureQuectel()`
reports `psm_refused`, and `textStandby()` logs why and leaves the receiver
awake. Sending `$PAIR650,5` would earn result 4 and burn a retry on something
that cannot work.

## 5. Unicore: the command table

The frame is `$MSGNAME,data1,data2,*CC` with CR LF (UC 3.1 pages 24 and 25). The
checksum is the XOR of everything between `$` and `*`, an input checksum is
optional but checked when present, and the total length is capped at 128 bytes.
Unsigned integers are decimal, or hexadecimal with a leading `h` or `H` (UC 1.3
pages 3 and 4).

| Operation | Command | UC section, table, page | Notes |
| :--- | :--- | :--- | :--- |
| identification | `$PDTINFO` | 3.2, Table 3-1, 26 | reply `$PDTINFO,<pdtName>,<config>,<hwVer>,<fwVer>,<PN>,<SN>` |
| acknowledgement | `$OK` | 3.2, Table 3-6, 30 | carries no command name |
| refusal | `$FAIL,<code>` | 3.2, Table 3-7, 31 | 0 parameters, 1 checksum; no reply to an illegal command |
| port | `$CFGPRT,1,0,<baud>,1,3` | 3.3, Tables 3-8 and 3-9, 31-33 | keep the UNICORE input on, add NMEA output |
| message rate | `$CFGMSG,0,<id>,<rate>` | 3.3, Tables 3-10 to 3-12, 34-36 | ids 0 GGA to 8 GBS; rate 0 to 100, 0 disables |
| fix rate | `$CFGNAV,<ms>,<ms>,` | 3.3, Tables 3-18 and 3-19, 43 | measRate must equal navRate or the receiver answers FAIL |
| constellation | `$CFGSYS,h<mask>` | 3.3, Tables 3-20 and 3-21, 44-46 | resets the receiver; QZSS needs GPS, SBAS needs GPS or BDS |
| NMEA version | `$CFGNMEA` | 3.3, Table 3-13, 40 | answered `,H52`; not sent by the driver |
| dynamic model | `$CFGDYN,1,<0 or 1>,0` | 3.3.20, Table 3-41, 58 | 0 Portable, 1 Static; Pedestrian and Vehicle have no counterpart |
| save | `$CFGSAVE` | 3.3, Table 3-24, 47 | flash-version products only; do not power off for 1 s |
| clear | `$CFGCLR` | 3.3, Table 3-25, 47 | not sent by the driver |
| restart | `$RESET,0,<mask>` | 3.2, Table 3-5, 29 | h00 hot, h01 warm, h85 or hFF cold |

`sysMask` bits used by the driver (UC 3.3 Table 3-21 pages 44 to 46): bit 0 GPS
L1CA, bit 4 BDS B1I, bit 8 GLONASS L1, bit 12 Galileo E1, bit 16 QZSS L1CA, bit
20 SBAS. L5 keys exist in the same table. The first version of this plan said
they were not written; a `$CFGSYS` write replaces the whole mask, so they were
written as zero. The follow-up below reads the mask first and keeps them.

### 5.1 What Unicore does not have

There is **no standby, sleep or power-save command anywhere in UC R1.5**, so
`Unicore::plan()` sets `psm_refused` and the driver logs it once. A user who
selects Standby on a UC6580 gets a receiver that keeps running and a console line
saying why, which is the behaviour this PR is for.

The dynamic platform model does exist. `$CFGDYN,mask,DynModel,StaticHoldThresh`
(UC 3.3.20, Table 3-41, page 58) takes DynModel 0 Portable and 1 Static, with
mask bit 0 selecting it and the document's own example `$CFGDYN,1,0,0`. Those two
values are exactly furble's Portable and Stationary, so `Unicore::plan()` queues
them; Pedestrian and Vehicle have no documented counterpart and are reported
refused. A reviewer found this: the earlier text of this section said the
document had no dynamic model at all, which was wrong and is corrected here and
in the three documents that repeated it.

Every refusal the planner makes is visible in three places, not only the log:
`gps text` on the console, the `refused:` line on the Raw NMEA page, and
`gps.text.refused` in the simulator. The first two are what a user without a
serial cable sees.

## 6. Integration points

| Point | Before | After |
| :--- | :--- | :--- |
| demultiplexer | NMEA, CASIC, UBX | plus `Kind::VENDOR`: one complete `$PAIR`, `$PQTM`, `$CFG`, `$PDTINFO`, `$OK` or `$FAIL` line, bounded by `GpsText::MAX_LINE` |
| detection | MON-VER poll, two attempts | MON-VER, `$PQTMVERNO` and `$PDTINFO` in one window, still two attempts, so the NMEA fallback keeps its 2 s budget |
| identity | `backend_t::NMEA` or `UBX` | plus `QUECTEL` and `UNICORE`, reported by `gps status` (`backend:`), `gps text` and `GPS::getBackend()` |
| configuration | CASIC queue or UBX queue | plus one text queue per vendor, same one-in-flight discipline, same status list, `GpsText::Op` in the message-id column |
| rate ladder | `GPS_RATE` to `RATE_MS` | unchanged values; PAIR050 and CFGNAV both accept all four |
| constellation | `GPS_GNSS` mask, else `GPS_CONSTEL` | same request, mapped to PAIR066 or CFGSYS, with each vendor's own validity rule |
| NMEA sentence set | `$PCAS03` for CASIC, untouched for UBX | PAIR062 per type for Quectel, CFGMSG per id for Unicore |
| standby | RXM-PMREQ or `$PCAS12` | plus PAIR650 for Quectel, a reported refusal for Unicore |
| save on shutdown | CFG-RST plus UPD-SOS | plus PAIR382/003/513/PQTMSAVEPAR/511, or CFGSAVE |
| restart | CFG-RST or `$PCAS10` | plus PAIR004/005/006 or `$RESET` |
| satellite page | `$PCAS03` sentence set | text parts keep the configured set; the page reads what the receiver already sends |
| MON-HW | CASIC only | unchanged: the poll is refused on every non-CASIC backend now, not only UBX |

### 6.1 The VENDOR line and the existing three

The splitter treats `$` lines that start a vendor name as one piece and
everything else as it always did. `$PCAS03` is not a vendor name, so the CASIC
path is untouched, and `gps-ubx` (which pins the split byte for byte) still
passes. A vendor line that never terminates is dropped one byte at a time past
`GpsText::MAX_LINE`, so a runaway line cannot grow the receive buffer, and the
fuzzer's `buffer.size() <= MAX_PENDING` invariant still holds.

One trap cost a debug cycle and is worth recording: `lineEnd()` originally
returned the buffer length both for "no terminator" and for "a terminator that
ends exactly at the buffer end", which silently swallowed every vendor line that
arrived in its own read. It now returns a bool plus an out parameter, and the
`gps-text` host test pins the completed-line-at-end-of-buffer case.

### 6.2 Rate, masks and where the values come from

`textRequest()` builds one `GpsText::Request` from the same settings the UBX
planner reads: `GPS_RATE` through `RATE_MS`, `GPS_GNSS` or `GPS_CONSTEL`,
`GPS_PSM`, `GPS_PLATFORM`, `GPS_NMEA` and the applied duty interval. The
constellation bit values are `Ubx::GNSS_MASK_*`, deliberately: it is one stored
setting, and the `gps-text` test asserts the two constant sets are equal so a
change in either fails there.

## 7. Simulator

| Model | File | What it does |
| :--- | :--- | :--- |
| `Sim::VirtualQuectel` | `sim/vendor_gnss.{h,cpp}` | PAIR and PQTM commands, `$PAIR001` acks with every result code, parameter range checks, backup mode with a wake timer, save and rail-cut persistence, and the documented gaps (`noFixRate`, `noSearchMode`) |
| `Sim::VirtualUnicore` | `sim/vendor_gnss.{h,cpp}` | `$PDTINFO`, `$OK` and `$FAIL`, CFGMSG/CFGNAV/CFGSYS/CFGPRT validation, CFGSAVE persistence, a reset on CFGSYS, silence for an illegal command, and the `flash` and `silent` gaps |

Both own no clock and no UART, as the virtual M10 does, so the host test drives
the same state machines the scenarios drive. The fake UART routes writes to
whichever model is selected by `seed gps_model quectel` or `unicore`, and the
scenarios read `text.<field>` for the model's own view.

## 8. Tests

| Test | Covers |
| :--- | :--- |
| `gps-text` (host) | framing against six checksums the Quectel documents print, prefix routing including `$PCAS` and `$GPGGA` negatives, reply parsing, every Quectel result code, `$OK`/`$FAIL`, the session's ack, nack, timeout, retry, busy and pending-cap behaviour, the settle window against the late `$OK` sequence, both planners including `$CFGDYN` and the power-on after a refused cut, the demultiplexer's vendor pieces including the `MAX_LINE` bound on a terminated line |
| `gps-text-sim` (host) | the same seam driven end to end against both virtual receivers: identification, a good command, a nacked command, an unsupported id, a corrupt checksum, a timeout, standby with a wake, the save path with a rail cut, and a whole planner queue |
| `console-commands` (host) | `gps text` and the `backend:` line `gps status` prints |
| `gps-ubx`, `gps-ubx-fuzz` | the existing three dialects still split byte for byte as before |
| `gps-quectel` (sim) | detection, the ten-command plan, the receiver's kept state, the fix |
| `gps-quectel-standby` (sim) | PAIR650 at 10 s, backup mode, no epochs, the wake fix |
| `gps-quectel-refusals` (sim) | a refused PAIR050, the rest of the plan continuing, and the 5 s standby refusal |
| `gps-quectel-save` (sim) | the save sequence, the rail cut, and the settings surviving it |
| `gps-unicore` (sim) | detection, the nine-command plan including CFGDYN static, the system mask, the reset |
| `gps-unicore-refusals` (sim) | no standby, no CFGDYN for Vehicle, a flashless save refusal, the refusal named in `gps.text.refused` and on the Raw NMEA page, and a silent part falling back to NMEA |
| `gps-quectel-rail-refused` (sim) | the save powering the GNSS off, a refused cut, and the `$PAIR002` that brings it back |

Every host test and every scenario fails without the driver: the host tests link
`GpsText.cpp`, `GpsQuectel.cpp` and `GpsUnicore.cpp` and would not build, and the
scenarios assert the backend, the acks and the receiver state the driver has to
produce.

## 9. Size

Measured with `python3 tools/check_size_budget.py --env m5stick-c
--env m5stick-c-plus --env m5stick-s3` after the branch's own builds:

| Env | Flash | Static DRAM | IRAM |
| :--- | :--- | :--- | :--- |
| `m5stack-core-debug` | 1,740,784 of 1,740,800 | 56,284 of 57,344 | 119,036 of 119,808 |
| `m5stick-c` | 1,525,056 of 1,740,800 | 55,172 of 55,296 | 114,024 of 114,688 |
| `m5stick-c-plus` | 1,574,816 of 1,740,800 | 55,148 of 55,296 | 114,024 of 114,688 |
| `m5stick-s3` | 1,884,352 of 3,145,728 | 47,608 of 48,128 | 114,944 of 115,712 |

`m5stack-core-debug` is the one profile that runs with `FURBLE_GPS_TEXT=0`, so its
flash number is after the backend came out; see 9.1.

**No budget is raised.** The first version of this branch put the text backend's
fixed state in `.bss` and needed the S3 budget lifted to 49,152; the review's
size pass then showed the classic ESP32 boards over their 55,296 byte budget
(55,404, 108 over, 512 bytes short of the headroom the budget was written with).
`text_state_t` now lives on the heap instead: `enable()` allocates it before the
UART task is woken, `disable()` frees it after the save path, a failed allocation
leaves the text backends off, and `getTextStatus()` answers an empty record while
it is absent. That removed 232 bytes of `.bss` on every board, which puts all
three under their existing budgets, so `tools/size_budget.json` is unchanged and
the S3 value goes back to 48,128 with 520 bytes of headroom.

What stays in `.bss` is the identity byte, the status mutex and one pointer. The
in-flight configuration command is still an in-DRAM `std::optional` for every
backend; moving it would touch the UBX and CASIC paths for about 150 bytes, which
this PR does not need once the text state is out.

### 9.1 Flash, and the Core debug capability

Flash is the other constraint. The seam, both dialects and the driver backend
measure 4,052 + 6,067 + 5,158 + 9,490 bytes of object text on a classic ESP32
build, about 24 KB before the linker drops what an unused path leaves behind.
The `m5stack-core-debug` profile has a fixed 1,740,800 byte app slot from
`partitions_two_ota_large.csv`, a full verbose debug log level and the console,
and the branch took it past that slot, which cannot be raised without giving up
a second OTA target. So the backend is a build capability:

- `FURBLE_GPS_TEXT` is absent (on) in every environment except
  `m5stack-core-debug`, which sets `-DFURBLE_GPS_TEXT=0` in `platformio.ini`.
- Off `GpsText.cpp` is not compiled, `GpsQuectel.cpp` and `GpsUnicore.cpp` are
  left unreferenced so the linker drops every symbol in them,
  `src/FurbleGPSText.cpp` becomes stubs that keep every entry point linkable,
  and the splitter's vendor routing, the `gps text` console command and its
  dialect helper, the refusal names on the Raw NMEA page and the
  `diag.nmea.refusals` query are gated too. The driver allocates nothing and
  sends no text probe, so identification falls back to MON-VER and then NMEA,
  and a `$PAIR` or `$CFG` line is ordinary NMEA text the parser ignores.
- The integration follows the capability as well, not only the seam: the
  shutdown save queue and its step, the standby dispatch, the rail restart after
  a refused cut, the detection shortcut that reads the answered dialect and the
  `resetText()`/`freeTextState()` calls are all gated, so a text-off build keeps
  master's UBX and NMEA paths and nothing else. With them in, the build was 928
  bytes over its slot even though the seam was out. With them gated, and with
  the capability also covering `binary_command_t`'s text fields, the header's
  text declarations and members, the console's backend line and usage verb, and
  `FurbleGPSText.cpp`'s stubs, the profile measures 1,740,784 of 1,740,800 by
  `check_size_budget.py` (pio 1,740,289) against master's 1,740,656 at
  `8da99ca5`: 16 bytes of headroom and 128 bytes of net cost. That is thin by
  design, because master itself has 144 bytes left in this slot; the profile is
  a developer-only verbose-console build with the fixed two-OTA partition.
- A Core debug build therefore keeps the NMEA receiver, the CASIC `$PCAS` path
  and the u-blox backend, and does not configure a Quectel or Unicore part. That
  is a real loss on that profile and it is recorded here rather than hidden; the
  Core release build, both StickC builds, every S3 build and the simulator keep
  the backend.
- `m5stack-core-usb-debug` extends the Core debug environment and inherits the
  flag with the rest of its build string. It has a single factory partition with
  room, so it could keep the backend, but PlatformIO matches `build_unflags`
  against whole list items and the inherited flags arrive as one item; splitting
  it means spelling its flags out, which this PR does not do. A follow-up can
  give that profile its own list.

## 10. Deviations from the request, and why

1. **One file per vendor rather than one driver class per vendor.** The request
   asked for "two drivers behind it"; the two dialects are `GpsQuectel` and
   `GpsUnicore` with one shared session, because the retry policy is identical
   and a second copy would be two places to fix a timeout.
2. **Baud configuration is implemented but not exercised by a setting.** There
   is no `GPS_BAUD` value that asks for a non-default rate beyond Auto, so the
   builders `Quectel::baud()` and `Unicore::port()` exist and are host-tested,
   and no driver path sends them yet. The autobaud ladder still owns rate
   discovery.
3. **The Core debug build compiles the text backend out.** It is the only
   profile whose fixed 1,740,800 byte slot cannot hold the branch, and the
   alternative was a partition change. `FURBLE_GPS_TEXT=0` leaves 96 bytes over
   master's own measurement there; see 9.1. Every other build keeps Quectel and
   Unicore support.
4. **`$PAIR002` (GNSS on) is sent only after a refused cut.** The save path
   powers the GNSS off before a rail cut and the rail does the rest, so there is
   nothing to turn back on unless the cut is refused. That case is real (a Core2
   on a low battery, or an IR hold) and used to leave the receiver fixless, so
   `railOffOrRestart()` now sends `$PAIR002`, or `$PAIR004` on an LC86G. Whether
   every part accepts it after `$PAIR511` at a non-1 Hz rate is UNVERIFIED
   (12.6).

## 11. Documentation updated in this PR

- `docs/protocols/gnss-quectel-pair.md` and `docs/protocols/gnss-unicore-cfg.md`,
  new pages with the tables above.
- `docs/protocols/README.md`, the protocol index.
- `README.md`, the GPS section and the feature table.
- `docs/supported-hardware.md`, the receiver table and the capability paragraph.
- `docs/wiki/Getting-Started.md` and `docs/wiki/Settings-Reference.md`, the
  receiver list and what each setting does on each part.
- `docs/console-commands.md`, `gps text` and the `backend:` line.
- `lib/furble/CLAUDE.md`, `src/CLAUDE.md`, `include/CLAUDE.md`,
  `sim/CLAUDE.md` and `tests/host/CLAUDE.md`, the directory rules.
- `docs/sim.md`, the new seed and query keys.

## 12. UNVERIFIED

1. **Every command on real Quectel hardware.** Nothing here has run on an LC76G,
   an LC29H or any other Quectel part. The formats come from the two protocol
   specifications, the behaviour comes from the simulator model.
2. **Every command on real Unicore hardware.** The same for the UC6580. The
   UC R1.5 document states the frames; no device confirmed that this firmware
   revision accepts them from a host at 115200 with NMEA output enabled.
3. **How a Quectel part answers a command it does not know.** The documents
   define result 3 for an unsupported *packet id* and say nothing about an
   unknown `$` name. Detection therefore relies on `$PQTMVERNO` being answered,
   and a part that stays silent is indistinguishable from a part with no PQTM
   support.
4. **How a CASIC AT6668 or an L76K reacts to `$PQTMVERNO` and `$PDTINFO`.** The
   driver sends both during detection on the assumption that a receiver ignores a
   sentence it does not implement. Neither document states what it does with an
   unknown proprietary sentence. If a CASIC part answered one of them with
   something that parses as a vendor reply, it would be misidentified.
5. **`$PAIR066` field order against Bayerwald-style variants.** The field order
   is read from the synopsis and the worked examples (GPS, GLONASS, Galileo,
   BDS, QZSS, reserved). The examples cover GPS+Galileo+BDS, GPS alone and the
   full four, which is consistent, but no example prints Galileo and BDS
   together with GLONASS off.
6. **`$PAIR002` after a refused rail cut.** Q76 2.3.44 note 2 page 69 documents
   the re-power after a save at more than 1 Hz, and the driver now sends
   `$PAIR002` whenever the cut it powered down for is refused, or `$PAIR004` on
   an LC86G. That an LC86G really has no `$PAIR002` rests on Q76 2.3.2 note page
   34, which the review read and this session could not re-read: the fetched
   copy truncated before page 34. Whether every part accepts the frame after
   `$PAIR511` at a non-1 Hz rate needs a device. The simulator covers the
   sequence, not the silicon.
7. **`$CFGNAV` with an empty `DRNavRate`.** UC 3.1 page 24 says an omitted
   parameter is an empty field before `,` or `,*`, and UC 3.3 page 43 says the
   parameter is invalid for non-integrated products. Whether a UC6580 accepts the
   empty field or wants a number is not stated.
8. **`$CFGMSG` class 0 versus class 200.** Class 0 "configures four ports or
   queries the current port" (UC 3.3 Table 3-12 page 36). The driver writes class
   0 so whichever port furble is on receives the setting. Whether that also
   changes a second port the product may expose is not stated.
9. **The 1 s `$CFGSAVE` power-off window.** UC 3.3 page 47 says not to power off
   within one second of the command. The first version of this item said the
   rail cut waited for the 1.5 s budget; it did not, it cut on the
   acknowledgement. Since the follow-up the rail stays on for one second after
   every `$CFGSAVE` frame, answered or not, on both save paths. Whether one
   second is enough on a part that answered slowly is unmeasured.
10. **The `PENDING` result.** Result 1 means "being processed" (Q76 2.3.1 page
    33). The session treats it as "keep waiting without spending an attempt",
    re-arms the one second deadline, and gives up after five answers as
    `Verdict::STALLED` so a receiver that never finishes cannot hold the queue.
    How long a real MNL takes to move from 1 to 0 for a `$PAIR066` that reboots
    the GNSS engine is unmeasured, so five is a bound, not a measurement.
11. **The `PAIR650` wake path.** The document says the module leaves backup mode
    when the timer expires (Q76 2.3.46 page 69) and that it cannot receive
    commands while it is there. Whether the first epoch after the wake is at the
    configured rate or needs a settling period is not stated, so the burst
    predictor may see one late or early burst per wake.
12. **`$CFGDYN` on a real UC6580.** UC 3.3.20 Table 3-41 page 58 defines
    `$CFGDYN,1,0,0` for Portable and `$CFGDYN,1,1,0` for Static, and the model
    accepts exactly that. Whether the part also wants a non-zero
    StaticHoldThresh for the static model to hold, and whether it answers `$OK`
    or says nothing, is not stated and needs a device.
13. **A Unicore `$OK` arriving late.** Because `$OK` carries no command name, an
    acknowledgement that arrives after its session failed would be taken for the
    next command's answer. The driver now closes the seam for one second after a
    Unicore failure and drops every windowed line inside it, which a host test
    pins against the exact sequence. Whether a real part ever holds a reply for
    longer than that second is unmeasured; if it does, the line would be dropped
    rather than miscredited, which is the safe direction.

## 13. Sources

All URLs read on 2026-11-27.

- Q76 Quectel "LC26G (AB)&LC76G&LC86G Series GNSS Protocol Specification" V1.1,
  mirror:
  https://www.sigmaelectronica.net/wp-content/uploads/2024/07/quectel_lc26gablc76glc86g_series_gnss_protocol_specification_v1-1-2.pdf
- Q29 Quectel "LC29H Series&LC79H (AL) GNSS Protocol Specification" V1.2, mirror:
  https://dfimg.dfrobot.com/wiki/19407/KIT0212_gnss-rtk-high-precision-positioning-kit-4g-for-nmea-thailand_datasheet_1.pdf
- UC Unicore "UFirebird II Series Protocol Specification", UC-04-FB2 EN R1.5:
  https://ko.unicore.com/uploads/file/UFirebirdII%20Series%20Protocol%20Specification_EN_R1.5.pdf
- S5 and S6 of [366](366-gps-receiver-selection.md), the LC76G and LC29H GNSS
  specifications, for the parts themselves.

Repository citations, not URLs:

- `lib/furble/protocol/GpsText.h` holds the seam contract and the document list.
- `lib/furble/protocol/GpsQuectel.h` and `lib/furble/protocol/GpsUnicore.h` hold
  every command with its section and page.
- `src/FurbleGPSText.cpp` is the backend, `sim/vendor_gnss.cpp` the models.

## Implementation state

Landed in this PR: the seam, the two dialects, the driver backend, the
demultiplexer piece, detection, configuration, standby, save, restart, the
console surface, the two virtual receivers, two host suites, eight scenarios and
the documentation listed in section 11. The review of PR 552 added `$CFGDYN`,
the power-on after a refused rail cut, the settle window, the busy and pending
caps, the id-before-checksum match, the `MAX_LINE` bound on a terminated line,
and the refusal line on the Raw NMEA page; `plans/552-review-feedback.md` answers
every finding.

Gates run before the PR: the host suite, the four GPS suites, the GPS fuzz
target, `check_sim_scenarios.py`, `pre_review.py`, the doc token check and both
citation gates, plus `m5stick-c`, `m5stick-c-plus` and `m5stick-s3` firmware
builds and `check_size_budget.py` on all three.

Not done, and not claimed: any run on Quectel or Unicore hardware. Every row of
section 12 needs a device.

## Follow-up: review of PRs 550 and 552

State: implemented on `fix/gnss-388-512-review`. An independent review read the
merged code against Q76, Q29 and UC (the revisions in section 13) and filed two
blockers, eight should-fix items and twelve nits. Each was re-read against the
document before it was changed; page numbers are the printed ones (Q76 and Q29
print one less than the PDF page, UC eleven less). The F10 items are recorded in
the plan 512 follow-up.

| Finding | Verified against | Verdict | Fix | Test |
| :--- | :--- | :--- | :--- | :--- |
| B1 `$CFGSAVE` then an immediate rail cut | UC 3.3 Table 3-24 page 47: "Do NOT power off the product within one second after entering the $CFGSAVE command" | confirmed | `Unicore::save()` carries `SAVE_SETTLE_MS` = 1000. `sendSaveFrame()` holds the rail for it after every send, answered or not, and stretches the save deadline to cover it; `textSaveBlocking()` waits it out before `disable()` cuts | gps-text `save().settle_ms`; gps-text-sim early-cut model; `gps-unicore-save` `text.early_cuts 0` |
| B2 every rail-cycle duty wake writes flash | Q76 2.3.44 note 1 page 68 and 2.3.45 note 1 page 69: "must be sent every time the parameters are modified" | confirmed | the text state keeps `held` (fingerprint of the plan the receiver runs) and `saved` (of its flash); `textSave()` runs only when they differ and the configuration queue is idle | gps-text fingerprint checks; `gps-quectel-save` `text.saves 3` after several cycles; `gps-unicore-save` `text.saves 1` |
| S5 `PAIR066` and `CFGSYS` resent on every rail wake | Q76 2.3.15 page 43 "The module reboots when it receives this command"; UC 3.3 pages 44 and 45 | confirmed | a cut sets `held = saved`; `textBeginPlan()` skips a plan whose fingerprint equals `held` | `gps-quectel-save` `text.reboots 1`; `gps-unicore-save` `text.resets 1` |
| S1 busy never reaches `Verdict::BUSY` | Q76 2.3.1 page 33, result 5 "MNL service is busy. You can try again soon" | confirmed: one answer per frame, so the deadline expired and the timeout branch resent, spending attempts | after a busy answer the session waits `BUSY_BACKOFF_MS` (200 ms, furble policy) and returns `SEND` without spending an attempt; the cap then fails as busy | gps-text: one busy per send, resend after the back-off, ack after one busy, and the cap |
| S2 LC29H dual-band constellation rule | Q29 2.4.15 notes 2, 3 and 5 page 65, examples page 64 (`$PAIR066,1,0,1,1,0,0*3B` checked byte for byte) | confirmed | `GpsText::Request::q29` from the `$PQTMVERNO` string (`Quectel::q29Model()`); on such a part only GPS plus Galileo plus BDS, GLONASS and QZSS optional, is written. `PAIR104` band switching is not implemented, so an L1 set is refused | gps-text Q29 rule and example frame; gps-text-sim LC29H plan; `gps-quectel` seeds the dual-band set |
| S3 `CFGSYS` strips L5 | UC 3.3 Table 3-21 pages 44 to 46, example `h55155`, and "each constellation must be enabled or disabled at the same time" page 46 | confirmed | the plan ends with a `$CFGSYS` read (`Command::query`, a bare `$OK` does not answer it); the write is queued from the answer and keeps the L5 bit of each constellation left on (`Unicore::keptL5()`). No answer, no write, and the constellation is reported refused | gps-text match and `system()` checks; gps-text-sim dual and L1 parts; `gps-unicore` `text.sys h100055` |
| S6 LC29H `PAIR080` | Q29 2.4.23 page 72: 4 stationary, 9 bike; Q76 2.3.23 page 50: 4 reserved | confirmed | Stationary is `PAIR080,4` on a Q29 part and stays refused on an LC76G; furble has no bike platform | gps-text `PAIR080,4*2A`; gps-text-sim LC29H runs nav mode 4 |
| S7 settings docs drift | the code | confirmed | `docs/settings-and-controls.md` now carries the wiki's GPS Signals, Platform, Power Save and Sleep between fixes rows; both say a text part is sent nothing for 0 and keeps what its flash holds | doc review |
| S8 citations | the code | confirmed | `docs/components/ublox-max-m10s.md` rows 1 to 9 and its other stale lines, and the save-path citations on both protocol pages | `check_doc_citations.py` |
| nit CFGNAV log said 50 ms | `GpsUnicore.h` | confirmed | log and doc say 100 to 1000 ms | none |
| nit "never stops the GNSS first" | `src/FurbleGPSText.cpp` | confirmed | comment rewritten | none |
| nit `!hasGpsBackupSupply()` always true | `textSave()` | confirmed | the test is gone, the comment says why | none |
| nit "2.3.30 has no note" | Q76 2.3.30 | partly false: 2.3.30 has notes 1 to 3 on page 57, note 2 is the LC86G rule. The page was wrong (56) | cited as 2.3.3 note 1 page 34 and 2.3.30 note 2 page 57 | none |
| nit cold start `h85` | UC 3.2 Table 3-5 page 30: "Use H85 or HFF (recommended)" | confirmed | `CLEAR_COLD` is `0xff` | gps-text `RESET,0,hff` |
| nit PQTM error 2 reported as a parameter error | Q29 Table 5 page 33 | confirmed | error 2 is `NACKED` | gps-text |
| nit dead builders | `src/` callers | confirmed | `Quectel::baud`, `Quectel::messageRate`, `Unicore::port` and `Unicore::clear` are removed with their tests; deviation 2 of section 10 no longer applies | build |
| nit the Quectel model never sends a pending ack | Q76 2.3.44 example page 68 prints `,1` then `,0`; the `PAIR513` example page 69 prints only `,0` | partly: not every example has it | `PAIR511` answers `,1` then `,0` in the model | gps-text-sim |
| nit unreachable allocation failure | `CONFIG_HEAP_ABORT_WHEN_ALLOCATION_FAILS` on every board | confirmed | `ensureTextState()` is an admission gate: the state's size plus `TEXT_STATE_HEADROOM` in one internal block, else the backends stay off | none |
| nit `psm_refused` mixed two settings | `configureQuectel()`, `textStandby()` | confirmed | `psm_refused` is the GPS Power Save setting on both text backends, as on Unicore; `PAIR650` keeps its own `standby` state | `gps-quectel-refusals` unchanged |
| nit u-blox `TXT` for the text probes | none | not changed: harmless and UNVERIFIED for M10 | none | none |

### Why UPD-SOS still runs every cycle

The UBX save on shutdown is a different object. UPD-SOS stores the receiver's
battery-backed navigation state for the next start (IFD 3.19.1), which changes
on every cycle, and on the flashless M10 modules furble ships it is refused once
and latched (`m_UbxSosBackup` 2). The Quectel and Unicore saves store
configuration, which a duty cycle does not change, and both documents tie them
to a change. `PAIR511` is "navigation data", but Q76 2.3.44 note 1 gives it the
same cadence as `PAIR513`, so it follows the configuration save; the flash copy
of the navigation data then ages between configuration changes, and what that
costs a warm start after a cut is UNVERIFIED.

### Design notes

- The fingerprint is FNV-1a over the frame bodies of the plan (`GpsText::
  fingerprint()`), plus the requested L1 mask on Unicore, because the read that
  ends that plan is the same frame for every mask. It is never zero, so zero
  means unknown.
- `held` and `saved` live in the heap text state, so they cost no `.bss`, and
  `resetText()` clears them. Every GPS session therefore applies its plan and
  saves it once; a new autobaud lock, which may mean another receiver, does
  the same (corrected in the second follow-up: this said a resync, which never
  called `resetText()`).
- A command that ends without a definite answer (`GpsText::settled()` false:
  timeout, stall, busy cap, malformed reply) clears `held`, so nothing is saved
  or skipped on the strength of a receiver state furble does not know.
- A refused rail cut leaves `held` alone, because the receiver kept its RAM.

### UNVERIFIED, added

14. Which settings `PAIR513` stores is not enumerated (Q76 2.3.45 page 68, "the
    current configurations"). Skipping the plan on a wake assumes every PAIR
    command furble sends is among them.
15. Whether an LC29H(AA) ships in its dual-band mode. If it does not, the
    dual-band set needs `PAIR104` first (Q29 2.4.15 note 5 page 65), which
    furble does not send, and the write will be refused.
16. UC Table 3-24 page 47 also says a configuration that is not saved "will not
    be effective after the reset". If that includes the reset `CFGSYS` itself
    triggers, the commands queued before `CFGSYS` would be lost to it until the
    save. The simulator model keeps them; a device has to say.
17. The 200 ms busy back-off is furble's own value; Q76 says only "soon".

Gates, run on this branch: `gps-text` 284 checks, `gps-text-sim` 84,
`gps-ubx` 331 and `gps-ubx-m10` 113, all passing; the host suite (238 tests) and
the sanitized host suite (234) pass, `control-tsan-wrapper-contract` only after a
rerun because its 10 s bound timed out under parallel build load; the 70
certified `gps` e2e scenarios pass on the StickS3 simulator, and reverting each
of the B1, B2 and S5 driver fixes in turn fails `gps-quectel-save` and
`gps-unicore-save`; `m5stick-s3` and `lilygo-tbeam-supreme` build and pass the
size and stack budgets (StickS3 flash 1,899,904 of 3,145,728, DRAM 46,792 of
48,128; T-Beam Supreme flash 1,846,944, DRAM 46,556 of 48,128).

## Follow-up: pre-push review of the fingerprint logic

State: implemented on `fix/gnss-388-512-review`, on top of the first follow-up.
A second independent review of that commit confirmed the protocol constants and
checksums and found two blockers in how far the fingerprints were trusted. The
rule this section implements: the driver may believe the receiver runs a plan
only while it has continuous evidence that the receiver kept it. When in doubt
it applies the plan again; a skipped plan must never be the failure mode.

The bookkeeping is now one pure class, `GpsText::Ledger`, so the host suite
pins it directly. It keeps the plan being sent (`pending`), the plan the
receiver runs (`held`) and the plan its flash holds (`saved`).

| Finding | Verified against | Verdict | Fix | Test |
| :--- | :--- | :--- | :--- | :--- |
| 1 `held` survives a restart, a silent receiver and a relock | `textRestart()` left it alone; UC Table 3-24 page 47 says an unsaved configuration does not survive a reset | confirmed | `Ledger::forget()` on a restart (an atomic `restarted` flag, because a restart is sent from the console or UI task; the GPS task consumes it and applies the plan again at once), on a degraded retry, and `resetText()` on a new autobaud lock, which covers the absent retry and a baud change. A command timeout already spoils the plan. A resync does not forget: a rail wake realigns its bursts that way while the receiver keeps talking, and forgetting there resent `CFGSYS` on every wake in `gps-unicore-save` | gps-text `testLedger()`; `gps-unicore-restart`, which fails without the reapply; the Unicore model now drops an unsaved configuration on `$RESET` |
| 2 a re-entry mid-plan dropped the rest of the queue while `held` already named the plan | `textBeginPlan()` cleared the queue before it compared | confirmed | `Ledger::begin()` returns `KEEP` for the same plan mid-flight and leaves the queue alone; a plan becomes `held` only when the queue drains with every command settled, and `SEND` clears `held` while it goes out | gps-text `testLedger()` (mid-plan KEEP, an unanswered command keeps the plan from counting) |
| 3 a trailing `$OK` after the `CFGSYS` value could be credited to the write | UC 3.2 page 30: `$OK` names no command | confirmed as a risk the document cannot rule out | `systemQuery()` carries `QUERY_SETTLE_MS`, so the seam stays closed for a second after the read; the model now answers a read with the value and then `$OK` | gps-text settle check |
| 4 no scenario ran the LC76G tables | `sim/scenarios` | confirmed | `seed gps_quectel_lc76g` reports `LC76GABNR02A01S`; `gps-quectel-lc76g` (two of three refused, Stationary refused) and `gps-quectel-lc76g-gps` (GPS alone accepted, one reboot) | both scenarios |
| 5 `Platform::powerOff()` and `powerOffUntil()` cut the rail inside a `$CFGSAVE` second | `src/FurblePlatform.cpp` | confirmed | `sendSaveFrame()` publishes the hold through `Platform::holdGpsRail()`; both power-off paths wait it out, capped at 3 s. The console `gps power off` is a rail experiment and does not wait; `onProbeFailed()` cuts only from detection or acquisition, where no save can be in flight | `boundary-platform-timed-wake` |
| 6 the "h85 cold" comment | `textRestart()` | confirmed | says hff, pages 29 and 30 | none |
| 7 a backup-supply board resent the plan on every wake | `railOffOrRestart()` | confirmed | `Ledger::cut(kept)`: a Quectel part with a backup supply keeps the RTC RAM its configuration lives in (Q76 2.3.45 page 68 and note 1), so it keeps its plan; Unicore documents no such domain and still resends; no supported board has a backup supply | gps-text `cut(true)` |
| 8 the plan said a resync resets the fingerprints | `onProbeLocked()` never called `resetText()` | confirmed | `onProbeLocked()` now calls `resetText()`; the design note below is corrected | none |
| 9 the write dropped B1C, L2, B2b, B3I | UC Table 3-21 pages 45 and 46 | confirmed | `keptBands()` keeps every other band of a constellation left on and every bit of a constellation furble has no setting for | gps-text B1C, B3I and NavIC checks |
| 10 `parseSystem()` took a sign, a space and wide values | `strtoul` | confirmed | digit by digit, 32 bits at most | gps-text |
| 11 the commands before `CFGSYS` could be lost to its reset | UNVERIFIED item 16 | addressed | the read goes first, the write built from it goes to the front of the queue, and `SYSTEM_SETTLE_MS` gives the reset a second before the next command; item 16 no longer applies to furble's order | gps-text order check |

The first follow-up's design note said a resync clears the fingerprints. That was
wrong: `resetText()` ran on enable and disable only. Now an enable, a disable and
a new autobaud lock reset the ledger, and a restart and a degraded retry forget
what the receiver runs.

Mutation evidence: each of these was reverted in place and its test failed:
the ledger holding a plan at its start, the mid-plan `KEEP`, `forget()`, the read
settle, the band keep, the power-off wait, and the restart's reapply
(`gps-unicore-restart` stays at two resets). The order check and the
`parseSystem()` checks fail against the first follow-up's code.
That list did not cover `SEND` clearing `held`; the third follow-up below
corrects it.

## Follow-up: read-back verification of the ledger

State: implemented on `fix/gnss-388-512-review`, on top of the second
follow-up. A review of that commit found no blocker, but the ledger still
trusted a plan on evidence the firmware could not see: a receiver that reboots
without a rail edge between the plan and its save (a connector bump, a 5 V sag)
answers nothing wrong, and a unit swapped for another of the same model while
the rail is off boots its own flash. The decision recorded here is to read the
plan back rather than infer it.

Every plan now carries one `GpsText::Check`: a cheap read whose answer the plan
decides, a field index or a run of 0/1 flags, a mask and the expected value
(`checkMatches()`). The driver sends it as the first frame of every save and on
every `SKIP`, the wake on which the flash already holds the plan. A value that
differs, a refusal or no answer runs `textCheckFailed()`, which resets the
ledger, `saved` included, and sends the plan again; the save is abandoned and
waits for a read that matches. The read for each dialect:

| Dialect | The plan writes | Read | Reply and source | Compared |
| :--- | :--- | :--- | :--- | :--- |
| Quectel | `PAIR066` | `PAIR067` | `$PAIR001,067,0`, then `$PAIR067,<GPS>,<GLO>,<GAL>,<BDS>,<QZSS>,<Reserved>`; Q76 2.3.16 pages 44 and 45, Q29 2.4.16 page 65, example `$PAIR067*3B` answered `$PAIR067,1,1,1,1,1,0*3A` | the five flags, packed GPS bit 0 to QZSS bit 4 |
| Quectel | no `PAIR066` | `PAIR051` | `$PAIR001,051,0`, then `$PAIR051,<Time>`; Q76 2.3.10 page 39, example `$PAIR051*3E` answered `$PAIR051,1000*13` | the fix interval in ms |
| Unicore | a mask | `CFGSYS` | `$CFGSYS,<mask>`; UC 3.3 Tables 3-20 and 3-21 pages 44 to 46 | the L1 and SBAS bits (`Unicore::SYS_L1`) |
| Unicore | no mask | `CFGNAV` | `$CFGNAV,<MeasRate>,<NavRate>,<DRNavRate>`; UC 3.3 Table 3-18 page 43 | MeasRate in ms |

The search mode is the most distinctive Quectel value because a factory part
runs every constellation it has; the fix rate is the fallback because the
default is 1 Hz. For a Quectel getter the `$PAIR001` result 0 only says the
command was taken, so `match()` waits for the value line under `Command::ack`.

| Finding | Verified against | Verdict | Fix | Test |
| :--- | :--- | :--- | :--- | :--- |
| 1 a silent reboot between apply and save saved defaults as the plan | `textSave()` trusted `held` | confirmed | the save queue starts with the read-back; a mismatch aborts the save before `$CFGSAVE` and resends the plan | `gps-unicore-silent-reboot` (one save, of the plan) |
| 1 a swapped unit was skipped forever | `textBeginPlan()` returned on `SKIP` | confirmed | `SKIP` enqueues the read-back; a mismatch resets the ledger and resends; the version query (`$PQTMVERNO`, `$PDTINFO`) goes first on every rail wake (`wake_identify`), and an identity that names another model resets the ledger | `gps-unicore-swap`; gps-text-sim `testReadBack()` |
| 1 a spoiled plan in continuous mode was never resent | no wake comes without a duty cycle | confirmed | `Ledger::finished()` returns `Drain`; `SPOILED` arms a retry after `TEXT_RETRY_MS` (30 s), doubling, at most `TEXT_RETRY_MAX` (3) times; a clean drain resets the count | `gps-unicore-retry` |
| 2 a save could start after a power off began its teardown | `Platform::powerOff()` waited before the SD unmount | confirmed | a `PoweringOff` guard raises `s_PoweringOff` before the teardown; `textSave()` refuses while `gpsSaveAllowed()` is false, and `sendSaveFrame()` publishes its hold before it checks the flag, so either the power off waits for it or it does not send; the wait moved to just before the PMIC shutdown | `boundary-platform-timed-wake` (the SD handshake sees the flag) |
| 3 `restarted` was stored before the restart frame was sent | `textRestart()` | confirmed | stored after `sendText()`, under `m_TextMutex` | none deterministic: the window is a cross-task ordering the host has no seam for; `gps-unicore-restart` still passes |
| 4 `PAIR066` went last, so its reboot could take the commands before it | Q76 2.3.15 page 43 | confirmed | it goes first with `SEARCH_SETTLE_MS` (1000 ms, furble's own) after it | gps-text order check |
| nit removing `m_Held = 0` on `SEND` survived the 308 checks | `Ledger::begin()` | confirmed | `begin(G)` with F held now reads `held()` 0 | gps-text `testLedger()` |
| nit `s_GpsRailHold` was cleared by the waiter and compared without wrap | `waitGpsRailHold()` | confirmed | the GPS side clears it (`textReleaseHold()`, `Platform::releaseGpsRail()` clears only that exact hold by compare-and-swap); the wait compares a signed tick difference and never stores | `boundary-platform-timed-wake` |
| nit `textRestart()` and `sendText()` read `m_TextState` without `m_TextMutex` | `disable()` frees it | confirmed | both take the mutex around the read | none |

The second follow-up's mutation evidence said each fix it listed failed its
test when reverted. Finding 2's `SEND` clearing `held` was not covered: removing
`m_Held = 0` there passed all 308 checks. The `begin(G)` check above covers it
now.

Mutation evidence for this follow-up, each reverted in place:

| Reverted | Result |
| :--- | :--- |
| the read-back at the head of the save queue | `gps-unicore-silent-reboot` fails: `text.sys` reads the factory `h55155` when the first save lands. Before the scenario asserted that, the wake read-back repaired it one cycle later and the scenario passed, so it now asserts the mask at the save and exactly one save |
| the read-back on `SKIP` | `gps-unicore-swap` fails: `text.saved` stays 0 |
| arming the retry of a spoiled plan | `gps-unicore-retry` fails: `text.rate_ms` stays 1000 |
| `PAIR066` at the front of the queue | gps-text fails 14 of 330 checks |
| the getter's `$PAIR001` result 0 taken as the answer | gps-text fails 1 of 330 |
| `m_Held = 0` on `SEND` | gps-text fails 1 of 330 |
| the `PoweringOff` guard | `boundary-platform-timed-wake` fails: the SD handshake saw saves allowed |
| the compare-and-swap in `releaseGpsRail()` | `boundary-platform-timed-wake` fails: releasing an older hold cleared a newer one |

The `restarted` ordering and the two `m_TextMutex` reads have no mutation
test; they close cross-task windows the host suites cannot schedule.

UNVERIFIED, added to section 12 in spirit: no device has answered `PAIR051`,
`PAIR067` or a bare `$CFGNAV` read; the model answers a Unicore read with the
value and then `$OK`, which the document does not state. Whether every Quectel
part reports QZSS in `PAIR067` as the plan wrote it is not stated beyond the
example; a part that did not would fail the read-back on every wake, which
costs a resend and a reboot but never a wrong skip. The retry constants and the
`PAIR066` settle are furble's own values.

## Follow-up: bounding the read-back

State: implemented on `fix/gnss-388-512-review`, on top of the third
follow-up. A targeted review of that commit found that the read-back could
bring back B2 (a flash write on every wake) and S5 (a reboot on every wake)
with no bound, because it trusted a read whose meaning the documents do not pin
down. The rule this section adds: the read-back is evidence only while it can
be confirmed, and the cost of not being able to confirm it is bounded per
session.

| Finding | Verified against | Verdict | Fix | Test |
| :--- | :--- | :--- | :--- | :--- |
| 1 a save that does not keep the checked field rewrote flash on every wake | `PAIR513` covers "the current configurations" (Q76 2.3.45 page 68), which is not enumerated; `CFGSAVE` likewise (UC 3.3 Table 3-24 page 47) | confirmed: a SKIP read mismatched, `textCheckFailed()` reset `saved`, the plan resent, the save read matched and the save ran again, every wake | the first SKIP read after a save tells whether the save kept what it checks (`save_unverified`). After `TEXT_SAVE_MISS_MAX` (2) such misses in a row, `save_distrusted` makes `textSave()` refuse for the session, logged once at WARN and reported as `flash: stopped` in `gps text` and `gps.text.flash` in the simulator. The plan is still applied on every wake | `gps-unicore-save-drops` (exactly 2 saves, then none over 60 s of wakes, the plan still applied); reverting the refusal gives 6 saves |
| 2 a read-back that never matches cost one reboot per wake | `PAIR067` reporting QZSS, rate rounding, an extra bit or no answer: none is stated by Q76 2.3.16 or 2.3.10 beyond one example each | confirmed: a failed save read reset the ledger, so every wake sent `PAIR066` or `CFGSYS` again | `check_misses` counts read-back failures in a row that no refusal explains, a match resets it. At `TEXT_CHECK_MISS_MAX` (2) the read-back is off for the session (`check_distrusted`): the save goes ahead without the read and later wakes skip without one, the ce55f073 rule. A refusal is definite, so it distrusts at once: the getter refused, or the plan's own write of the checked value refused (or, on Unicore, the mask read answered with no mask), because then the receiver runs its own value and no read can ever match. Logged once at WARN, reported as `readback: off` and `gps.text.readback` | `gps-quectel-readback-stuck` (2 reboots and one save, then none over 60 s of wakes); `gps-quectel-refusals` now asserts `readback off` after the refused `PAIR066` |
| 3 the `PAIR067` flags loop parsed every field, Reserved included | Q76 2.3.16 page 45: `$PAIR067,<GPS>,<GLO>,<GAL>,<BDS>,<QZSS>,<Reserved>` | confirmed: `$PAIR067,1,0,1,0,0,` never matched | `checkMatches()` reads exactly the masked flags and requires each of them to be present | gps-text: an empty Reserved matches, a Reserved value is ignored, a reply without QZSS does not match |
| nit CFGNAV compared NavRate while the plan said MeasRate | UC 3.3 Table 3-18 page 43, `$CFGNAV,MeasRate,NavRate,DRNavRate` | confirmed | the check reads field 0, MeasRate | gps-text: `CFGNAV,500,1000,0` confirms a 500 ms plan and `CFGNAV,1000,500,0` does not |

Why N is 2. A real disturbance, a silent reboot or a swapped unit, fails one
read; the plan is then resent and drains clean, and the next read is made
against a receiver that has just been given the plan, so it matches and resets
the count (`gps-unicore-silent-reboot`, `gps-unicore-swap`). A second failure
in a row comes after a clean resend and says the read cannot confirm the plan
on this part. Three would buy no extra discrimination, because nothing changes
between the second and the third read, and would cost one more `PAIR066` or
`CFGSYS` reboot. The same argument sets the save bound at 2: one miss after a
save can be a disturbance at the cut, two in a row after two clean saves is the
save itself. Both values are furble's own and reset on a new GPS session or a
different receiver identity (`textResetBounds()`).

What a distrusted read-back gives up: a unit swapped later in the same session
is caught only by the identification query on the rail wake, not by the value
read, which is the ce55f073 behaviour plus that query. A stopped flash costs a
`PAIR066` or `CFGSYS` reboot on every wake, which is the price of applying the
plan on a part that cannot keep it; the alternative was a flash write per wake.

Mutation evidence, each reverted in place: the save refusal (`gps-unicore-save-drops`
fails with 6 saves), the miss count (`gps-quectel-readback-stuck` fails, the
read-back stays on), the refusal distrust (`gps-quectel-refusals` fails), the
masked-flag width (gps-text fails) and the CFGNAV field (gps-text fails).

UNVERIFIED, added: whether any Quectel or Unicore save leaves the checked field
out, and whether any getter reports a value other than the one written. The two
fault models (`seed gps_unicore_save_drops_sys`, `seed gps_quectel_qzss_stuck`)
are furble's, not a documented part.

## Review audit

All four review rounds on `fix/gnss-388-512-review`, for the merge gate. Every
finding was re-read against the document or the code before it was changed,
and every one is fixed, already fixed, or recorded as a false positive with its
evidence. The tables above carry the citations; this is the index.

| Round | Commit | Findings | Disposition |
| :--- | :--- | :--- | :--- |
| 1, review of PRs 550 and 552 | 15a67f00 | B1 `$CFGSAVE` then an immediate cut; B2 flash on every wake; S1 busy never reached; S2 LC29H dual-band rule; S3 `CFGSYS` stripped L5; S5 `PAIR066` and `CFGSYS` on every wake; S6 LC29H `PAIR080`; S7 settings docs; S8 citations; the nits in that table. S4 and the F10 items are in the plan 512 follow-up | all fixed except two nits: "2.3.30 has no note" was partly false (2.3.30 has notes 1 to 3 on page 57; the page was wrong and is corrected), and the u-blox `TXT` for the text probes was left as harmless and UNVERIFIED. The pending-ack nit was partly true and the model was changed for `PAIR511` only |
| 2, pre-push review of the fingerprint logic | ce55f073 | 1 `held` survived a restart, a silent receiver and a relock; 2 a re-entry mid-plan dropped the queue; 3 a trailing `$OK` credited to the write; 4 no LC76G scenario; 5 power-off cut inside a `$CFGSAVE` second; nits 6 to 11 | all fixed (`GpsText::Ledger`); the mutation claim for finding 2 was corrected in round 3 |
| 3, review of ce55f073 | 1afc8457 | 1 the ledger trusted a plan it could not see (silent reboot, swap, spoiled plan in continuous mode); 2 a save could start during a power-off teardown; 3 `restarted` stored before the frame; 4 `PAIR066` last; nits: SEND kept `held`, the rail hold atomic, `m_TextState` read without its mutex | all fixed; the read-back decision is the coordinator's; items 3 and the mutex nit have no deterministic test, recorded as such |
| 4, targeted review of 1afc8457 | this commit | 1 unbounded flash writes; 2 unbounded reboots; 3 `PAIR067` Reserved parsed; nit CFGNAV field | all fixed, this section |

Open after all four rounds, and not claimed: every row of section 12, and the
UNVERIFIED notes of each follow-up, need a device. No Quectel or Unicore part
has run any of this.
