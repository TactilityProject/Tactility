// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/bindings/bindings.h>
#include <drivers/ek79007.h>

// The devicetree compiler derives the expected config typedef name from the compatible
// string's suffix (e.g. "fitipower,ek79007" -> ek79007_config_dt), not from the node name or driver
// name, so the tag here must match that exactly.
DEFINE_DEVICETREE(ek79007, struct Ek79007Config)
