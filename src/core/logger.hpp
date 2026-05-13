// logger.hpp — single-file rotating logger for MariusHybridFX.
//
// Writes to %LOCALAPPDATA%\FiveM\FiveM.app\plugins\MariusHybridFX.log.
// Thread-safe (one global mutex). No external deps.

#pragma once

#include <string>

namespace mhfx::log {

// Initialise the log file. Truncates previous file. Safe to call once at DllMain.
bool init();

// Flush and close. Called on detach.
void shutdown();

// printf-style logging. Adds timestamp + thread id + newline.
void info (const char* fmt, ...);
void warn (const char* fmt, ...);
void error(const char* fmt, ...);

// Returns the absolute log file path (after init()).
const std::string& path();

} // namespace mhfx::log
