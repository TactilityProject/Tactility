Tests for projects should be placed in the `Tests/` or `tests/` subfolder of that project.

# Automatron tests

Automatron (`Apps/Automatron` of TactilityApps, see its `README.md`) runs UI tests on a device or the simulator with `.auto` scripts.

- When you write an Automatron script to test a change, and it's useful to run again later, save it in the subproject whose code it tests, as `Tests/Scripts/<subject>.auto` or `tests/scripts/<subject>.auto` (e.g. `Tactility/Tests/Scripts/` for a built-in app). The tests of an app from TactilityApps go in `Apps/<App>/tests/` of that repository.
- Start the script with a comment that says what it tests and what it needs, e.g. hardware, a language or settings.
- Restore the settings that the script changes, and stop the apps that it started.
- Don't save scripts that only take screenshots, print widgets or depend on private data, such as contacts or Wi-Fi networks.
- Run a script with `Apps/Automatron/automatron.sh <path to the script>`.
