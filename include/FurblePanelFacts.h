#ifndef FURBLE_PANELFACTS_H
#define FURBLE_PANELFACTS_H

#include <cstddef>
#include <cstdint>

/**
 * Pure facts for the panel controllers M5GFX 0.2.27 does not carry.
 *
 * Each controller has an M5GFX panel class in include/FurblePanel*.h. Those
 * classes need the board support library, so a host test cannot build them.
 * Everything a host test can check lives here instead: the init lists in
 * M5GFX's encoding, the native geometry, the rotations the controller can do
 * in hardware, the window offset rule of the base class each one derives
 * from, and the flush alignment the controller requires. The panel classes
 * return these tables and constants and add no other numbers, so the test and
 * the driver cannot describe different panels. See plans/402-panel-classes.md
 * and docs/components/{st7796,rm67162,co5300,uc8253}.md.
 *
 * Document keys, as listed on those pages:
 *   ST7796S-DS  Sitronix ST7796S V1.0, 2014/11
 *   RM67162-DS  Raydium RM67162 Data Sheet Rev 0.0, 2016/05/16
 *   CO5300-DS   CHIPONE CO5300 Datasheet V0.01, 2023
 *   UC8253-DS   UltraChip UC8253c_A0.6, 2020/10/13
 *   GDEQ-DS     Good Display GDEQ031T10 Specification V1.0, 2022/03/08
 * Vendor init sources, pinned:
 *   LGL  Xinyuan-LilyGO/LilyGoLib 1189726f8bd76e436ded757ac4e6136889c98740
 *   TDS3 Xinyuan-LilyGO/T-Display-S3-AMOLED edd133335c9f7c38d1e9be2d0eb67371f1f6428e
 *   WS   waveshareteam/ESP32-S3-Touch-AMOLED-1.75 54816190c194c3a9cf612f85063899c89b18a776
 */
namespace Furble {
namespace Panel {

/**
 * M5GFX's init-list encoding: command, argument count, arguments. An argument
 * count with this bit set is followed by one delay byte in milliseconds (255
 * means 500). `0xFF, 0xFF` ends the list. The panel classes static_assert that
 * this equals lgfx::Panel_Device::CMD_INIT_DELAY.
 */
constexpr uint8_t INIT_DELAY = 0x80;
constexpr uint8_t INIT_END = 0xFF;

/** One decoded init-list entry. */
struct InitCommand {
  uint8_t command;
  uint8_t argCount;
  const uint8_t *args;
  bool hasDelay;
  uint8_t delayMs;
};

/**
 * Decode the entry at `offset` of `list` (`length` bytes), writing it to
 * `out` and returning the offset of the next entry. Returns `length + 1` when
 * the entry runs past the end of the table, and `length` at the terminator.
 * The host test walks every table with this.
 */
constexpr size_t decodeInit(const uint8_t *list, size_t length, size_t offset, InitCommand &out) {
  if (offset + 1 >= length) {
    return length + 1;
  }
  const uint8_t command = list[offset];
  const uint8_t count = list[offset + 1];
  if (command == INIT_END && count == INIT_END) {
    return length;
  }
  const uint8_t args = static_cast<uint8_t>(count & ~INIT_DELAY);
  const bool delayed = (count & INIT_DELAY) != 0;
  size_t next = offset + 2 + args + (delayed ? 1 : 0);
  if (next > length) {
    return length + 1;
  }
  out.command = command;
  out.argCount = args;
  out.args = &list[offset + 2];
  out.hasDelay = delayed;
  out.delayMs = delayed ? list[offset + 2 + args] : 0;
  return next;
}

/** Native geometry, in the controller's own axes at rotation 0. */
struct Geometry {
  int32_t memoryWidth;
  int32_t memoryHeight;
  int32_t panelWidth;
  int32_t panelHeight;
  int32_t offsetX;
  int32_t offsetY;
};

/** The driven size and the address of logical (0, 0) at one rotation. */
struct Origin {
  int32_t width;
  int32_t height;
  int32_t colStart;
  int32_t rowStart;
};

/**
 * M5GFX's `Panel_LCD::setRotation()` with `offset_rotation` 0: odd rotations
 * swap the axes, and the offset is mirrored inside the memory on the rotations
 * whose MADCTL mirrors that axis (rotation 2 and 3 for columns, 1, 2, 4 and 7
 * for rows).
 */
constexpr Origin lcdOrigin(const Geometry &g, uint8_t rotation) {
  const uint8_t r = rotation & 7;
  const bool swap = (r & 1) != 0;
  const int32_t ox = swap ? g.offsetY : g.offsetX;
  const int32_t oy = swap ? g.offsetX : g.offsetY;
  const int32_t pw = swap ? g.panelHeight : g.panelWidth;
  const int32_t ph = swap ? g.panelWidth : g.panelHeight;
  const int32_t mw = swap ? g.memoryHeight : g.memoryWidth;
  const int32_t mh = swap ? g.memoryWidth : g.memoryHeight;
  const int32_t col = (r & 2) ? mw - (pw + ox) : ox;
  const int32_t row = ((1u << r) & 0x96u) ? mh - (ph + oy) : oy;
  return {pw, ph, col, row};
}

/**
 * M5GFX's `Panel_AMOLED::setRotation()`: odd rotations swap the axes and the
 * offset, and the offset is never mirrored.
 */
constexpr Origin amoledOrigin(const Geometry &g, uint8_t rotation) {
  const bool swap = (rotation & 1) != 0;
  return {swap ? g.panelHeight : g.panelWidth, swap ? g.panelWidth : g.panelHeight,
          swap ? g.offsetY : g.offsetX, swap ? g.offsetX : g.offsetY};
}

/** An inclusive window in logical coordinates. */
struct Window {
  int32_t x1;
  int32_t y1;
  int32_t x2;
  int32_t y2;
};

/** Round `value` down to a multiple of `step`, for value >= 0. */
constexpr int32_t alignDown(int32_t value, int32_t step) {
  return step <= 1 ? value : value - (value % step);
}

/**
 * Grow a window outward until its start and its width are multiples of
 * `xStep` and `yStep`. This is the rounder a board wires into LVGL's
 * invalidate event for a controller that refuses an odd window. The window
 * never grows past the driven size when that size is itself a multiple of the
 * step, which every row below satisfies (the host test checks it).
 */
constexpr Window alignOutward(const Window &w, int32_t xStep, int32_t yStep) {
  const int32_t x1 = alignDown(w.x1, xStep);
  const int32_t y1 = alignDown(w.y1, yStep);
  const int32_t x2 = xStep <= 1 ? w.x2 : alignDown(w.x2, xStep) + xStep - 1;
  const int32_t y2 = yStep <= 1 ? w.y2 : alignDown(w.y2, yStep) + yStep - 1;
  return {x1, y1, x2, y2};
}

/**
 * True when the controller window CASET/RASET would carry for `w` at `o`
 * meets a start and width multiple of the steps.
 */
constexpr bool controllerAligned(const Origin &o, const Window &w, int32_t xStep, int32_t yStep) {
  const int32_t xs = w.x1 + o.colStart;
  const int32_t ys = w.y1 + o.rowStart;
  const int32_t width = w.x2 - w.x1 + 1;
  const int32_t height = w.y2 - w.y1 + 1;
  return xs % xStep == 0 && width % xStep == 0 && ys % yStep == 0 && height % yStep == 0;
}

/**
 * Rotation support. Bit r (0 to 3) is set when the class can drive rotation r,
 * and ROTATION_FLIPS when it can also drive the flipped set (4 to 7).
 */
constexpr uint8_t ROTATION_FLIPS = 0x10;
constexpr uint8_t ROTATIONS_ALL = 0x0F | ROTATION_FLIPS;
constexpr uint8_t ROTATIONS_ZERO_ONLY = 0x01;

/**
 * The rotation a class is actually driven at for a requested `rotation`. A
 * flip the class does not support is dropped. An unsupported rotation falls
 * back to the other one on the same axis pair (1 to 0, 3 to 2) when that one
 * is supported, and to rotation 0 otherwise, which every class supports.
 */
constexpr uint8_t constrainRotation(uint8_t supported, uint8_t rotation) {
  const uint8_t base = rotation & 3;
  const uint8_t flip = ((rotation & 4) != 0 && (supported & ROTATION_FLIPS) != 0) ? 4 : 0;
  if ((supported >> base) & 1) {
    return static_cast<uint8_t>(base | flip);
  }
  if ((supported >> (base ^ 1)) & 1) {
    return static_cast<uint8_t>((base ^ 1) | flip);
  }
  return 0;
}

/** MIPI DCS MADCTL bits, as named in each controller's MADCTL table. */
constexpr uint8_t MAD_MY = 0x80;
constexpr uint8_t MAD_MX = 0x40;
constexpr uint8_t MAD_MV = 0x20;
constexpr uint8_t MAD_BGR = 0x08;

// --------------------------------------------------------------------------
// Sitronix ST7796S / ST7796U, as fitted to the LilyGO T-LoRa Pager.
// --------------------------------------------------------------------------

/**
 * 320x480 frame memory (ST7796S-DS page 1, "320RGB x 480"); the Pager's glass
 * shows 222 columns starting at column 49 (LGL variants/lilygo_tlora_pager/
 * pins_arduino.h `DISP_WIDTH 222`, src/LilyGo_LoRa_Pager.cpp rotation_config
 * offset 49). (320 - 222) / 2 = 49, so the window sits centred in the memory
 * and a column mirror leaves it where it was.
 */
constexpr Geometry ST7796_PAGER = {320, 480, 222, 480, 49, 0};

/**
 * MADCTL per rotation, without the RGB/BGR bit (M5GFX adds it from
 * `rgb_order`). The vendor table (LGL src/LilyGo_LoRa_Pager.cpp
 * rotation_config) is 0xE8, 0x48, 0x28, 0x88 for its rotations 0 to 3, which is
 * M5GFX's standard sequence with MX inverted: the glass is mounted column
 * mirrored relative to the controller default. The rows here keep M5GFX's
 * order (0 portrait, 1 the next quarter turn) so odd rotations are the swapped
 * ones `Panel_LCD::setRotation()` sizes, and rows 4 to 7 are the flipped set
 * with the same inversion. ST7796S-DS section 9.2.28 MADCTL, page 183, names
 * MY, MX, MV, ML, RGB and MH.
 */
constexpr uint8_t ST7796_PAGER_MADCTL[8] = {
    MAD_MX,                    // 0: vendor rotation 1, 222x480 portrait
    MAD_MV,                    // 1: vendor rotation 2, 480x222
    MAD_MY,                    // 2: vendor rotation 3, 222x480
    MAD_MY | MAD_MX | MAD_MV,  // 3: vendor rotation 0, 480x222
    MAD_MY | MAD_MX,           // 4 to 7: the flipped set
    MAD_MX | MAD_MV,
    0,
    MAD_MY | MAD_MV,
};

/** The vendor sets BGR (0x08) in every MADCTL value, so M5GFX `rgb_order` is false. */
constexpr bool ST7796_PAGER_BGR = true;
/** The vendor init ends with INVON (21h), so the M5GFX `invert` default is true. */
constexpr bool ST7796_PAGER_INVERT = true;

/**
 * Serial clock limits. ST7796S-DS section 7.4.3, page 54: TSCYCW 66 ns min
 * for a write, TSCYCR 150 ns for a read. The vendor writes at 80 MHz
 * (LGL src/display/LilyGoDispInterface.h `CONFIG_ARDUINO_SPI_MAX_FREQ 80`),
 * five times the documented write limit; which one a board uses is the board
 * PR's choice and is UNVERIFIED on hardware.
 */
constexpr uint32_t ST7796_WRITE_HZ_DATASHEET = 15000000;
constexpr uint32_t ST7796_READ_HZ_DATASHEET = 6000000;
constexpr uint32_t ST7796_WRITE_HZ_VENDOR = 80000000;

/**
 * The Pager init list, LGL src/LilyGo_LoRa_Pager.cpp st7796_init_list, in the
 * vendor's order. The vendor's 0x80 length flag means a 120 ms wait after the
 * command (LGL src/display/LilyGoDispInterface.cpp LilyGoDispArduinoSPI::init).
 * The vendor sends 15 bytes for E0 and E1 (length 0x0F with a zero-filled
 * 15th byte); the datasheet lists 14 parameters, so 14 are sent here.
 */
// clang-format off
constexpr uint8_t ST7796_PAGER_INIT[] = {
    // SWRESET, ST7796S-DS 9.2.2 p141: 5 ms before the next command, 120 ms
    // before SLPOUT when sent in Sleep In (p142).
    0x01, 0 | INIT_DELAY, 120,
    // SLPOUT, 9.2.13 p160: 5 ms before the next command, 120 ms before SLPIN.
    0x11, 0 | INIT_DELAY, 120,
    // CSCON, 9.3.23 p239: C3h enables command 2 part I, 96h part II. The vendor
    // writes C3h twice.
    0xF0, 1, 0xC3,
    0xF0, 1, 0xC3,
    0xF0, 1, 0x96,
    // MADCTL, 9.2.28 p183: the vendor's portrait value. setRotation() rewrites it.
    0x36, 1, 0x48,
    // COLMOD, 9.2.32 p190: 0x55 is 16 bits per pixel on both interfaces.
    0x3A, 1, 0x55,
    // DIC, 9.3.5 p216: DINV 01 is 1-dot inversion (the reset default).
    0xB4, 1, 0x01,
    // DFC, 9.3.7 p218: 80h 02h 3Bh are the datasheet defaults (SS = 0, S1 to
    // S960). Upstream LovyanGFX sends 22h as the second byte (SS = 1).
    0xB6, 3, 0x80, 0x02, 0x3B,
    // DOCA, 9.3.22 p237 and p238: source equalising and gate timing.
    0xE8, 8, 0x40, 0x8A, 0x00, 0x00, 0x29, 0x19, 0xA5, 0x33,
    // PWR2, 9.3.10 p224: VRH.
    0xC1, 1, 0x06,
    // PWR3, 9.3.11 p227: source and gamma driving current.
    0xC2, 1, 0xA7,
    // VCMPCTL, 9.3.12 p227, then the vendor's 120 ms.
    0xC5, 1 | INIT_DELAY, 0x18, 120,
    // PGC, 9.3.18 p233 to p234: 14 positive gamma parameters.
    0xE0, 14, 0xF0, 0x09, 0x0B, 0x06, 0x04, 0x15, 0x2F, 0x54, 0x42, 0x3C, 0x17, 0x14, 0x18, 0x1B,
    // NGC, 9.3.19 p235: 14 negative gamma parameters, then 120 ms.
    0xE1, 14 | INIT_DELAY, 0xE0, 0x09, 0x0B, 0x06, 0x04, 0x03, 0x2B, 0x43, 0x42, 0x3B, 0x16, 0x14,
    0x17, 0x1B, 120,
    // CSCON, 9.3.23 p239: 3Ch and 69h disable command 2, then 120 ms.
    0xF0, 1, 0x3C,
    0xF0, 1 | INIT_DELAY, 0x69, 120,
    // INVON, 9.2.17 p166. LGFX_Device::init_impl() rewrites it from `invert`.
    0x21, 0,
    // DISPON, 9.2.19 p169.
    0x29, 0,
    INIT_END, INIT_END,
};
// clang-format on

// --------------------------------------------------------------------------
// Raydium RM67162, as fitted to the LilyGO T-Display S3 AMOLED.
// --------------------------------------------------------------------------

/**
 * 240x536 (TDS3 examples/factory/pins_config.h `TFT_WIDTH 240`,
 * `TFT_HEIGHT 536`). RM67162-DS section 2, page 7, lists 480x480 GRAM and a
 * set of resolutions that does not include 240x536; the vendor drives 536 rows
 * at no offset, so the panel's row count is a vendor fact, UNVERIFIED against
 * the datasheet.
 */
constexpr Geometry RM67162_TDS3 = {240, 536, 240, 536, 0, 0};

/**
 * RM67162-DS MADCTR (36h), page 85, has MY, MX and MV, so all four rotations
 * are hardware rotations. The page's comment column says MV 0 is the exchange
 * and 1 is normal, which is the reverse of MIPI DCS; the vendor's own landscape
 * is MX | MV (TDS3 examples/factory/rm67162.cpp lcd_setRotation), the same
 * value `Panel_AMOLED::update_madctl()` writes for rotation 1, so the code
 * follows the vendor and the datasheet comment is recorded as a conflict.
 */
constexpr uint8_t RM67162_ROTATIONS = ROTATIONS_ALL;

/**
 * CASET and RASET: the start and the width must both be divisible by 2
 * (RM67162-DS page 68 and page 70). `Panel_AMOLED::setWindow()` checks the
 * columns only, so the rows are the caller's job.
 */
constexpr int32_t RM67162_ALIGN_X = 2;
constexpr int32_t RM67162_ALIGN_Y = 2;

/**
 * RM67162-DS section 7.6.1 page 132 tabulates the 3-wire SPI only: TSCYC
 * 20 ns write, 300 ns read. No quad SPI timing is given. The vendor runs the
 * quad bus at 75 MHz (TDS3 examples/factory/pins_config.h `SPI_FREQUENCY`).
 */
constexpr uint32_t RM67162_WRITE_HZ_DATASHEET = 50000000;
constexpr uint32_t RM67162_WRITE_HZ_VENDOR = 75000000;

/**
 * COLMOD (3Ah) for a pixel width, RM67162-DS page 90: the parameter is
 * 0, 1, 1, 1, 0 then IFPF[2:0] (default 77h), and IFPF 101, 110 and 111 are 16,
 * 18 and 24 bits. Returns 0 for a width the interface does not take. The
 * vendor's quad-SPI list writes 55h and its SPI list 75h; 75h is the documented
 * pattern. `Panel_AMOLED::setColorDepth()` writes 55h, so the class overrides it.
 */
constexpr uint8_t rm67162Colmod(int bits) {
  return bits == 16 ? 0x75 : bits == 18 ? 0x76 : bits == 24 ? 0x77 : 0;
}

/** Reset: RM67162-DS section 7.6.3 page 136, tRESW 10 us min, 120 ms complete. */
constexpr uint32_t RM67162_RESET_LOW_US = 10;
constexpr uint32_t RM67162_RESET_COMPLETE_MS = 120;

/**
 * The vendor's quad-SPI init (TDS3 examples/factory/rm67162.cpp
 * rm67162_qspi_init, 0x80 meaning a 120 ms wait), with the page switch to the
 * user command set added first. Upstream LovyanGFX's Panel_RM67162 also writes
 * OVSS trims on manufacturer pages 5 and 1; the vendor's factory firmware does
 * not, and neither does this list.
 */
// clang-format off
constexpr uint8_t RM67162_INIT[] = {
    // CMD Mode Switch (FEh), RM67162-DS page 122: 00h selects the user command
    // set. It is the reset default; it is written in case an earlier session
    // left a manufacturer page selected.
    0xFE, 1, 0x00,
    // SLPOUT (11h), page 56: 5 ms before the next command, 120 ms before SLPIN.
    0x11, 0 | INIT_DELAY, 120,
    // COLMOD (3Ah), page 90: 0, 111, 0, then IFPF; IFPF 101 is 16 bits per pixel.
    0x3A, 1, 0x75,
    // WRDISBV (51h), page 99: dark while the display turns on.
    0x51, 1, 0x00,
    // DISPON (29h), page 67, then the vendor's 120 ms.
    0x29, 0 | INIT_DELAY, 120,
    // WRDISBV: the vendor's level. The device's setBrightness() replaces it.
    0x51, 1, 0xD0,
    INIT_END, INIT_END,
};
// clang-format on

// --------------------------------------------------------------------------
// CHIPONE CO5300, as fitted to the Waveshare ESP32-S3-Touch-AMOLED-1.75.
// --------------------------------------------------------------------------

/**
 * A 466x466 round panel at column offset 6, row offset 0 (WS
 * examples/arduino/01_HelloWorld/01_HelloWorld.ino:10-11,
 * `Arduino_CO5300(bus, LCD_RESET, 0, 466, 466, 6, 0, 0, 0)`). The memory is
 * 480 sources by 480 gates (CO5300-DS page 6), and 6 + 466 = 472 fits it.
 */
constexpr Geometry CO5300_466 = {480, 480, 466, 466, 6, 0};

/**
 * CO5300-DS section 7.5.29 MADCTL, page 172: the parameter is MY, MX, -, -,
 * RGB, -, -, -. There is no row/column exchange, so rotations 1 and 3 do not
 * exist in hardware (`Panel_AMOLED::update_madctl()` writes 0x60 for rotation
 * 1, which this controller reads as MX alone). Rotation 2 does exist, but MY
 * and MX mirror the whole 480x480 memory while `Panel_AMOLED::setRotation()`
 * never mirrors the offset, and this glass is not centred: rotation 2 would
 * need column 8 and row 14 (`CO5300_466_MIRROR_COL`, `_ROW`) where the base
 * class keeps 6 and 0. Waveshare never drives it (its second offset pair is
 * 0, 0). So the class drives rotation 0 only until a bench confirms them.
 */
constexpr uint8_t CO5300_ROTATIONS = ROTATIONS_ZERO_ONLY;

/** The window start rotation 2 would need: memory minus glass minus offset. UNVERIFIED. */
constexpr int32_t CO5300_466_MIRROR_COL = 480 - 466 - 6;
constexpr int32_t CO5300_466_MIRROR_ROW = 480 - 466 - 0;

/** CASET (7.5.21 p159) and RASET (7.5.22 p161): start and width divisible by 2. */
constexpr int32_t CO5300_ALIGN_X = 2;
constexpr int32_t CO5300_ALIGN_Y = 2;

/**
 * CO5300-DS section 6.4.1 page 107: TSCYC 20 ns write, 100 ns read, and note 3
 * caps quad-SPI transfers of RGB888, RGB666 and RGB555 at 50 MHz.
 */
constexpr uint32_t CO5300_WRITE_HZ_DATASHEET = 50000000;

/** Reset: CO5300-DS section 6.6 page 116, tRESW 10 us min, 120 ms complete. */
constexpr uint32_t CO5300_RESET_LOW_US = 10;
constexpr uint32_t CO5300_RESET_COMPLETE_MS = 120;

/**
 * The Waveshare init (WS examples/arduino/libraries/GFX_Library_for_Arduino/
 * src/display/Arduino_CO5300.h co5300_init_operations), in the vendor's order.
 * Unlike M5GFX's Panel_CO5300 list it programs no window: the T-Watch Ultra's
 * 22..431 columns would be wrong here, and `Panel_AMOLED::setWindow()` sends
 * CASET and RASET before every write.
 */
// clang-format off
constexpr uint8_t CO5300_466_INIT[] = {
    // SLPOUT, 7.5.12 p145, then the vendor's CO5300_SLPOUT_DELAY of 120 ms.
    0x11, 0 | INIT_DELAY, 120,
    // CMD page switch (FEh), 7.5.61 p220: 00h is the user command set.
    0xFE, 1, 0x00,
    // SetSPIMode (C4h), 7.5.57 p216: the vendor's 80h.
    0xC4, 1, 0x80,
    // COLMOD (3Ah), 7.5.32 p176: 0x55 is 16 bits per pixel.
    0x3A, 1, 0x55,
    // WRCTRLD (53h), 7.5.40 p186: 20h sets the brightness control block on.
    0x53, 1, 0x20,
    // WRHBMDISBV (63h), 7.5.46 p196: the high brightness mode ceiling.
    0x63, 1, 0xFF,
    // DISPON (29h), 7.5.20 p157.
    0x29, 0,
    // WRDISBV (51h), 7.5.38 p184: the vendor's level; setBrightness() replaces it.
    0x51, 1, 0xD0,
    // WRIMGEHCCTR (58h), 7.5.44 p192: colour enhancement off, then 10 ms.
    0x58, 1 | INIT_DELAY, 0x00, 10,
    INIT_END, INIT_END,
};
// clang-format on

// --------------------------------------------------------------------------
// UltraChip UC8253 on the Good Display GDEQ031T10, as fitted to the LilyGO
// T-Deck Pro.
// --------------------------------------------------------------------------

/**
 * 240 sources by 320 gates (GDEQ-DS section 1.3 page 5, "320(V) x 240(H)",
 * driver IC UC8253). One bit per pixel.
 */
constexpr Geometry UC8253_GDEQ031T10 = {240, 320, 240, 320, 0, 0};

/**
 * The frame lives in a host buffer (M5GFX Panel_HasBuffer), so every rotation
 * is a software rotation of that buffer and the controller never sees one.
 */
constexpr uint8_t UC8253_ROTATIONS = ROTATIONS_ALL;

/**
 * PTL (90h), UC8253-DS page 37: the horizontal start and end are channel
 * banks, HRST[7:3] and HRED[7:3], so a partial window covers whole bytes of
 * eight pixels. Rows are single lines.
 */
constexpr int32_t UC8253_ALIGN_X = 8;
constexpr int32_t UC8253_ALIGN_Y = 1;

/**
 * Serial clock: GDEQ-DS section 3.5 page 15, 4-SPI TSCYCW 100 ns min write,
 * 150 ns read. UC8253-DS page 60 tabulates the 3-wire interface at 170 ns.
 * The board is 4-wire (BS1 low), so the module figure applies.
 */
constexpr uint32_t UC8253_WRITE_HZ_DATASHEET = 10000000;

/**
 * Refresh times at 25 C, GDEQ-DS section 3.2 page 12: full 3 s, fast 1 s,
 * partial 0.4 s, all typical. A command sent while BUSY_N is low is ignored
 * (UC8253-DS page 46), so the driver waits for BUSY_N, bounded at twice the
 * full refresh. Neither document gives a refresh time away from 25 C, although
 * the module operates from 0 to 50 C (GDEQ-DS section 1.2) and the controller
 * senses temperature before each power on (UC8253-DS page 15, TS_AUTO). The
 * bound is UNVERIFIED at the cold end; a wait that expires is logged and counted.
 */
constexpr uint32_t UC8253_FULL_REFRESH_MS = 3000;
constexpr uint32_t UC8253_BUSY_TIMEOUT_MS = 2 * UC8253_FULL_REFRESH_MS;

/**
 * PSR (00h) first byte, UC8253-DS page 14: RES 00 (TRES overrides it), REG 0
 * (LUT from OTP), KW/R 1 (black and white with NEW and OLD data), UD 1, SHL 1,
 * SHD_N 1, RST_N 1. The GDEQ-DS flow on page 16 writes 0Fh, which is the KWR
 * mode where DTM2 is red data; the OLD/NEW transfer the driver uses needs KW.
 */
constexpr uint8_t UC8253_PSR_KW = 0x1F;
/** The same byte with RST_N 0: a soft reset, at least 50 us with BUSY_N low (page 14). */
constexpr uint8_t UC8253_PSR_SOFT_RESET = 0x1E;
/** PSR second byte, page 14 and 15: TS_AUTO, TIEG and VC_LUTZ, the defaults. */
constexpr uint8_t UC8253_PSR2 = 0x0D;

/**
 * CDI (50h), UC8253-DS pages 29 and 30: VBD 11, DDX 01, CDI 0111 (10 hsync)
 * is the reset value D7h. DDX 00 inverts the data. DDX[1] = 1 drops the OLD
 * data (KW mode "without NEW/OLD"), which is what a power-down writes.
 */
constexpr uint8_t UC8253_CDI_NORMAL = 0xD7;
constexpr uint8_t UC8253_CDI_INVERT = 0xC7;
constexpr uint8_t UC8253_CDI_NEW_ONLY = 0xF7;
constexpr uint8_t UC8253_CDI_NEW_ONLY_INVERT = 0xE7;

/** TRES (61h) bytes for a width and height, UC8253-DS page 32. */
constexpr uint8_t tresHorizontal(int32_t width) {
  return static_cast<uint8_t>(width & 0xF8);
}
constexpr uint8_t tresVerticalHigh(int32_t height) {
  return static_cast<uint8_t>((height >> 8) & 0x01);
}
constexpr uint8_t tresVerticalLow(int32_t height) {
  return static_cast<uint8_t>(height & 0xFF);
}

/**
 * PTL (90h) horizontal bytes, UC8253-DS page 37: HRST[7:3] with 000 and
 * HRED[7:3] with 111 in the low bits.
 */
constexpr uint8_t ptlStart(int32_t x) {
  return static_cast<uint8_t>(x & 0xF8);
}
constexpr uint8_t ptlEnd(int32_t x) {
  return static_cast<uint8_t>((x & 0xF8) | 0x07);
}

/**
 * A partial window in the controller's own coordinates: whole banks of eight
 * columns (`xs` a bank start, `xe` a bank end) and rows `ys` to `ye`.
 */
struct PtlWindow {
  int32_t xs;
  int32_t xe;
  int32_t ys;
  int32_t ye;
};

/**
 * The PTL window covering native columns `left` to `right` and rows `top` to
 * `bottom` on a `width` by `height` panel. PTL requires HRED greater than HRST
 * and VRED greater than VRST (UC8253-DS page 37), so a window one bank wide or
 * one row tall is widened by one bank or row, inward at the panel's far edge.
 * The extra pixels are sent from the frame buffer, which already holds what
 * the panel shows there. Needs a panel at least two banks wide and two rows tall.
 */
constexpr PtlWindow ptlWindow(int32_t left,
                              int32_t top,
                              int32_t right,
                              int32_t bottom,
                              int32_t width,
                              int32_t height) {
  const int32_t l = left < 0 ? 0 : left;
  const int32_t t = top < 0 ? 0 : top;
  const int32_t r = right > width - 1 ? width - 1 : right;
  const int32_t b = bottom > height - 1 ? height - 1 : bottom;
  const int32_t lastBank = (width - 1) >> 3;
  int32_t bs = l >> 3;
  int32_t be = r >> 3;
  if (be <= bs) {
    if (bs < lastBank) {
      be = bs + 1;
    } else {
      bs = be - 1;
    }
  }
  int32_t ys = t;
  int32_t ye = b;
  if (ye <= ys) {
    if (ys < height - 1) {
      ye = ys + 1;
    } else {
      ys = ye - 1;
    }
  }
  return {bs << 3, (be << 3) | 7, ys, ye};
}

/** The seven PTL parameter bytes for a window, UC8253-DS page 37. PT_SCAN is 1. */
struct PtlBytes {
  uint8_t b[7];
};
constexpr PtlBytes ptlBytes(const PtlWindow &w) {
  return {
      {ptlStart(w.xs), ptlEnd(w.xe), static_cast<uint8_t>((w.ys >> 8) & 0x01),
       static_cast<uint8_t>(w.ys & 0xFF), static_cast<uint8_t>((w.ye >> 8) & 0x01),
       static_cast<uint8_t>(w.ye & 0xFF), 0x01}
  };
}

/**
 * The CDI byte for the driver's state: `newOnly` while powering down (KW mode
 * without OLD data), `inverted` when the image polarity is flipped.
 */
constexpr uint8_t uc8253Cdi(bool newOnly, bool inverted) {
  if (newOnly) {
    return inverted ? UC8253_CDI_NEW_ONLY_INVERT : UC8253_CDI_NEW_ONLY;
  }
  return inverted ? UC8253_CDI_INVERT : UC8253_CDI_NORMAL;
}

/**
 * Map a logical window at M5GFX internal rotation `r` (0 to 7) to the native
 * buffer, as `Panel_HasBuffer::_rotate_pos()` maps one pixel: odd rotations
 * swap the axes, rotations 1, 2, 6 and 7 mirror the columns, and 2, 3, 4 and 7
 * the rows. The result is ordered, x1 <= x2 and y1 <= y2.
 */
constexpr Window rotateToNative(uint8_t r,
                                int32_t panelWidth,
                                int32_t panelHeight,
                                const Window &w) {
  int32_t xs = w.x1;
  int32_t ys = w.y1;
  int32_t xe = w.x2;
  int32_t ye = w.y2;
  const uint8_t rot = r & 7;
  if (rot & 1) {
    const int32_t t1 = xs;
    xs = ys;
    ys = t1;
    const int32_t t2 = xe;
    xe = ye;
    ye = t2;
  }
  const uint32_t rb = 1u << rot;
  if (rb & 0xC6u) {
    const int32_t a = panelWidth - 1 - xe;
    const int32_t b = panelWidth - 1 - xs;
    xs = a;
    xe = b;
  }
  if (rb & 0x9Cu) {
    const int32_t a = panelHeight - 1 - ye;
    const int32_t b = panelHeight - 1 - ys;
    ys = a;
    ye = b;
  }
  return {xs, ys, xe, ye};
}

/**
 * Reset pulse for a board that wires RST_N: low at least 50 us (UC8253-DS
 * page 6), then more than 1 ms before the first command (GDEQ-DS section 3.6.2
 * note 4, page 17).
 */
constexpr uint32_t UC8253_RESET_LOW_MS = 1;
constexpr uint32_t UC8253_RESET_SETTLE_MS = 2;

/**
 * The init sequence, in the order of the module flow, GDEQ-DS section 3.6.1
 * page 16: reset, power on, wait for BUSY_N, panel setting, resolution, VCOM
 * and data interval. It is three lists because the driver waits on BUSY_N,
 * bounded, after each one; M5GFX's list format can only wait a fixed time.
 * No reset line reaches the panel on the T-Deck Pro
 * (T-Deck-Pro 53bcfa593b1df064894a8efc5a7e15e4524b09d2
 * examples/factory/utilities.h `BOARD_EPD_RST -1`), so the first list is the
 * PSR soft reset. The flow's booster soft start step names no value, so BTST
 * keeps its reset value 17h, 17h, 17h (UC8253-DS page 19).
 */
// clang-format off
constexpr uint8_t UC8253_INIT_RESET[] = {
    // PSR with RST_N 0: soft reset, at least 50 us with BUSY_N low (page 14).
    0x00, 2 | INIT_DELAY, UC8253_PSR_SOFT_RESET, UC8253_PSR2, 1,
    INIT_END, INIT_END,
};
constexpr uint8_t UC8253_INIT_POWER[] = {
    // PON, page 19: BUSY_N returns high when every rail is up.
    0x04, 0,
    INIT_END, INIT_END,
};
constexpr uint8_t UC8253_INIT_PANEL[] = {
    // PSR: KW mode, OTP LUT, scan up, shift right, booster on (page 14).
    0x00, 2, UC8253_PSR_KW, UC8253_PSR2,
    // TRES, page 32: 240 sources by 320 gates.
    0x61, 3, tresHorizontal(240), tresVerticalHigh(320), tresVerticalLow(320),
    // CDI, pages 29 and 30. setInvert() rewrites it.
    0x50, 1, UC8253_CDI_NORMAL,
    INIT_END, INIT_END,
};
// clang-format on

}  // namespace Panel
}  // namespace Furble

#endif  // FURBLE_PANELFACTS_H
