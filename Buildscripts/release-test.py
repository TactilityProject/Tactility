#!/usr/bin/env python3
"""Runs the smoke tests of a release on the simulator or a device."""

import argparse
import contextlib
import glob
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time

PROJECT_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(PROJECT_ROOT, "Buildscripts", "TactilitySDK", "Tools"))

import automatron
import release_test_steps
import screenshot
import shell

PROGRAM_NAME = "release-test.py"
DESCRIPTION = """run the smoke tests of a release: open every built-in app, run the Automatron tests of this repository, and check the main features

Without --host they run on a new simulator with an empty data folder. The language of the device must be English."""

BUILD_FOLDER = os.path.join(PROJECT_ROOT, "build-release-test")
DEFAULT_OUTPUT = os.path.join(BUILD_FOLDER, "results")
TEST_PATTERNS = ("Tactility/Tests/Scripts/*.auto", "Modules/*/tests/scripts/*.auto")
SIMULATOR_HOST = "127.0.0.1"
START_TIMEOUT_SECONDS = 60
# How long a device that restarted gets to come back
RECONNECT_TIMEOUT_SECONDS = 90
LOG_TAIL_LINES = 40

# The screen can keep changing, e.g. with a list of networks, so it doesn't have to settle
OPEN_APP_SCRIPT = """start {id}
wait app {id}
try wait settle 300 3000
check app {id}
stop {id}
wait stopped {id}
wait app tactility.launcher
"""


def build_simulator():
    """@return the path of the simulator, which keeps its data next to its executable"""
    # These select an ESP32 build
    environment = {key: value for key, value in os.environ.items()
                   if key not in ("IDF_PATH", "ESP_IDF_VERSION", "IDF_PYTHON_ENV_PATH")}
    # Not configured again after the first time, so options like Python3_EXECUTABLE are kept
    if not os.path.isfile(os.path.join(BUILD_FOLDER, "build.ninja")):
        subprocess.run(["cmake", "-S", PROJECT_ROOT, "-B", BUILD_FOLDER, "-G", "Ninja", "-DTT_SIM_ROOT_PATH="], env=environment, check=True)
    subprocess.run(["ninja", "-C", BUILD_FOLDER, "Tactility"], env=environment, check=True)
    return os.path.join(BUILD_FOLDER, "Tactility", "Tactility")


def is_reachable(host, port):
    try:
        socket.create_connection((host, port), timeout=2).close()
        return True
    except OSError:
        return False


def wait_reachable(host, port, timeout, is_running=lambda: True):
    deadline = time.monotonic() + timeout
    while is_running() and time.monotonic() < deadline:
        if is_reachable(host, port):
            return True
        time.sleep(1)
    return False


class Simulator:
    def __init__(self, executable, folder):
        self.folder = folder
        self.log_path = os.path.join(folder, "simulator.log")
        shutil.copy2(executable, os.path.join(folder, "Tactility"))
        self.write("tactility/.setup_complete", "99")
        self.write("tactility/service/development-server/server.properties", "enableOnBoot=true\n")
        shell.ensure_client_identity()
        self.write("tactility/service/development-server/trusted_clients.txt", f"{shell.client_fingerprint()} release-test\n")
        # The certificate of the simulator is new every time, so it doesn't belong in the known hosts of the user
        shell.KNOWN_HOSTS_PATH = os.path.join(folder, "known_hosts")

        self.start()

    def start(self):
        environment = {**os.environ, "SDL_VIDEODRIVER": "dummy", "SDL_AUDIODRIVER": "dummy"}
        with open(self.log_path, "ab") as log:
            self.process = subprocess.Popen([os.path.join(self.folder, "Tactility")], cwd=self.folder, env=environment,
                                            stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)

    def restart(self, port):
        self.stop()
        self.start()
        self.connect(port)

    def write(self, path, content):
        path = os.path.join(self.folder, "data", path)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w", encoding="utf-8") as file:
            file.write(content)

    def is_running(self):
        return self.process.poll() is None

    def connect(self, port):
        if not wait_reachable(SIMULATOR_HOST, port, START_TIMEOUT_SECONDS, self.is_running):
            shell.fail(f"the simulator didn't start:\n{self.log_tail()}")
        connection = shell.Connection(SIMULATOR_HOST, port)
        shell.write_known_host(f"{SIMULATOR_HOST}:{port}", connection.fingerprint)
        connection.close()

    def log_tail(self):
        with open(self.log_path, encoding="utf-8", errors="replace") as file:
            return "".join(file.readlines()[-LOG_TAIL_LINES:])

    def stop(self):
        if self.is_running():
            self.process.terminate()
            try:
                self.process.wait(10)
            except subprocess.TimeoutExpired:
                self.process.kill()


def app_tests(args, folder):
    """@return a test for every built-in app of the launcher, that opens and closes it"""
    code, output = shell.run_command(args.host, args.port, "automatron apps")
    ids = sorted(output.split())
    if code != 0 or not ids:
        shell.fail(f"can't list the apps: {output.strip()}")
    # The name of a test comes from the folder that holds its tests folder
    tests_folder = os.path.join(folder, "open", "tests")
    os.makedirs(tests_folder)
    tests = []
    for app_id in ids:
        path = os.path.join(tests_folder, f"{app_id}.auto")
        with open(path, "w", encoding="utf-8") as file:
            file.write(OPEN_APP_SCRIPT.format(id=app_id))
        tests.append(automatron.Test(path))
    return tests


def save_screenshot(args, path):
    # In this process, as its known hosts differ from those of the user for a simulator
    arguments, sys.argv = sys.argv, ["screenshot.py", "-h", args.host, "-p", str(args.port), path]
    try:
        with contextlib.suppress(SystemExit):
            screenshot.main()
    finally:
        sys.argv = arguments
        shell.PROGRAM_NAME = PROGRAM_NAME


def run_tests(args, tests, output_folder, simulator):
    """Runs the tests until the device is gone. Tests that didn't run get an error."""
    directory = automatron.remote_directory(args.host, args.port)
    lost = False
    for index, test in enumerate(tests, 1):
        if lost:
            test.status = "ERROR"
            test.output = "error: not run, the device is gone"
            continue
        print(f"[{index}/{len(tests)}] {test.name} ...", end=" ", flush=True)
        try:
            if isinstance(test, release_test_steps.StepTest):
                test.run(directory)
            else:
                automatron.run_test(args, test, directory)
        except SystemExit:
            test.status = "ERROR"
            test.output = "error: the connection to the device was lost"
        print(f"{test.status} ({test.seconds:.1f}s)", flush=True)
        if test.status not in ("FAIL", "ERROR"):
            continue
        if simulator is not None and not simulator.is_running():
            test.output += f"\nerror: the simulator ended with {simulator.process.returncode}"
            lost = True
        elif not wait_reachable(args.host, args.port, RECONNECT_TIMEOUT_SECONDS):
            test.output += "\nerror: the device can't be reached any more"
            lost = True
        else:
            save_screenshot(args, os.path.join(output_folder, test.name.replace("/", "-") + ".png"))


def main():
    shell.PROGRAM_NAME = PROGRAM_NAME
    parser = argparse.ArgumentParser(description=DESCRIPTION, epilog=automatron.EPILOG, add_help=False,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--help", action="help", help="show this help message and exit")
    parser.add_argument("-h", "--host", help="run on the device with this hostname or IP address (default: a new simulator)")
    parser.add_argument("-p", "--port", type=int, default=shell.DEFAULT_PORT, help=f"device port (default: {shell.DEFAULT_PORT})")
    parser.add_argument("--simulator", metavar="FILE", dest="simulator_file", help="a simulator that was built with -DTT_SIM_ROOT_PATH= (default: build it)")
    parser.add_argument("--app", metavar="FILE", help="an .app package with a window, to test installing it (default: skip that test)")
    parser.add_argument("--offline", action="store_true", help="skip the tests that need the internet")
    parser.add_argument("--only", metavar="TEXT", help="only run the tests with this text in their name")
    parser.add_argument("--output", metavar="FOLDER", default=DEFAULT_OUTPUT,
                        help="folder for the report, the log of the simulator and the screenshots of failures (default: %(default)s)")
    parser.add_argument("--timeout", type=float, default=120, help="seconds a test may take (default: 120)")
    args = parser.parse_args()

    if args.output == DEFAULT_OUTPUT:
        # Screenshots of an earlier run
        shutil.rmtree(args.output, ignore_errors=True)
    os.makedirs(args.output, exist_ok=True)
    simulator = None
    with tempfile.TemporaryDirectory(prefix="tactility-release-test-") as folder:
        try:
            if args.host is None:
                args.host = SIMULATOR_HOST
                if is_reachable(args.host, args.port):
                    shell.fail(f"port {args.port} is in use, stop the other simulator first")
                simulator = Simulator(args.simulator_file or build_simulator(), folder)
                simulator.connect(args.port)
            scripts = [path for pattern in TEST_PATTERNS for path in sorted(glob.glob(os.path.join(PROJECT_ROOT, pattern)))]
            tests = app_tests(args, folder) + [automatron.Test(path) for path in scripts]
            args.simulator = simulator
            args.is_reachable = lambda: is_reachable(args.host, args.port)
            tests += release_test_steps.create_tests(args)
            if args.only is not None:
                tests = [test for test in tests if args.only in test.name]
            start = time.monotonic()
            run_tests(args, tests, args.output, simulator)
            text = automatron.report(tests, time.monotonic() - start)
        finally:
            if simulator is not None:
                simulator.stop()
                shutil.copy2(simulator.log_path, args.output)

    print(f"\n{text}\nResults: {args.output}")
    with open(os.path.join(args.output, "report.txt"), "w", encoding="utf-8") as file:
        file.write(text)
    if any(test.status == "ERROR" for test in tests):
        return automatron.EXIT_ERROR
    return automatron.EXIT_CHECKS_FAILED if any(test.status == "FAIL" for test in tests) else automatron.EXIT_PASSED


if __name__ == "__main__":
    try:
        exit_code = main()
    except SystemExit as error:
        exit_code = automatron.EXIT_ERROR if error.code else automatron.EXIT_PASSED
    sys.exit(exit_code)
