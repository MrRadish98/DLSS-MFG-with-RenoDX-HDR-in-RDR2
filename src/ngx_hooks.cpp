// SPDX-License-Identifier: MIT
#include "ngx_hooks.hpp"
#include "hooks.hpp"
#include "log.hpp"
#include "sl_bridge.hpp"
#include "vk_hooks.hpp"

#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>
#include <nvsdk_ngx_defs_vk.h>

#include <algorithm>
#include <cwctype>
#include <unordered_map>

namespace dlssg::ngx
{
	using PFN_CreateFeature = NVSDK_NGX_Result(NVSDK_CONV *)(VkCommandBuffer, NVSDK_NGX_Feature, NVSDK_NGX_Parameter *, NVSDK_NGX_Handle **);
	using PFN_CreateFeature1 = NVSDK_NGX_Result(NVSDK_CONV *)(VkDevice, VkCommandBuffer, NVSDK_NGX_Feature, NVSDK_NGX_Parameter *, NVSDK_NGX_Handle **);
	using PFN_EvaluateFeature = NVSDK_NGX_Result(NVSDK_CONV *)(VkCommandBuffer, const NVSDK_NGX_Handle *, const NVSDK_NGX_Parameter *, PFN_NVSDK_NGX_ProgressCallback);
	using PFN_EvaluateFeature_C = NVSDK_NGX_Result(NVSDK_CONV *)(VkCommandBuffer, const NVSDK_NGX_Handle *, const NVSDK_NGX_Parameter *, PFN_NVSDK_NGX_ProgressCallback_C);
	using PFN_ReleaseFeature = NVSDK_NGX_Result(NVSDK_CONV *)(NVSDK_NGX_Handle *);
	using PFN_LoadLibraryExW = HMODULE(WINAPI *)(LPCWSTR, HANDLE, DWORD);

	static PFN_CreateFeature s_create_feature = nullptr;
	static PFN_CreateFeature1 s_create_feature1 = nullptr;
	static PFN_EvaluateFeature s_evaluate_feature = nullptr;
	static PFN_EvaluateFeature_C s_evaluate_feature_c = nullptr;
	static PFN_ReleaseFeature s_release_feature = nullptr;
	static PFN_LoadLibraryExW s_load_library_ex_w = nullptr;

	struct feature_info
	{
		NVSDK_NGX_Feature id = NVSDK_NGX_Feature_Reserved_Unknown;
		int flags = 0;
		bool flags_known = false;
		unsigned int render_width = 0, render_height = 0;
		unsigned int output_width = 0, output_height = 0;
	};

	static std::mutex s_mutex;
	static std::unordered_map<const NVSDK_NGX_Handle *, feature_info> s_features;
	static HMODULE s_hooked_module = nullptr;
	static stats s_stats;
	static std::atomic<bool> s_hooked { false };
	static thread_local int t_depth = 0; // NGX entry points may call each other

	template <typename T>
	static T get_param(const NVSDK_NGX_Parameter *params, const char *name, T fallback)
	{
		T value = fallback;
		if (params == nullptr || NVSDK_NGX_FAILED(params->Get(name, &value)))
			return fallback;
		return value;
	}

	static void *get_pointer(const NVSDK_NGX_Parameter *params, const char *name)
	{
		void *value = nullptr;
		if (params == nullptr || NVSDK_NGX_FAILED(params->Get(name, &value)))
			return nullptr;
		return value;
	}

	static void on_feature_created(NVSDK_NGX_Feature id, const NVSDK_NGX_Parameter *params, NVSDK_NGX_Handle *handle)
	{
		if (handle == nullptr || id != NVSDK_NGX_Feature_SuperSampling)
			return;

		feature_info info;
		info.id = id;
		info.flags_known = params != nullptr && NVSDK_NGX_SUCCEED(params->Get(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, &info.flags));
		info.render_width = get_param<unsigned int>(params, NVSDK_NGX_Parameter_Width, 0);
		info.render_height = get_param<unsigned int>(params, NVSDK_NGX_Parameter_Height, 0);
		info.output_width = get_param<unsigned int>(params, NVSDK_NGX_Parameter_OutWidth, 0);
		info.output_height = get_param<unsigned int>(params, NVSDK_NGX_Parameter_OutHeight, 0);

		const std::lock_guard<std::mutex> lock(s_mutex);
		s_features[handle] = info;
		s_stats.dlss_features_created++;
		s_stats.create_flags = static_cast<uint32_t>(info.flags);
		s_stats.create_flags_known = info.flags_known;

		LOG_INFO("Game created DLSS Super Resolution: render %ux%u -> output %ux%u, flags 0x%x%s.",
			info.render_width, info.render_height, info.output_width, info.output_height,
			static_cast<unsigned int>(info.flags), info.flags_known ? "" : " (unknown)");
	}

	static bool read_image(const NVSDK_NGX_Parameter *params, const char *name, sl_bridge::dlss_image &out)
	{
		const auto *resource = static_cast<const NVSDK_NGX_Resource_VK *>(get_pointer(params, name));
		if (resource == nullptr || resource->Type != NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW)
			return false;

		const NVSDK_NGX_ImageViewInfo_VK &view = resource->Resource.ImageViewInfo;
		if (view.ImageView == VK_NULL_HANDLE || view.Image == VK_NULL_HANDLE || view.Width == 0 || view.Height == 0)
			return false;

		out.image = view.Image;
		out.view = view.ImageView;
		out.format = view.Format;
		out.width = view.Width;
		out.height = view.Height;
		out.range = view.SubresourceRange;
		return true;
	}

	static sl_bridge::rect clamp_rect(int32_t x, int32_t y, uint32_t width, uint32_t height, const sl_bridge::dlss_image &image)
	{
		sl_bridge::rect r;
		r.x = std::clamp<int32_t>(x, 0, static_cast<int32_t>(image.width) - 1);
		r.y = std::clamp<int32_t>(y, 0, static_cast<int32_t>(image.height) - 1);
		r.width = std::min<uint32_t>(width, image.width - static_cast<uint32_t>(r.x));
		r.height = std::min<uint32_t>(height, image.height - static_cast<uint32_t>(r.y));
		return r;
	}

	static void on_evaluate(VkCommandBuffer cmd, const NVSDK_NGX_Handle *handle, const NVSDK_NGX_Parameter *params)
	{
		feature_info info;
		bool known = false;
		{
			const std::lock_guard<std::mutex> lock(s_mutex);
			if (const auto it = s_features.find(handle); it != s_features.end())
			{
				info = it->second;
				known = true;
			}
		}

		sl_bridge::dlss_inputs in;
		if (!read_image(params, NVSDK_NGX_Parameter_Depth, in.depth) ||
			!read_image(params, NVSDK_NGX_Parameter_MotionVectors, in.mvec))
			return; // not DLSS Super Resolution (or not a Vulkan image)

		if (!known)
			LOG_WARN_ONCE("DLSS evaluation from a feature created before the hooks were installed; DLSS flags are unknown, using settings.");

		// Render resolution: the per-frame subrect if the game sets it, else the size the feature was created with
		in.render_width = get_param<unsigned int>(params, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, 0);
		in.render_height = get_param<unsigned int>(params, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, 0);
		if (in.render_width == 0 || in.render_height == 0)
		{
			in.render_width = info.render_width != 0 ? info.render_width : in.depth.width;
			in.render_height = info.render_height != 0 ? info.render_height : in.depth.height;
		}

		sl_bridge::dlss_image output;
		if (read_image(params, NVSDK_NGX_Parameter_Output, output))
		{
			in.output_width = output.width;
			in.output_height = output.height;
		}
		if (info.output_width != 0 && info.output_height != 0)
		{
			in.output_width = info.output_width;
			in.output_height = info.output_height;
		}

		in.flags_known = known && info.flags_known;
		in.depth_inverted = (info.flags & NVSDK_NGX_DLSS_Feature_Flags_DepthInverted) != 0;
		in.mvec_jittered = (info.flags & NVSDK_NGX_DLSS_Feature_Flags_MVJittered) != 0;
		// Without MVLowRes the motion vectors are at output resolution
		const bool mvec_low_res = !in.flags_known || (info.flags & NVSDK_NGX_DLSS_Feature_Flags_MVLowRes) != 0;

		const uint32_t depth_x = get_param<unsigned int>(params, NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, 0);
		const uint32_t depth_y = get_param<unsigned int>(params, NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y, 0);
		const uint32_t mvec_x = get_param<unsigned int>(params, NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X, 0);
		const uint32_t mvec_y = get_param<unsigned int>(params, NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y, 0);

		uint32_t mvec_width = in.render_width, mvec_height = in.render_height;
		if (!mvec_low_res && in.output_width != 0 && in.output_height != 0)
		{
			mvec_width = in.output_width;
			mvec_height = in.output_height;
		}

		in.depth_rect = clamp_rect(static_cast<int32_t>(depth_x), static_cast<int32_t>(depth_y), in.render_width, in.render_height, in.depth);
		in.mvec_rect = clamp_rect(static_cast<int32_t>(mvec_x), static_cast<int32_t>(mvec_y), mvec_width, mvec_height, in.mvec);

		in.jitter_x = get_param<float>(params, NVSDK_NGX_Parameter_Jitter_Offset_X, 0.0f);
		in.jitter_y = get_param<float>(params, NVSDK_NGX_Parameter_Jitter_Offset_Y, 0.0f);
		in.mvec_scale_x = get_param<float>(params, NVSDK_NGX_Parameter_MV_Scale_X, 1.0f);
		in.mvec_scale_y = get_param<float>(params, NVSDK_NGX_Parameter_MV_Scale_Y, 1.0f);
		in.reset = get_param<int>(params, NVSDK_NGX_Parameter_Reset, 0) != 0;

		{
			const std::lock_guard<std::mutex> lock(s_mutex);
			s_stats.dlss_evaluates++;
		}

		sl_bridge::on_dlss_evaluate(cmd, in);
	}

	// --- Hooks ---

	static NVSDK_NGX_Result NVSDK_CONV hook_create_feature(VkCommandBuffer cmd, NVSDK_NGX_Feature id, NVSDK_NGX_Parameter *params, NVSDK_NGX_Handle **handle)
	{
		const bool game = vk::is_game_caller(DLSSG_RETURN_ADDRESS());
		++t_depth;
		const NVSDK_NGX_Result result = s_create_feature(cmd, id, params, handle);
		--t_depth;
		if (game && t_depth == 0 && NVSDK_NGX_SUCCEED(result) && handle != nullptr)
			on_feature_created(id, params, *handle);
		return result;
	}

	static NVSDK_NGX_Result NVSDK_CONV hook_create_feature1(VkDevice device, VkCommandBuffer cmd, NVSDK_NGX_Feature id, NVSDK_NGX_Parameter *params, NVSDK_NGX_Handle **handle)
	{
		const bool game = vk::is_game_caller(DLSSG_RETURN_ADDRESS());
		++t_depth;
		const NVSDK_NGX_Result result = s_create_feature1(device, cmd, id, params, handle);
		--t_depth;
		if (game && t_depth == 0 && NVSDK_NGX_SUCCEED(result) && handle != nullptr)
			on_feature_created(id, params, *handle);
		return result;
	}

	static NVSDK_NGX_Result NVSDK_CONV hook_evaluate_feature(VkCommandBuffer cmd, const NVSDK_NGX_Handle *handle, const NVSDK_NGX_Parameter *params, PFN_NVSDK_NGX_ProgressCallback callback)
	{
		const bool game = vk::is_game_caller(DLSSG_RETURN_ADDRESS());
		++t_depth;
		const NVSDK_NGX_Result result = s_evaluate_feature(cmd, handle, params, callback);
		--t_depth;
		// Streamline's own DLSS-G evaluations also come through here; only the game's are of interest
		if (game && t_depth == 0 && NVSDK_NGX_SUCCEED(result))
			on_evaluate(cmd, handle, params);
		return result;
	}

	static NVSDK_NGX_Result NVSDK_CONV hook_evaluate_feature_c(VkCommandBuffer cmd, const NVSDK_NGX_Handle *handle, const NVSDK_NGX_Parameter *params, PFN_NVSDK_NGX_ProgressCallback_C callback)
	{
		const bool game = vk::is_game_caller(DLSSG_RETURN_ADDRESS());
		++t_depth;
		const NVSDK_NGX_Result result = s_evaluate_feature_c(cmd, handle, params, callback);
		--t_depth;
		if (game && t_depth == 0 && NVSDK_NGX_SUCCEED(result))
			on_evaluate(cmd, handle, params);
		return result;
	}

	static NVSDK_NGX_Result NVSDK_CONV hook_release_feature(NVSDK_NGX_Handle *handle)
	{
		{
			const std::lock_guard<std::mutex> lock(s_mutex);
			s_features.erase(handle);
		}
		return s_release_feature(handle);
	}

	static HMODULE WINAPI hook_load_library_ex_w(LPCWSTR file_name, HANDLE file, DWORD flags)
	{
		const HMODULE module = s_load_library_ex_w(file_name, file, flags);
		if (module != nullptr && file_name != nullptr && !s_hooked.load(std::memory_order_relaxed))
		{
			std::wstring name(file_name);
			std::transform(name.begin(), name.end(), name.begin(), [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
			if (name.find(L"nvngx") != std::wstring::npos)
				poll_install();
		}
		return module;
	}

	bool install_load_library_hook()
	{
		if (s_load_library_ex_w != nullptr)
			return true;

		HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll");
		if (kernelbase == nullptr)
			kernelbase = GetModuleHandleW(L"kernel32.dll");
		void *target = kernelbase != nullptr ? reinterpret_cast<void *>(GetProcAddress(kernelbase, "LoadLibraryExW")) : nullptr;
		return hooks::create(target, &hook_load_library_ex_w, &s_load_library_ex_w, "LoadLibraryExW");
	}

	void poll_install()
	{
		if (s_hooked.load(std::memory_order_acquire))
			return;

		// The driver's NGX core. Older SDKs loaded "nvngx.dll" instead.
		HMODULE module = GetModuleHandleW(L"_nvngx.dll");
		if (module == nullptr)
			module = GetModuleHandleW(L"nvngx.dll");
		if (module == nullptr)
			return;

		const std::lock_guard<std::mutex> lock(s_mutex);
		if (s_hooked.load(std::memory_order_relaxed))
			return;

		const auto get = [module](const char *name) { return reinterpret_cast<void *>(GetProcAddress(module, name)); };

		bool ok = true;
		ok &= hooks::create(get("NVSDK_NGX_VULKAN_EvaluateFeature"), &hook_evaluate_feature, &s_evaluate_feature, "NVSDK_NGX_VULKAN_EvaluateFeature");
		ok &= hooks::create(get("NVSDK_NGX_VULKAN_EvaluateFeature_C"), &hook_evaluate_feature_c, &s_evaluate_feature_c, "NVSDK_NGX_VULKAN_EvaluateFeature_C");
		// Feature creation is only used to read the DLSS flags; missing it is not fatal
		hooks::create(get("NVSDK_NGX_VULKAN_CreateFeature"), &hook_create_feature, &s_create_feature, "NVSDK_NGX_VULKAN_CreateFeature");
		hooks::create(get("NVSDK_NGX_VULKAN_CreateFeature1"), &hook_create_feature1, &s_create_feature1, "NVSDK_NGX_VULKAN_CreateFeature1");
		hooks::create(get("NVSDK_NGX_VULKAN_ReleaseFeature"), &hook_release_feature, &s_release_feature, "NVSDK_NGX_VULKAN_ReleaseFeature");

		s_hooked_module = module;
		s_stats.hooked = s_evaluate_feature != nullptr || s_evaluate_feature_c != nullptr;
		s_stats.module_name = narrow(module_file_name(module));
		s_hooked.store(true, std::memory_order_release);

		if (s_stats.hooked)
			LOG_INFO("Hooked NGX in %s%s.", s_stats.module_name.c_str(), ok ? "" : " (some entry points are missing)");
		else
			LOG_ERROR("NGX module %s has no Vulkan evaluate entry points; DLSS inputs cannot be captured.", s_stats.module_name.c_str());
	}

	stats get_stats()
	{
		const std::lock_guard<std::mutex> lock(s_mutex);
		return s_stats;
	}
}
