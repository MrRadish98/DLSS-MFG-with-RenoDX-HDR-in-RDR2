// SPDX-License-Identifier: MIT
//
// DLSS Frame Generation for Red Dead Redemption 2 (Vulkan), as a ReShade addon.
// Designed to sit alongside RenoDX's rdr2vk addon (HDR) without touching its work.
//
// How the pieces fit:
//   addon.cpp      ReShade entry point, settings UI, Vulkan 1.3 instance request
//   vk_hooks.cpp   hooks on vulkan-1.dll, routes the game's swap chain calls to Streamline
//   sl_bridge.cpp  Streamline (manual hooking): device setup, tags, constants, markers, present
//   ngx_hooks.cpp  hooks on NGX to read the depth and motion vectors RDR2 gives DLSS
//   input_copy.cpp compute pass that copies those inputs into images the addon owns

#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>

#include "common.hpp"
#include "log.hpp"
#include "ngx_hooks.hpp"
#include "settings.hpp"
#include "sl_bridge.hpp"
#include "vk_hooks.hpp"
#include "version.hpp"

#include <algorithm>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>

using namespace dlssg;

namespace
{
	// ReShade calls this before the game's vkCreateInstance goes down the layer chain.
	// The addon was just loaded, the game has no device yet: the right moment to hook the loader.
	bool on_create_device(reshade::api::device_api api, uint32_t &api_version)
	{
		if (api != reshade::api::device_api::vulkan || !get_settings().enabled)
			return false;

		vk::install();

		// Vulkan 1.2/1.3 feature structures (needed by Streamline) require a 1.3 instance.
		// ReShade encodes the version as major << 12 | minor << 8.
		constexpr uint32_t k_vulkan_1_3 = (1u << 12) | (3u << 8);
		if (api_version < k_vulkan_1_3)
		{
			LOG_INFO("Requesting a Vulkan 1.3 instance (game asked for %u.%u).", api_version >> 12, (api_version >> 8) & 0xF);
			api_version = k_vulkan_1_3;
			return true;
		}
		return false;
	}

	// The swap chain ReShade sees is the real one (after RenoDX changed its format). With Streamline in
	// between, the game draws into Streamline's copies, which keep the format the game asked for.
	void on_init_swapchain(reshade::api::swapchain *swapchain, bool resize)
	{
		if (swapchain == nullptr || swapchain->get_device() == nullptr || swapchain->get_device()->get_api() != reshade::api::device_api::vulkan)
			return;
		const reshade::api::resource_desc desc = swapchain->get_device()->get_resource_desc(swapchain->get_back_buffer(0));
		const char *name = "other";
		switch (desc.texture.format)
		{
		case reshade::api::format::b8g8r8a8_unorm: case reshade::api::format::b8g8r8a8_typeless: case reshade::api::format::b8g8r8a8_unorm_srgb: name = "8-bit SDR"; break;
		case reshade::api::format::r8g8b8a8_unorm: case reshade::api::format::r8g8b8a8_typeless: case reshade::api::format::r8g8b8a8_unorm_srgb: name = "8-bit SDR"; break;
		case reshade::api::format::r10g10b10a2_unorm: case reshade::api::format::r10g10b10a2_typeless: case reshade::api::format::b10g10r10a2_unorm: name = "10-bit (HDR10)"; break;
		case reshade::api::format::r16g16b16a16_float: case reshade::api::format::r16g16b16a16_typeless: name = "16-bit float (scRGB)"; break;
		default: break;
		}
		LOG_INFO("Real swap chain%s: %ux%u, ReShade format %u (%s), %u buffers.", resize ? " (resized)" : "",
			desc.texture.width, desc.texture.height, static_cast<unsigned int>(desc.texture.format), name, swapchain->get_back_buffer_count());
	}

	void on_reshade_present(reshade::api::effect_runtime *runtime)
	{
		settings &cfg = get_settings();
		const int key = cfg.toggle_key.load();
		if (key > 0 && key < 256 && runtime->is_key_pressed(static_cast<uint32_t>(key)))
		{
			cfg.frame_generation = !cfg.frame_generation.load();
			save_settings();
			LOG_INFO("Frame generation toggled %s with the hotkey.", cfg.frame_generation.load() ? "on" : "off");
		}
	}

	const char *load_state_text(sl_bridge::load_state state)
	{
		switch (state)
		{
		case sl_bridge::load_state::not_attempted: return "waiting for the game's device";
		case sl_bridge::load_state::missing_files: return "Streamline files missing";
		case sl_bridge::load_state::foreign_streamline: return "another Streamline is loaded";
		case sl_bridge::load_state::signature_failed: return "signature check failed";
		case sl_bridge::load_state::load_failed: return "failed to load";
		case sl_bridge::load_state::init_failed: return "initialization failed";
		case sl_bridge::load_state::dlssg_unavailable: return "DLSS-G unavailable";
		case sl_bridge::load_state::initialized: return "running";
		}
		return "?";
	}

	void status_line(const char *label, bool good, const char *format, ...)
	{
		char text[512];
		va_list args;
		va_start(args, format);
		std::vsnprintf(text, sizeof(text), format, args);
		va_end(args);

		ImGui::TextUnformatted(label);
		ImGui::SameLine(170.0f);
		ImGui::TextColored(good ? ImVec4(0.45f, 0.85f, 0.45f, 1.0f) : ImVec4(0.95f, 0.65f, 0.25f, 1.0f), "%s", text);
	}

	void draw_settings(reshade::api::effect_runtime *)
	{
		settings &cfg = get_settings();
		bool changed = false;

		const sl_bridge::status st = sl_bridge::get_status();
		const vk::stats vs = vk::get_stats();
		const ngx::stats ns = ngx::get_stats();

		ImGui::TextDisabled("DLSS-G for RDR2 %s", DLSSG_RDR2_VERSION);

		if (!cfg.enabled)
		{
			ImGui::TextWrapped("The addon is disabled (Enabled=0 in the [DLSSG_RDR2] section of ReShade.ini). Restart the game after enabling it.");
			return;
		}

		// --- Status ---
		ImGui::SeparatorText("Status");
		status_line("Vulkan hooks", vk::installed(), "%s", vk::installed() ? "installed" : "not installed (is the game running on Vulkan?)");
		if (vs.device_seen)
			status_line("GPU", vs.device_is_nvidia, "%s", vs.device_is_nvidia ? "NVIDIA" : "not NVIDIA (DLSS-G needs RTX 40/50)");
		status_line("Streamline", st.state == sl_bridge::load_state::initialized,
			st.state == sl_bridge::load_state::initialized ? "%s (%u.%u.%u)" : "%s", load_state_text(st.state), st.sl_version_major, st.sl_version_minor, st.sl_version_build);
		if (st.state != sl_bridge::load_state::initialized && st.state != sl_bridge::load_state::not_attempted && !st.message.empty())
			ImGui::TextWrapped("%s", st.message.c_str());
		status_line("Device", st.device_attached, "%s", st.device_attached ? (st.native_optical_flow ? "attached (native optical flow)" : "attached (optical flow interop)") : "not attached");
		if (st.swapchain_active)
			status_line("Swap chain", true, "%ux%u, format %d, color space %d", st.swapchain_width, st.swapchain_height, st.swapchain_format, st.swapchain_color_space);
		status_line("DLSS hooks", ns.hooked, "%s", ns.hooked ? ns.module_name.c_str() : "NGX not loaded yet");
		if (st.last_frame_had_dlss)
		{
			status_line("DLSS inputs", true, "render %ux%u, motion vectors %ux%u, depth %s",
				st.render_width, st.render_height, st.mvec_width, st.mvec_height, st.depth_inverted ? "inverted" : "normal");
		}
		else
		{
			status_line("DLSS inputs", false, "%s", "none this frame");
			ImGui::TextWrapped("Set the game's upscaling to DLSS (any quality mode). Menus and loading screens never have DLSS, so nothing is generated there.");
		}
		if (st.gameplay)
			status_line("Gameplay", true, "%s", "detected, frame generation allowed");
		else if (!st.window_focused)
			status_line("Gameplay", false, "%s", "paused: game window is not in front");
		else
			status_line("Gameplay", false, "waiting for DLSS frames (%u of 60)", st.dlss_streak);
		if (st.dlssg_state_valid)
		{
			status_line("DLSS-G", st.dlssg_status == 0, "%s, %u frame(s) per present, up to %u generated", sl_bridge::dlssg_status_to_string(st.dlssg_status),
				st.frames_actually_presented, st.max_frames_to_generate);
			if (st.vram_bytes != 0)
				ImGui::TextDisabled("Estimated VRAM use: %.0f MB", static_cast<double>(st.vram_bytes) / (1024.0 * 1024.0));
		}
		ImGui::TextDisabled("Frames: %" PRIu64 " with DLSS, %" PRIu64 " without, %" PRIu64 " extra evaluations ignored",
			st.dlss_frames, st.frames_without_dlss, st.extra_evaluates);

		// --- Controls ---
		ImGui::SeparatorText("Frame generation");

		bool fg = cfg.frame_generation.load();
		char fg_label[64];
		if (cfg.toggle_key.load() >= 0x70 && cfg.toggle_key.load() <= 0x87)
			std::snprintf(fg_label, sizeof(fg_label), "Enable frame generation (F%d)", cfg.toggle_key.load() - 0x70 + 1);
		else
			std::snprintf(fg_label, sizeof(fg_label), "Enable frame generation");
		if (ImGui::Checkbox(fg_label, &fg))
		{
			cfg.frame_generation = fg;
			changed = true;
		}

		{
			static const char *const k_multipliers[] = { "2x", "3x", "4x", "5x", "6x" };
			int max_multiplier = 6;
			if (st.dlssg_state_valid && st.max_frames_to_generate > 0)
				max_multiplier = static_cast<int>(std::min<uint32_t>(st.max_frames_to_generate + 1, 6));
			int index = cfg.multiplier.load() - 2;
			if (ImGui::Combo("Multiplier", &index, k_multipliers, max_multiplier - 1))
			{
				cfg.multiplier = index + 2;
				changed = true;
			}
			ImGui::SetItemTooltip("3x and higher need an RTX 50 series GPU (multi frame generation).");
		}

		{
			static const char *const k_reflex[] = { "On", "On + Boost" };
			int index = cfg.reflex_mode.load() - 1;
			if (ImGui::Combo("NVIDIA Reflex", &index, k_reflex, 2))
			{
				cfg.reflex_mode = index + 1;
				changed = true;
			}
			ImGui::SetItemTooltip("DLSS Frame Generation always runs with Reflex.");

			bool sleep = cfg.reflex_sleep.load();
			if (ImGui::Checkbox("Reflex sleep (lower latency)", &sleep))
			{
				cfg.reflex_sleep = sleep;
				changed = true;
			}

			int limit = cfg.reflex_fps_limit.load();
			if (ImGui::SliderInt("Rendered FPS limit", &limit, 0, 240, limit == 0 ? "off" : "%d"))
			{
				cfg.reflex_fps_limit = limit;
				changed = true;
			}
			ImGui::SetItemTooltip("Caps the frames the game renders (before generation). 0 = off.\nUse this instead of the in-game or driver limiter.");
		}

		if (ImGui::CollapsingHeader("Advanced"))
		{
			{
				static const char *const k_modes[] = { "Copy (recommended)", "Tag game images, copy now", "Tag game images, read at present" };
				int mode = cfg.input_mode.load();
				if (ImGui::Combo("Input handling", &mode, k_modes, 3))
				{
					cfg.input_mode = mode;
					changed = true;
				}
				ImGui::SetItemTooltip("How the depth and motion vectors RDR2 gives DLSS reach DLSS-G.\nTry another mode if generated frames show garbage.");
			}
			{
				static const char *const k_layouts[] = { "Shader read-only", "General", "Depth read-only" };
				static const int k_layout_values[] = { VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL };
				int index = 0;
				for (int i = 0; i < 3; ++i)
					if (k_layout_values[i] == cfg.input_layout.load())
						index = i;
				if (ImGui::Combo("Input image layout", &index, k_layouts, 3))
				{
					cfg.input_layout = k_layout_values[index];
					changed = true;
				}
				ImGui::SetItemTooltip("Layout of the game's DLSS inputs when DLSS runs. Only change this if the Vulkan validation layer complains.");
			}
			{
				static const char *const k_depth[] = { "Auto (from DLSS flags)", "Normal", "Inverted" };
				int index = cfg.depth_inverted.load() + 1;
				if (ImGui::Combo("Depth", &index, k_depth, 3))
				{
					cfg.depth_inverted = index - 1;
					changed = true;
				}
			}
			{
				float fov = cfg.camera_fov_deg.load();
				if (ImGui::SliderFloat("Camera FOV (vertical)", &fov, 30.0f, 110.0f, "%.0f deg"))
				{
					cfg.camera_fov_deg = fov;
					changed = true;
				}
				float near_plane = cfg.camera_near.load();
				if (ImGui::SliderFloat("Camera near plane", &near_plane, 0.01f, 1.0f, "%.3f", ImGuiSliderFlags_Logarithmic))
				{
					cfg.camera_near = near_plane;
					changed = true;
				}
				float far_plane = cfg.camera_far.load();
				if (ImGui::SliderFloat("Camera far plane", &far_plane, 100.0f, 50000.0f, "%.0f", ImGuiSliderFlags_Logarithmic))
				{
					cfg.camera_far = far_plane;
					changed = true;
				}
				ImGui::SetItemTooltip("RDR2 does not hand its camera to DLSS. DLSS-G gets an approximation built from these values.\nMatching the in-game FOV slider helps a little; motion vectors do most of the work.");
			}
			{
				bool menus = cfg.menu_detection.load();
				if (ImGui::Checkbox("Pause generation in full screen menus", &menus))
				{
					cfg.menu_detection = menus;
					changed = true;
				}
				bool only = cfg.show_only_generated.load();
				if (ImGui::Checkbox("Debug: show only generated frames", &only))
				{
					cfg.show_only_generated = only;
					changed = true;
				}
				int parallel = cfg.queue_parallelism.load();
				static const char *const k_parallel[] = { "Block presenting queue (safe)", "Block no queues (experimental)" };
				if (ImGui::Combo("Queue parallelism", &parallel, k_parallel, 2))
				{
					cfg.queue_parallelism = parallel;
					changed = true;
				}
			}

			ImGui::Spacing();
			ImGui::TextDisabled("Restart required: Enabled, NativeOpticalFlow, AllowOTA, VerifySignature,");
			ImGui::TextDisabled("StreamlineLogLevel, StreamlineDir, GameModules (ReShade.ini, [DLSSG_RDR2]).");
		}

		if (changed)
			save_settings();
	}
}

extern "C" __declspec(dllexport) const char *NAME = "DLSS-G for RDR2";
extern "C" __declspec(dllexport) const char *DESCRIPTION =
	"Adds NVIDIA DLSS Frame Generation to Red Dead Redemption 2 (Vulkan). Works next to RenoDX (rdr2vk). Needs the game's DLSS upscaling enabled.";

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
	switch (reason)
	{
	case DLL_PROCESS_ATTACH:
		g_addon_module = module;
		if (!reshade::register_addon(module))
			return FALSE;
		load_settings();
		reshade::register_event<reshade::addon_event::create_device>(on_create_device);
		reshade::register_event<reshade::addon_event::reshade_present>(on_reshade_present);
		reshade::register_event<reshade::addon_event::init_swapchain>(on_init_swapchain);
		reshade::register_overlay(nullptr, draw_settings);
		break;
	case DLL_PROCESS_DETACH:
		// ReShade unloads addons when the game destroys its Vulkan instance. On process exit
		// (reserved != nullptr) other threads are already gone, leave the hooks alone.
		if (reserved == nullptr)
			vk::uninstall();
		reshade::unregister_overlay(nullptr, draw_settings);
		reshade::unregister_event<reshade::addon_event::init_swapchain>(on_init_swapchain);
		reshade::unregister_event<reshade::addon_event::reshade_present>(on_reshade_present);
		reshade::unregister_event<reshade::addon_event::create_device>(on_create_device);
		reshade::unregister_addon(module);
		break;
	}
	return TRUE;
}
