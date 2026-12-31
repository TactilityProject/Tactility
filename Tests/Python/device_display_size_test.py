"""Run with: python3 -m unittest discover -s Tests/Python -p '*_test.py'"""

import io
import os
import sys
import unittest

sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..")))

import device  # noqa: E402


def generate(size):
    output = io.StringIO()
    device.write_lvgl_variables(output, {"display.size": size, "display.dpi": "143", "lvgl.colorDepth": "16"})
    return output.getvalue()


class DeviceDisplaySizeTest(unittest.TestCase):
    def test_size_in_hundredths_of_an_inch(self):
        for size, expected in (('5"', 500), ('3.97"', 397), ('10.1"', 1010), ('2.8', 280)):
            with self.subTest(size=size):
                self.assertIn(f"CONFIG_TT_DISPLAY_SIZE={expected}\n", generate(size))

    def test_invalid_size_fails(self):
        with self.assertRaises(SystemExit):
            generate("large")


if __name__ == "__main__":
    unittest.main()
