# Migration guide

The migration guides are in the [TactilityDocs](https://github.com/TactilityProject/TactilityDocs) repository (usually checked out next to this one), with one file per target version: `docs/migration/<version>.md`, e.g. `docs/migration/0.11.0.md`. They aren't part of the docs of one version: versions link to them in their `_sidebar.md`.

The file of the version in `version.txt` lists its breaking changes, compared with the latest version on the `beta` or `stable` branch.

- Update it together with the breaking change, not afterwards. When TactilityDocs isn't available, give the user the text for it. Breaking changes are:
  - removed or renamed functions, types, headers, exported symbols, devicetree bindings, and properties of devices or manifests
  - changed function signatures, return values, struct layouts or ownership
  - changed behaviour that callers must adapt to
- Write what to do in the new version, with the replacement for everything that was removed. Put it under the readers that it affects: apps, drivers and kernel modules, or boards.
- Leave out additions, changes that don't affect code outside this repository, and deprecations. List a deprecated API when it is removed.
- When a breaking change is reverted or changed before the release, change its entry too.
- When `version.txt` moves to a new minor or major version, add a file for that version and link it in the "Migration" group of `docs/main/_sidebar.md`. Keep the files of earlier versions.
