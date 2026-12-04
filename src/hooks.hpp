// SPDX-License-Identifier: MIT
// Thin wrapper around MinHook.
#pragma once

#include "common.hpp"

namespace dlssg::hooks
{
	bool initialize();
	// Creates and enables an inline hook. 'original' receives a trampoline to the unhooked function.
	bool create(void *target, void *detour, void **original, const char *name);
	// Disables and removes every hook created through this module.
	void uninstall_all();

	template <typename T>
	inline bool create(void *target, T detour, T *original, const char *name)
	{
		return create(target, reinterpret_cast<void *>(detour), reinterpret_cast<void **>(original), name);
	}
}
