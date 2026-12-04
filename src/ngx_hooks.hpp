// SPDX-License-Identifier: MIT
// Hooks on NVIDIA NGX (the driver's _nvngx.dll) to see RDR2's DLSS Super Resolution calls.
// RDR2 links the NGX SDK statically and calls the Vulkan entry points exported by _nvngx.dll.
// From those calls we read the depth buffer, the motion vectors, the jitter and the DLSS flags.
#pragma once

#include "common.hpp"

namespace dlssg::ngx
{
	// Hooks LoadLibraryExW so the NGX hooks go in the moment the game loads NGX.
	bool install_load_library_hook();
	// Installs the NGX hooks if the NGX module is loaded and not hooked yet. Cheap; called every frame.
	void poll_install();

	struct stats
	{
		bool hooked = false;
		std::string module_name;
		uint32_t dlss_features_created = 0;
		uint64_t dlss_evaluates = 0;
		uint32_t create_flags = 0;
		bool create_flags_known = false;
	};
	stats get_stats();
}
