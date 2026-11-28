# Quectel `$PAIR` and `$PQTM` protocol

The text command protocol of the Quectel LC76G and LC29H families. The codec is
`lib/furble/protocol/GpsQuectel.{h,cpp}` on top of the shared seam in
`lib/furble/protocol/GpsText.{h,cpp}`, the driver is `src/FurbleGPSText.cpp`, and
the simulator receiver is `sim/vendor_gnss.cpp`.

| Item | Value |
| :--- | :--- |
| Primary source | Quectel "LC26G (AB)&LC76G&LC86G Series GNSS Protocol Specification", V1.1, 2022-12-20. Cited as Q76 |
| Second source | Quectel "LC29H Series&LC79H (AL) GNSS Protocol Specification", V1.2, 2023-06-20. Cited as Q29 |
| Codec | `lib/furble/protocol/GpsQuectel.h:20-31` |
| Plan | [388](../../plans/388-gnss-vendor-text.md) |

Where the two documents disagree about which variant supports a command, the
driver obeys the narrower one and reports the refusal.

The driver's `$PAIR and $PQTM` backend is compiled out of one profile:
`m5stack-core-debug` sets `FURBLE_GPS_TEXT=0` because its fixed OTA slot
cannot hold the full debug image, so that build reads NMEA from the part
and sends no configuration command. Every other build keeps it.

## Frame layout

| Offset | Size | Field | Citation |
| :--- | ---: | :--- | :--- |
| 0 | 1 | `$`, 0x24 | Q76 2.1 Table 3, page 11 |
| 1 | n | body: `PAIR<id>[,<Data>]` or `PQTM<Name>[,<Data>]` | Q76 2.3 page 32, 2.4 page 95 |
| 1+n | 1 | `*`, 0x2A | Q76 2.1 Table 3, page 11 |
| 2+n | 2 | checksum, two ASCII hex digits | Q76 2.1 Table 3, page 12 |
| 4+n | 2 | CR LF | Q76 2.1 Table 3, page 12 |

The checksum is the 8-bit XOR of every character between but not including the
`$` and the `*` (Q76 2.1 Table 3, page 12). A vendor line is capped at
`GpsText::MAX_LINE` = 128 bytes (`lib/furble/protocol/GpsText.h:46`), the Unicore
bound, which is generous for a Quectel sentence. The splitter enforces the cap on
a finished line too: a terminated vendor line longer than that, terminator
included, is dropped whole rather than parsed, so `GpsText::parse()` never sees
more than the cap.

## Acknowledgements

`$PAIR001,<CommandID>,<Result>` acknowledges a PAIR command (Q76 2.3.1 page 32,
Q29 2.4.1 pages 51 and 52). The result codes furble decodes are in
`lib/furble/protocol/GpsText.cpp`, `match()`:

| Result | Meaning | furble |
| ---: | :--- | :--- |
| 0 | command sent | acknowledged |
| 1 | being processed | wait, no retry spent |
| 2 | sending failed | refusal |
| 3 | command id not supported | refusal, "this part does not have it" |
| 4 | parameter error, including a checksum error | refusal |
| 5 | MNL busy, try again soon | the frame is sent again after 200 ms with no attempt spent; after three busy answers the command fails as busy |

A PQTM set or get repeats the command name instead: `$PQTMSAVEPAR,OK` and
`$PQTMSAVEPAR,ERROR,<code>`, and `$PQTMVERNO,<VerStr>,<BuildDate>,<BuildTime>`
(Q76 2.4.3 page 98, 2.4.5 page 100). Error code 1 is invalid parameters and 2 is
execution failed (Q29 Table 5 page 33); furble reports the first as a parameter
error and the second as a refusal. A reply whose checksum fails is reported as a
malformed reply, never as a verdict.

## Identification

`$PQTMVERNO` (Q76 2.4.5 pages 99 and 100, Q29 2.3.1 page 33) is sent with every
identification window, alongside the u-blox MON-VER poll and the Unicore
`$PDTINFO` query. A reply decides the Quectel backend at once. The version string
and the build stamp are reported by `gps text`. It is sent again at the front of
the queue on every rail wake, so a unit swapped for another model while the rail
was off is caught: a version string that names a different model forgets what
the old part saved and configures the new one.

## The read-back

A plan carries one cheap read whose answer tells whether the receiver runs it.
When the plan writes `PAIR066`, that read is `PAIR067`, the search mode getter,
answered `$PAIR001,067,0` and then `$PAIR067,<GPS>,<GLO>,<GAL>,<BDS>,<QZSS>,<Reserved>`
(Q76 2.3.16 pages 44 and 45, Q29 2.4.16 page 65, whose example is `$PAIR067*3B`
answered `$PAIR067,1,1,1,1,1,0*3A`). The five flags are compared with the plan;
the Reserved field after them is not read.
Otherwise it is `PAIR051`, the fix rate getter, answered `$PAIR051,<Time>` in
milliseconds (Q76 2.3.10 page 39, example `$PAIR051,1000*13`), and compared with
the planned interval. For a getter the `$PAIR001` result 0 only says the command
was taken; the value line is the answer (`GpsText::match()`).

The driver sends the read before every save and on every wake that would skip
the plan because the flash already holds it. A value that differs, a refusal or
no answer means the part does not run the plan: a silent reboot between the plan
and the save, or a swapped unit. The driver then forgets the plan and its saved
copy and sends the plan again, and the save waits for a read that matches. A
plan whose every command timed out, which no wake will resend in continuous
mode, is retried after `GPS::TEXT_RETRY_MS` (30 s), doubling up to
`GPS::TEXT_RETRY_MAX` (3) times. Those two values are furble's own.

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

## Commands furble sends

| Operation | Sentence | Q76 | Q29 | Driver decision |
| :--- | :--- | :--- | :--- | :--- |
| fix rate | `PAIR050,<ms>` | 2.3.9, 38 | 2.4.9, 57 | 100 to 1000 ms; outside is refused before it is sent |
| sentence rate | `PAIR062,<type>,<n>` | 2.3.12, 40 | 2.4.13, 61 | types 0 to 5 only, rate 0 or 1 only |
| constellation | `PAIR066,<GPS>,<GLO>,<GAL>,<BDS>,<QZSS>,0` | 2.3.15, 43-44 | 2.4.15, 63-65 | first in the queue with a one second quiet window after it, because the module reboots on it and the commands after it must land on the rebooted part; the LC29H set is the dual-band one, see below |
| get fix rate | `PAIR051` | 2.3.10, 39 | 2.4.10, 58 | the read-back when the plan writes no search mode |
| get search mode | `PAIR067` | 2.3.16, 44-45 | 2.4.16, 65 | the read-back when the plan writes `PAIR066` |
| SBAS | `PAIR410,<0/1>` | 2.3.34, 60 | 2.4.35, 84 | refused in fitness mode |
| navigation mode | `PAIR080,<mode>` | 2.3.23, 50 | 2.4.23, 72 | 0 normal for Portable, 1 fitness for Pedestrian, and on an LC29H or LC79H 4 stationary for Stationary |
| sleep lock | `PAIR382,1` | 2.3.30, 56-57 | 2.4.31, 80 | only on the save path |
| GNSS off | `PAIR003` | 2.3.3, 34 | 2.4.3, 53 | only on the save path |
| save settings | `PAIR513` | 2.3.45, 68-69 | 2.4.46, 94 | save path |
| save PQTM settings | `PQTMSAVEPAR` | 2.4.3, 98 | 2.3.2, 34 | save path |
| save navigation data | `PAIR511` | 2.3.44, 67-68 | 2.4.45, 93 | save path, which only runs without a backup supply |
| backup mode | `PAIR650,<s>` | 2.3.46, 69 | 2.4.47, 95 | 10 s or more; 0 means no timer |
| restart | `PAIR004`, `PAIR005`, `PAIR006` | 2.3.4 to 2.3.6, 34-36 | 2.4.4 to 2.4.6, 54-55 | hot, warm, cold |

`PAIR864` (baud rate) and `PQTMCFGMSGRATE` are not sent and have no builder: no
setting asks for them, and the autobaud ladder owns the port rate.

Sentence type ids of PAIR062 (Q76 2.3.12 page 40): 0 GGA, 1 GLL, 2 GSA, 3 GSV,
4 RMC, 5 VTG, 6 ZDA, 7 GRS, 8 GST, 9 GNS. furble writes 0 to 5, the six both
documents define and the six an LC29H (BA, CA, DA, EA) accepts.

## The constellation rule

Q76 2.3.15 note 2 page 44 lists the supported search modes. GPS is in every one.
Beyond GPS, exactly zero, exactly one or all three of GLONASS, Galileo and BDS
appear. **Two of the three is not listed**, so `Quectel::gnssSupported()`
(`lib/furble/protocol/GpsQuectel.h:154`) refuses it and the driver logs the
refusal instead of sending it. SBAS is not part of PAIR066: it is PAIR410, and it
is refused in fitness and swimming mode (Q76 2.3.34 note page 60).

An LC29H or LC79H, which furble names from the `$PQTMVERNO` version string, has a
second table. Its L1 modes are the same list (Q29 2.4.15 note 2 page 65), but its
L1 + L5 modes are GPS plus Galileo plus BDS, with GLONASS and QZSS optional (note
3), the document's own example being `$PAIR066,1,0,1,1,0,0` (page 64). Moving
between the two band modes needs `PAIR104` and a GNSS power cycle first (note 5
and the examples on pages 64 and 65), which furble does not send. So on those
parts only the dual-band set is written, and any other mask is refused and
logged. That assumes the module is in its dual-band mode, which the document
does not state as a default; it is UNVERIFIED (plan 388 follow-up).

## The standby gap

`PAIR650` accepts 0 or 10 s to 62208000 s (Q76 2.3.46 page 69). furble's duty
ladder offers 5, 10 and 15 s, so 5 s cannot be expressed. `Quectel::standby()`
(`lib/furble/protocol/GpsQuectel.h:204`) refuses it and the driver reports the
refusal rather than sending a value the receiver will reject with result 4.

## The save path

Above 1 Hz the GNSS engine must be powered off before `PAIR513` or `PAIR511`,
and `PAIR382,1` has to go first so the port still accepts the save (Q76 2.3.45
note 2 page 69, 2.3.3 note 1 page 34, 2.3.30 note 2 page 57). The driver sends
`PAIR382,1`, `PAIR003`, `PAIR513`, `PQTMSAVEPAR` and `PAIR511`
(`src/FurbleGPSText.cpp:696`), after the read-back above has matched. It does so whatever the fix rate: the extra frames
are short and the rail is about to be cut. The save path only runs on a board
that can cut the rail and has no backup supply.

The save follows a change, not a power cycle: both save commands "must be sent
every time the parameters are modified" when the backup domain is not powered
(Q76 2.3.44 note 1 page 68, 2.3.45 note 1 page 69). The driver keeps a
fingerprint of the plan the receiver runs and of the one in its flash, and saves
only when they differ (`src/FurbleGPSText.cpp:734`). A rail wake boots the part
from that flash, so the plan is not sent again either: a duty wake costs no
flash write and no `PAIR066` reboot. The fingerprints live with the text backend
state, so a new GPS session applies and saves once more. They are trusted only
while the firmware has evidence the receiver kept its configuration
(`GpsText::Ledger`): a plan counts once every command was answered definitely
and the queue drained, and a restart, a degraded retry after a silent receiver
or a new autobaud lock forgets it, so the plan is sent again. A read-back that
does not match forgets the saved copy too. A part with a
backup supply keeps its RTC RAM over a cut and keeps its plan with it.

If the board then refuses the cut, the receiver is powered with its GNSS engine
off. Q76 2.3.44 note 2 page 68 documents the re-power after a save, so the driver
sends `$PAIR002` when the cut is refused (`Quectel::powerBackOn()`), or `$PAIR004`
hot start on an LC86G, which has no `$PAIR002` (Q76 2.3.2 note page 34). Without
that frame the receiver would stay fixless until the next power cycle.

## Simulation

`seed gps_model quectel` puts `Sim::VirtualQuectel` on the port, an LC29H by
default. It answers every command above, returns result 3 for an id it does not
have, result 4 for a value out of range and for a bad checksum, answers
`PAIR511` with result 1 before result 0 as the document's example does, applies
the LC29H search-mode and navigation-mode tables, keeps its saved settings
across a rail cut and nothing else, counts each `PAIR066` reboot in
`text.reboots`, and enters backup mode with a wake timer. `seed
gps_quectel_no_fix_rate true` models an LC76G (PA)/(PB) that refuses PAIR050 and
`seed gps_quectel_no_search_mode true` an LC29H (BA, CA, DA, EA) that refuses
PAIR066. It answers the `PAIR051` and `PAIR067` getters as the documents print
them, and the `gps-text-*` actions in [docs/sim.md](../sim.md) mute it, deafen
it, reboot it silently or swap it. `seed gps_quectel_lc76g true` reports an LC76G version string, so the
Q76 tables apply; `gps-quectel-lc76g` and `gps-quectel-lc76g-gps` cover them. Scenarios read its state through the `text.` query keys.

## Open rows

- Whether a part answers an unknown `$` name at all is not stated by either
  document, so detection depends on `$PQTMVERNO` being answered.
- Whether every part accepts `PAIR002` after `PAIR511` at a fix rate above 1 Hz,
  when the rail cut that should have followed is refused, is not stated. The
  driver sends it.
- Which settings `PAIR513` covers is not enumerated ("the current
  configurations", Q76 2.3.45 page 68). furble treats every PAIR command it
  sends as covered, which is what lets a rail wake skip the plan.
- Whether an LC29H(AA) ships in its dual-band mode is not stated.
- The first epoch after a `PAIR650` wake has no documented settling time.
- Neither document states how long the `PAIR066` reboot takes. The one second
  wait after it is furble's own, and a command that still finds the part
  restarting is retried by the session.
- Whether `PAIR067` reports QZSS as the plan wrote it on every part is not
  stated beyond the example; a part that did not would fail the read-back and be
  configured again on every wake, which costs a reboot but never a wrong skip.
