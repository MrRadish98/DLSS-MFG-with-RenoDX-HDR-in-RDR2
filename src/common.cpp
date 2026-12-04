// SPDX-License-Identifier: MIT
#include "common.hpp"
#include "log.hpp"

#include <reshade.hpp>

#include <cstdarg>
#include <cstdio>
#include <cwctype>
#include <mutex>
#include <unordered_set>

namespace dlssg
{
	void report_lock_timeout(const char *name)
	{
		static std::atomic<int> s_reported { 0 };
		if (s_reported.fetch_add(1) < 10)
			LOG_ERROR("Lock '%s' was not released for 2 seconds; continuing without it. Please send ReShade.log.", name);
	}

	HMODULE g_addon_module = nullptr;

	HMODULE module_from_address(const void *address)
	{
		HMODULE module = nullptr;
		GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			static_cast<LPCWSTR>(address), &module);
		return module;
	}

	std::wstring module_file_name(HMODULE module)
	{
		if (module == nullptr)
			return {};

		wchar_t path[MAX_PATH * 2] = {};
		const DWORD len = GetModuleFileNameW(module, path, static_cast<DWORD>(std::size(path)));
		std::wstring name(path, len);
		if (const size_t slash = name.find_last_of(L"\\/"); slash != std::wstring::npos)
			name.erase(0, slash + 1);
		for (wchar_t &c : name)
			c = static_cast<wchar_t>(std::towlower(c));
		return name;
	}

	const std::wstring &addon_directory()
	{
		static const std::wstring directory = []() {
			wchar_t path[MAX_PATH * 2] = {};
			const DWORD len = GetModuleFileNameW(g_addon_module, path, static_cast<DWORD>(std::size(path)));
			std::wstring dir(path, len);
			if (const size_t slash = dir.find_last_of(L"\\/"); slash != std::wstring::npos)
				dir.erase(slash + 1);
			return dir;
		}();
		return directory;
	}

	std::string narrow(const std::wstring &s)
	{
		if (s.empty())
			return {};
		const int len = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
		std::string out(static_cast<size_t>(len), '\0');
		WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len, nullptr, nullptr);
		return out;
	}

	std::wstring widen(const std::string &s)
	{
		if (s.empty())
			return {};
		const int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
		std::wstring out(static_cast<size_t>(len), L'\0');
		MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
		return out;
	}
}

namespace dlssg::log
{
	static void vwrite(level lvl, const char *format, va_list args)
	{
		char buffer[2048];
		const int prefix = std::snprintf(buffer, sizeof(buffer), "[DLSSG] ");
		std::vsnprintf(buffer + prefix, sizeof(buffer) - static_cast<size_t>(prefix), format, args);
		reshade::log::message(static_cast<reshade::log::level>(lvl), buffer);
	}

	void write(level lvl, const char *format, ...)
	{
		va_list args;
		va_start(args, format);
		vwrite(lvl, format, args);
		va_end(args);
	}

	void write_once(level lvl, const char *format, ...)
	{
		static std::mutex mutex;
		static std::unordered_set<const void *> seen;
		{
			const std::lock_guard<std::mutex> lock(mutex);
			if (!seen.insert(format).second)
				return;
		}

		va_list args;
		va_start(args, format);
		vwrite(lvl, format, args);
		va_end(args);
	}
}
