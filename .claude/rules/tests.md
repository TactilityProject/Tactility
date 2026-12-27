Tests for projects should be placed in the `Tests/` or `tests/` subfolder of that project.

# Automatron tests

The `automatron` command (`Tactility/Source/app/automatron/`) runs UI tests on a device or the simulator with `.auto` scripts. It is in the firmware of all devices except those with 4 MB flash. The scripts and selectors are described in `docs/main/app-development/ui-tests.md` of TactilityDocs: update it when the command changes.

- When you write an Automatron script to test a change, and it's useful to run again later, save it in the subproject whose code it tests, as `Tests/Scripts/<subject>.auto` or `tests/scripts/<subject>.auto` (e.g. `Tactility/Tests/Scripts/` for a built-in app). The tests of an app from TactilityApps go in `Apps/<App>/tests/` of that repository.
- Start the script with a comment that says what it tests and what it needs, e.g. hardware, a language or settings.
- Restore the settings that the script changes, and stop the apps that it started.
- Don't save scripts that only take screenshots, print widgets or depend on private data, such as contacts or Wi-Fi networks.
- Run scripts with `python Buildscripts/TactilitySDK/Tools/automatron.py [-h <host>] <script or project folder>...` (`tt automatron` in the SDK).
