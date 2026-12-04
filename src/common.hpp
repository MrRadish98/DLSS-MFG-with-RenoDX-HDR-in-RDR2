// SPDX-License-Identifier: MIT
// Shared includes and small helpers used by every translation unit.
#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

// All Vulkan entry points are called through function pointers; the addon never links vulkan-1.lib.
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

#include <atomic>
#include <iterator>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#if defined(_MSC_VER)
#include <intrin.h>
#pragma intrinsic(_ReturnAddress)
#define DLSSG_RETURN_ADDRESS() _ReturnAddress()
#else
#define DLSSG_RETURN_ADDRESS() __builtin_return_address(0)
#endif

namespace dlssg
{
	// Lock for the short bookkeeping sections inside the Vulkan hooks (device map, surface list, stats).
	// It spins and yields instead of using a kernel-backed lock, and gives up after a timeout, logging
	// the lock's name, instead of hanging the game forever.
	void report_lock_timeout(const char *name);

	class spin_lock
	{
	public:
		bool lock(const char *name) noexcept
		{
			ULONGLONG start = 0;
			for (uint32_t spins = 0;; ++spins)
			{
				if (!_locked.load(std::memory_order_relaxed) && !_locked.exchange(true, std::memory_order_acquire))
					return true;
				if (spins < 256)
				{
					YieldProcessor();
					continue;
				}
				const ULONGLONG now = GetTickCount64();
				if (start == 0)
					start = now;
				else if (now - start > 2000)
				{
					report_lock_timeout(name);
					return false;
				}
				SwitchToThread();
			}
		}
		void unlock() noexcept { _locked.store(false, std::memory_order_release); }

	private:
		std::atomic<bool> _locked { false };
	};

	class spin_guard
	{
	public:
		spin_guard(spin_lock &lock, const char *name) noexcept : _lock(lock), _owned(lock.lock(name)) {}
		~spin_guard() { if (_owned) _lock.unlock(); }
		spin_guard(const spin_guard &) = delete;
		spin_guard &operator=(const spin_guard &) = delete;

	private:
		spin_lock &_lock;
		bool _owned;
	};

	// Vulkan dispatchable handles (VkInstance, VkPhysicalDevice, VkDevice, VkQueue, VkCommandBuffer)
	// start with a pointer to the loader dispatch table, which is shared by all handles of one device.
	template <typename T>
	inline void *dispatch_key(T handle)
	{
		return handle != nullptr ? *reinterpret_cast<void *const *>(handle) : nullptr;
	}

	// Module that contains the given code address (no reference is added).
	HMODULE module_from_address(const void *address);

	// File name (without directory) of a module, lower case.
	std::wstring module_file_name(HMODULE module);

	// Directory of the addon module, with a trailing backslash.
	const std::wstring &addon_directory();

	std::string narrow(const std::wstring &s);
	std::wstring widen(const std::string &s);

	extern HMODULE g_addon_module;
}
