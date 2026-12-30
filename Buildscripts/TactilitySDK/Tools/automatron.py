#!/usr/bin/env python3
# License: Apache License v2
"""Runs Automatron UI tests on the device through its development server. Run it as "tt automatron"."""

import argparse
import glob
import os
import re
import shlex
import struct
import sys
import time

import shell

DESCRIPTION = """run Automatron UI tests (.auto files) on the device, one at a time, and report the results

A folder stands for the .auto files in its tests/ and tests/scripts/ folders (case ignored)."""
EPILOG = "Exit code: 0 when every check passed (skipped tests don't count), 1 when a check failed, 2 when a test stopped on an error."

REMOTE_FOLDER = "automatron-tests"
TEST_FOLDERS = ("tests", "scripts")

EXIT_PASSED = 0
EXIT_CHECKS_FAILED = 1
EXIT_ERROR = 2
# The exit code of the shell for an unknown command
SHELL_NOT_FOUND = 127

SUMMARY_LINE = re.compile(r"^(\d+) passed, (\d+) failed$")
RESULT_LINE = re.compile(r"^automatron result (PASS|FAIL|ERROR)$")
# A script prints it when the device doesn't have what it requires
SKIP_LINE = re.compile(r"^SKIP ")
PROBLEM_LINE = re.compile(r"^(FAIL|ERROR|error:) ")
OUTPUT_TAIL_LINES = 20


class Test:
    def __init__(self, path):
        self.path = os.path.abspath(path)
        # The project folder holds the tests folder
        project = os.path.dirname(self.path)
        while os.path.basename(project).lower() in TEST_FOLDERS:
            project = os.path.dirname(project)
        prefix = os.path.basename(project)
        stem = os.path.splitext(os.path.basename(path))[0]
        self.name = prefix if stem == prefix.lower() else f"{prefix}/{stem}"
        self.remote_name = self.name.replace("/", "-") + ".auto"
        self.status = None
        self.passed = 0
        self.failed = 0
        self.seconds = 0.0
        self.output = ""

    def problems(self):
        """@return the FAIL and ERROR lines of the output"""
        return [line for line in self.output.splitlines() if PROBLEM_LINE.match(line)]


def folder_tests(folder):
    """@return the sorted paths of the tests of a folder, see DESCRIPTION"""
    paths = []
    if os.path.basename(os.path.abspath(folder)).lower() in TEST_FOLDERS:
        paths += glob.glob(os.path.join(glob.escape(folder), "*.auto"))
    for name in os.listdir(folder):
        if name.lower() in TEST_FOLDERS and os.path.isdir(os.path.join(folder, name)):
            paths += folder_tests(os.path.join(folder, name))
    return sorted(paths, key=str.lower)


def find_tests(selections):
    """@return the paths of the selected tests, in the given order without duplicates"""
    paths = []
    for selection in selections or ["."]:
        matches = []
        for match in sorted(glob.glob(selection)) if glob.has_magic(selection) else [selection]:
            if os.path.isdir(match):
                matches += folder_tests(match)
            elif os.path.isfile(match):
                matches.append(match)
            else:
                shell.fail(f"no such file or folder: {match}")
        if not matches:
            shell.fail("no tests in this folder" if selection == "." else f"no tests in {selection}")
        paths += matches
    return list(dict.fromkeys(os.path.abspath(path) for path in paths))


def remote_directory(host, port):
    """Creates the folder for the tests in the data folder of the device. @return its path"""
    # The shell starts in the data folder
    code, output = shell.run_command(host, port, f"mkdir -p {REMOTE_FOLDER} && cd {REMOTE_FOLDER} && pwd")
    lines = output.strip().splitlines()
    if code != 0 or not lines or not lines[-1].startswith("/"):
        shell.fail(f"can't create {REMOTE_FOLDER} on the device: {output.strip()}")
    return lines[-1]


def push(host, port, local_path, remote_path):
    connection = shell.open_session(host, port, "sync")
    try:
        shell.send_file(connection, shell.FRAME_SYNC_PUSH, remote_path, local_path)
        shell.expect_ok(connection, remote_path)
    finally:
        connection.close()


def run_command(host, port, command, timeout):
    """Runs a command that may take up to timeout seconds. @return (exit code or None when it didn't end, output)"""
    output = bytearray()
    code = None
    deadline = time.monotonic() + timeout
    try:
        connection = shell.open_session(host, port, "shell", command=command)
        try:
            while code is None and (remaining := deadline - time.monotonic()) > 0:
                frame_type, payload = connection.read_frame(remaining)
                if frame_type == shell.FRAME_DATA:
                    output += payload
                elif frame_type == shell.FRAME_EXIT and len(payload) == 4:
                    code = struct.unpack(">i", payload)[0]
        finally:
            connection.close()
    except SystemExit:
        # shell reported the problem and exits, the tests that follow can still run
        pass
    return code, output.decode("utf-8", errors="replace").replace("\r", "")


def result_status(code, output):
    """
    @return "PASS", "SKIP", "FAIL" or "ERROR" from the result line that automatron prints last.
    Devices don't always pass on the exit code, so it only counts when it reports a problem.
    Without a result line automatron didn't run to the end.
    """
    status = "ERROR"
    for line in output.splitlines():
        match = RESULT_LINE.match(line.strip())
        if match:
            status = match.group(1)
    if code not in (EXIT_PASSED, EXIT_CHECKS_FAILED):
        return "ERROR"
    if code == EXIT_CHECKS_FAILED and status == "PASS":
        return "FAIL"
    if status == "PASS" and any(SKIP_LINE.match(line) for line in output.splitlines()):
        return "SKIP"
    return status


def run_test(args, test, directory):
    remote = f"{directory}/{test.remote_name}"
    start = time.monotonic()
    push(args.host, args.port, test.path, remote)
    code, output = run_command(args.host, args.port, f"automatron run {shlex.quote(remote)}", args.timeout)
    test.seconds = time.monotonic() - start
    if code == SHELL_NOT_FOUND:
        shell.fail("the firmware of the device has no automatron command")
    if code is None:
        output += f"\nerror: no result after {test.seconds:.0f} s"
    # Messages name the file as it is on this computer
    test.output = output.strip().replace(remote, os.path.relpath(test.path))

    for line in test.output.splitlines():
        match = SUMMARY_LINE.match(line)
        if match:
            test.passed, test.failed = int(match.group(1)), int(match.group(2))
    test.status = result_status(code, test.output)


def script_line(test, problem):
    """@return the line of the test script that a FAIL or ERROR line names, or None"""
    match = re.match(r"^\S+ [^:]+:(\d+): ", problem)
    if match is None:
        return None
    with open(test.path, encoding="utf-8", errors="replace") as file:
        script = file.read().splitlines()
    number = int(match.group(1))
    return script[number - 1].strip() if 0 < number <= len(script) else None


def report(tests, seconds):
    """@return the report text"""
    lines = []
    width = max([len("Test")] + [len(test.name) for test in tests])
    lines.append(f"{'Test':<{width}}  Result  Checks     Time")
    for test in tests:
        checks = f"{test.passed}/{test.passed + test.failed}"
        lines.append(f"{test.name:<{width}}  {test.status:<6}  {checks:<9} {test.seconds:5.1f}s")

    failures = [test for test in tests if test.status in ("FAIL", "ERROR")]
    if failures:
        lines.append("")
        lines.append("Failures")
        for test in failures:
            lines.append("")
            lines.append(f"{test.name} ({os.path.relpath(test.path)}): {test.status}")
            problems = test.problems()
            # Without FAIL or ERROR lines the output itself tells what went wrong
            details = problems if problems else test.output.splitlines()[-OUTPUT_TAIL_LINES:]
            if not details:
                lines.append("  (no output)")
            for line in details:
                lines.append(f"  {line}")
                source = script_line(test, line)
                if source is not None:
                    lines.append(f"    > {source}")

    counts = {status: sum(1 for test in tests if test.status == status) for status in ("PASS", "FAIL", "ERROR", "SKIP")}
    passed = sum(test.passed for test in tests)
    failed = sum(test.failed for test in tests)
    lines.append("")
    lines.append(f"{len(tests)} tests: {counts['PASS']} passed, {counts['FAIL']} failed, {counts['ERROR']} errors, {counts['SKIP']} skipped "
                 f"({passed} checks passed, {failed} failed) in {seconds:.1f}s")
    return "\n".join(lines) + "\n"


def main():
    shell.PROGRAM_NAME = "tt automatron" if "TACTILITY_SDK_VERSION" in os.environ else "automatron.py"
    parser = argparse.ArgumentParser(prog=shell.PROGRAM_NAME, description=DESCRIPTION, epilog=EPILOG, add_help=False,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    shell.add_connection_arguments(parser)
    parser.add_argument("tests", nargs="*", help="test files, folders or patterns (default: the current folder)")
    parser.add_argument("--list", action="store_true", help="list the selected tests and exit")
    parser.add_argument("--timeout", type=float, default=120, help="seconds a test may take (default: 120)")
    parser.add_argument("--verbose", "-v", action="store_true", help="print the output of every test")
    parser.add_argument("--report", metavar="FILE", help="also write the report to FILE")
    args = shell.parse_arguments(parser)

    tests = [Test(path) for path in find_tests(args.tests)]
    if args.list:
        for test in tests:
            print(f"{test.name:<20} {os.path.relpath(test.path)}")
        return EXIT_PASSED

    directory = remote_directory(args.host, args.port)
    start = time.monotonic()
    for index, test in enumerate(tests, 1):
        print(f"[{index}/{len(tests)}] {test.name} ...", end=" ", flush=True)
        run_test(args, test, directory)
        print(f"{test.status} ({test.passed}/{test.passed + test.failed} checks, {test.seconds:.1f}s)", flush=True)
        if args.verbose and test.output:
            print("\n".join(f"  {line}" for line in test.output.splitlines()), flush=True)

    text = report(tests, time.monotonic() - start)
    print()
    print(text, end="")
    if args.report:
        with open(args.report, "w", encoding="utf-8") as file:
            file.write(text)

    if any(test.status == "ERROR" for test in tests):
        return EXIT_ERROR
    return EXIT_CHECKS_FAILED if any(test.status == "FAIL" for test in tests) else EXIT_PASSED


if __name__ == "__main__":
    import _bootstrap
    _bootstrap.run()
    try:
        exit_code = main()
    except SystemExit as error:
        # Errors of shell exit with 1, which stands for a failed check here
        exit_code = EXIT_ERROR if error.code else EXIT_PASSED
    sys.exit(exit_code)
