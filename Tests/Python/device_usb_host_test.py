"""Run with: python3 -m unittest discover -s Tests/Python -p '*_test.py'"""

import io
import os
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..")))

import device  # noqa: E402

NODE = 'usbhost0 {\n\tcompatible = "espressif,esp32-usbhost";\n\tstatus = "disabled";\n};\n'


class DeviceUsbHostTest(unittest.TestCase):
    def generate(self, dts, properties=None):
        with tempfile.TemporaryDirectory() as directory:
            os.mkdir(os.path.join(directory, "test"))
            with open(os.path.join(directory, "test", "test.dts"), "w") as file:
                file.write(dts)
            output = io.StringIO()
            with mock.patch.object(device, "DEVICES_DIRECTORY", directory):
                device.write_usbhost_variables(output, properties or {}, "test")
            return output.getvalue()

    def test_node_enables_drivers(self):
        config = self.generate(NODE)
        self.assertIn("CONFIG_TT_USB_HOST=y\n", config)
        self.assertIn("CONFIG_FATFS_VOLUME_COUNT=6\n", config)

    def test_formatting_of_node_does_not_matter(self):
        for dts in (
            'usbhost0 { compatible = "espressif,esp32-usbhost"; status = "disabled"; };',
            'usbhost0 {\n\t/* Port 2 */ compatible\n\t\t= "espressif,esp32-usbhost";\n};\n',
            'model = "a // b /* c"; ' + NODE,
        ):
            with self.subTest(dts=dts):
                self.assertIn("CONFIG_TT_USB_HOST=y\n", self.generate(dts))

    def test_no_node_leaves_drivers_out(self):
        for dts in (
            "",
            '// compatible = "espressif,esp32-usbhost";\n',
            f"/*\n{NODE}*/\n",
            'usbhost0 { // compatible = "espressif,esp32-usbhost";\n};\n',
            'usbhost0 { compatible = "espressif,esp32-usbhost-other"; };',
            'usbhost0 { not-compatible = "espressif,esp32-usbhost"; };',
        ):
            config = self.generate(dts)
            self.assertIn("CONFIG_TT_USB_HOST=n\n", config)
            self.assertNotIn("CONFIG_FATFS_VOLUME_COUNT", config)

    def test_replaced_property_fails(self):
        with self.assertRaises(SystemExit):
            self.generate(NODE, {"hardware.usbHostEnabled": "true"})


if __name__ == "__main__":
    unittest.main()
