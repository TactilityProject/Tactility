# Release channels

See ADR 0023.

- Firmware channels are `stable`, `beta`, `develop` and `snapshot`, each published to a CDN folder of the same name. Branch `main` publishes to `develop`, `beta` to `beta`, `stable` to `stable`. Builds of pull requests (not from forks) can be published to `snapshot` by hand.
- `version.txt` holds a version without a suffix (e.g. `0.8.0`), and never a version that is already tagged. CI derives `-dev`, `-snapshot` (pull requests) and `-beta.N` (`Buildscripts/ci-version.py`) and creates the tags. Never add a suffix to `version.txt`.
- After a stable release, `main` moves to the next minor version, and the first breaking change bumps the major version (from 1.0.0 on). Patch versions only exist on `stable`. Merging a fix down keeps `main`'s `version.txt`.
- A commit that changes `version.txt` must run CI: never put `[no ci]` in its title. Its build on `main` publishes the `<version>-dev` SDK to the CDN (`sdk/<version>/index.json`), which the apps (TactilityApps) need before they can target that SDK.
- The app hub reads `apps/<channel>/<version>/` by the firmware's own version: releases read `stable`, builds with a suffix read `beta`. `<version>` is the major version, or major and minor before 1.0.0 (`app_hub_catalog_get_catalog_folder()`).
- An installed app is compatible when its `target.sdk` has the firmware's major version (major and minor before 1.0.0) and isn't newer, ignoring the patch version (`app_package_manifest_is_sdk_compatible()`). Patch releases must not change the SDK. The app hub offers the catalog build of an app built for another SDK version as an update, whatever its `version.code`.
- An app manifest without `target.sdk` gets `sdk.version` of `tactility.properties` from tt, with the suffix of the git branch or `TT_SDK_CHANNEL`.
- CI writes the version and source of a build to `build-version.txt` and `build-source.txt` (gitignored). Without them, a build is local: version `<version.txt>-dev`, source `local` (`Buildscripts/version.cmake`, `Buildscripts/generate-build-info.py`).
- After a stable release, TactilityDocs gets `docs/v<version>/`, a copy of `docs/main/`, published at `https://docs.tactilityproject.org/v<version>/`.
- Only stable builds get a GitHub release. CI creates it after the stable firmware is published, with notes generated from the titles of the pull requests since the previous stable release, grouped by label (`.github/release.yml`), and the files of the build: firmware, symbols, SDKs, simulators and Linux desktop builds (`Buildscripts/package-release-assets.py`). Promotion pull requests (main into beta, beta into stable) get the `promotion` label, so they are left out.
