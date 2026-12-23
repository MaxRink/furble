"""The LilyGO images keep UART0 free for GNSS and console over USB Serial/JTAG.

GPIO43 and GPIO44 are UART0's default RX/TX pins on the ESP32-S3, and the
T-Deck Plus and the T-Watch Ultra route those pins to their GNSS receiver. The
LilyGO sdkconfigs therefore make the USB Serial/JTAG peripheral the primary
console, with no UART console and no secondary console.
"""

from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[1]
LILYGO_ENVS = ("lilygo-tdeck", "lilygo-twatch-ultra", "lilygo-tbeam-supreme")


def config_values(env):
    text = (ROOT / f"sdkconfig.{env}").read_text(encoding="utf-8")
    values = {}
    for line in text.splitlines():
        match = re.match(r"^(CONFIG_[A-Z0-9_]+)=(.*)$", line)
        if match:
            values[match.group(1)] = match.group(2).strip('"')
    return values


class LilyGoConsoleConfigTest(unittest.TestCase):
    def test_lilygo_console_is_usb_serial_jtag_primary(self):
        for env in LILYGO_ENVS:
            with self.subTest(env=env):
                values = config_values(env)
                self.assertEqual(values.get("CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG"), "y")
                self.assertEqual(values.get("CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED"), "y")
                self.assertEqual(values.get("CONFIG_ESP_CONSOLE_SECONDARY_NONE"), "y")
                self.assertNotEqual(values.get("CONFIG_ESP_CONSOLE_UART_DEFAULT"), "y")
                self.assertNotEqual(values.get("CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG"), "y")
                self.assertNotEqual(values.get("CONFIG_ESP_CONSOLE_UART_CUSTOM"), "y")
                self.assertNotEqual(values.get("CONFIG_ESP_CONSOLE_NONE"), "y")
                self.assertNotIn("CONFIG_ESP_CONSOLE_UART", values)
                self.assertEqual(values.get("CONFIG_ESP_CONSOLE_UART_NUM"), "-1")
                self.assertNotIn("CONFIG_ESP_CONSOLE_UART_BAUDRATE", values)


if __name__ == "__main__":
    unittest.main()
