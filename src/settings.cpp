// SPDX-License-Identifier: MIT
#include "settings.hpp"
#include "version.hpp"
#include "log.hpp"

#include <reshade.hpp>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>

namespace dlssg
{
	static constexpr const char *k_section = "DLSSG_RDR2";

	settings &get_settings()
	{
		static settings instance;
		return instance;
	}

	static bool read_string(const char *key, std::string &value)
	{
		size_t size = 0;
		if (!reshade::get_config_value(nullptr, k_section, key, nullptr, &size) || size == 0)
			return false;
		std::string buffer(size, '\0');
		if (!reshade::get_config_value(nullptr, k_section, key, buffer.data(), &size))
			return false;
		buffer.resize(size > 0 ? size - 1 : 0); // drop null terminator
		value = buffer;
		return true;
	}

	static void read_bool(const char *key, bool &value)
	{
		std::string s;
		if (read_string(key, s) && !s.empty())
			value = std::atoi(s.c_str()) != 0;
	}
	static void read_bool(const char *key, std::atomic<bool> &value)
	{
		bool v = value.load();
		read_bool(key, v);
		value = v;
	}

	static void read_int(const char *key, int &value)
	{
		std::string s;
		if (read_string(key, s) && !s.empty())
			value = static_cast<int>(std::strtol(s.c_str(), nullptr, 0)); // allows 0x.. for key codes
	}
	static void read_int(const char *key, std::atomic<int> &value)
	{
		int v = value.load();
		read_int(key, v);
		value = v;
	}

	static void read_float(const char *key, std::atomic<float> &value)
	{
		std::string s;
		if (read_string(key, s) && !s.empty())
			value = static_cast<float>(std::atof(s.c_str()));
	}

	static void write_string(const char *key, const std::string &value)
	{
		reshade::set_config_value(nullptr, k_section, key, value.c_str());
	}
	static void write_int(const char *key, int value)
	{
		write_string(key, std::to_string(value));
	}
	static void write_float(const char *key, float value)
	{
		char buffer[32];
		std::snprintf(buffer, sizeof(buffer), "%.4g", value);
		write_string(key, buffer);
	}

	void load_settings()
	{
		settings &s = get_settings();

		read_bool("Enabled", s.enabled);
		read_bool("NativeOpticalFlow", s.native_optical_flow);
		read_bool("AllowOTA", s.allow_ota);
		read_bool("VerifySignature", s.verify_signature);
		read_int("StreamlineLogLevel", s.streamline_log_level);
		read_string("GameModules", s.game_modules);

		std::string dir;
		if (read_string("StreamlineDir", dir) && !dir.empty())
		{
			std::wstring wdir = widen(dir);
			// Relative paths are relative to the addon folder (the game folder)
			if (wdir.size() < 2 || (wdir[1] != L':' && !(wdir[0] == L'\\' && wdir[1] == L'\\')))
				wdir = addon_directory() + wdir;
			if (wdir.back() != L'\\' && wdir.back() != L'/')
				wdir += L'\\';
			s.streamline_dir = wdir;
		}
		else
		{
			s.streamline_dir = addon_directory() + L"dlssg-rdr2\\";
		}

		read_bool("FrameGeneration", s.frame_generation);
		read_int("Multiplier", s.multiplier);
		read_int("ReflexMode", s.reflex_mode);
		read_bool("ReflexSleep", s.reflex_sleep);
		read_int("ReflexFpsLimit", s.reflex_fps_limit);
		read_int("InputMode", s.input_mode);
		read_int("InputLayout", s.input_layout);
		read_int("DepthInverted", s.depth_inverted);
		read_float("CameraFOV", s.camera_fov_deg);
		read_float("CameraNear", s.camera_near);
		read_float("CameraFar", s.camera_far);
		read_bool("ShowOnlyGenerated", s.show_only_generated);
		read_bool("MenuDetection", s.menu_detection);
		read_int("QueueParallelism", s.queue_parallelism);
		read_int("ToggleKey", s.toggle_key);

		// Sanitize
		s.multiplier = std::clamp(s.multiplier.load(), 2, 6);
		s.reflex_mode = std::clamp(s.reflex_mode.load(), 1, 2);
		s.input_mode = std::clamp(s.input_mode.load(), 0, 2);
		s.depth_inverted = std::clamp(s.depth_inverted.load(), -1, 1);
		s.queue_parallelism = std::clamp(s.queue_parallelism.load(), 0, 1);
		s.reflex_fps_limit = std::clamp(s.reflex_fps_limit.load(), 0, 1000);
		s.camera_fov_deg = std::clamp(s.camera_fov_deg.load(), 10.0f, 150.0f);
		if (!(s.camera_near.load() > 0.0f))
			s.camera_near = 0.05f;
		if (!(s.camera_far.load() > s.camera_near.load()))
			s.camera_far = s.camera_near.load() * 1000.0f;

		LOG_INFO("Version " DLSSG_RDR2_VERSION ". Settings loaded: enabled=%d fg=%d multiplier=%d reflex=%d input_mode=%d streamline_dir='%s'",
			s.enabled ? 1 : 0, s.frame_generation.load() ? 1 : 0, s.multiplier.load(), s.reflex_mode.load(),
			s.input_mode.load(), narrow(s.streamline_dir).c_str());
	}

	void save_settings()
	{
		const settings &s = get_settings();

		write_int("Enabled", s.enabled ? 1 : 0);
		write_int("NativeOpticalFlow", s.native_optical_flow ? 1 : 0);
		write_int("AllowOTA", s.allow_ota ? 1 : 0);
		write_int("VerifySignature", s.verify_signature ? 1 : 0);
		write_int("StreamlineLogLevel", s.streamline_log_level);
		write_string("GameModules", s.game_modules);

		write_int("FrameGeneration", s.frame_generation ? 1 : 0);
		write_int("Multiplier", s.multiplier);
		write_int("ReflexMode", s.reflex_mode);
		write_int("ReflexSleep", s.reflex_sleep ? 1 : 0);
		write_int("ReflexFpsLimit", s.reflex_fps_limit);
		write_int("InputMode", s.input_mode);
		write_int("InputLayout", s.input_layout);
		write_int("DepthInverted", s.depth_inverted);
		write_float("CameraFOV", s.camera_fov_deg);
		write_float("CameraNear", s.camera_near);
		write_float("CameraFar", s.camera_far);
		write_int("ShowOnlyGenerated", s.show_only_generated ? 1 : 0);
		write_int("MenuDetection", s.menu_detection ? 1 : 0);
		write_int("QueueParallelism", s.queue_parallelism);
		write_int("ToggleKey", s.toggle_key);
	}
}
