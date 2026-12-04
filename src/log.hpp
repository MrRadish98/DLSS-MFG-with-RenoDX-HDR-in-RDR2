// SPDX-License-Identifier: MIT
// Logging into ReShade's log file (ReShade.log next to RDR2.exe), prefixed with [DLSSG].
#pragma once

namespace dlssg::log
{
	enum class level : int
	{
		error = 1,
		warning = 2,
		info = 3,
		debug = 4,
	};

	void write(level lvl, const char *format, ...)
#if defined(__GNUC__)
		__attribute__((format(printf, 2, 3)))
#endif
		;

	// Logs a message at most once per process (keyed by the format string address).
	void write_once(level lvl, const char *format, ...);
}

#define LOG_ERROR(...) ::dlssg::log::write(::dlssg::log::level::error, __VA_ARGS__)
#define LOG_WARN(...) ::dlssg::log::write(::dlssg::log::level::warning, __VA_ARGS__)
#define LOG_INFO(...) ::dlssg::log::write(::dlssg::log::level::info, __VA_ARGS__)
#define LOG_DEBUG(...) ::dlssg::log::write(::dlssg::log::level::debug, __VA_ARGS__)
#define LOG_WARN_ONCE(...) ::dlssg::log::write_once(::dlssg::log::level::warning, __VA_ARGS__)
#define LOG_INFO_ONCE(...) ::dlssg::log::write_once(::dlssg::log::level::info, __VA_ARGS__)
