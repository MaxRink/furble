#ifndef FURBLE_HAL_TCA8418_H
#define FURBLE_HAL_TCA8418_H

#include <cstdint>

#include "HalBus.h"

/*
 * Texas Instruments TCA8418 keypad scan IC, matrix scan and event FIFO.
 *
 * Source: TI "TCA8418 I2C Controlled Keypad Scan IC With Integrated ESD
 * Protection", SCPS215G, September 2009, revised June 2018. Section numbers
 * below refer to that document. The register map is Table 9 (section 8.6.2,
 * pages 25 to 28); its default value in every register is 0.
 *
 * Every access is a single byte. The CFG AI bit (auto-increment, Table 11)
 * stays 0, and KEY_EVENT_A is read one byte per event because each read pops
 * the FIFO (section 8.6.2.4).
 *
 * Unused pins. A row or column left out of the matrix stays a GPIO input with
 * its internal pull-up, no FIFO event and no interrupt: KP_GPIO, GPIO_DIR,
 * GPI_EM, GPIO_INT_EN and GPIO_PULL all reset to 0 (Table 9, sections
 * 8.6.2.10 to 8.6.2.16). begin() writes only the matrix and the configuration,
 * so it relies on those defaults. They hold after power-on reset or a RESET
 * pulse (tW 120 us, section 6.7); a board that shares the part with other
 * firmware pulses RESET before begin().
 *
 * Overflow. CFG sets OVR_FLOW_M and OVR_FLOW_IEN together: the overflow
 * erratum (section 8.6.4.1) says the overflow interrupt needs both bits, so
 * IEN alone would leave Batch::overflow unreachable. With OVR_FLOW_M set the
 * FIFO keeps the newest ten events and drops the oldest (Table 6). Either way
 * events are lost, so an overflow tells the caller that its key state is no
 * longer known; the safe response is to treat every key as released.
 *
 * Interrupt. INT is open drain and active low with no polarity bit (section
 * 8.3.5). INT_CFG stays 0, so INT remains asserted while events are pending
 * (Table 11), which suits a level-triggered GPIO. read() drains the FIFO and
 * then clears the two status bits it decodes; K_INT does not clear while the
 * FIFO still holds events (section 8.6.2.2), so an event that lands during the
 * drain keeps INT asserted and the handler runs again.
 *
 * No retries: a false return means a transfer failed, and the caller owns any
 * retry. A read() that fails while draining returns false and delivers no
 * events, and any event it had already popped is gone, so the caller treats it
 * like an overflow. A read() that drains but cannot clear INT_STAT still
 * delivers the events and returns true with Batch::clearFailed set: the bits
 * stay latched and INT stays asserted, so the next read() clears them.
 */

namespace Furble {
namespace HAL {

class TCA8418 {
 public:
  /** 7-bit address 0110100, fixed, section 8.6.1 Table 8. */
  static constexpr uint8_t ADDRESS = 0x34;
  /** 8 rows by 10 columns, 80 keys (section 8.1). */
  static constexpr uint8_t MAX_ROWS = 8;
  static constexpr uint8_t MAX_COLUMNS = 10;
  /** Ten-byte event FIFO, section 8.3.1.3. */
  static constexpr uint8_t FIFO_DEPTH = 10;

  /** Where an event came from (Tables 1, 2 and 3). */
  enum class Source : uint8_t {
    MATRIX,      // codes 1 to 80, row * 10 + column + 1
    GPI_ROW,     // codes 97 to 104, R0 to R7
    GPI_COLUMN,  // codes 105 to 114, C0 to C9
  };

  struct Event {
    bool press;  // bit 7: 1 press, 0 release (section 8.3.1.3)
    Source source;
    uint8_t row;     // matrix row, or the GPI row; 0 for a GPI column
    uint8_t column;  // matrix column, or the GPI column; 0 for a GPI row
    uint8_t code;    // bits 6:0, the Key Event Table value
  };

  struct Batch {
    uint8_t count;
    Event events[FIFO_DEPTH];
    bool overflow;     // OVR_FLOW_INT was set: events were lost
    bool clearFailed;  // the INT_STAT clear write failed; INT stays asserted
  };

  explicit TCA8418(RegisterBus &bus) : m_Bus(bus) {}

  /**
   * Decode one KEY_EVENT_A byte. False for 0 (the FIFO is empty) and for any
   * code outside Tables 1 to 3 (81 to 96 and 115 to 127). Pure, no bus access.
   */
  static bool decode(uint8_t raw, Event &event);

  /**
   * Put rows R0..rows-1 and columns C0..columns-1 in the matrix (KP_GPIO1 to 3,
   * section 8.6.2.11), enable the key event and overflow interrupts (CFG,
   * section 8.6.2.1), unlock the keypad if a previous owner locked it
   * (KEY_LCK_EC bit 6, section 8.6.2.3), discard any queued events and clear
   * every INT_STAT bit (section 8.6.2.2). rows 1 to 8 and columns 1 to 10;
   * anything else is refused with no write.
   */
  bool begin(uint8_t rows, uint8_t columns);

  /**
   * The FIFO read procedure of section 8.3.1.3: INT_STAT, the KEY_LCK_EC event
   * count, then KEY_EVENT_A once per event until the count is spent or a 0
   * reads back, then write 1 to the INT_STAT bits it decoded. An undecodable
   * code is dropped from the batch but still popped. False only when the drain
   * failed; a failed clear is reported in Batch::clearFailed.
   */
  bool read(Batch &batch);

 private:
  bool drain(Batch &batch, uint8_t &status);

  RegisterBus &m_Bus;
};

}  // namespace HAL
}  // namespace Furble

#endif
