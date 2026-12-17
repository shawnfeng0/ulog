#pragma once

// ulog.h — single public entry point.
//
// In C++ translation units, includes the C++17 core (ulog/logger.h).
// In pure C translation units, includes the thin C bridge (ulog/ulog_c.h).
// C++ callers that also need C bridge functions (logger_create / LOGGER_INFO)
// can explicitly include "ulog/ulog_c.h".

#ifdef __cplusplus
#  include "ulog/logger.h"
#else
#  include "ulog/ulog_c.h"
#endif
