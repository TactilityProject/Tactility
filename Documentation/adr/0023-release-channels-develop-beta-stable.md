# 0023. Release channels develop, beta and stable

- Status: Accepted
- Date: 2026-12-07

## Context

Firmware was published on three channels. The name of a channel in the Software app (the front-end name) could differ from its name in the firmware and settings (`tt_build_channel`, `TT_BUILD_CHANNEL`) and from its folder on the CDN:

| Front-end name | Internal name | CDN folder | Content                                                                 |
|----------------|---------------|------------|-------------------------------------------------------------------------|
| Main           | `stable`      | `stable`   | Official releases, from `v*` tags, which happened rarely.               |
| Beta           | `unstable`    | `snapshot` | A new build on every merge into `main`.                                 |
| Develop        | `develop`     | `develop`  | Ad-hoc builds of any branch, published by hand to test changes before they were merged. Only listed in the Software app for devices that follow it, or after tapping the channel 5 times. |

The rest of this ADR uses the front-end names in lower case for the old channels.

Because official releases were rare, everyone was advised to use `beta`. There was no real release and no preview phase: changes that break compatibility with apps reached all users on the next merge, before app developers had an SDK to update their apps with.

## Decision

Code moves down through three branches, each published on its own channel. A fourth channel takes builds of pull requests:

| Branch   | Channel    | Content                                                    |
|----------|------------|------------------------------------------------------------|
| (any)    | `snapshot` | Ad-hoc builds of pull requests, published by hand.         |
| `main`   | `develop`  | All merged work, including breaking changes.               |
| `beta`   | `beta`     | The content of `main`, promoted every 1 to 2 weeks.        |
| `stable` | `stable`   | The content of `beta`, promoted every 1 to 2 weeks.        |

The SDK of `beta` lets app developers update their apps before breaking changes reach `stable`.

`snapshot` takes over the ad-hoc builds of the old `develop` channel: builds of pull requests into any branch, published by hand to test changes on devices before they are merged. Pull requests from forks aren't published, because the publish scripts of the pull request run with the CDN secrets. The Software app always lists it, and labels it "Snapshot".

Branches are promoted with merge commits. The maintainer decides when to promote, and how long a breaking change stays on `beta` before it is promoted to `stable`.

Fixes are made where their urgency requires:

- Usually on `beta`.
- On `main` when the fix can wait for the next promotion.
- On `stable` only when the fix is urgent there.

A fix made on `stable` or `beta` is merged down (`stable` into `beta`, `beta` into `main`) right after it lands, and before the next promotion. Fixes are merged, not cherry-picked, so the next promotion doesn't carry duplicate commits.

### Versions

`version.txt` holds the version of the next stable release (e.g. `2.0.0`), without a suffix, so promotions don't conflict on it. Once a version has a beta, `main` moves to the next minor version (e.g. `2.1.0`) before the first change that breaks the ABI is merged, or together with it, and at the latest right before the stable release. Firmware of `main` then never shares its version with a beta or stable build that has another ABI, whose apps and kernel modules it would load. From then on, `beta` only takes fixes, and `main` isn't promoted to `beta` until the stable release. The first breaking change of a release bumps the major version. Before 1.0.0, minor versions can contain breaking changes, so the bump after a release is enough. Patch versions are only used on `stable`, for fixes. They don't change the SDK, so an app built for a later patch release runs on an earlier one, and one catalog build per app serves every patch release. When a fix is merged down, `main` keeps its own `version.txt`.

CI derives the version of each build and SDK from the branch:

| Branch   | Version        | Tag            | SDK on the CDN                       |
|----------|----------------|----------------|--------------------------------------|
| `main`   | `2.0.0-dev`    | none           | Overwritten on every merge.          |
| Pull requests | `2.0.0-snapshot` | none     | None.                                |
| `beta`   | `2.0.0-beta.N` | `v2.0.0-beta.N` | A new SDK for every published build. |
| `stable` | `2.0.0`        | `v2.0.0`       | A new SDK for every release.         |

Every merge into `beta` or `stable` publishes a build. Every build that is published to `beta` gets the next beta number: CI takes the highest existing `v2.0.0-beta.*` tag, adds one and tags the commit. Nobody tracks the number by hand. Beta builds of the same version can contain breaking changes between them.

A merge into `stable` tags the commit with its version and publishes the SDK. The firmware waits for an approval, which is given once the apps of the release are published (see Apps).

The version in `version.txt` never has a tag. CI fails when it has one, so the version is bumped in time: on `main` to the next minor version before the release, and on `stable` after it to the next patch version with the fix of a patch release.

Builds outside CI are local builds, with the `-snapshot` version of `version.txt` and the `snapshot` channel, so `-dev` always is a build of `main` by CI. An SDK that is built locally has the `-dev` version, because tt adds that suffix to the SDK version of a project. Every build records its source, which System Info shows: the branch (`main`, `beta`, `stable`), the pull request (`pr/<number>`) or `local`.

An SDK with a beta or stable version is never overwritten, so an app's `target.sdk` always identifies the SDK it was built against.

### Apps

The app hub reads its catalog from `apps/<channel>/<major>/`, where `<major>` is the major version of the firmware. Before 1.0.0 it is the major and minor version (e.g. `0.8`), because minor versions can break compatibility. The firmware picks the catalog by the branch it was built for and its own version, not by the chosen update channel:

| Firmware                                                      | Catalog                  |
|---------------------------------------------------------------|--------------------------|
| `main`, and pull requests into `main` or another branch       | `apps/develop/<major>/`  |
| `beta`, and pull requests into `beta`                         | `apps/beta/<major>/`     |
| `stable`, and pull requests into `stable`                     | `apps/stable/<major>/`   |
| Local builds                                                  | The one of `main`, `beta` or `stable`, whichever the git branch started from |

The version of a pull request (`-snapshot`) doesn't tell its target branch, so CI records the catalog in the build, like the source. A device that switched channels keeps the catalog of the firmware it runs until it updates. Catalogs of older major versions stay published, so devices that don't update keep a working app hub.

The SDK version is the contract of the ABI: a change that breaks apps or kernel modules, such as a changed function, struct, enum value or behaviour, needs a new major version (minor before 1.0.0). Public structs have no size or version field.

An installed app is compatible when its `target.sdk` has the major version of the firmware (major and minor before 1.0.0) and isn't newer, ignoring the patch version, the same line as the catalogs. An app without kernel modules that is built for another SDK version still starts, and the Launcher shows it greyed out with a warning badge. Kernel modules use the structs of the kernel and of other modules, so the modules of a package are only loaded when its `target.sdk` is compatible: a package found at boot stays registered without them and its apps don't start, and an install of such a package is refused. App Details shows why the modules weren't loaded. A bare `.elf` or `.so` has no manifest and runs without a check, as a development feature. A switch of channel can move the firmware to another major version, forward or back. The app hub then offers the catalog build of each app that was built for another SDK version as an update, even when its `version.code` is lower, and the dialog that reports the firmware update tells the user to update the apps in the app hub.

TactilityApps has the same three branches as the firmware, and is promoted together with it:

| Branch   | SDK                                   | Catalog                  |
|----------|---------------------------------------|--------------------------|
| `main`   | `2.0.0-dev`                           | `apps/develop/<major>/`  |
| `beta`   | The newest beta SDK (`2.0.0-beta.N`)  | `apps/beta/<major>/`     |
| `stable` | `2.0.0`                               | `apps/stable/<major>/`   |

- The SDK version is set once for the project, without a suffix (`sdk.version=2.0.0` in `tactility.properties`), like `version.txt` of the firmware. App manifests don't set `target.sdk`.
- tt adds the suffix of the branch: `-dev` on `main` and other branches, the newest published beta SDK of the version on `beta`, and none on `stable`. `TT_SDK_CHANNEL` overrides the branch, e.g. in CI. The firmware CI names the newest beta SDK in `sdk/<version>-beta.json` on the CDN. A beta build can pick up a newer beta SDK without a change, which is accepted for beta.
- A manifest that sets `target.sdk` keeps it, so projects without `tactility.properties` work as before.
- The `.app` holds the SDK it was built with as `target.sdk`, so the catalog and devices see the full version.
- Promotions need no change to the SDK version: `main` is merged into `beta`, and `beta` into `stable`.
- Apps are adapted to breaking changes on `main`, as soon as they land in the firmware.
- When the firmware is promoted to `stable`, TactilityApps `beta` is promoted to `stable` and published before the firmware is approved. The catalog exists when devices update.
- Fixes are made where their urgency requires and merged down, as in the firmware.
- `version.code` of an app is never lower on a higher branch (`main` ≥ `beta` ≥ `stable`), so a device that moves to another channel doesn't see an older build as an update.

The `-dev` SDK is overwritten on every merge into `main` of the firmware, so the `develop` catalog can be older than the firmware that reads it. After a merge that breaks apps or modules, the latest build of TactilityApps `main` is run again by hand. Tactility Release Manager warns when that build is older than the SDK. TactilityAppPublisher publishes `beta` and `stable` by default, so other repositories only have a `develop` catalog when they choose to.

The `develop` channel no longer publishes builds of unmerged code: those go to `snapshot`.

Existing devices are moved to the new channels by an intermediate build, published on the old channels: devices on `main` move to `stable`, devices on `beta` move to `develop` and devices on `develop` move to `snapshot`. The old `beta` channel and the new `develop` channel both publish builds of `main`, so these devices keep the same builds.

The firmware and its settings use the channel names `stable`, `beta`, `develop` and `snapshot`, and each channel has a CDN folder of the same name. The firmware moves the channel that a user chose to the new names without asking (`unstable` becomes `develop`, `develop` becomes `snapshot`), and keeps the old setting for a rollback. When the name in the Software app changes (Main becomes Stable, Beta becomes Develop, Develop becomes Snapshot), the dialog that reports the successful update says so. Until devices with older firmware on the `beta` channel have updated, the `snapshot` folder keeps serving them the builds of `main`, so builds of the `snapshot` channel can only be published there after that. Until then, ad-hoc builds stay in the `develop` folder, where devices with older firmware on the `develop` channel find them. Devices on the new `develop` channel are offered those ad-hoc builds too, until the next merge into `main` replaces them.

The transition ended on 2026-12-10: ad-hoc builds are published to the `snapshot` folder, and builds of `main` only to the `develop` folder.

## Consequences

- `stable` becomes a regular release with a version tag.
- App developers get a preview period for breaking changes, with a published SDK.
- Changes reach `stable` one to four weeks after they are merged.
- Fixes on `beta` or `stable` need a merge down, or they are lost at the next promotion.
- The channel of ad-hoc builds is renamed from `develop` to `snapshot`, and `develop` becomes the channel of `main`. The Software app shows "Snapshot" for it, and the workflow that publishes pull requests (`publish-snapshot.yml`) publishes to the `snapshot` folder once the transition ends.
- `main` stays the branch that pull requests target. `beta` and `stable` are new branches, created from `main`.
- CI derives the version from the branch and creates the tags. Tags don't start builds.
- After a stable release, builds of `main` fail until `version.txt` is bumped, and builds of `beta` until the next promotion or bump.
- `beta` and `stable` need branch protection, because every push to them is published.
- The first release on these channels is 0.8.0, and 1.0.0 follows soon after. Before 1.0.0, minor versions can contain breaking changes, so each minor version has its own catalog.
- The app hub (`app_hub_catalog.cpp`) needs the channel and major version in the catalog path, and TactilityAppPublisher needs to publish to that path.
- TactilityApps gets `beta` and `stable` branches, and its publish workflow publishes them to their own catalogs.
- tt and the app tools of the SDK read `tactility.properties` and resolve the SDK of the branch.
- Devices with builds of `main` get apps that are built against the `-dev` SDK. After `version.txt` on `main` is bumped, they find no catalog until TactilityApps `main` targets the new version and is published.
- The `-dev` firmware and SDK keep one version while the ABI changes, so kernel modules that were built before a breaking change still load on newer `-dev` firmware and can crash it, until they are built and installed again. An app that is built again keeps its `version.code`, so it isn't offered as an update.
- A fix on `main` that a version in beta needs is made on `beta` separately once `main` has moved to the next version.
- A local build finds the branch it started from in the first-parent history of `origin/main`, `origin/beta` and `origin/stable`. Git doesn't record the target branch, so a branch from `main` that will be merged into `beta` reads the `develop` catalog locally.
- A merge down of a fix in TactilityApps can conflict on `version.code`. The higher one is kept.
- A merge into `stable` publishes the SDK right away, but the firmware only after an approval in the `stable` environment of GitHub, once the apps are published.
- The firmware keeps reading the old `channel` setting until devices with older firmware have updated. The first stable release replaces the intermediate build in the `stable` folder, and moves the devices that update late.
- Devices with older firmware on the `beta` channel that update after the transition get a build of the `snapshot` channel from the `snapshot` folder. With a saved channel they still move to `develop`. Without one they follow the channel of the build and end up on `snapshot`.

## Flow

One release cycle with a breaking change, from `main` to the stable release of 2.0.0:

```text
Step            1                2                3                4                5                6
Tactility
  main        ──●────────────────●────────────────●─────────────────────────────────────────────────────────────
                  breaking 2.0.0 │                │ merge down
                                 ▼                ▲
  beta        ───────────────────●────────────────●────────────────●────────────────────────────────────────────
                                   v2.0.0-beta.1    fix beta.2     │
                                                                   ▼
  stable      ─────────────────────────────────────────────────────●─────────────────────────────────●──────────
                                                                     tag v2.0.0                        OTA 2.0.0

SDK             2.0.0-dev        2.0.0-beta.1     2.0.0-beta.2     2.0.0

TactilityApps
  main        ──●────────────────●──────────────────────────────────────────────────────────────────────────────
                  2.0.0-dev      │
                  apps/develop/2 │
                                 ▼
  beta        ───────────────────●──────────────────────────────────────────────────●───────────────────────────
                                   sdk 2.0.0-beta.1                                 │
                                   apps/beta/2                                      ▼
  stable      ──────────────────────────────────────────────────────────────────────●───────────────────────────
                                                                                      sdk 2.0.0
                                                                                      apps/stable/2
```

1. A breaking change is merged into `main` and `version.txt` becomes `2.0.0`. The `develop` channel and the `2.0.0-dev` SDK are updated on every merge. TactilityApps `main` sets `sdk.version=2.0.0`, adapts the apps and publishes to `apps/develop/2/`.
2. `main` is promoted to `beta` as `v2.0.0-beta.1`, which publishes its SDK. TactilityApps `main` is promoted to `beta`, builds against that SDK and publishes to `apps/beta/2/`.
3. A fix on `beta` is published as `v2.0.0-beta.2` and merged down into `main`. The apps pick up this SDK with their next build on `beta`.
4. `beta` is promoted to `stable`. CI tags it `v2.0.0` and publishes the `2.0.0` SDK.
5. TactilityApps `beta` is promoted to `stable`, builds against the `2.0.0` SDK and publishes to `apps/stable/2/`.
6. The firmware is approved and published on the `stable` channel. Devices update and find the catalog in `apps/stable/2/`.
7. TactilityDocs gets the documentation of the release: `docs/main/` is copied to `docs/v2.0.0/` and pushed to `main`, which publishes https://docs.tactilityproject.org/v2.0.0/.
