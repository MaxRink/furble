#ifndef FURBLE_BOARD_CAPS_H
#define FURBLE_BOARD_CAPS_H

/**
 * Hardware capabilities derived from the board identity macros.
 *
 * platformio.ini, the simulator and the host test targets set one board
 * identity macro such as FURBLE_M5STICKS3. Code that depends on what the
 * hardware has asks for the capability here instead of naming a board, so a
 * new board with the same part only needs a line in this file.
 *
 * Every macro is defined to 0 or 1. Test it with `#if`, never `#ifdef` or
 * `defined()`, and include this header directly in every file that uses one.
 * tools/check_coupling_ratchet.py enforces both rules, because a missing
 * include would silently evaluate the macro as 0.
 *
 * The settings enum and its switch tables keep the board macro: the settings
 * contract scanner checks each board-conditional setting against the host
 * test target that defines that board macro.
 */

// The M5PM1 PMIC: hardware watchdog, power button, status LED, IMU wake
// latch, download recovery lock, timed wake and the speaker amplifier enable.
#if defined(FURBLE_M5STICKS3)
#define FURBLE_HAS_M5PM1 1
#else
#define FURBLE_HAS_M5PM1 0
#endif

// The GPS burst holds a NO_LIGHT_SLEEP lock, which makes sleep while
// connected safe for the GPS UART. See plans/98 and FurbleBatterySaver.h.
#if defined(FURBLE_M5STICKS3)
#define FURBLE_HAS_GPS_BURST_LOCK 1
#else
#define FURBLE_HAS_GPS_BURST_LOCK 0
#endif

// A board image built for one LilyGO product.
//
// M5Unified does not detect these boards, so the profile row comes from the
// build macro (Board::compiledProfile()), the panel is Furble's own
// lgfx::LGFX_Device (include/FurbleDisplay.h) and the input devices are
// Furble's own (include/FurbleLilyGo.h). The LilyGO facts for the family live
// in include/FurbleLilyGo.h; a new LilyGO board adds a row there and one arm
// here. See plans/387-lilygo-family-port.md.
#if defined(FURBLE_LILYGO_TDECK) || defined(FURBLE_LILYGO_TWATCH_ULTRA)
#define FURBLE_LILYGO_BOARD 1
#else
#define FURBLE_LILYGO_BOARD 0
#endif

// The console runs on the ESP32-S3 USB Serial/JTAG port, not on UART0. Every
// LilyGO board here is an ESP32-S3 with the native USB port, and so is the
// CoreS3: its schematic routes the USB-C data pair to GPIO19/20 through 22 ohm
// resistors, with no USB-UART bridge (plans/393-cores3-port.md).
#if defined(FURBLE_M5STICKS3) || FURBLE_LILYGO_BOARD || defined(FURBLE_USB_CONSOLE) \
    || defined(FURBLE_LILYGO_TBEAM_SUPREME) || defined(FURBLE_M5STACK_CORES3)
#define FURBLE_HAS_USB_SERIAL_JTAG_CONSOLE 1
#else
#define FURBLE_HAS_USB_SERIAL_JTAG_CONSOLE 0
#endif

// An SD card slot. The StickC family has none. Where the card is wired is the
// board row's `sd` column: the panel's SPI bus on the M5 boards and the T-Deck,
// its own SPI host and pins on the T-Watch Ultra and the T-Beam Supreme.
#if defined(FURBLE_M5STICKC) || defined(FURBLE_M5STICKC_PLUS)
#define FURBLE_HAS_SD 0
#else
#define FURBLE_HAS_SD 1
#endif

// Software-readable VBUS. The Waveshare ESP32-S3-ETH exposes none, and neither
// LilyGO board here wires a charger status input to the SoC: the T-Deck's
// charger drives a charge LED and the T-Watch Ultra's AXP2101 reports charging
// over I2C, which this port does not read yet. A zero column keeps M5Unified's
// undriven judgement out of the battery display.
#if defined(FURBLE_WAVESHARE_S3_ETH) || FURBLE_LILYGO_BOARD || defined(FURBLE_LILYGO_TBEAM_SUPREME)
#define FURBLE_HAS_VBUS_SENSE 0
#else
#define FURBLE_HAS_VBUS_SENSE 1
#endif

// An internal I2C bus with devices M5Unified can identify. The Waveshare has
// none: the pins M5Unified would use for one are the camera header and W5500
// pins, so opening In_I2C there manufactures bus traffic on a pin that is not
// a bus. Neither LilyGO image opens M5Unified's In_I2C: the T-Deck keyboard and
// the T-Watch Ultra PMIC/expander sit on their own buses, driven here.
#if defined(FURBLE_WAVESHARE_S3_ETH) || FURBLE_LILYGO_BOARD || defined(FURBLE_LILYGO_TBEAM_SUPREME)
#define FURBLE_HAS_INTERNAL_I2C 0
#else
#define FURBLE_HAS_INTERNAL_I2C 1
#endif

// Panel classes. At most one is 1. Headless profiles have none.
#if defined(FURBLE_M5STICKC)
#define FURBLE_PANEL_80X160 1
#else
#define FURBLE_PANEL_80X160 0
#endif

#if defined(FURBLE_M5STICKC_PLUS) || defined(FURBLE_M5STICKS3)
#define FURBLE_PANEL_135X240 1
#else
#define FURBLE_PANEL_135X240 0
#endif

// A 320x240 landscape panel. The Core family, the CoreS3 included, reaches it
// through M5Unified and the T-Deck reaches it through its own lgfx device, but
// the UI layout tier is the same, which is why the T-Deck port reuses the
// densest existing layout.
#if defined(FURBLE_M5COREX) || defined(FURBLE_LILYGO_TDECK)
#define FURBLE_PANEL_320X240 1
#else
#define FURBLE_PANEL_320X240 0
#endif

// A 410x502 portrait AMOLED, the T-Watch Ultra's CO5300 at its native rotation
// (the part cannot exchange rows and columns, see include/FurbleLilyGo.h). It is
// not narrow and it is not the 320x240 Core tier, so the UI takes its wide
// defaults; the tier exists so a later layout pass can address it without
// another board macro.
#if defined(FURBLE_LILYGO_TWATCH_ULTRA)
#define FURBLE_PANEL_410X502 1
#else
#define FURBLE_PANEL_410X502 0
#endif

// A panel controller that writes columns and rows in pairs: every window must
// start on an even column and row and span an even width and height, and M5GFX
// drops a draw that is not, without an error. The CO5300 (datasheet V0.01,
// 7.5.21 CASET p. 159 and 7.5.22 RASET p. 161; M5GFX Panel_AMOLED::setWindow).
// The UI rounds every LVGL area to pairs and the boot screen draws through a
// full-frame canvas on such a panel.
#if defined(FURBLE_LILYGO_TWATCH_ULTRA)
#define FURBLE_PANEL_PAIRED_WINDOW 1
#else
#define FURBLE_PANEL_PAIRED_WINDOW 0
#endif

// The AXP2101 through lib/hal and its RegisterBus adapter, instead of the board
// support library's own path. The T-Beam image also builds its panel here, so
// it shares the LilyGO display path without being a LilyGO-PMIC board.
#if defined(FURBLE_LILYGO_TBEAM_SUPREME)
#define FURBLE_HAS_AXP2101_HAL 1
#else
#define FURBLE_HAS_AXP2101_HAL 0
#endif

// A 128x64 1-bit OLED. M5GFX drives it with lgfx::Panel_SH110x over I2C; there
// is no backlight and brightness is a contrast command, and 24 pixel icons are
// what fits four rows. See plans/390-tbeam-supreme-port.md.
#if defined(FURBLE_LILYGO_TBEAM_SUPREME)
#define FURBLE_PANEL_128X64 1
#else
#define FURBLE_PANEL_128X64 0
#endif

// Panel controller drivers that M5GFX 0.2.27 does not carry, one macro per
// controller: an ST7796 over SPI, an RM67162 or a 466x466 CO5300 over quad
// SPI, and a UC8253 e-paper. They are driver capabilities, not layout tiers,
// so a board that sets one still picks one FURBLE_PANEL_ class above. No board
// selects one yet (plans/402-panel-classes.md); the board PR that wires a panel
// adds its identity macro here. FURBLE_COMPILE_PANEL_DRIVERS turns all four on
// for the compile-only check and is set by no environment.
#if defined(FURBLE_COMPILE_PANEL_DRIVERS)
#define FURBLE_HAS_PANEL_ST7796 1
#define FURBLE_HAS_PANEL_RM67162 1
#define FURBLE_HAS_PANEL_CO5300_466 1
#define FURBLE_HAS_PANEL_UC8253 1
#else
#define FURBLE_HAS_PANEL_ST7796 0
#define FURBLE_HAS_PANEL_RM67162 0
#define FURBLE_HAS_PANEL_CO5300_466 0
#define FURBLE_HAS_PANEL_UC8253 0
#endif

// The image draws through a panel device of its own (src/FurbleDisplay.cpp)
// instead of M5Unified's M5.Display, because M5Unified detects nothing it can
// drive. Every display call site keys on this one capability: the UI, the boot
// screen, the SD service and the platform.
#define FURBLE_HAS_OWN_PANEL (FURBLE_LILYGO_BOARD || FURBLE_PANEL_128X64)

// A portrait Stick panel, 80 or 135 pixels wide, or the T-Beam's 128x64 OLED.
#define FURBLE_PANEL_NARROW (FURBLE_PANEL_80X160 || FURBLE_PANEL_135X240 || FURBLE_PANEL_128X64)

// Any panel with room for the wide layouts. At most one large class is 1.
#define FURBLE_PANEL_LARGE (FURBLE_PANEL_320X240 || FURBLE_PANEL_410X502)

#endif
