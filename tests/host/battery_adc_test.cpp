// The pure battery ADC decode and port seam in include/FurbleBatteryAdc.h.
//
// The 2:1 divider is the vendor example's value (T-Deck utilities.h
// readAdcVoltage(BAT_ADC_PIN) * 2), not a datasheet fact, so this test pins
// the decode rule rather than claiming a bench measurement.

#include <cstdint>
#include <iostream>

#include "FurbleBatteryAdc.h"

namespace {

int g_Failures = 0;

void check(bool condition, const char *message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    g_Failures++;
  }
}

class FakePort final: public Furble::BatteryAdc::Port {
 public:
  bool ok = true;
  uint16_t pinMillivolts = 0;

  bool readMillivolts(uint16_t &millivolts) override {
    if (!ok) {
      return false;
    }
    millivolts = pinMillivolts;
    return true;
  }
};

}  // namespace

int main() {
  using namespace Furble::BatteryAdc;

  check(DIVIDER_MULTIPLIER == 2, "the vendor example's divider is 2:1");
  check(decodeMillivolts(0) == 0, "zero pin millivolts is zero battery millivolts");
  check(decodeMillivolts(1000) == 2000, "1 V at the pin is a 2 V cell");
  check(decodeMillivolts(2100) == 4200, "2.1 V at the pin is a 4.2 V full cell");
  check(decodeMillivolts(1650) == 3300, "1.65 V at the pin is a 3.3 V cell");

  FakePort port;
  uint16_t battery = 0xFFFF;
  port.pinMillivolts = 1900;
  check(readMillivolts(port, battery) && battery == 3800,
        "the port reading is decoded through the divider");
  port.ok = false;
  battery = 0x1234;
  check(!readMillivolts(port, battery) && battery == 0x1234,
        "a failed ADC read leaves the battery voltage untouched");

  if (g_Failures != 0) {
    return 1;
  }
  std::cout << "battery-adc: PASS\n";
  return 0;
}
