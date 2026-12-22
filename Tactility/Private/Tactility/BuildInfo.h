// SPDX-License-Identifier: Apache-2.0
#pragma once

extern "C" {
/** The git commit hash that the firmware was built from, empty when unknown */
extern const char tt_build_git_commit[];
/** When the firmware was built, in seconds since the Unix epoch (UTC) */
extern const long long tt_build_timestamp;
/** The release channel that the firmware was published to: "stable", "beta", "develop" or "snapshot" (ADR 0023) */
extern const char tt_build_channel[];
/** Where the firmware was built: "main", "beta" or "stable" for those branches, "pr/<number>" for a pull request, or "local" */
extern const char tt_build_source[];
/** The app catalog of the branch that the firmware is for: "develop", "beta" or "stable" (ADR 0023) */
extern const char tt_build_catalog[];
}
