// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <Tactility/app/automatron/Session.h>

namespace tt::app::automatron {

error_t scriptRun(Session* session, const char* script, const char* sourceName);

} // namespace tt::app::automatron
