// SPDX-License-Identifier: MIT
// User settings, stored in the [DLSSG_RDR2] section of ReShade.ini.
#pragma once

#include "common.hpp"

namespace dlssg
{
	// How the depth and motion vector images that RDR2 hands to DLSS are passed on to DLSS-G.
	enum class input_mode : int
	{
		// Copy them into images owned by the addon with a compute pass (default, most robust).
		copy = 0,
		// Tag the game's own images and let Streamline copy them right away.
		tag_now = 1,
		// Tag the game's own images and let Streamline read them at present time.
		tag_until_present = 2,
	};

	struct settings
	{
		// --- Read once at startup (need a game restart) ---

		// Master switch. When off the addon installs no hooks at all.
		bool enabled = true;
		// Give DLSS-G a native Vulkan optical flow queue when the GPU has one (RTX 40/50).
		bool native_optical_flow = true;
		// Let Streamline download newer plugins from NVIDIA (over-the-air updates).
		bool allow_ota = false;
		// Refuse to load Streamline DLLs that are not signed by NVIDIA.
		bool verify_signature = true;
		// Streamline log level: 0 = off, 1 = default, 2 = verbose. Logs go into the Streamline folder.
		int streamline_log_level = 1;
		// Modules whose Vulkan calls are routed through Streamline (comma separated).
		std::string game_modules = "RDR2.exe";
		// Folder that holds sl.interposer.dll and the other Streamline files.
		std::wstring streamline_dir;

		// --- Can be changed while the game runs ---

		std::atomic<bool> frame_generation { true };
		// Total frames shown per rendered frame: 2 = 2x (one generated frame), 3 = 3x, 4 = 4x ...
		std::atomic<int> multiplier { 2 };
		// 1 = Reflex on, 2 = Reflex on + boost. DLSS-G needs Reflex, so 0 is not offered.
		std::atomic<int> reflex_mode { 1 };
		// Call Reflex sleep after every present (lower latency, recommended).
		std::atomic<bool> reflex_sleep { true };
		// Optional frame rate cap through Reflex, in FPS of rendered frames. 0 = off.
		std::atomic<int> reflex_fps_limit { 0 };
		std::atomic<int> input_mode { static_cast<int>(dlssg::input_mode::copy) };
		// Image layout the depth and motion vector images are in when RDR2 calls DLSS.
		std::atomic<int> input_layout { VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
		// -1 = take it from the game's DLSS flags, 0 = normal depth, 1 = inverted depth.
		std::atomic<int> depth_inverted { -1 };
		// Camera values used to build the projection matrices DLSS-G asks for.
		std::atomic<float> camera_fov_deg { 60.0f };
		std::atomic<float> camera_near { 0.05f };
		std::atomic<float> camera_far { 15000.0f };
		// Debug: show only the generated frames.
		std::atomic<bool> show_only_generated { false };
		// Let DLSS-G detect full screen menus on its own and pause generation there.
		std::atomic<bool> menu_detection { true };
		// 0 = block the presenting queue (safe default), 1 = block no client queues.
		std::atomic<int> queue_parallelism { 0 };
		// Virtual key that toggles frame generation (0 = none). Default: F9 (0x78).
		std::atomic<int> toggle_key { 0x78 };
	};

	settings &get_settings();
	void load_settings();
	void save_settings();
}
