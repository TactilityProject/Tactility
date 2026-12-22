# Migration guide

`MIGRATION.md` lists the breaking changes of the version in `version.txt`, compared with the latest version on the `beta` or `stable` branch.

- Update it in the same change as the breaking change, not afterwards. Breaking changes are:
  - removed or renamed functions, types, headers, exported symbols, devicetree bindings, and properties of devices or manifests
  - changed function signatures, return values, struct layouts or ownership
  - changed behaviour that callers must adapt to
- Write what to do in the new version, with the replacement for everything that was removed. Put it under the readers that it affects: apps, drivers and kernel modules, or boards.
- Leave out additions, changes that don't affect code outside this repository, and deprecations. List a deprecated API when it is removed.
- When a breaking change is reverted or changed before the release, change its entry too.
- When `version.txt` moves to a new minor or major version, start the file again for that version. The previous one stays available in the tag of its release.
