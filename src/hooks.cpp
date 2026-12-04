// SPDX-License-Identifier: MIT
#include "hooks.hpp"
#include "log.hpp"

#include <MinHook.h>

namespace dlssg::hooks
{
	static std::mutex s_mutex;
	static bool s_initialized = false;
	static std::vector<void *> s_targets;

	bool initialize()
	{
		const std::lock_guard<std::mutex> lock(s_mutex);
		if (s_initialized)
			return true;

		const MH_STATUS status = MH_Initialize();
		if (status != MH_OK && status != MH_ERROR_ALREADY_INITIALIZED)
		{
			LOG_ERROR("MinHook initialization failed: %s", MH_StatusToString(status));
			return false;
		}
		s_initialized = true;
		return true;
	}

	bool create(void *target, void *detour, void **original, const char *name)
	{
		if (target == nullptr)
		{
			LOG_WARN("Cannot hook %s: function not found.", name);
			return false;
		}

		const std::lock_guard<std::mutex> lock(s_mutex);
		if (!s_initialized)
			return false;

		MH_STATUS status = MH_CreateHook(target, detour, original);
		if (status != MH_OK)
		{
			LOG_ERROR("Failed to create hook for %s: %s", name, MH_StatusToString(status));
			return false;
		}

		status = MH_EnableHook(target);
		if (status != MH_OK)
		{
			LOG_ERROR("Failed to enable hook for %s: %s", name, MH_StatusToString(status));
			MH_RemoveHook(target);
			return false;
		}

		s_targets.push_back(target);
		LOG_DEBUG("Hooked %s at %p.", name, target);
		return true;
	}

	void uninstall_all()
	{
		const std::lock_guard<std::mutex> lock(s_mutex);
		if (!s_initialized)
			return;

		MH_DisableHook(MH_ALL_HOOKS);
		for (void *target : s_targets)
			MH_RemoveHook(target);
		s_targets.clear();
		MH_Uninitialize();
		s_initialized = false;
	}
}
