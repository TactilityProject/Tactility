"""The tests of release-test.py that need more than an Automatron script: they restart the device, copy files to it or use its shell."""

import datetime
import os
import posixpath
import shlex
import tarfile
import tempfile
import time

import automatron
import shell

PROJECT_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# Small apps of the App Hub. The first one that isn't installed is used, as the test removes it.
HUB_APPS = ("tactility.helloworld", "tactility.magic8ball", "tactility.diceware", "tactility.calculator")
# The device is offline shortly while it restarts or reconnects to Wi-Fi
OFFLINE_TIMEOUT_SECONDS = 90


class Skip(Exception):
    pass


class Failure(Exception):
    pass


class StepTest(automatron.Test):
    """A function that gets this object. It fails when a check fails or it raises Failure."""

    def __init__(self, name, function, options):
        super().__init__(__file__)
        self.name = f"steps/{name}"
        self.function = function
        self.options = options
        self.directory = None

    def run(self, directory):
        self.directory = directory
        start = time.monotonic()
        try:
            self.function(self)
            self.status = "PASS" if self.failed == 0 else "FAIL"
        except Skip as reason:
            self.status = "SKIP"
            self.output += f"SKIP {reason}\n"
        except SystemExit:
            # The tools printed the problem
            self.status = "ERROR"
            self.output += "ERROR a request to the device failed\n"
        except Exception as reason:
            # The other tests can still run
            self.status = "ERROR"
            self.output += f"ERROR {type(reason).__name__}: {reason}\n"
        self.seconds = time.monotonic() - start

    def check(self, condition, description):
        if condition:
            self.passed += 1
        else:
            self.failed += 1
            self.output += f"FAIL {description}\n"

    def command(self, command, timeout=30):
        """@return (exit code, output) of a shell command"""
        code, output = automatron.run_command(self.options.host, self.options.port, command, timeout)
        if code is None:
            raise Failure(f"no answer to: {command}")
        return code, output

    def push(self, local_path, name):
        """@return the path of the copy on the device"""
        remote_path = f"{self.directory}/{name}"
        automatron.push(self.options.host, self.options.port, local_path, remote_path)
        return remote_path

    def run_script(self, script):
        """@return (the status of the Automatron script, its output)"""
        with tempfile.NamedTemporaryFile("w", suffix=".auto", encoding="utf-8") as file:
            file.write(script)
            file.flush()
            remote_path = self.push(file.name, "step.auto")
        code, output = self.command(f"automatron run {shlex.quote(remote_path)}", 60)
        return automatron.result_status(code, output), output

    def script(self, script):
        """Runs an Automatron script that must pass"""
        status, output = self.run_script(script)
        if status != "PASS":
            raise Failure(f"script failed: {output.strip()}")

    def is_true(self, setup, check):
        """@return the result of a check after a setup that must pass"""
        status, output = self.run_script(f"{setup}\n{check}")
        if status not in ("PASS", "FAIL"):
            raise Failure(f"script failed: {output.strip()}")
        return status == "PASS"

    def has_app(self, app_id):
        status, output = self.run_script(f"require app {app_id}")
        if status not in ("PASS", "SKIP"):
            raise Failure(f"script failed: {output.strip()}")
        return status == "PASS"

    def wait_for(self, condition, timeout):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if condition():
                return True
            time.sleep(0.2)
        return False


def open_app(app_id):
    return f"start {app_id}\nwait app {app_id}\nwait settle"


def shell_commands(test):
    path = test.push(os.path.join(PROJECT_ROOT, "Tactility", "Tests", "Scripts", "shell_test.sh"), "shell_test.sh")
    _, output = test.command(f"sh {shlex.quote(path)}", 100)
    test.output += output
    test.check(", failed: 0" in output, "the shell test has failures")


def settings_restart(test):
    page = open_app("tactility.timedatesettings")
    switch = "obj[text=\"24-hour format\"]:any > switch:any"
    was_on = test.is_true(page, f"check checked '{switch}'")

    def toggle(on):
        test.script(f"{page}\nclick '{switch}'\nwait settle\ncheck {'checked' if on else 'unchecked'} '{switch}'")

    try:
        toggle(not was_on)
        if test.options.simulator is not None:
            # The simulator doesn't support "shutdown reboot"
            test.options.simulator.restart(test.options.port)
        else:
            # A device can restart without closing the connection. The timeout is shorter than a restart, which is noticed after it.
            automatron.run_command(test.options.host, test.options.port, "shutdown reboot", 3)
            if not test.wait_for(lambda: not test.options.is_reachable(), 20):
                raise Failure("the device didn't restart")
        if not test.wait_for(test.options.is_reachable, OFFLINE_TIMEOUT_SECONDS):
            raise Failure("the device didn't come back after a restart")
        test.script("timeout 20000\nwait app tactility.launcher")
        test.check(test.is_true(page, f"check {'unchecked' if was_on else 'checked'} '{switch}'"), "the setting wasn't kept after a restart")
    finally:
        if not test.options.is_reachable():
            test.check(False, f"the device is offline, so \"24-hour format\" must be turned {'on' if was_on else 'off'} by hand")
        elif test.is_true(page, f"check checked '{switch}'") != was_on:
            toggle(was_on)


def switch_chip(test, page, chips, apply=""):
    """Selects another chip than the selected one, and then the first one again
    @param apply the script command that applies the selection, when the app doesn't do it by itself"""
    selected = [chip for chip in chips if test.is_true(page, f"check checked '{chip}'")]
    if len(selected) != 1:
        raise Failure(f"expected one selected option, found {len(selected)}")
    other = next(chip for chip in chips if chip != selected[0])

    def select(chip):
        test.script(f"{page}\ntimeout 15000\nclick '{chip}'\n{apply}\nwait settle 1000 15000")
        test.check(test.is_true(page, f"check checked '{chip}'"), f"{chip} isn't selected")

    try:
        select(other)
    finally:
        select(selected[0])


# The button with the check mark in the toolbar of the window
APPLY = "click 'window icon_button > image'"


def display_theme(test):
    if not test.has_app("tactility.appearance"):
        raise Skip("this device has no appearance settings")
    switch_chip(test, open_app("tactility.appearance"), ['chip[text="Light"]:any', 'chip[text="Dark"]:any'], APPLY)


def display_orientation(test):
    if not test.has_app("tactility.display"):
        raise Skip("this device has no display settings")
    page = open_app("tactility.display")
    if test.is_true(page, "check checked 'obj[text=\"Auto-rotate\"]:any > switch:any'"):
        raise Skip("auto-rotate is on")
    chip = 'obj[text="Orientation"]:any chip:nth({}):any'
    if not test.is_true(page, f"check exists '{chip.format(1)}'"):
        raise Skip("the display can't rotate")
    switch_chip(test, page, [chip.format(index) for index in range(4)])


def image_viewer(test):
    files = {
        "image.png": "Devices/elecrow-crowpanel-advance-101-esp32p4-v1/system/boot.png",
        "image.jpg": "Modules/jpeg-module/tests/data/color_37x23.jpg",
        "image.svg": "Data/system/app_icon/tactility.files.svg",
    }
    for name, source in files.items():
        path = test.push(os.path.join(PROJECT_ROOT, source), name)
        status, _ = test.run_script(f'start tactility.imageviewer "{path}"\nwait app tactility.imageviewer\nwait gone tt_spinner\n'
                                    f'wait settle\ncheck missing "Can\'t show this image"\ncheck exists image')
        test.check(status == "PASS", f"{name} isn't shown")
        test.command(f"rm {shlex.quote(path)}")


def check_opens(test, app_id):
    test.check(test.run_script(f"{open_app(app_id)}\ncheck app {app_id}\nstop {app_id}\nwait stopped {app_id}")[0] == "PASS", f"{app_id} doesn't open")


def install_package(test):
    if test.options.app is None:
        raise Skip("no --app")
    with tarfile.open(test.options.app) as package:
        manifest = package.extractfile("manifest.properties").read().decode("utf-8")
    properties = dict(line.split("=", 1) for line in manifest.splitlines() if "=" in line)
    package_id = properties["id"]
    # Default ids of apps depend on the package id
    app_id = properties.get("app.0.id", package_id)
    # The folder of the tests is in the data folder, like the one of the packages
    package_path = f"{posixpath.dirname(test.directory)}/app/{package_id}"
    _, output = test.command(f"if [ -e {shlex.quote(package_path)} ]; then echo exists; else echo missing; fi")
    if output.strip() not in ("exists", "missing"):
        raise Failure(f"can't look for {package_path}: {output.strip()}")
    if output.strip() == "exists" or test.has_app(app_id):
        raise Skip(f"{package_id} is already installed")
    shell.install(test.options.host, test.options.port, test.options.app)
    try:
        test.check(test.has_app(app_id), f"{app_id} isn't installed")
        check_opens(test, app_id)
    finally:
        shell.uninstall(test.options.host, test.options.port, package_id)
    test.check(not test.has_app(app_id), f"{app_id} is still installed")


def app_hub(test):
    """Covers HTTPS downloads too"""
    if test.options.offline:
        raise Skip("--offline")
    _, output = test.command("apphub refresh", 60)
    if "Catalog updated" not in output:
        raise Failure(f"can't download the catalog: {output.strip()}")
    infos = {app: test.command(f"apphub info {app}")[1] for app in HUB_APPS}
    app_id = next((app for app, info in infos.items() if "installed: no" in info), None)
    if app_id is None:
        missing = [app for app, info in infos.items() if "installed: " not in info]
        if missing:
            raise Failure(f"the catalog doesn't have {', '.join(missing)}")
        raise Skip("every app of this test is already installed")
    _, output = test.command(f"apphub install {app_id}", 90)
    # An app that this test didn't install stays
    if f"Installed {app_id}" not in output:
        raise Failure(f"can't install {app_id}: {output.strip()}")
    test.passed += 1
    try:
        check_opens(test, app_id)
    finally:
        _, output = test.command(f"apphub remove {app_id}")
    test.check(f"Removed {app_id}" in output, f"can't remove {app_id}: {output.strip()}")


def clock(test):
    if test.options.offline:
        raise Skip("--offline")
    _, output = test.command("date")
    now = datetime.datetime.now()
    device = datetime.datetime.strptime(output.strip()[:19], "%Y-%m-%d %H:%M:%S")
    # The time zone of the device can differ
    test.check(abs(now - device) < datetime.timedelta(hours=27), f"the time of the device is {device}")


def wifi(test):
    # The names of the networks are private, so the output isn't part of the report
    _, status = test.command("wifi status")
    if "station: connected" not in status:
        raise Skip("the device isn't connected to Wi-Fi")
    _, networks = test.command("wifi scan", 30)
    test.check("(* = saved)" in networks, "the scan found no networks")

    # The connection ends with the radio, so the device does this by itself. The last command runs again when it fails, so the device comes back.
    log = f"{test.directory}/wifi.txt"
    test.command(f"rm -f {shlex.quote(log)}")
    script = f"wifi radio off > {log}; wifi radio on >> {log} || wifi radio on >> {log}"
    automatron.run_command(test.options.host, test.options.port, f"automatron -e 'start sh sh -c \"{script}\"'", 10)
    time.sleep(5)
    if not test.wait_for(test.options.is_reachable, OFFLINE_TIMEOUT_SECONDS):
        raise Failure("the device didn't reconnect to Wi-Fi")
    _, output = test.command(f"cat {shlex.quote(log)}")
    test.check(output.split() == "radio: off radio: on".split(), f"the radio didn't turn off and on: {output.strip()}")
    test.check("station: connected" in test.command("wifi status")[1], "Wi-Fi isn't connected")
    test.command(f"rm {shlex.quote(log)}")


def bluetooth(test):
    code, status = test.command("bt status")
    if "radio: " not in status:
        raise Skip("this device has no Bluetooth")
    was_on = "radio: on" in status
    if not was_on:
        test.check("radio: on" in test.command("bt radio on")[1], "the radio doesn't turn on")
    try:
        # The names of the devices are private, so the output isn't part of the report
        _, output = test.command("bt scan", 40)
        test.check("(* = paired)" in output or "No devices found" in output, "the scan failed")
    finally:
        if not was_on:
            test.check("radio: off" in test.command("bt radio off")[1], "the radio doesn't turn off")


def create_tests(options):
    """@param options host, port, app, offline, simulator (None for a device) and is_reachable()"""
    return [StepTest(name, function, options) for name, function in (
        ("shell", shell_commands),
        ("settings-restart", settings_restart),
        ("theme", display_theme),
        ("orientation", display_orientation),
        ("image-viewer", image_viewer),
        ("install-package", install_package),
        ("app-hub", app_hub),
        ("clock", clock),
        ("wifi", wifi),
        ("bluetooth", bluetooth),
    )]
