# src/ (app layer)

Application layer on top of lib/furble. Headers live in include/, sources here.

- `main.cpp` starts two contexts: a FreeRTOS control task
  (`Furble::Control::getInstance()`, priority 4) and the UI loop in the main
  task. Init order matters: Settings, Platform, Feedback, Device before
  Control. Settings must precede Platform because Platform reads FB_OUTPUT to
  set `cfg.internal_spk` before `M5.begin()`.
- `FurbleControl`: camera connection state machine. It owns the mutex from the
  root traps section. Keep critical sections short and delay-free. Restart
  entry points use `Platform::restart()` so camera disconnects, the bounded
  wait, and the S3 watchdog shutdown stay together.
  An empty connect target set returns idle, never active. A concurrent cancel
  still takes precedence and returns disconnecting.
  Every walk of `m_Targets` holds `m_Mutex`, including the control task's
  `STATE_ACTIVE` liveness check and command fan-out and the 1 Hz GPS service's
  `updateGPS()` fan-out. That service runs on the UI loop, and it releases the
  lock before posting the command that reaches the control queue. See
  include/CLAUDE.md for the ownership and lock-order contract (plan 327).
  The control task's queue wait is a 250 ms idle tick. Work that is not a
  command, such as reaping the drain after a cancel, must wake it: the
  interactive disconnect posts one no-op `CMD_ERROR`, or every cancel holds
  the connect gate for up to a tick (plan 317).
  A per-target queue of 8 bounds every camera command except a shutter or focus
  release, which takes the slot of the oldest waiting GPS update, or failing
  that the oldest waiting request, instead of being dropped, wherever that
  request sits, and goes to the tail. A release already in the queue is kept,
  because on Lumix, Sony, Canon EOS Smart, Nikon Remote, Ricoh and DJI a focus
  release does not let go of the shutter, so the two release kinds are not
  interchangeable (plans 374 and 546). Only a queue of
  releases alone gives one up, and only one that a later release of the same
  kind repeats, so a full queue never refuses a release. The press a release
  ends was already delivered and no vendor driver times the hold out, so the
  release is the one command a full queue must not lose. The selection is
  `Target::makeRoomForRelease()`. Both sides stay non-blocking and the queue
  never grows. Every producer posts under `m_Mutex`, which is what keeps the
  check-and-send atomic; `sendCommand` carries that contract. The producer side
  and the target task's `getCommand()` also share `Target::m_QueueMutex`, so a
  dequeue cannot interleave with the drain and re-send and reverse the waiting
  order. The task waits on the `m_QueueWake` condition variable under that
  mutex (the wait releases it), never in a blocking queue receive, so a
  producer is never stalled by the consumer and the 250 ms idle tick is
  unchanged. A queued
  `CMD_DISCONNECT` refuses every later command, so a release cannot evict it.
- The simulator UI loop calls its post-`lv_task_handler` hook only after the
  real production UI handler returns. Keep this hook observational: it may
  advance simulator settle bookkeeping, but must not move restart ownership or
  restore UI, Control, LVGL, or task state across a process reboot.
- Adaptive Bluetooth power sampling stays in the control task and uses the
  weakest connected camera because NimBLE connection power is global. NVS
  reads, RSSI reads and radio calls run with the Control mutex released,
  snapshot the targets first.
- `FurbleSettings`: type-safe NVS settings via `Settings::load<KEY>()` /
  `Settings::save<KEY>()`, backed by lib/preferences. New settings need the
  enum entry, a `storage_type` specialization, and a default.
- The remembered multi-connect set is keyed on the camera's displayed name, and
  a vendor client may compose that name. Store and compare it only through
  `Settings::multiselectAdd()` and `Settings::multiselectContains()`, which
  compare the whole stored string. A prefix comparison ticks the wrong body of
  the same model. `Settings::load<multiselect_t>()` widens a record written in
  the pre-32-byte layout, so changing `MULTISELECT_NAME_MAX` again means adding
  another legacy layout rather than dropping every saved selection.
- The IMU setting is a persisted bool at wire id 46, defaults off, and applies
  on reboot because it controls `M5.begin()` capability discovery. IMU pages
  must be gated on both that setting and `M5.Imu.isEnabled()`; the Level timer
  is started and stopped by page dispatch, not a widget-only callback. The
  motion activity callback is gated by the cached `IMU_WAKE` setting, so Wake
  Gesture Off never resets display inactivity. The MPU6886 hardware wake path
  remains uncertified until its clear-on-read race with M5Unified is measured.
  Every motion count and its documented mg, ms and g value lives in
  `FurbleIMUMotionScale.h`; the three backends here read it and never convert a
  count by hand. The simulator derives the same thresholds from it, and the
  `imu-motion-encoding` host test pins both sides. The MPU-6886 count size is
  this project's assumption until a measured tilt test settles it, see plan 332.
- `FurbleTimeKeeper`: owns one versioned CRC-protected wall-clock blob. Normal
  synchronization writes are limited to four per day and shutdown checkpoints
  without a backed RTC use a separate three-and-a-half-hour age budget. The
  strict rolling-window maximum is eight per day. Only a known battery-backed
  RTC may suppress those checkpoints, and the Plus2 counts as one because the
  board keeps its BM8563 alive across the HOLD power-off; its protection against
  a real outage is the BM8563 voltage-low flag (`0x02` bit 7), which is read on a
  backed RTC only. Keep every restart and power-off path on the
  shared flush helper and never add per-tick NVS writes.
  A copy of the same record in `RTC_NOINIT_ATTR` memory keeps the running
  system clock across soft resets on boards without an RTC chip. Rewrite it on
  every accepted sample, anchored where the system clock was set; never seed
  the system clock from NVS after a reset that kept it. The kept sample is
  demoted to `RTC` authority (NVS stays NVS) so the next GPS, NTP or companion
  sample can correct it; never restore it as GPS or NTP. Its uncertainty is an
  estimate of RC slow-clock drift, not a bound. The intervalometer does not
  trust an `RTC` sample when no RTC chip is present (plan 139).
- `Platform::getInstance()` clears the RTC IRQ at boot only when
  `Board::clearsStaleRtcAlarm()` is true, which is `rtcOnBus` and a timed wake
  that is not `RTC_ALARM`. A BM8563 answers at 0x51 on the StickC, the StickC
  Plus, the StickC Plus2, the Core2, the Tough and the CoreS3, so the clear is
  live on the StickC, Core2, Tough and CoreS3 and excluded on the Plus2 and the
  Plus, whose alarm flag `consumeTimedWake()` reads. The two columns carry
  different facts: the chip fact says an RTC answers on the bus, and the
  timed-wake kind says the flag must be left alone. `board-profile` pins the
  predicate's answer per row as a literal, so dropping either term fails it.
  M5Unified probes 0x51 on every board, so on the StickS3 no RTC instance
  exists; gate on the chip, never on the timed-wake kind alone.
- Every M5PM1 IRQ status clear goes through `Platform::clearPmicIrqLatches()`:
  arm, disarm, `clearMotionWake()` and, for Status 2 only,
  `motionWakeSample()`. The PMIC holds PYG1_IRQ low until both latches are
  cleared, and a 5VIN latch left behind arms a level wake on a line that never
  releases. `PmicIrq::clearLatched()` clears Status 1 first and Status 2 second,
  so an edge that lands between the two writes survives for the motion poll;
  Status 1 is the register that poll consumes. `armMotionWake()` returns false
  when either clear fails, because an unproven release is not an armed wake.
  The clear is defensive: no hardware run has shown the 5VIN latch actually
  holding the line (plans/implemented/20-imu-hw-motion.md leaves the physical
  event path uncertified), and `tests/host/platform-wake` proves the sequence
  against the PMIC shim only. See plans/363.
- The StickS3 M5PM1 watchdog is armed for 45 seconds through the shared
  `Watchdog` constants. Keep `watchdogFeed()` at its one second cadence and
  preserve verified disarm and readback before flash or power-off paths.
  `watchdogEnable()` already logs the failing step at ERROR, and
  `m5pm1Access()` logs a WARN, so `app_main()` adds one neutral WARN naming the
  requested state (`arm` or `disable`) and keeps booting. That covers both
  paths: the disarm is the normal call when the setting is off, so it must not
  be reported as a refused arm. A refused change is a degraded state, not a
  boot loop. `boundary-headless-service-watchdog-refused` in tests/host covers
  the arm case.
- `FurbleGPS`: TinyGPSPlus over UART2. Mind the UART clock source trap. The
  parser is owned by GPS and guarded by its mutex; UI and console consumers use
  `getStatusSnapshot()` and must not retain parser references. GPX logging only
  builds a point and queues it via `SD::logPoint()`, never does file I/O.
  The UART pins come from `Board::gpsPins()`, never from a local `M5.getPin()`
  call. A row with `GpsPinSource::NONE` has no GPS UART: `getInstance()`
  installs no driver, logs once and stores `ABSENT`, and `enable()`/`disable()`
  return early while the task is missing, so a stored GPS setting cannot create
  a receiver or wind down a driver that was never installed. Never add a pin
  fallback for that case. The UI offers GPS surfaces from
  `gpsEnabledForUI()` in `src/FurbleUI.cpp`, which reads the setting, never
  from `isEnabled()`: on a `NONE` row the receiver can never start, so gating
  the GPS settings rows, the Connected page's GPS Data entry or the GPS
  sub-pages on `isEnabled()` hides every one of them, including the page that
  reports the receiver `absent`.
  Burst power cycling uses a bounded degraded retry state. It releases
  `NO_LIGHT_SLEEP` during backoff, ignores late UART lock reacquisition, and
  reacquires only after moving to the time-bounded acquisition probe. Keep the
  host policy and simulator power-accounting tests aligned with these states.
  Under `FURBLE_SIM`, the fresh-fix parser counter is observability only; it lets
  GPS scenarios distinguish parser progression from a cached source without
  claiming a coherent delivered-geotag snapshot or timing-sensitive cycle state.
  Duty-cycle freshness is established at the per-byte TinyGPS++ location update
  boundary under `m_GPSMutex`, not by comparing `location.age()` values.
  `uart_driver_install()` is checked once. A failed install has no queue and no
  task, so `enable()` and `reset()` return before the power lock and before any
  `xQueue*` call, the receiver reads `absent` for the session, and the install is
  never retried.
  The service mutex covers each task pass and settings reset. Before waiting
  for it, settings transitions must set the enable gate false and send the
  private front-of-queue wake event so an idle UART receive releases the mutex.
  Cycle status readers (`isDegraded()`, `getCycleStatusSnapshot()`,
  `getReceiverStatus()`) load the word `publishCycleStatus()` stores at the end
  of each task pass and after enable() or disable(); they never take
  `m_CycleMutex`. The service passes lock it blocking and never skip: a pass
  that skipped a consumed UART event lost the whole burst, and the cycle went
  degraded for at least the 10 s backoff.
- `FurbleIR`: RMT on `RMT_CLK_SRC_DEFAULT` (APB) is safe under DFS here, but not
  because the driver locks APB. The driver takes `ESP_PM_CPU_FREQ_MAX` for a
  channel without DMA and `ESP_PM_NO_LIGHT_SLEEP` for one with DMA
  (`components/esp_driver_rmt/src/rmt_common.c:230`), and `ESP_PM_APB_FREQ_MAX`
  appears nowhere in `esp_driver_rmt`. `createChannel()` never sets `with_dma`.
  furble raises the PM CPU maximum itself, 160 MHz by default
  (`include/FurblePlatform.h:26-29`, `src/FurblePlatform.cpp:335`), and APB is
  80 MHz at that maximum, so the 38 kHz carrier holds. The divisor is
  fixed at channel creation, before the lock is taken, so this only holds while
  APB is already 80. Setting `with_dma` on the S3 would swap the lock for
  `ESP_PM_NO_LIGHT_SLEEP` and let the carrier drift. Do NOT switch to
  `RMT_CLK_SRC_XTAL`, it does not exist on plain ESP32. Transmission runs on the
  dedicated ir task, never under the Control mutex. The emitter polarity is a
  profile fact (`irMarkLow`): the StickC and Plus drive the cathode from the
  pin, so their channel sets `invert_out` and the encoder stays mark-high. The
  carrier duty is flipped on those rows so the optical duty stays a third.
- `FurblePinShare`: the Plus2 drives the red LED and the IR emitter from G19, so
  `PinShare` owns that pin. Feedback records its level through
  `PinShare::requestLed()`; IR calls `beginIr()` before a frame and `endIr()`
  after `rmt_disable()`, and the hand-over restores the last recorded level and
  returns the pad to the GPIO path (`rmt_disable` leaves it muxed to the RMT
  signal). The mutex there is taken per call and never held across a transfer or
  an RMT wait. Boards whose LED and emitter pins differ never enter the path,
  and an unrecorded level parks the pad at the profile's inactive level
  instead of being invented from the frame. The glue is compiled only where
  `FURBLE_PIN_SHARE` is defined, which the two StickC family envs and the
  boundary targets set; the simulator shims Feedback and IR and does not
  compile it.
- `FurbleFeedback`: optional sound, LED and vibration event outputs. DFS-safe
  by construction: all sound paths go through I2S and the IDF i2s driver holds
  `ESP_PM_APB_FREQ_MAX` while the channel is enabled, so no extra pm lock is
  needed. The LED is plain GPIO, DFS-immune, and `PM_SLP_DISABLE_GPIO` is
  unset so pads hold through light sleep. Vibration is I2C, whose divider is
  recomputed per transaction. The output selection is frozen at boot (it
  decides `cfg.internal_spk`), only the event mask and volume reload live.
  `beginSpeaker()` records the amplifier settle deadline (`AMP_SETTLE_MS`) and
  `startTone()` parks the first tone on it; the LVGL feedback timer retries, so
  never add a delay or a mutex here. The settle belongs to an amplifier enable,
  not to a pattern: the session stays open for `AMP_IDLE_TIMEOUT_MS` after its
  last tone, so a pattern that follows a completed one inside that window
  sounds immediately, and only a cold session waits. Do not end the session at
  the final tone again, and do not park a tone when
  `setTimerPathActive(false)` reports that console mode skips
  `lv_task_handler()`: nothing would retry it and the beep would be lost.
  `applyVolume()` is the only volume write while a session is open: it caps at
  `FeedbackPolicy::MAX_BATTERY_VOLUME` when the pattern started on battery,
  logs the cap once, and leaves the stored setting alone. The power source is
  sampled once per pattern for that reason. Only a positive VBUS reading counts
  as mains power; never let the charge flag stand in for it, because a failed
  PMIC read reports "charging".
- The touch Remote shutter page keeps its 64 px controls intact. Measure the
  page content width through native flex row wrapping so the full-size
  content-sized controls stay in one row when they fit and wrap into scrolling
  rows when they do not.
  On the 320x240 Core touch model at Large, the root 2026-09-13 GDB trace
  measured a 316 px page, 136/114/136 px content-sized cells, 106/84/106 px
  labels and 162 px cells; the inherited horizontal wrapper padding made the
  third cell wrap and produced a 344 px row. Candidate `f76a374e` removes only
  that wrapper's left/right padding under `FURBLE_M5COREX`, preserving the
  64 px controls, selected font and vertical spacing. Runtime validation is
  pending; do not relax the Core fit assertion or shrink the controls/font.
- `FurbleGPS` demultiplexes NMEA and CASIC binary frames. It sends at most one
  acknowledged configuration command at a time and keeps the fallback path.
  Phase 2 adds `GPS_BAUD` Auto with the `Casic::Autobaud` ladder and a
  no-receiver state, tier 2 ephemeris poll and replay, the GSV/GSA satellite
  page parser, the `GPS_PLATFORM` dyModel write and a MON-HW poll. The
  parseable logic lives in `lib/furble/protocol/GpsCasic`.
- `FurbleGPS` identifies the receiver once per session before configuring it:
  a UBX-MON-VER poll, two attempts a second apart (`Ubx::Detect`), with
  `$PQTMVERNO` and `$PDTINFO` sent in the same window (`sendIdentifyProbes()`).
  A u-blox answer gets the UBX backend in `src/FurbleGPSUbx.cpp`, a Quectel or
  Unicore answer the text backend in `src/FurbleGPSText.cpp`, and anything else
  keeps the NMEA backend, which is the CASIC/$PCAS path unchanged. All three
  probes go out together so the fallback keeps its two second budget instead of
  one window per vendor, and a text answer decides at once instead of waiting
  out the peers.
  Between the two, `GPS::serviceCaps()` asks a u-blox receiver which signal
  bands it implements with one CFG-VALGET of the four L5 keys at the default
  layer (`Ubx::CapsProbe`), and `applyConfiguration()` builds nothing until
  that answers: a signal VALSET carrying one key the firmware does not know is
  refused in full, so a wrong guess costs the rate and the L1 signals with it.
  A receiver that ignores the poll stays on L1. The answer is a capability,
  not a setting, and it gates the L5 rows, the GLONASS mask, the power-save
  keys and the update-rate ceiling, so do not write an M10-only assumption back
  into `configureUbx()`. `src/FurbleGPSText.cpp` owns the text backend the way
  `FurbleGPSUbx.cpp` owns UBX: the configuration queue entry carries
  `binary_command_t::text` and a `GpsText::Command`, `serviceConfig()` drives
  the vendor session instead of the binary retry, and `serviceText()` parses one
  `VENDOR` piece into either an identification answer or an acknowledgement.
  Standby and save-on-shutdown dispatch by backend: `textStandby()` sends
  `PAIR650` and reports a refusal for a 5 s interval or for any Unicore part, and
  `textSave()`/`textSaveBlocking()` run the vendor's save sequence under
  `TEXT_SAVE_BUDGET_MS`. A setting a part has no command for must be reported
  refused, never silently skipped. The text state keeps a `GpsText::Ledger`
  of the plan the receiver runs and the one its flash holds: `textSave()` runs
  only when they differ, because both vendors tie a save to a change (Q76
  2.3.44 and 2.3.45 note 1), a cut makes the flash plan the running one, and
  `textBeginPlan()` skips a plan the receiver runs, so a duty wake neither
  writes flash nor resends a rebooting `PAIR066` or `CFGSYS`. A plan counts only
  once its queue drained with every command answered definitely; a re-entry
  with the same plan leaves the queue alone. The ledger is trusted only on
  continuous evidence: a restart (`text_state_t::restarted`, consumed on the
  GPS task, which also reapplies the plan), a degraded retry and a new autobaud
  lock (`resetText()`) forget it. When in doubt, re-apply: a skipped plan must
  never be the failure mode. A resync does not forget, because a rail wake
  realigns its bursts that way while the receiver keeps talking. Evidence is
  read, not assumed: every plan carries a `GpsText::Check`, one read the
  receiver answers with a value the plan decides (Quectel `PAIR067` or
  `PAIR051`, Unicore `CFGSYS` or `CFGNAV`). The save queue starts with it and
  a SKIP sends it, and a mismatch, a refusal or no answer runs
  `textCheckFailed()`, which resets the ledger and sends the plan again, so a
  silent reboot or a swapped unit never has defaults saved as the plan. A rail
  wake also queues the identification query first (`wake_identify`), and a
  plan whose every command timed out is retried after `TEXT_RETRY_MS`,
  doubling, at most `TEXT_RETRY_MAX` times. The read-back is bounded per
  session through `textCheckOutcome()`: `TEXT_CHECK_MISS_MAX` failures in a row
  or one refusal (of the read, or of the plan's write of the checked value) set
  `check_distrusted`, after which saves and skips go without the read, and
  `TEXT_SAVE_MISS_MAX` saves in a row that the next SKIP read did not find set
  `save_distrusted`, which `textSave()` refuses on. Each logs once and shows in
  `gps text` (`readback:`, `flash:`). Never drop either bound: without them a
  part that cannot confirm or keep the plan costs a reboot or a flash write on
  every wake. A save frame
  with `settle_ms` (Unicore `$CFGSAVE`) holds the rail for that long after
  every send through `sendSaveFrame()`, which also publishes the hold through
  `Platform::holdGpsRail()` before it checks `Platform::gpsSaveAllowed()`, and
  gives it back with `textReleaseHold()` once it is over; the duty path,
  `textSaveBlocking()` before `disable()` cuts, and
  `Platform::powerOff()`/`powerOffUntil()` all wait it out, the latter two as
  the last step before the PMIC shutdown, with new saves already refused.
  `textRestart()` and `sendText()` read `m_TextState` under `m_TextMutex`,
  because `disable()` frees it. UPD-SOS on UBX stays per cycle: it is
  navigation state, not configuration (plans/388 follow-up). The backend's fixed state is one heap
  allocation (`GPS::text_state_t`): `enable()` creates it before the UART task
  is woken and `disable()` frees it, because about 230 bytes of sessions and
  status in `.bss` put the classic ESP32 boards over their DRAM budget. The
  allocation is behind an admission gate (`TEXT_STATE_HEADROOM`), because every
  board aborts on a failed allocation.
  `FURBLE_GPS_TEXT=0` compiles the whole text backend out of a build with no
  flash for it, which is the Core debug profile: `sendIdentifyProbes()` sends
  only the MON-VER poll there, the stubs keep every entry point linkable and the
  NMEA and UBX paths are unchanged. Vendor-specific
  actions (configure, restart, standby, satellite capture, MON-HW, ephemeris)
  switch on `GPS::backend_t`; add a vendor as one more value and one more
  configure function. The `$PCAS` command set, its argument ranges and the
  MON-HW layout are recorded per protocol revision on
  `docs/components/at6668.md`: the 2020 specification and the 2025 one disagree
  about `$PCAS04`, `$PCAS15`, the binary classes and the `antStatus` encoding,
  and the receiver does not state which revision its ROM follows. UBX configuration goes through the same one-in-flight
  queue, via `enqueueUbxConfig()` with a codec-built frame, with a one second
  ACK timeout and writes RAM and BBR, because software
  standby clears RAM. The settle wait after a signal change is a
  `Ubx::Settle` gate, never a raw tick compared with 0: that form stalled every
  command in the second half of the tick range. A fresh NAV-PVT overlays the
  parser snapshot under `m_GPSMutex` unless the NMEA fix is more than two
  seconds newer; when it is stale the NMEA parser is the fallback. A valid but
  not fully resolved PVT time keeps the fix, and `status_t::time_resolved`
  gates the TimeKeeper sync. The ephemeris cache and AID-INI are CASIC only and
  never reach a UBX receiver. The stream split is the pure
  `GpsDemux::split()`; keep demultiplexing there, not in the driver.
- `FurbleDisplay.cpp` is the board panel behind `include/FurbleDisplay.h` on
  every image with `FURBLE_HAS_OWN_PANEL`; the M5 images compile it empty and
  get `Display::screen()` from `src/FurbleUI.cpp`, which returns `M5.Display`.
  The T-Deck's ST7789 is `SpiPanel` on SPI2_HOST, RGB order, rotation 1. The
  T-Watch Ultra's CO5300 is `QspiPanel` on SPI3_HOST at its native 410x502 and
  rotation 0: its MADCTL has no row/column exchange bit, so it cannot be
  rotated, and it takes windows in column and row pairs only
  (`FURBLE_PANEL_PAIRED_WINDOW`). The UI rounds every LVGL area to pairs with
  `Display::Detail::roundToPairs()` and the boot screen draws through a PSRAM
  canvas on that panel; M5GFX drops any other draw without an error. The
  T-Beam Supreme's SH1106 is `Sh1106Panel` on its row's I2C bus (port 0 at SDA
  17 and SCL 18) at the row's column offset 2, the address probed at 0x3C then 0x3D through
  `Display::Detail::probePanel()`, and no drawing at all until one answers. Its
  init stream is `Display::Detail::SH1106_128X64_INIT`, so `display-probe` pins
  the bytes the panel is sent. On the simulator every LilyGO panel is a
  `Panel_sdl` window at the driven geometry; it models no controller rule.
- `FurblePanels.cpp` is the UC8253 e-paper class and the completeness checks
  for the header-only panel classes in `include/FurblePanels.h`. It is empty in
  every image whose board selects no new panel. The UC8253 driver never sends
  deep sleep without a reset line (only a hardware reset ends it), wakes in
  place without reallocating its buffer, writes the normal CDI before every
  power on, maps `display()` windows through the rotation and widens them to
  the PTL minimum through the pure helpers in `include/FurblePanelFacts.h`,
  bounds its BUSY_N wait at twice the 3 s full refresh and logs an expiry, and
  keeps no row buffer on the caller's stack. A failed wait aborts the transfer
  before the command BUSY_N would swallow, `sendFullFrame()` refreshes with
  `CMD_DRF` only after both planes landed, and a failed refresh keeps
  `m_RangeOld`/`_range_mod` so the next `display()` resends them; `uc8253-panel`
  runs those paths against host M5GFX doubles. Compile-check all four classes
  with `PLATFORMIO_BUILD_FLAGS=-DFURBLE_COMPILE_PANEL_DRIVERS` on `lilygo-tdeck`
  (plans/402).
- `FurbleLilyGo.cpp` holds the family facts and the pure decoders;
  `FurbleLilyGoDevice.cpp` the board I/O: the input pins, the keyboard and the
  XL9555 on `I2c::Device` (`FurbleI2c.cpp`, the one I2C adapter) and the
  peripheral gates. The AXP2101 belongs to `FurblePlatform.cpp`, which runs the
  row's plan through `FurbleAxpPower.cpp` before `Display::begin()`, records
  the `AxpPower::panelRailUp()` answer with `Display::setPanelRailReady()`, and
  polls the power key at 50 Hz into `LilyGo::Buttons::pmicKey()`, and answers
  the battery, the GPS rail and the soft power off on the T-Watch Ultra and the
  T-Beam alike. The T-Deck has no PMIC: it reads its GPIO4 2:1 divider through
  `FurbleBatteryAdc.h` with the ESP-IDF ADC oneshot driver and curve-fitting
  calibration, reporting voltage only (level, current and charging stay false,
  and the ratio is bench-UNVERIFIED). `Display::begin()` refuses before
  `powerOn()` when the rail is not up, and the UI's fallback `Display::begin()`
  is simulator-only, so a
  failed panel rail never enables the XL9555 output or sends controller init
  into an unpowered panel; `powerOn(false)` also returns before any gate or
  select. Power off disables the key interrupts and drains REG 49 before the
  cut and re-enables them if the PMIC refuses.
  The T-Deck trackball lines are Hall switches, so `LilyGo::TrackballSteps`
  counts their edges into one-shot LEFT and RIGHT steps and never reads a level
  as a press; `Buttons` counts the steps, up to `MAX_QUEUED_STEPS` per
  direction, so a fast roll is not merged into one. The keyboard is polled by
  elapsed time, at most 20 ms apart with the panel on or off, because its
  firmware drives no interrupt line and keeps one byte. `Buttons::begin()`
  configures pins and resets state only on the first call (`m_Configured`,
  cleared by the `reset()` test seam), so a retry while the keyboard is probed
  preserves queued keys, trackball steps, held roles and the PMIC key level.
  The three LilyGO sdkconfigs make USB Serial/JTAG the primary console with no
  UART console, leaving UART0 and GPIO43/44 free for GNSS; `FurbleConsole.cpp`
  already reads that path. The boot screen takes a
  compact layout on a panel of 64 rows or fewer (the T-Beam's SH1106): wordmark,
  version, board, label and a 4-row bar, with the reset reason as the first
  label. `LilyGo::powerOn()` raises the T-Deck's GPIO10 gate or the Ultra's
  XL9555 panel enable (the AXP2101 rails ran already), then drives the
  shared-bus chip selects in `Facts::idleHigh` high, then waits the ST7789V's
  120 ms reset window on the T-Deck.
- `FurbleEthernet.cpp` owns the W5500 RESETn pulse. The pinned ESP-IDF W5500
  PHY hardcodes 100 us in `w5500_reset_hw()`, so the transport drives a 500 us
  pulse before `esp_eth_driver_install()` (which runs the PHY hardware reset and
  then the MAC init over SPI) and passes `reset_gpio_num = -1`. Do not hand the
  pin back: a second 100 us assertion would be the last one and under the
  datasheet minimum. `Ethernet::getIP()` takes the connected state from the
  link and IP events and the address from the transport's live
  `assignedAddress()` under `g_StateMutex`, and `isConnected()` is that answer
  being non-empty, because `IP_EVENT_ETH_LOST_IP` waits for the 120 s ip-lost
  timer while the netif address is already zero. A transport that does not
  override `assignedAddress()` answers `nullopt` and keeps the GOT_IP event
  cache, so one written against the callback alone still reports its address;
  an engaged empty answer from a live transport never falls back to that cache.
- The duty cycle waits until the receiver is identified and the configuration
  queue is idle. The NMEA sentence prune is `Casic::sentenceCommand()`, never a
  hand-written `$PCAS03`: an empty field keeps the receiver's rate, so a short
  sentence cannot turn a sentence off. On UBX the driver follows
  `Ubx::PlanSummary`: when the plan enables BeiDou B1C it sends the
  `OPERATEMODE=FULL` write before the signal batch, because a power save mode
  an earlier session left behind makes the receiver reject B1C (ROM release
  notes 7.2), and it reports the ANA value the plan actually wrote, which is
  false with B1C (RN 5.1.5). Standby sends `$PCAS12` only on the NMEA backend and
  RXM-PMREQ (force flag) on UBX. A duty request seen in STANDBY or RAIL_OFF
  is stale (the UI pushed a fix the cycle already parked for) and is dropped;
  a resent PMREQ would wake a UART-wake receiver at once. Rail cycling on UBX without a backup supply
  first sends CFG-RST GNSS stop and UPD-SOS create and holds the cut in
  `m_RailOffPending` for up to one second; `disable()` does the same inline,
  so it can block for up to one second with the GPS task parked. Neither runs
  when `Platform::canCutGpsRail()` is false (the board profile's `gpsRail`
  column: Core, StickC Plus2, Waveshare, headless) or
  `hasGpsBackupSupply()` is true. A refused or unanswered save sets a latch
  (`m_UbxSosBackup` 2) that lasts until the next GPS enable. If the rail stays
  on after a cut that followed a GNSS stop, `railOffOrRestart()` sends GNSS
  start. `m_UbxStopped` records that stop; only `railOffOrRestart()` clears
  it, because `disable()` runs `resetUbx()` between the stop and the cut.
- The companion settings read is redacted for the two credentials. `WIFI_PSK`
  and `MQTT_PASS` answer the word `set` or `unset` in `settingValue()`; the
  stored text never crosses the characteristic, matching the console and the
  WebUI. Writes are unaffected, so the settings stay write-only rather than
  read-only. Keep `MQTT_URI` readable: it is the broker address, and userinfo
  inside it is a separate open item. Any new secret setting belongs in
  `secretIndicator()` too (plans/96 C6).
- `CompanionService::m_Mutex` serializes the status and camera notification
  caches and all
  trigger rate and held-command state, including timer and disconnect release.
  Keep transport-triggered callbacks on that ownership rule, but never hold it
  across a transport virtual call because production GATT takes its own mutex.
  A zero-duration timed trigger releases inline because `handleTrigger()`
  already owns the service mutex.
- The companion cameras characteristic never drives `Control` itself. Connect
  and disconnect go through `UI::sendRequest`, the same request queue the
  console uses, because `Control::disconnect()` waits for the teardown and the
  on-device screen has to follow the remote action. That queue is compiled into
  every build; only `PERF` and `AUDIT` stay behind `FURBLE_CONSOLE`. For the
  same reason the camera records read rssi from `Control::getTargetState()`,
  never `Camera::getRssi()`, which does a synchronous HCI round trip under the
  camera connect mutex a cold connect holds for the whole connect timeout. That
  call is `try_lock`'d, so it no longer stalls a caller, but it still returns 0
  on contention and still belongs to Control's sampler. Companion connect
  requests carry stable saved camera ids and are resolved and busy-checked again
  on the UI task; transient scan indexes must never cross that queue boundary.
  Console completion envelopes use the same intrusive `RequestState*` ownership
  in display and headless builds. Caller timeout does not release the queued
  owner's reference; completion or queue draining does.
- Companion credentials use the checked
  `Settings::loadPassword()` path: missing is unset, storage errors deny access.
  Never seed an empty password after an unsuccessful NVS existence check.
  Password console commands verify persistence and reload the live gate.
  The application gate rejects writes with a framed Auth result indication,
  not a custom ATT return from NimBLE's void write callback.
  `CompanionService::reloadPassword()` is the single live reload path, including
  a companion GATT password write; its password callback re-evaluates the WebUI
  credential gate so `m_PasswordReady` cannot stay true after a clear.
- `CompanionIdentity` owns the random-static LE address rotated by
  `companion reidentify`. Persist it under `companion_bleid` (15 characters,
  distinct from the `companion_addr` peer bond) and apply it in
  `CompanionGatt::init()` and on every disabled->enabled transition in
  `CompanionGatt::enable()`, before advertising. Rotation order is stop
  advertising, generate -> apply -> persist, then drop the link/bond; an apply
  failure leaves NVS untouched and a persist failure restores the previous
  controller identity. `Device::init()` intentionally restores the default RPA
  policy; applying the stored identity in the device library would couple
  protocol code to app NVS policy. Camera bonds are never deleted by the
  rotation.
- NimBLE may deliver `onAuthenticationComplete()` before `onConnect()` for a
  bonded central. `onConnect()` must inherit `connInfo.isEncrypted()` and
  `connInfo.isBonded()`; do not reset the flags to false, or the first auth
  write is ignored as unencrypted. Do not send a Service Changed indication
  during authentication. `CompanionGatt::reidentify()` is the explicit
  recovery for a stale host GATT cache: it drops only the companion bond,
  applies and persists the rotated LE address and reopens the pairing window.
  Camera bonds are untouched.
- `CompanionDebug` is the `FURBLE_BLE_DEBUG`-only, read-only BLE status service.
  It attaches during GATT construction without reading `CompanionGatt` state,
  and refreshes its snapshot only from the companion service task. Never call
  its update path while `CompanionGatt` holds `m_Mutex`, and keep it
  unencrypted so it still answers when companion auth or the host cache is
  broken. It is not part of the production companion contract.
- Compare `strcmp` results explicitly (`== 0`, `!= 0`). clang-tidy's
  `bugprone-suspicious-string-compare` runs on the firmware databases, and a
  bare `strcmp` used as a bool in `FurbleConsole` failed it (#463).
- Settings switch tables in `FurbleConsole`, `FurbleCompanionService` and
  `FurbleSD` must include every new `Settings::type_t` case. The `-debug` build
  enforces this with `-Werror=switch`, so build a debug env after adding a
  setting.
- `FurbleSD`: SD card service for every board row with `sdSlot`. The row's
  `sd` wiring says where the card is: on the panel's SPI bus, whose host the
  mount borrows (the M5 boards and the T-Deck), or on a bus of its own, which
  the writer brings up with `spi_bus_initialize()` on the row's host and pins
  (the T-Watch Ultra and the T-Beam Supreme). The support gate and the mount
  both resolve the card select through `Board::sdChipSelect()`, so a LilyGO row
  is never refused by M5Unified's SD table. A dedicated writer task
  owns the card mount and all SD I/O. Every other task (LVGL, GPS, NimBLE)
  interacts only through `SD::request()` / `SD::logPoint()` and the atomic
  state accessors.   Never mount, unmount or touch files under `/sd` from
  another task. The mount point is `/sd` on device. `FURBLE_SD_MOUNT_POINT`
  exists only so the linked host conformance target can redirect the same
  production code to a writable sandbox; firmware leaves it undefined and
  device behavior is unchanged. `SD::powerOff()` is a handshake, not a post and
  forget: it waits 3 s, extends once by 5 s, and returns false when the writer
  never acknowledged or never even took the request because its queue was full,
  and `Platform::powerOff()` must then leave the rail up. Never discard the take
  or the send result; the GPX tail and the FAT state are what they protect. A
  refusal holds the automatic paths off for `AutoOff::retryBlocked()`, because
  each attempt blocks the UI task for the whole handshake.
  device behavior is unchanged.
  `exportSettings()` skips `Settings::COMPANION_PASSWORD`, which the file
  format excludes and `importSetting()` refuses, and treats every other
  serialization failure as fatal. Treating the password exclusion as an error
  aborted every export at a table-order-dependent position. The backup is
  written to `settings.tmp` and renamed over `settings.txt` only after it
  flushed and closed, so a full card reports the failure and keeps the previous
  backup. `SD::handlePoint()` still disables GPX logging and persists
  `SD_GPX` false after `MAX_FAILURES` consecutive point failures.
- `CompanionService::notifyCameras()` re-publishes every camera record on
  `CAMERA_KEEPALIVE_MS` as well as on a change, because the transport reports
  no delivery result: a refused notification would otherwise keep the phone's
  list stale until that camera changed again. The existing
  `CAMERA_NOTIFY_INTERVAL_MS` rate gate still applies to the keepalive, and
  `notifyStatus()` has the same 30 s cadence.
- `FurbleGPX`: GPX 1.1 track writer. Pure file writer with no SD or settings
  knowledge; every method runs on the SD writer task.
- `FurbleWiFi`: station lifecycle, remembered access point state and NTP.
  Never fall back to a WiFi scan while a camera is active. The event handler
  runs on the default event loop task (3,072-byte stack): it must not open
  NVS, read a setting or start SNTP. It updates memory and queues the
  access point save or erase and the NTP start for the 4 KiB worker
  (`serviceEventStorage()`); a newer save or erase replaces the older one.
  Every NVS write of the access point runs under `g_ApStorageMutex`. A clear
  bumps `g_ApGeneration` and cancels the queued work; a save captured under an
  older generation is dropped, so a clear is never undone.
  `WiFi::init()` installs `Control::setWifiConnectedProbe()` before its own
  early return, so the adaptive transmit floor applies to a station the user
  enables after boot as well as to one that was on at boot. The probe reads
  `g_Connected`, which is lock-free, and it is the only WiFi state the BLE side
  gets.
  `IP_EVENT_STA_LOST_IP` clears `g_GotIp` and the cached address on the same
  task and notifies the worker, without stopping the station, the NTP client or
  the driver: esp-netif resets the address to 0 before it posts the event, and
  the DHCP client recovers on its own. A queued NTP start declines because
  `startNtp()` re-reads `g_GotIp`. The warning is logged only when an address
  was held: esp-netif re-arms the ip-lost timer at every DHCP start, so the
  event repeats while none is. `assignedAddress()` answers readiness and the
  address from one read of the live station netif instead of the cache, and
  `hasAssignedAddress()` wraps it; the WebUI gate and its status page call
  them, and MQTT asks the same question of every netif.
- `FurbleMemoryPressure`: the runtime load-shedding governor. `tick()` runs
  right after `CrashLog::update()` in both UI loops and reads the internal heap
  once a second. AMBER pauses the WebUI server, RED also pauses the MQTT
  client; each service reads `MemoryPressure::current()` in its own run
  decision and returns through its own start gate. A pause never writes NVS,
  is not a connect failure and never touches BLE, Control, the UI, GPS, WiFi
  or the companion, so it never consumes an MQTT retry backoff step either.
  The MQTT owner reports the internal queue storage its
  next start still needs through `setMQTTStartExtra()`, from the same
  `MQTT::startExtra()` its start gate uses; RED adds it to its exit. Keep the
  two on that one helper. `app_main()` registers `MemoryPressure::admit()` as
  the Control admit hook, and `Control::addActive()` calls it under its own
  mutex after the duplicate check, with the Target, its queue block and the
  task: when the new target would take the heap into AMBER or RED, that level
  is entered at once instead of after the debounce. A repeated connect admits
  nothing, and connects from two tasks are admitted one after the other.
  Callers of `addActive()` never admit themselves. On a rise `admit()` calls
  the escalate hook outside the governor mutex; `WebUI::init()` registers one
  that wakes the supervisor, so the server stops shortly after the target
  task is created. Nothing orders that stop against the NimBLE client or the
  connected page's first draw. MQTT keeps reading the level on its own loop.
  `tick()` and `admit()` share one mutex, never held across a delay or another
  lock; include/CLAUDE.md records the hook lock order. Policy and thresholds live in the header and are
  host tested in `tests/host/memory_pressure_test.cpp`.
- `FurbleWebUI`: HTTPS-only browser and REST surface. Keep it fail closed on
  password or TLS identity errors. `networkReady()` is
  `WiFi::hasAssignedAddress()` or `Ethernet::isConnected()`, and `/api/status`
  derives `connected` from the one address string `WiFi::assignedAddress()` or
  `Ethernet::getIP()` returns, so a lost DHCP lease closes the listener instead
  of serving on a dead address and the page never sends `connected:true` with
  an empty `ip`; the cached `WiFi::status_t` keeps the last address until the
  next event and is read only for the RSSI. Camera
  actions stay on `UI::sendRequest`, settings stay on `Provision::apply`, and
  held releases remain owned until the Control queue accepts them or the camera
  session ends. Complete Control session replacement expires held ownership by
  generation, including when disconnect and reconnect both occur between WebUI
  supervisor polls.
  `HTTPD_MAX_SOCKETS` counts client sockets; ESP-IDF reserves three additional
  internal sockets. The production value is two clients (five total).
  `reloadSetting()` must not create the TLS identity task while `web_ui` is off.
  `initEarly()` prepares the TLS identity before the radios and display; the
  supervisor and HTTPS stacks stay in internal RAM at 4 KiB/8 KiB and must not
  move to PSRAM because the HTTPS task commits NVS. `reloadSetting()` caches
  the setting, password and credential state, so the supervisor loop never
  reads NVS. `startServer()` runs `WebUIMemory::serverGate()` before allocating
  and logs the measured free/largest pair when it refuses. An out-of-memory
  start keeps the stored identity; only a rejected certificate/key pair is
  replaced once. Every runtime identity task goes through
  `startIdentityTask()`, which runs `WebUIMemory::identityGate()` first; a
  refusal clears `m_IdentityTaskActive` and writes no NVS, so the next
  `reloadSetting()` retries. Only the boot path in `initEarly()` is ungated.
- `FurbleCompanion`: `CompanionGatt::enable()` runs
  `CompanionMemory::startGate()` (`include/FurbleCompanionMemory.h`) before the
  first enable creates the retained task and GATT database. A refusal leaves
  `m_Enabled` false and logs the measured pair. Later enables reuse both and
  are not gated; never delete the task or the services on disable.
- `FurbleUI*`: LVGL UI. Respect the changed-check rule for periodic setters.
  Both session teardowns (`doDisconnect()` and the connect timer's idle path)
  end with `dropSessionImages()`, which empties the LVGL image cache on boards
  that have one so the connected-page entries return their internal metadata
  and the WebUI can clear the AMBER exit (plan 304). It is safe only because
  LVGL runs with `LV_OS_NONE` and is called on the UI task outside a refresh;
  `lv_image_cache_drop(NULL)` frees an entry that is still referenced. Never
  call it from a draw callback or another task.
  LVGL 9.4 retains an encoder input device's `last_pressed` object when that
  object is deleted. Only when switching a persistent physical-button device
  from `LV_INDEV_TYPE_BUTTON` to `LV_INDEV_TYPE_ENCODER`, reset it through the
  public pointer input path, then restore the encoder type. This clears the retained object without using
  private LVGL fields. Keep the reset under the UI mutex and do not treat it as
  a replacement for releasing held inputs.
 Menu rows keep their icons and the selected font. Their labels wrap inside
  the row and the page scrolls vertically when the rows no longer fit. Do not
  use circular scrolling for an eager-built menu row: LVGL keeps its animation
  running while the page is hidden and invalidates it every frame. Camera names
  and spinner summaries also explicitly wrap. `ui.row_scrolling` and
  `ui.invalidate_count` measure this redraw trap. A wrapped row is taller and
  fills its width; it
  used to reach the indicators the Stick boards floated over the page. Where
  the legends sit is the `LEGEND` setting now: in the default Buttons placement
  the Right one is drawn over the page and `reserveLegendColumns()` gives every
  potentially scrolling row a stable right boundary when the page loads. In
  Bottom placement all three are in the navigation band and the reserve is
  zero. `LEGEND_OFF` uses the Buttons geometry and reservation but makes the
  indicator surfaces transparent; the LVGL button objects and physical input
  points remain live. Do not relayout rows from a scroll callback.
  The SCROLL_END settle cancels the async pass a SCROLL frame queued; a stale
  pass after the settle moves rows without re-pinning the bottom. Info pages
  use `addInfoPage()`: the reservation replaces its container's right
  padding while it is narrowed (plan 317).
  The width sample must follow the final 24x24 indicator sizing and a settled
  layout; the 2026-09-13 host-GDB trace found the pre-fix `m_LegendWidth` was
  26 px while the final Right box was 24 px (`x1=111,y1=173,x2=134,y2=196`).
  Commit `8aa65dfd90a108bb92e59977173d718024fc2128` records that narrow
  measurement-order correction. It is a two-pixel reserve correction, not a
  claim that every Large-font label becomes single-line.
  `ui.indicator_clearance` is still the check, and it has to hold in both
  placements.
  The simulator overlap metrics apply LVGL's native `lv_obj_area_is_visible`
  to each measured leaf before comparing it with the viewport or indicators.
  This is diagnostic clipping only: `simDrawnArea()` and the raw drawn-area
  path used by `ui.cut_labels` remain unchanged. The 2026-09-13 GDB trace
  measured a Bulb roller at x=50..74 while its horizontal scroll-row parent
  ended at x=51 and the legend began at x=56, proving the prior overlap was a
  clipped-child false positive. Keep the existing physical 80x160 clearance
  scenario as the runtime regression; do not add a second geometry framework.
  The Display settings page reserves an 8 px row gap for the themed 3 px
  focus outline plus 2 px outline padding; raw widget bounds do not include
  that decoration. The simulator's separate `ui.focus_overlaps` query measures
  conservative expanded bounds against unrelated content, not knob/shadow pixels.
  The Display settings page uses content-sized rows on all panel/layout
  variants; keep the three-panel touch matrix as the gate for any geometry
  claim.
  The Sensors Restart button likewise needs an explicit parent width before its
  percentage-sized label; otherwise LVGL can converge on a zero-width
  parent/child cycle. Keep the strict touch fit checks until runtime validation
  confirms the measured fix.
  The Bulb Start button follows the same rule: set its parent width before a
  percentage-sized Start label. Keep compact-fit and clipped-value assertions
  unchanged while validating all panel variants.
  `addSettingItem()` uses a full-width wrapping label in its row-wrap
  container. Do not restore natural/max-only width or flex-grow: a switch can
  squeeze a long setting name into a clipped line instead of letting the name
  wrap above the switch.
  Plus/S3 spin rows keep their vertical padding but spend no horizontal pixels:
  at Large text `999 mins` needs the full 103 px narrowed row width. Four pixels
  of horizontal padding make that complete value wrap and push the Bulb page
  past its viewport.
 Standalone buttons on pages with a reserved legend column must wrap their
 labels inside the narrowed button and keep the text centered; natural-width
 labels are clipped by the button's parent even when the label itself fits.
  Simulator page identity maps use inferred-size arrays, never a hand-counted
  element bound. Navigation action names may be aliases, so parity checks must
 allow the documented action-to-page mapping rather than compare table sizes.
 Page-level prose labels are not rows and must keep the page width; only
  layout children that can pass through the floating legend are narrowed.
  Scan advertisements are copied by `Scan` and drained on this task before
  `CameraList` or LVGL is touched; keep scan start unlocked around controller
  calls so the watchdog and callback handoff remain responsive.
  Aggregate UI context assignments must initialize every field explicitly. Keep
  the connect timer paused until its context and widgets are ready.
  `doDisconnect()` returns to the Main page from every teardown path, including
  Cancel and terminal connect failure, so it must restore the physical-button
  indicators hidden by the connect modal before returning.
  Under `FURBLE_SIM`, a driver exit request is observed inside the locked UI
  phase. Unlock and return from the task so simulator workers can be joined;
  never terminate the process from this production source.
  Simulator scenario actions enter through the typed parser in
  `sim/scenario_action.{h,cpp}` and are dispatched from that same canonical
  representation. `UI::simScenarioAction` reports `APPLIED`,
  `VALID_NO_EFFECT`, `UNAVAILABLE`, or `INVALID`; malformed direct calls must
  fail closed. Queue closures own their action and result state so a timed-out
  `simRunOnUi` request cannot retain stack references. Keep the explicit
  `page main` and `page menu` root routes, and reject scroll `INT32_MIN` because
  the signed value is negated for LVGL's int32 scroll delta.
  Camera pairing actions use the production modal and answer path, and their
  queries read the rendered code, modal kind, overflow, pending state, and
  timer state. The generic `ui.modal` query covers camera and companion
  dialogs, while `ble.pairing_answers` and `ble.pairing_answer` read the real
  MockNimBLE injection tally. A second pending camera keeps the timer armed
  until its prompt is shown; a declined or expired camera is not retried until
  an explicit fresh connect.
  `ControlMode::PRESET` remaps the three keys to minus, confirm and plus while
  the bulb Duration page uses the exposure preset picker.
  The header row is end aligned so the battery holds the right edge. Do not
  add a zero-width spacer or other empty header child: each one still costs a
  flex column gap, which pushed the battery off the 80 px header (plan 315).
  The Cameras page relies on `reserveLegendColumns()` alone; padding its
  labels as well reserves the legend column twice. A page container that can
  outgrow the 80x160 viewport is content sized so the page scrolls, never a
  full-height nested scroller.
  Fonts come from `fontForTextSize` and `fontForIconMenu` in FurbleUI.cpp:
  never hardcode a Montserrat font in a widget, and Large may only grow the
  icon menu font, never below its montserrat 16 default.
- `FurbleUIAudit`: layout audit walker (`FURBLE_SIM`/`FURBLE_CONSOLE` only),
  reached via `ui audit` on the console. Reports clipped labels and label
  overlaps as JSON Lines, see tools/ui-audit.md.
  The display off state machine lives here: `processInactivity` dims or sleeps
  the panel, sleep/wake pairs the APB lock with both 120 ms panel dwells, and a
  wake press is swallowed until every input source reports released. The dwell
  rule is per panel: ILI9342C needs 120 ms from SLPIN to the next SLPOUT as
  well as from SLPOUT to the next SLPIN, so `wakeDisplay()` keeps its wait
  (`src/FurbleUI.cpp:1903-1913`); ST7789V and ST7796S need only the SLPOUT to
  next SLPIN interval, which `sleepDisplay()` gates at `:1859-1861`.
  Only a pending low battery power-off countdown holds the panel awake
  through that state machine, the plain warning rides the normal dim/sleep
  path, and the LVGL idle clock is never touched. `wakeDisplay` does not count
  as activity, only a real input press triggers `lv_display_trigger_activity`.
  Intervalometer timed wake must retain its resume record when
  `Platform::powerOffUntil()` accepts the power-cycle request; clear it only
  after an explicit setup failure or normal completion.
  Modal boxes that steal focus must own a dedicated stacked input group, capture
  and restore the previous focus, and return physical navigation and shutter
  input to the page underneath when closed.
- `FurbleBtDebug`: console-only active BLE onboarding. Keep the raw explorer
  independent of `Camera`, NVS, and `CameraList`; pairing input is console
  passthrough and passive third-party sniffing is not supported by NimBLE.
  `Scan::start()` returns the physical NimBLE start result; leave the scan
  callback state stopped when the controller rejects the request.
- The GPS Data and Raw NMEA pages show TinyGPSPlus speed in km/h. Format
  user-visible coordinates to five decimal places without narrowing the double.
- Power policies: the one-second timer drives `processAutoOff` (disconnected
  idle power off, skipped while scanning or charging by default) and
  `processLowBattery` (warn or warn-then-off, consecutive-sample hysteresis on
  the smoothed level, power off gated on a real charging measurement).
  `AUTO_OFF_CHARGING` is an explicit opt-in for auto-off on external power;
  its saved bool uses wire id 43 and the `autooff_charge` NVS key. Both
  auto-off settings are cached in members, refreshed by the rollers and
  `Request::POWER_RELOAD`; no policy tick writes NVS. While the sampled battery
  state says charging, UI holds `NO_LIGHT_SLEEP`, allowing the panel to turn
  off without entering CPU/light sleep. All power off paths go through
  `UI::doPowerOff`: watchdog off, intervalometer quiesced with a proper shutter
  release, disconnect, then `Platform::powerOff`, which reports failure so the
  UI can resume. A profile row with no `powerOffPath` refuses before any
  teardown and logs the profile name: the deep sleep start it would otherwise
  reach arms no wake source, so the node would sit asleep until a power cycle
  while the call reported success (plan 349).
- `Platform::keepIp5306BoostOn()` runs at boot on `pmic_ip5306`, before anything
  can dim the panel. M5Unified clears SYS_CTL0 bit 1 at `M5.begin()`, and a
  panel-off Core is below the IP5306 45 mA light-load threshold. The helper in
  `FurbleIP5306.h` sets the bit through M5Unified and reads it back. On a
  readback failure `Platform::canTurnDisplayOff()` goes false and
  `processInactivity()` forces Dim, because a panel-off load would drop under
  the 45 mA cutoff. The one path that releases the bit is the manual Off:
  M5Unified sleeps the panel, clears it through `setPowerBoostKeepOn(false)` and
  deep sleeps, and the light-load cut then removes the boost, so the Core's Off
  is deferred by the `SYS_CTL2` window rather than immediate. See plans/354.
- The companion status battery fields come only from
  `Platform::getBatteryStatus()`, in display and headless builds alike. Each
  field follows its own capability flag through `BatteryStatus::gate()`, so a
  board without a battery backend reports every field as unknown; VBUS
  follows `FURBLE_HAS_VBUS_SENSE`. Do not read `M5.Power` for status elsewhere.
- `GPS::setRailPower()` is the only code that switches the external 5 V rail.
  The console `gps power` request goes through it too, so every switch gets
  the M5PM1 readback and single retry. On the Core2 and Tough that rail is one
  BUS_5V net shared by Grove Port A and the M-Bus, so `Rail::GPS` is not a
  private GPS supply. The request is advisory: M5Unified can refuse an enable
  on a low battery with VBUS current and no ACIN. It returns
  `Platform::setRail()`'s final read-back, which `railOffOrRestart()` uses to
  restart a receiver whose cut did not take. On the StickC and Plus the rail is
  already on before this runs: `M5.begin()` calls
  `Power.setExtOutput(cfg.output_power)` with the default `output_power = true`,
  which reaches AXP192 EXTEN, and M5GFX also writes `0x12 = 0x4D` (bit 6 is
  EXTEN) in the same boot. `enable()` may not assume a power-on edge. Only the
  `RAIL_OFF` cycle state is a real off-to-on transition. The EXTEN-to-Grove-5V
  routing is UNVERIFIED; see plans/350.
- `Platform::setRail()` is the rail owner's own switch: it refuses a switch-on
  with no counted holder, so it can never leave the port powered with nobody
  accounting for it. The LED/rail byte has one writer,
  `Platform::updatePowerConfig()`, under the leaf `m_PowerConfigMutex`. Do not
  add a second `PWR_CFG` 0x06 writer, do not hold that mutex across an event wait
  or a Control call, and do not take `m_RailMutex` while holding it. The vendor
  driver retries each transaction with a 50 ms delay, so one update can hold the
  lock for about 240 ms; that is the bound the header states. `src/FurbleIR.cpp`
  takes `RailHolder::IR` when the IR task dequeues the request and releases it
  after `transmit()` returns, so `fire()` never touches the rail or the I2C bus
  and a queued request cannot cut a burst in flight. `Platform::init()` sets
  `cfg.output_power = false` under `FURBLE_HAS_M5PM1` only, so M5Unified cannot
  commit the StickS3 port to output mode before the rail manager and its supply
  interlock run, while the AXP boards keep M5Unified's own boot-time port
  control and its low-battery cancel.
- `Rail::EXT_5V` on the StickS3 is the EXT_5V port, not a GPS rail: it also
  feeds the Grove 5 V output and the IR circuit. Anything that needs Grove power
  takes a `RailHolder::GROVE` hold through `Platform::railAcquire()`. The console
  `rail status` command prints the holders, the last interlock verdict and both
  refusal counters; keep it read only so a diagnostic never changes ownership.
  On the StickC and Plus the rail is already on before this runs: M5.begin()
  calls Power.setExtOutput(cfg.output_power) with the default output_power =
  true, which reaches AXP192 EXTEN, and M5GFX also writes 0x12 = 0x4D (bit 6
  is EXTEN) in the same boot. enable() may not assume a power-on edge. Only
  the RAIL_OFF cycle state is a real off-to-on transition. The
  EXTEN-to-Grove-5V routing is UNVERIFIED; see plans/350.
- Under `FURBLE_SIM`, battery policy is exercised through the deterministic
  `Furble::Sim::battery_reading_t` seam. Keep `Platform::readBattery()` as the
  production boundary; scenario seeds/actions may replace its sample and
  `Platform::powerOff()` records the request so policy ordering can be asserted
  without terminating the host process, and refuses it on the same profile rows
  the firmware refuses, so `platform.power_off` cannot read a success the
  hardware would not produce.
- `FurbleOTABoot`: the OTA rollback health check (plan 125). `app_main()` arms
  it after `BootScreen::finish()` and both UI loops call `OTABoot::service()`
  after releasing their locks. It marks a PENDING_VERIFY image valid with
  `esp_ota_mark_app_valid_cancel_rollback()` only when `OTA::BootMonitor`
  returns MarkValid, which needs 20 s of uptime as well as every gate, and on
  a gate still failing at the 60 s deadline it calls
  `esp_ota_mark_app_invalid_rollback()` and then `Platform::restart()`, never
  `esp_ota_mark_app_invalid_rollback_and_reboot()`, so the restart keeps the
  camera teardown and watchdog disarm. A factory image (`ESP_ERR_NOT_SUPPORTED`)
  and a slot with no otadata record (`ESP_ERR_NOT_FOUND`) are settled, and so
  are an unreadable or NEW state, because a mark rewrites the active otadata
  entry, which need not be the running slot. The reset reason is not a gate:
  a pending image boots once, so it describes the previous image.
  `service()` records the last time the control heartbeat moved and passes
  `controlReady` only when that is within
  `BootHealth::CONTROL_PROGRESS_MAX_AGE_MS` or
  `Control::connectInProgress()` is true for the bounded connect attempt that
  legitimately blocks the task; the seam keeps the clock reads and the policy
  keeps the age predicate. The file refuses to build without
  `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`.
- New source files must be added to `src/CMakeLists.txt` (alphabetical, before
  main.cpp). Component deps go in `idf_component_register` there.

Control cross-thread state contracts: `Control::m_State` is an acquire/release
atomic because the control task publishes it under `m_StateMutex` while UI and
other readers may sample it without that mutex. Keep compound transitions and
power-lock ordering under `m_StateMutex`; the atomic only removes the plain
read/write race. `Control::Target::m_Stopped` is also acquire/release atomic:
the target task publishes its terminal state before deleting itself, while
drain/reap predicates may observe it concurrently. The same explicit
acquire/release contract applies to `m_ConnectAbort`, `m_ConnectInProgress`,
and debug-only `m_SleepLockHeld`, whose readers cross task or snapshot
boundaries. The reconnect mode, backoff, attempt, and hint fields are also
independent acquire/release atomics for their cross-task reads and writes. They
do not provide group coherence, reset-wins, or a new request policy;
`m_ConnectFailCount` remains control-task-owned. `m_Heartbeat` is a relaxed
counter the control task bumps per loop pass and per backoff slice for the OTA
boot health check; it orders nothing and must not be used as a state flag. These are narrow
synchronization changes, not a claim that the Control state surface is
race-free; raw TSAN and firmware/hardware evidence remain required.
