// SPDX-License-Identifier: MIT
#include "sl_bridge.hpp"
#include "input_copy.hpp"
#include "log.hpp"
#include "ngx_hooks.hpp"
#include "settings.hpp"
#include "vk_hooks.hpp"

#include <math.h> // sl_matrix_helpers.h uses sqrtf without including it
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <set>
#include <string_view>
#include <type_traits>

#include <sl.h>
#include <sl_consts.h>
#include <sl_dlss_g.h>
#include <sl_helpers.h>
#include <sl_helpers_vk.h>
#include <sl_matrix_helpers.h>
#include <sl_pcl.h>
#include <sl_reflex.h>
#if defined(_MSC_VER)
#include <sl_security.h> // defines non-inline functions, include in this file only
#define DLSSG_HAS_SIGNATURE_CHECK 1
#else
#define DLSSG_HAS_SIGNATURE_CHECK 0 // MinGW's wintrust.h lacks the newer signature settings (syntax checks only)
#endif

namespace dlssg::sl_bridge
{
	// ------------------------------------------------------------------------------------------------
	// Streamline entry points (loaded from sl.interposer.dll at runtime)
	// ------------------------------------------------------------------------------------------------

	namespace
	{
		struct api_table
		{
			HMODULE module = nullptr;
			PFun_slInit *Init = nullptr;
			PFun_slShutdown *Shutdown = nullptr;
			PFun_slIsFeatureSupported *IsFeatureSupported = nullptr;
			PFun_slIsFeatureLoaded *IsFeatureLoaded = nullptr;
			PFun_slSetTagForFrame *SetTagForFrame = nullptr;
			PFun_slGetFeatureRequirements *GetFeatureRequirements = nullptr;
			PFun_slGetFeatureVersion *GetFeatureVersion = nullptr;
			PFun_slSetConstants *SetConstants = nullptr;
			PFun_slGetFeatureFunction *GetFeatureFunction = nullptr;
			PFun_slGetNewFrameToken *GetNewFrameToken = nullptr;
			PFun_slSetVulkanInfo *SetVulkanInfo = nullptr;
			PFN_vkGetDeviceProcAddr vkGetDeviceProcAddr = nullptr;
			PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;

			// Feature functions, available after slSetVulkanInfo
			PFun_slDLSSGSetOptions *DLSSGSetOptions = nullptr;
			PFun_slDLSSGGetState *DLSSGGetState = nullptr;
			PFun_slReflexSetOptions *ReflexSetOptions = nullptr;
			PFun_slReflexSleep *ReflexSleep = nullptr;
			PFun_slPCLSetMarker *PCLSetMarker = nullptr;

			// Streamline's Vulkan proxies (sl_hooks.h's mandatory list)
			PFN_vkCreateSwapchainKHR CreateSwapchainKHR = nullptr;
			PFN_vkDestroySwapchainKHR DestroySwapchainKHR = nullptr;
			PFN_vkGetSwapchainImagesKHR GetSwapchainImagesKHR = nullptr;
			PFN_vkAcquireNextImageKHR AcquireNextImageKHR = nullptr;
			PFN_vkQueuePresentKHR QueuePresentKHR = nullptr;
			PFN_vkDeviceWaitIdle DeviceWaitIdle = nullptr;
			PFN_vkCreateWin32SurfaceKHR CreateWin32SurfaceKHR = nullptr;
			PFN_vkDestroySurfaceKHR DestroySurfaceKHR = nullptr;
		};

		struct frame_state
		{
			uint32_t index = 0;
			sl::FrameToken *token = nullptr;
			bool simulation_start_sent = false;
			bool simulation_end_sent = false;
			bool tagged = false;
		};

		struct bridge_state
		{
			std::recursive_mutex mutex;

			bool init_attempted = false;
			bool initialized = false;
			load_state state = load_state::not_attempted;
			std::string message;
			sl::FeatureVersion version {};

			bool device_attached = false;
			std::atomic<bool> surfaces_ready { false };
			VkDevice device = VK_NULL_HANDLE;
			VkPhysicalDevice physical_device = VK_NULL_HANDLE;
			VkInstance instance = VK_NULL_HANDLE;
			uint32_t graphics_family = 0;
			uint32_t compute_family = 0;
			bool native_optical_flow = false;

			bool swapchain_active = false;
			std::vector<VkSwapchainKHR> swapchains; // created through Streamline and not destroyed yet
			uint32_t swapchain_width = 0;
			uint32_t swapchain_height = 0;
			VkFormat swapchain_format = VK_FORMAT_UNDEFINED;
			VkColorSpaceKHR swapchain_color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;

			frame_state frame;

			// What was last sent to Streamline
			bool dlssg_options_valid = false;
			sl::DLSSGMode applied_mode = sl::DLSSGMode::eOff;
			uint32_t applied_frames = 0;
			sl::DLSSGFlags applied_flags {};
			int applied_parallelism = -1;
			uint64_t failed_options = 0; // last option set Streamline rejected, not retried until it changes
			bool force_mode_off = false; // during swap chain changes
			int applied_reflex_mode = -1;
			int applied_reflex_limit = -1;

			input_copier copier;
			bool copier_failed = false;

			uint32_t last_render_width = 0;
			uint32_t last_render_height = 0;

			sl::DLSSGState dlssg_state {};
			bool dlssg_state_valid = false;
			uint64_t dlss_frames = 0;
			uint64_t frames_without_dlss = 0;
			uint64_t extra_evaluates = 0;
			bool last_frame_had_dlss = false;
			// Frame generation only runs in gameplay: after the game's DLSS ran for k_warmup_frames presents
			// in a row with the window in front. Loading screens, menus and window changes switch it off.
			uint32_t dlss_streak = 0;
			uint32_t no_dlss_streak = 0;
			bool gameplay = false;
			bool window_focused = true;
			HWND swapchain_hwnd = nullptr;
			bool first_dlss_logged = false;
			uint32_t mvec_width = 0;
			uint32_t mvec_height = 0;
			bool depth_inverted = false;
			int effective_input_mode = 0;
		};

		api_table g_api;

		bridge_state &S()
		{
			static bridge_state state;
			return state;
		}

		const sl::ViewportHandle k_viewport { 0 };
		constexpr uint32_t k_warmup_frames = 60;   // presents with DLSS before frame generation starts
		constexpr uint32_t k_off_after_frames = 3; // presents without DLSS before it stops

		void fail(load_state state, const std::string &message)
		{
			S().state = state;
			S().message = message;
			LOG_ERROR("%s", message.c_str());
		}

		void sl_log_callback(sl::LogType type, const char *message)
		{
			if (message == nullptr)
				return;
			std::string_view text(message);
			while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
				text.remove_suffix(1);
			const std::string line(text);
			switch (type)
			{
			case sl::LogType::eError:
				LOG_ERROR("Streamline: %s", line.c_str());
				break;
			case sl::LogType::eWarn:
				LOG_WARN("Streamline: %s", line.c_str());
				break;
			default:
				if (get_settings().streamline_log_level >= 2)
					LOG_DEBUG("Streamline: %s", line.c_str());
				break;
			}
		}

		bool equal_paths(const std::wstring &a, const std::wstring &b)
		{
			return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_EQUAL;
		}

		std::wstring module_path(HMODULE module)
		{
			wchar_t path[MAX_PATH * 2] = {};
			const DWORD len = GetModuleFileNameW(module, path, static_cast<DWORD>(std::size(path)));
			return std::wstring(path, len);
		}

		void set_marker(sl::PCLMarker marker, const sl::FrameToken *token)
		{
			if (g_api.PCLSetMarker != nullptr && token != nullptr)
				g_api.PCLSetMarker(marker, *token);
		}
	}

	// ------------------------------------------------------------------------------------------------
	// Initialization
	// ------------------------------------------------------------------------------------------------

	bool ensure_initialized()
	{
		bridge_state &s = S();
		const std::lock_guard<std::recursive_mutex> lock(s.mutex);
		if (s.init_attempted)
			return s.initialized;
		s.init_attempted = true;

		const settings &cfg = get_settings();
		const std::wstring &dir = cfg.streamline_dir;
		const std::wstring interposer_path = dir + L"sl.interposer.dll";

		for (const wchar_t *file : { L"sl.interposer.dll", L"sl.common.dll", L"sl.dlss_g.dll", L"sl.reflex.dll", L"sl.pcl.dll", L"nvngx_dlssg.dll" })
		{
			if (GetFileAttributesW((dir + file).c_str()) == INVALID_FILE_ATTRIBUTES)
			{
				fail(load_state::missing_files, "Streamline file '" + narrow(file) + "' not found in '" + narrow(dir) +
					"'. Copy the Streamline SDK binaries there (see README).");
				return false;
			}
		}

		// A second Streamline in the same process (from another mod) would fight over the swap chain
		if (const HMODULE existing = GetModuleHandleW(L"sl.interposer.dll"); existing != nullptr)
		{
			const std::wstring existing_path = module_path(existing);
			if (!equal_paths(existing_path, interposer_path))
			{
				fail(load_state::foreign_streamline, "Another Streamline is already loaded from '" + narrow(existing_path) +
					"'. Remove the other frame generation mod or this addon.");
				return false;
			}
		}

#if DLSSG_HAS_SIGNATURE_CHECK
		if (cfg.verify_signature && !sl::security::verifyEmbeddedSignature(interposer_path.c_str()))
#else
		if (false)
#endif
		{
			fail(load_state::signature_failed, "sl.interposer.dll is not signed by NVIDIA. Use the official Streamline SDK binaries (or set VerifySignature=0).");
			return false;
		}

		g_api.module = LoadLibraryExW(interposer_path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
		if (g_api.module == nullptr)
		{
			fail(load_state::load_failed, "Failed to load '" + narrow(interposer_path) + "' (error " + std::to_string(GetLastError()) + ").");
			return false;
		}

#define GET(name) g_api.name = reinterpret_cast<PFun_sl##name *>(GetProcAddress(g_api.module, "sl" #name))
		GET(Init);
		GET(Shutdown);
		GET(IsFeatureSupported);
		GET(IsFeatureLoaded);
		GET(SetTagForFrame);
		GET(GetFeatureRequirements);
		GET(GetFeatureVersion);
		GET(SetConstants);
		GET(GetFeatureFunction);
		GET(GetNewFrameToken);
		GET(SetVulkanInfo);
#undef GET
		g_api.vkGetDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(GetProcAddress(g_api.module, "vkGetDeviceProcAddr"));
		g_api.vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(g_api.module, "vkGetInstanceProcAddr"));

		if (g_api.Init == nullptr || g_api.Shutdown == nullptr || g_api.SetTagForFrame == nullptr || g_api.GetFeatureRequirements == nullptr ||
			g_api.SetConstants == nullptr || g_api.GetFeatureFunction == nullptr || g_api.GetNewFrameToken == nullptr ||
			g_api.SetVulkanInfo == nullptr || g_api.vkGetDeviceProcAddr == nullptr || g_api.vkGetInstanceProcAddr == nullptr)
		{
			fail(load_state::load_failed, "sl.interposer.dll is missing entry points (too old?). Use Streamline 2.14 or newer.");
			return false;
		}

		// Kept alive for the lifetime of the process, Streamline may hold on to these pointers
		static std::wstring s_plugin_dir;
		static const wchar_t *s_plugin_paths[1];
		s_plugin_dir = dir;
		if (!s_plugin_dir.empty() && (s_plugin_dir.back() == L'\\' || s_plugin_dir.back() == L'/'))
			s_plugin_dir.pop_back();
		s_plugin_paths[0] = s_plugin_dir.c_str();

		static const sl::Feature s_features[] = { sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL };

		sl::Preferences pref {};
		pref.showConsole = false;
		pref.logLevel = cfg.streamline_log_level <= 0 ? sl::LogLevel::eOff : (cfg.streamline_log_level >= 2 ? sl::LogLevel::eVerbose : sl::LogLevel::eDefault);
		pref.pathsToPlugins = s_plugin_paths;
		pref.numPathsToPlugins = 1;
		pref.pathToLogsAndData = cfg.streamline_log_level > 0 ? s_plugin_paths[0] : nullptr;
		pref.logMessageCallback = &sl_log_callback;
		pref.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseManualHooking | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
		if (cfg.allow_ota)
			pref.flags |= sl::PreferenceFlags::eAllowOTA | sl::PreferenceFlags::eLoadDownloadedPlugins;
		pref.featuresToLoad = s_features;
		pref.numFeaturesToLoad = static_cast<uint32_t>(std::size(s_features));
		pref.engine = sl::EngineType::eCustom;
		pref.engineVersion = "RAGE";
		pref.projectId = "6f1e9b44-4c1d-4c56-9f3a-2d6d0a7c5e21"; // identifies this addon to NGX
		pref.renderAPI = sl::RenderAPI::eVulkan;

		const sl::Result result = g_api.Init(pref, sl::kSDKVersion);
		if (result != sl::Result::eOk)
		{
			fail(load_state::init_failed, std::string("slInit failed: ") + sl::getResultAsStr(result) + ". See the Streamline log in '" + narrow(dir) + "'.");
			return false;
		}

		bool dlssg_loaded = false;
		if (g_api.IsFeatureLoaded != nullptr)
			g_api.IsFeatureLoaded(sl::kFeatureDLSS_G, dlssg_loaded);
		if (!dlssg_loaded)
		{
			g_api.Shutdown();
			fail(load_state::dlssg_unavailable, "Streamline could not load DLSS Frame Generation (sl.dlss_g.dll / nvngx_dlssg.dll). Check the Streamline log.");
			return false;
		}

		if (g_api.GetFeatureVersion != nullptr)
			g_api.GetFeatureVersion(sl::kFeatureDLSS_G, s.version);

		s.initialized = true;
		s.state = load_state::initialized;
		s.message = "Streamline initialized.";
		LOG_INFO("Streamline %u.%u.%u initialized (manual hooking, Vulkan).",
			s.version.versionSL.major, s.version.versionSL.minor, s.version.versionSL.build);
		return true;
	}

	bool is_initialized()
	{
		return S().initialized;
	}

	// ------------------------------------------------------------------------------------------------
	// Device creation: add what DLSS-G, Reflex and PCL need to the game's VkDeviceCreateInfo
	// ------------------------------------------------------------------------------------------------

	struct device_edit
	{
		VkDeviceCreateInfo info {};

		std::set<std::string> extension_names;
		std::vector<const char *> extensions;

		std::vector<VkDeviceQueueCreateInfo> queues;
		std::vector<std::unique_ptr<std::vector<float>>> priorities;

		// Feature structures we prepend to the game's pNext chain (stable addresses)
		VkPhysicalDeviceVulkan12Features features12 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
		VkPhysicalDeviceVulkan13Features features13 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
		VkPhysicalDeviceTimelineSemaphoreFeatures timeline_semaphore { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES };
		VkPhysicalDeviceBufferDeviceAddressFeatures buffer_device_address { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES };
		VkPhysicalDeviceShaderFloat16Int8Features float16_int8 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES };
		VkPhysicalDeviceSynchronization2Features synchronization2 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES };
		VkPhysicalDeviceOpticalFlowFeaturesNV optical_flow { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPTICAL_FLOW_FEATURES_NV };

		// Flags raised inside the game's own structures, restored after vkCreateDevice
		std::vector<std::pair<VkBool32 *, VkBool32>> raised;

		uint32_t graphics_family = 0;
		uint32_t graphics_index = 0;
		uint32_t graphics_flags = 0;
		uint32_t compute_family = 0;
		uint32_t compute_index = 0;
		uint32_t compute_flags = 0;
		bool native_optical_flow = false;
		uint32_t optical_flow_family = 0;

		void prepend(void *structure)
		{
			auto *base = static_cast<VkBaseOutStructure *>(structure);
			base->pNext = static_cast<VkBaseOutStructure *>(const_cast<void *>(info.pNext));
			info.pNext = structure;
		}

		void raise(const VkBool32 &flag)
		{
			auto *ptr = const_cast<VkBool32 *>(&flag);
			if (*ptr == VK_TRUE)
				return;
			raised.emplace_back(ptr, *ptr);
			*ptr = VK_TRUE;
		}
	};

	void device_edit_deleter::operator()(device_edit *edit) const
	{
		delete edit;
	}

	const VkDeviceCreateInfo *edited_create_info(device_edit *edit)
	{
		return &edit->info;
	}

	void restore_game_structures(device_edit *edit)
	{
		for (auto it = edit->raised.rbegin(); it != edit->raised.rend(); ++it)
			*it->first = it->second;
		edit->raised.clear();
	}

	namespace
	{
		// Feature structures are a header followed by a run of VkBool32 members.
		template <typename T>
		VkBool32 *bools_of(T &features, size_t &count)
		{
			constexpr size_t header = sizeof(VkBaseOutStructure); // sType + pNext, including padding
			count = (sizeof(T) - header) / sizeof(VkBool32);
			return reinterpret_cast<VkBool32 *>(reinterpret_cast<uint8_t *>(&features) + header);
		}

		// Raises every flag that is both required and supported in 'target' (a structure of the same type).
		template <typename T>
		void merge_required(device_edit &edit, T &target, const T &required, const T &supported, bool target_is_game, const char *what)
		{
			size_t count = 0;
			VkBool32 *dst = bools_of(target, count);
			const VkBool32 *req = bools_of(const_cast<T &>(required), count);
			const VkBool32 *sup = bools_of(const_cast<T &>(supported), count);
			for (size_t i = 0; i < count; ++i)
			{
				if (!req[i] || dst[i])
					continue;
				if (!sup[i])
				{
					LOG_WARN("A %s feature Streamline asks for (index %u) is not supported by the GPU.", what, static_cast<unsigned int>(i));
					continue;
				}
				if (target_is_game)
					edit.raise(dst[i]);
				else
					dst[i] = VK_TRUE;
			}
		}

		template <typename T>
		bool any_bool(const T &features)
		{
			size_t count = 0;
			const VkBool32 *b = bools_of(const_cast<T &>(features), count);
			return std::any_of(b, b + count, [](VkBool32 v) { return v != VK_FALSE; });
		}

		template <typename T>
		T *find_in_chain(const void *next, VkStructureType type)
		{
			for (auto *s = static_cast<const VkBaseInStructure *>(next); s != nullptr; s = s->pNext)
				if (s->sType == type)
					return reinterpret_cast<T *>(const_cast<VkBaseInStructure *>(s));
			return nullptr;
		}

		bool chain_has_any(const void *next, std::initializer_list<VkStructureType> types)
		{
			for (auto *s = static_cast<const VkBaseInStructure *>(next); s != nullptr; s = s->pNext)
				if (std::find(types.begin(), types.end(), s->sType) != types.end())
					return true;
			return false;
		}
	}

	device_edit_ptr edit_device(VkPhysicalDevice physical_device, const VkDeviceCreateInfo *create_info)
	{
		bridge_state &s = S();
		const std::lock_guard<std::recursive_mutex> lock(s.mutex);
		if (!s.initialized)
			return nullptr;

		const vk::loader_functions &vkl = vk::loader();
		const settings &cfg = get_settings();

		// Is DLSS-G available on this GPU at all?
		if (g_api.IsFeatureSupported != nullptr)
		{
			sl::AdapterInfo adapter {};
			adapter.vkPhysicalDevice = physical_device;
			const sl::Result supported = g_api.IsFeatureSupported(sl::kFeatureDLSS_G, adapter);
			if (supported != sl::Result::eOk)
			{
				s.state = load_state::dlssg_unavailable;
				s.message = std::string("DLSS Frame Generation is not supported on this GPU/driver: ") + sl::getResultAsStr(supported) +
					" (needs an RTX 40/50 series GPU, a recent driver and hardware-accelerated GPU scheduling).";
				LOG_ERROR("%s", s.message.c_str());
				return nullptr;
			}
		}

		device_edit_ptr edit(new device_edit());
		edit->info = *create_info;

		// --- Collect requirements ---
		std::set<std::string> required_extensions = { VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME };
		std::vector<const char *> names12 = { "timelineSemaphore", "descriptorIndexing", "bufferDeviceAddress" };
		std::vector<const char *> names13;
		uint32_t extra_graphics = 0, extra_compute = 0, extra_optical_flow = 0;

		for (const sl::Feature feature : { sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL })
		{
			sl::FeatureRequirements req {};
			const sl::Result result = g_api.GetFeatureRequirements(feature, req);
			if (result != sl::Result::eOk)
			{
				LOG_WARN("slGetFeatureRequirements(%s) failed: %s", sl::getFeatureAsStr(feature), sl::getResultAsStr(result));
				if (feature == sl::kFeatureDLSS_G)
					return nullptr;
				continue;
			}

			if (feature == sl::kFeatureDLSS_G && !(req.flags & sl::FeatureRequirementFlags::eVulkanSupported))
			{
				LOG_ERROR("This Streamline DLSS-G build does not support Vulkan.");
				return nullptr;
			}

			for (uint32_t i = 0; i < req.vkNumDeviceExtensions; ++i)
				required_extensions.insert(req.vkDeviceExtensions[i]);
			for (uint32_t i = 0; i < req.vkNumFeatures12; ++i)
				names12.push_back(req.vkFeatures12[i]);
			for (uint32_t i = 0; i < req.vkNumFeatures13; ++i)
				names13.push_back(req.vkFeatures13[i]);
			for (uint32_t i = 0; i < req.vkNumInstanceExtensions; ++i)
				LOG_INFO("%s asks for instance extension %s (cannot be added after instance creation; usually already enabled).",
					sl::getFeatureAsStr(feature), req.vkInstanceExtensions[i]);
			extra_graphics += req.vkNumGraphicsQueuesRequired;
			extra_compute += req.vkNumComputeQueuesRequired;
			extra_optical_flow = std::max(extra_optical_flow, req.vkNumOpticalFlowQueuesRequired);
		}

		// --- What the GPU offers ---
		VkPhysicalDeviceProperties props = {};
		vkl.GetPhysicalDeviceProperties(physical_device, &props);

		uint32_t extension_count = 0;
		vkl.EnumerateDeviceExtensionProperties(physical_device, nullptr, &extension_count, nullptr);
		std::vector<VkExtensionProperties> available(extension_count);
		vkl.EnumerateDeviceExtensionProperties(physical_device, nullptr, &extension_count, available.data());
		const auto has_extension = [&available](const char *name) {
			return std::any_of(available.begin(), available.end(), [name](const VkExtensionProperties &e) { return std::strcmp(e.extensionName, name) == 0; });
		};

		uint32_t family_count = 0;
		vkl.GetPhysicalDeviceQueueFamilyProperties(physical_device, &family_count, nullptr);
		std::vector<VkQueueFamilyProperties> families(family_count);
		vkl.GetPhysicalDeviceQueueFamilyProperties(physical_device, &family_count, families.data());

		const bool has_vk13 = props.apiVersion >= VK_API_VERSION_1_3;
		const bool has_optical_flow_ext = has_extension(VK_NV_OPTICAL_FLOW_EXTENSION_NAME);

		VkPhysicalDeviceOpticalFlowFeaturesNV supported_of { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPTICAL_FLOW_FEATURES_NV };
		VkPhysicalDeviceVulkan13Features supported13 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
		VkPhysicalDeviceVulkan12Features supported12 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
		VkPhysicalDeviceFeatures2 supported { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
		supported.pNext = &supported12;
		if (has_vk13)
		{
			supported12.pNext = &supported13;
			if (has_optical_flow_ext)
				supported13.pNext = &supported_of;
		}
		vkl.GetPhysicalDeviceFeatures2(physical_device, &supported);

		// --- Native optical flow queue (RTX 40/50): first family with the optical flow bit ---
		uint32_t of_family = UINT32_MAX;
		for (uint32_t i = 0; i < family_count; ++i)
		{
			if ((families[i].queueFlags & VK_QUEUE_OPTICAL_FLOW_BIT_NV) != 0)
			{
				of_family = i;
				break;
			}
		}
		bool game_uses_of_family = false;
		for (uint32_t i = 0; i < create_info->queueCreateInfoCount; ++i)
			game_uses_of_family |= create_info->pQueueCreateInfos[i].queueFamilyIndex == of_family;

		edit->native_optical_flow = cfg.native_optical_flow && extra_optical_flow > 0 && has_vk13 && has_optical_flow_ext &&
			of_family != UINT32_MAX && !game_uses_of_family && supported_of.opticalFlow && supported13.synchronization2;
		if (edit->native_optical_flow)
		{
			edit->optical_flow_family = of_family;
			required_extensions.insert(VK_NV_OPTICAL_FLOW_EXTENSION_NAME);
			names13.push_back("synchronization2");
		}
		LOG_INFO("Optical flow for DLSS-G: %s.", edit->native_optical_flow ? "native Vulkan queue" : "interop mode");

		// --- Feature structures ---
		const VkPhysicalDeviceVulkan12Features required12 = sl::getVkPhysicalDeviceVulkan12Features(static_cast<uint32_t>(names12.size()), names12.data());
		const VkPhysicalDeviceVulkan13Features required13 = sl::getVkPhysicalDeviceVulkan13Features(static_cast<uint32_t>(names13.size()), names13.data());

		const void *game_chain = create_info->pNext;
		auto *game12 = find_in_chain<VkPhysicalDeviceVulkan12Features>(game_chain, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
		auto *game13 = find_in_chain<VkPhysicalDeviceVulkan13Features>(game_chain, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES);

		// Vulkan 1.2: the game either uses VkPhysicalDeviceVulkan12Features or the individual structures (never both)
		const bool game_uses_individual12 = chain_has_any(game_chain, {
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGELESS_FRAMEBUFFER_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_EXTENDED_TYPES_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SEPARATE_DEPTH_STENCIL_LAYOUTS_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES });

		if (game_uses_individual12 || props.apiVersion < VK_API_VERSION_1_2)
		{
			if (required12.timelineSemaphore && supported12.timelineSemaphore)
			{
				if (auto *f = find_in_chain<VkPhysicalDeviceTimelineSemaphoreFeatures>(game_chain, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES))
					edit->raise(f->timelineSemaphore);
				else
				{
					edit->timeline_semaphore.timelineSemaphore = VK_TRUE;
					edit->prepend(&edit->timeline_semaphore);
				}
			}
			if (required12.bufferDeviceAddress && supported12.bufferDeviceAddress)
			{
				if (auto *f = find_in_chain<VkPhysicalDeviceBufferDeviceAddressFeatures>(game_chain, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES))
					edit->raise(f->bufferDeviceAddress);
				else
				{
					edit->buffer_device_address.bufferDeviceAddress = VK_TRUE;
					edit->prepend(&edit->buffer_device_address);
				}
				required_extensions.insert(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME);
			}
			if (required12.shaderFloat16 && supported12.shaderFloat16)
			{
				if (auto *f = find_in_chain<VkPhysicalDeviceShaderFloat16Int8Features>(game_chain, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES))
					edit->raise(f->shaderFloat16);
				else
				{
					edit->float16_int8.shaderFloat16 = VK_TRUE;
					edit->prepend(&edit->float16_int8);
				}
			}
			if (required12.descriptorIndexing && supported12.descriptorIndexing && has_extension(VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME))
				required_extensions.insert(VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME);
		}
		else if (game12 != nullptr)
		{
			merge_required(*edit, *game12, required12, supported12, true, "Vulkan 1.2");
		}
		else if (any_bool(required12))
		{
			edit->features12 = required12;
			edit->features12.pNext = nullptr;
			size_t count = 0;
			VkBool32 *dst = bools_of(edit->features12, count);
			const VkBool32 *sup = bools_of(supported12, count);
			for (size_t i = 0; i < count; ++i)
				dst[i] = dst[i] && sup[i];
			edit->prepend(&edit->features12);
		}

		// Vulkan 1.3 (same rule)
		const bool game_uses_individual13 = chain_has_any(game_chain, {
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_ROBUSTNESS_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIVATE_DATA_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_TERMINATE_INVOCATION_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TEXTURE_COMPRESSION_ASTC_HDR_FEATURES,
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ZERO_INITIALIZE_WORKGROUP_MEMORY_FEATURES });

		if (any_bool(required13))
		{
			if (game_uses_individual13 || !has_vk13)
			{
				if (required13.synchronization2)
				{
					if (auto *f = find_in_chain<VkPhysicalDeviceSynchronization2Features>(game_chain, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES))
						edit->raise(f->synchronization2);
					else
					{
						edit->synchronization2.synchronization2 = VK_TRUE;
						edit->prepend(&edit->synchronization2);
					}
					if (has_extension(VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME))
						required_extensions.insert(VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME);
				}
				VkPhysicalDeviceVulkan13Features others = required13;
				others.synchronization2 = VK_FALSE;
				if (any_bool(others))
					LOG_WARN("Some Vulkan 1.3 features Streamline asks for could not be enabled (game uses individual feature structures).");
			}
			else if (game13 != nullptr)
			{
				merge_required(*edit, *game13, required13, supported13, true, "Vulkan 1.3");
			}
			else
			{
				edit->features13 = required13;
				edit->features13.pNext = nullptr;
				size_t count = 0;
				VkBool32 *dst = bools_of(edit->features13, count);
				const VkBool32 *sup = bools_of(supported13, count);
				for (size_t i = 0; i < count; ++i)
					dst[i] = dst[i] && sup[i];
				edit->prepend(&edit->features13);
			}
		}

		if (edit->native_optical_flow)
		{
			if (auto *f = find_in_chain<VkPhysicalDeviceOpticalFlowFeaturesNV>(game_chain, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPTICAL_FLOW_FEATURES_NV))
				edit->raise(f->opticalFlow);
			else
			{
				edit->optical_flow.opticalFlow = VK_TRUE;
				edit->prepend(&edit->optical_flow);
			}
		}

		// --- Extensions ---
		for (uint32_t i = 0; i < create_info->enabledExtensionCount; ++i)
			edit->extension_names.insert(create_info->ppEnabledExtensionNames[i]);
		for (const std::string &name : required_extensions)
		{
			if (edit->extension_names.count(name) != 0)
				continue;
			if (!has_extension(name.c_str()))
			{
				// VK_NV_low_latency (Reflex v1) is legacy, Reflex runs through VK_NV_low_latency2 on current drivers
				if (name == "VK_NV_low_latency")
				{
					LOG_WARN("Device extension %s is not available; skipping it.", name.c_str());
					continue;
				}
				LOG_ERROR("Device extension %s needed by Streamline is not available. DLSS Frame Generation stays off.", name.c_str());
				return nullptr;
			}
			edit->extension_names.insert(name);
		}
		if (edit->extension_names.count(VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME) != 0)
			edit->extension_names.erase(VK_EXT_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME); // VUID-VkDeviceCreateInfo-ppEnabledExtensionNames-03328
		for (const std::string &name : edit->extension_names)
			edit->extensions.push_back(name.c_str());
		edit->info.enabledExtensionCount = static_cast<uint32_t>(edit->extensions.size());
		edit->info.ppEnabledExtensionNames = edit->extensions.data();

		// --- Queues (mirrors what sl.interposer does when it creates the device itself) ---
		// Streamline needs queues of its own. A family may appear only once in pQueueCreateInfos
		// (VUID-VkDeviceCreateInfo-queueFamilyIndex-02802), so extra queues are appended to the game's
		// entry for that family. Streamline never shares a queue with the game: queues are not thread safe.
		constexpr uint32_t k_none = std::numeric_limits<uint32_t>::max();
		edit->graphics_family = k_none;
		uint32_t compute_only_family = k_none;
		for (uint32_t i = 0; i < family_count; ++i)
		{
			if (edit->native_optical_flow && i == edit->optical_flow_family)
				continue;
			if ((families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0)
			{
				if (edit->graphics_family == k_none)
					edit->graphics_family = i;
			}
			else if ((families[i].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0)
			{
				if (compute_only_family == k_none)
					compute_only_family = i;
			}
		}
		if (edit->graphics_family == k_none)
		{
			LOG_ERROR("No graphics queue family found. DLSS Frame Generation stays off.");
			return nullptr;
		}

		// Queues the game itself creates in each family (first unprotected entry, the one we extend)
		std::vector<uint32_t> used(family_count, 0);
		std::vector<bool> has_entry(family_count, false);
		for (uint32_t i = 0; i < create_info->queueCreateInfoCount; ++i)
		{
			const VkDeviceQueueCreateInfo &queue = create_info->pQueueCreateInfos[i];
			if (queue.queueFamilyIndex >= family_count || (queue.flags & VK_DEVICE_QUEUE_CREATE_PROTECTED_BIT) != 0 || has_entry[queue.queueFamilyIndex])
				continue;
			has_entry[queue.queueFamilyIndex] = true;
			used[queue.queueFamilyIndex] = queue.queueCount;
		}

		const uint32_t gf = edit->graphics_family;
		uint32_t extra_on_graphics = extra_graphics;
		uint32_t extra_on_compute = 0;
		edit->compute_family = compute_only_family != k_none ? compute_only_family : gf;
		if (extra_compute > 0)
		{
			if (compute_only_family != k_none && families[compute_only_family].queueCount >= used[compute_only_family] + extra_compute)
			{
				extra_on_compute = extra_compute;
			}
			else
			{
				if (compute_only_family != k_none)
					LOG_INFO("The game uses all %u queues of compute family %u; Streamline gets a graphics-family queue for compute instead.",
						families[compute_only_family].queueCount, compute_only_family);
				edit->compute_family = gf;
				extra_on_graphics += extra_compute;
			}
		}
		if (families[gf].queueCount < used[gf] + extra_on_graphics)
		{
			LOG_ERROR("Not enough graphics queues for Streamline (family %u has %u, game uses %u, Streamline needs %u). DLSS Frame Generation stays off.",
				gf, families[gf].queueCount, used[gf], extra_on_graphics);
			return nullptr;
		}

		edit->graphics_index = extra_graphics > 0 ? used[gf] : 0;
		if (extra_compute == 0)
			edit->compute_index = 0;
		else if (edit->compute_family == gf)
			edit->compute_index = used[gf] + extra_graphics;
		else
			edit->compute_index = used[edit->compute_family];

		const auto extend = [&](VkDeviceQueueCreateInfo &queue, uint32_t extra) {
			auto prios = std::make_unique<std::vector<float>>(queue.pQueuePriorities, queue.pQueuePriorities + queue.queueCount);
			prios->resize(queue.queueCount + extra, 0.0f);
			queue.queueCount += extra;
			queue.pQueuePriorities = prios->data();
			edit->priorities.push_back(std::move(prios));
		};
		bool graphics_done = extra_on_graphics == 0;
		bool compute_done = extra_on_compute == 0;
		for (uint32_t i = 0; i < create_info->queueCreateInfoCount; ++i)
		{
			VkDeviceQueueCreateInfo queue = create_info->pQueueCreateInfos[i];
			const bool unprotected = (queue.flags & VK_DEVICE_QUEUE_CREATE_PROTECTED_BIT) == 0;
			if (!graphics_done && unprotected && queue.queueFamilyIndex == gf)
			{
				extend(queue, extra_on_graphics);
				edit->graphics_flags = queue.flags;
				if (edit->compute_family == gf)
					edit->compute_flags = queue.flags;
				graphics_done = true;
			}
			else if (!compute_done && unprotected && queue.queueFamilyIndex == edit->compute_family)
			{
				extend(queue, extra_on_compute);
				edit->compute_flags = queue.flags;
				compute_done = true;
			}
			edit->queues.push_back(queue);
		}
		const auto add_family = [&](uint32_t family, uint32_t count) {
			auto prios = std::make_unique<std::vector<float>>(count, 0.0f);
			VkDeviceQueueCreateInfo queue { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
			queue.queueFamilyIndex = family;
			queue.queueCount = count;
			queue.pQueuePriorities = prios->data();
			edit->priorities.push_back(std::move(prios));
			edit->queues.push_back(queue);
		};
		if (!graphics_done)
			add_family(gf, extra_on_graphics); // the game does not use this family (indices computed with used[gf] == 0)
		if (!compute_done)
			add_family(edit->compute_family, extra_on_compute);

		if (edit->native_optical_flow)
		{
			auto prios = std::make_unique<std::vector<float>>(std::max(extra_optical_flow, 1u), 0.0f);
			VkDeviceQueueCreateInfo queue { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
			queue.queueFamilyIndex = edit->optical_flow_family;
			queue.queueCount = static_cast<uint32_t>(prios->size());
			queue.pQueuePriorities = prios->data();
			edit->priorities.push_back(std::move(prios));
			edit->queues.push_back(queue);
		}

		edit->info.queueCreateInfoCount = static_cast<uint32_t>(edit->queues.size());
		edit->info.pQueueCreateInfos = edit->queues.data();

		std::string ext_list;
		for (const char *name : edit->extensions)
			(ext_list += ' ') += name;
		LOG_INFO("Creating the game's device with Streamline's requirements: graphics family %u (Streamline queue %u), compute family %u (queue %u), extensions:%s",
			edit->graphics_family, edit->graphics_index, edit->compute_family, edit->compute_index, ext_list.c_str());
		return edit;
	}

	// ------------------------------------------------------------------------------------------------
	// Device lifetime
	// ------------------------------------------------------------------------------------------------

	bool on_device_created(device_edit *edit, VkInstance instance, VkPhysicalDevice physical_device, VkDevice device)
	{
		bridge_state &s = S();
		const std::lock_guard<std::recursive_mutex> lock(s.mutex);

		sl::VulkanInfo info {};
		info.device = device;
		info.instance = instance;
		info.physicalDevice = physical_device;
		info.computeQueueIndex = edit->compute_index;
		info.computeQueueFamily = edit->compute_family;
		info.graphicsQueueIndex = edit->graphics_index;
		info.graphicsQueueFamily = edit->graphics_family;
		info.opticalFlowQueueIndex = 0;
		info.opticalFlowQueueFamily = edit->optical_flow_family;
		info.useNativeOpticalFlowMode = edit->native_optical_flow;
		info.computeQueueCreateFlags = edit->compute_flags;
		info.graphicsQueueCreateFlags = edit->graphics_flags;
		info.opticalFlowQueueCreateFlags = 0;

		const sl::Result result = g_api.SetVulkanInfo(info);
		if (result != sl::Result::eOk)
		{
			s.message = std::string("slSetVulkanInfo failed: ") + sl::getResultAsStr(result);
			LOG_ERROR("%s", s.message.c_str());
			on_device_attach_failed();
			return false;
		}

		const auto feature_function = [](sl::Feature feature, const char *name, auto &out) {
			void *function = nullptr;
			if (g_api.GetFeatureFunction(feature, name, function) != sl::Result::eOk)
				function = nullptr;
			out = reinterpret_cast<std::remove_reference_t<decltype(out)>>(function);
			if (function == nullptr)
				LOG_ERROR("Streamline function %s is missing.", name);
		};
		feature_function(sl::kFeatureDLSS_G, "slDLSSGSetOptions", g_api.DLSSGSetOptions);
		feature_function(sl::kFeatureDLSS_G, "slDLSSGGetState", g_api.DLSSGGetState);
		feature_function(sl::kFeatureReflex, "slReflexSetOptions", g_api.ReflexSetOptions);
		feature_function(sl::kFeatureReflex, "slReflexSleep", g_api.ReflexSleep);
		feature_function(sl::kFeaturePCL, "slPCLSetMarker", g_api.PCLSetMarker);

		// Streamline's vkGetDeviceProcAddr returns its proxies for the functions it intercepts
		const auto gdpa = g_api.vkGetDeviceProcAddr;
		g_api.CreateSwapchainKHR = reinterpret_cast<PFN_vkCreateSwapchainKHR>(gdpa(device, "vkCreateSwapchainKHR"));
		g_api.DestroySwapchainKHR = reinterpret_cast<PFN_vkDestroySwapchainKHR>(gdpa(device, "vkDestroySwapchainKHR"));
		g_api.GetSwapchainImagesKHR = reinterpret_cast<PFN_vkGetSwapchainImagesKHR>(gdpa(device, "vkGetSwapchainImagesKHR"));
		g_api.AcquireNextImageKHR = reinterpret_cast<PFN_vkAcquireNextImageKHR>(gdpa(device, "vkAcquireNextImageKHR"));
		g_api.QueuePresentKHR = reinterpret_cast<PFN_vkQueuePresentKHR>(gdpa(device, "vkQueuePresentKHR"));
		g_api.DeviceWaitIdle = reinterpret_cast<PFN_vkDeviceWaitIdle>(gdpa(device, "vkDeviceWaitIdle"));
		g_api.CreateWin32SurfaceKHR = reinterpret_cast<PFN_vkCreateWin32SurfaceKHR>(g_api.vkGetInstanceProcAddr(instance, "vkCreateWin32SurfaceKHR"));
		g_api.DestroySurfaceKHR = reinterpret_cast<PFN_vkDestroySurfaceKHR>(g_api.vkGetInstanceProcAddr(instance, "vkDestroySurfaceKHR"));

		if (g_api.CreateSwapchainKHR == nullptr || g_api.DestroySwapchainKHR == nullptr || g_api.GetSwapchainImagesKHR == nullptr ||
			g_api.AcquireNextImageKHR == nullptr || g_api.QueuePresentKHR == nullptr || g_api.DeviceWaitIdle == nullptr ||
			g_api.DLSSGSetOptions == nullptr || g_api.PCLSetMarker == nullptr || g_api.ReflexSetOptions == nullptr)
		{
			s.message = "Streamline is missing proxies or feature functions; frame generation stays off.";
			LOG_ERROR("%s", s.message.c_str());
			on_device_attach_failed();
			return false;
		}

		s.device_attached = true;
		s.device = device;
		s.physical_device = physical_device;
		s.instance = instance;
		s.graphics_family = edit->graphics_family;
		s.compute_family = edit->compute_family;
		s.native_optical_flow = edit->native_optical_flow;

		// DLSS-G looks up the window of a swap chain through the surface. The game created its surface
		// before Streamline had a device, so show it to Streamline now (the surface hook returns the
		// existing surface instead of creating a second one).
		if (g_api.CreateWin32SurfaceKHR != nullptr)
		{
			for (const vk::surface_record &surface : vk::game_surfaces())
			{
				if (surface.instance != instance)
					continue;
				VkWin32SurfaceCreateInfoKHR surface_info { VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR };
				surface_info.hinstance = surface.hinstance;
				surface_info.hwnd = surface.hwnd;
				VkSurfaceKHR reused = VK_NULL_HANDLE;
				vk::set_surface_to_reuse(surface.surface);
				const VkResult r = g_api.CreateWin32SurfaceKHR(instance, &surface_info, nullptr, &reused);
				vk::set_surface_to_reuse(VK_NULL_HANDLE);
				if (r != VK_SUCCESS || reused != surface.surface)
					LOG_WARN("Could not register the game's window surface with Streamline (%d).", static_cast<int>(r));
			}
			s.surfaces_ready = true;
		}

		// First frame
		s.frame = {};
		s.frame.index = 1;
		g_api.GetNewFrameToken(s.frame.token, &s.frame.index);

		s.dlssg_options_valid = false;
		s.applied_reflex_mode = -1;
		s.applied_reflex_limit = -1;
		s.copier_failed = false;

		LOG_INFO("Streamline attached to the game's device (optical flow: %s).", s.native_optical_flow ? "native" : "interop");
		return true;
	}

	void on_device_attach_failed()
	{
		bridge_state &s = S();
		const std::lock_guard<std::recursive_mutex> lock(s.mutex);
		if (s.initialized && g_api.Shutdown != nullptr)
			g_api.Shutdown();
		s.initialized = false;
		s.device_attached = false;
		s.surfaces_ready = false;
		if (s.state == load_state::initialized)
			s.state = load_state::init_failed;
	}

	void on_device_destroyed(VkDevice device)
	{
		bridge_state &s = S();
		const std::lock_guard<std::recursive_mutex> lock(s.mutex);
		if (!s.device_attached || s.device != device)
			return;

		s.copier.destroy(); // vkDestroyDevice requires the device to be idle already
		s.device_attached = false;
		s.surfaces_ready = false;
		s.swapchain_active = false;
		s.swapchains.clear();

		if (g_api.Shutdown != nullptr)
			g_api.Shutdown();
		s.initialized = false;
		s.init_attempted = false; // allow a new slInit if the game creates another device
		s.state = load_state::not_attempted;
		s.message = "Device destroyed.";
		g_api.DLSSGSetOptions = nullptr;
		g_api.DLSSGGetState = nullptr;
		g_api.ReflexSetOptions = nullptr;
		g_api.ReflexSleep = nullptr;
		g_api.PCLSetMarker = nullptr;
		LOG_INFO("Streamline shut down (device destroyed).");
	}

	// ------------------------------------------------------------------------------------------------
	// Options
	// ------------------------------------------------------------------------------------------------

	namespace
	{
		// Must be called with the state mutex held
		void apply_reflex_options(bridge_state &s)
		{
			const settings &cfg = get_settings();
			const int mode = cfg.reflex_mode.load();
			const int limit = cfg.reflex_fps_limit.load();
			if (g_api.ReflexSetOptions == nullptr || (mode == s.applied_reflex_mode && limit == s.applied_reflex_limit))
				return;

			sl::ReflexOptions options {};
			options.mode = mode >= 2 ? sl::ReflexMode::eLowLatencyWithBoost : sl::ReflexMode::eLowLatency;
			options.frameLimitUs = limit > 0 ? static_cast<uint32_t>(1000000 / limit) : 0;
			options.useMarkersToOptimize = false;
			const sl::Result result = g_api.ReflexSetOptions(options);
			if (result != sl::Result::eOk)
				LOG_WARN("slReflexSetOptions failed: %s", sl::getResultAsStr(result));
			s.applied_reflex_mode = mode;
			s.applied_reflex_limit = limit;
		}

		void apply_dlssg_options(bridge_state &s, bool force = false)
		{
			if (g_api.DLSSGSetOptions == nullptr)
				return;

			const settings &cfg = get_settings();
			const bool on = cfg.frame_generation.load() && s.swapchain_active && !s.force_mode_off && s.gameplay;
			const sl::DLSSGMode mode = on ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;

			// Ask once how many frames this GPU can generate (1 on RTX 40, more on RTX 50)
			if (!s.dlssg_state_valid && g_api.DLSSGGetState != nullptr && s.swapchain_active)
			{
				sl::DLSSGState state {};
				if (g_api.DLSSGGetState(k_viewport, state, nullptr) == sl::Result::eOk)
				{
					s.dlssg_state = state;
					s.dlssg_state_valid = true;
				}
			}

			uint32_t frames = static_cast<uint32_t>(std::max(1, cfg.multiplier.load() - 1));
			if (s.dlssg_state_valid && s.dlssg_state.numFramesToGenerateMax > 0)
				frames = std::min(frames, s.dlssg_state.numFramesToGenerateMax);

			sl::DLSSGFlags flags {};
			if (cfg.show_only_generated)
				flags |= sl::DLSSGFlags::eShowOnlyInterpolatedFrame;
			if (cfg.menu_detection)
				flags |= sl::DLSSGFlags::eEnableFullscreenMenuDetection;

			const int parallelism = cfg.queue_parallelism.load();

			if (!force && s.dlssg_options_valid && mode == s.applied_mode && frames == s.applied_frames &&
				flags == s.applied_flags && parallelism == s.applied_parallelism)
				return;

			const uint64_t signature = (static_cast<uint64_t>(mode) << 48) | (static_cast<uint64_t>(frames) << 32) |
				(static_cast<uint64_t>(static_cast<uint32_t>(flags)) << 8) | static_cast<uint64_t>(parallelism + 1);
			if (!force && signature == s.failed_options)
				return;

			sl::DLSSGOptions options {};
			options.mode = mode;
			options.numFramesToGenerate = frames;
			options.flags = flags;
			options.queueParallelismMode = parallelism == 1 ? sl::DLSSGQueueParallelismMode::eBlockNoClientQueues : sl::DLSSGQueueParallelismMode::eBlockPresentingClientQueue;
			options.colorWidth = s.swapchain_width;
			options.colorHeight = s.swapchain_height;
			options.colorBufferFormat = static_cast<uint32_t>(s.swapchain_format);
			options.mvecDepthWidth = s.last_render_width;
			options.mvecDepthHeight = s.last_render_height;
			options.depthBufferFormat = VK_FORMAT_R32_SFLOAT;
			options.mvecBufferFormat = VK_FORMAT_R16G16_SFLOAT;

			const sl::Result result = g_api.DLSSGSetOptions(k_viewport, options);
			if (result != sl::Result::eOk)
			{
				LOG_WARN("slDLSSGSetOptions(mode %u, %u generated frame(s)) failed: %s", static_cast<unsigned int>(mode), frames, sl::getResultAsStr(result));
				s.failed_options = signature;
				return;
			}
			s.failed_options = 0;
			if (!s.dlssg_options_valid || mode != s.applied_mode || frames != s.applied_frames)
				LOG_INFO("DLSS Frame Generation %s (%ux).", mode == sl::DLSSGMode::eOn ? "on" : "off", frames + 1);

			s.dlssg_options_valid = true;
			s.applied_mode = mode;
			s.applied_frames = frames;
			s.applied_flags = flags;
			s.applied_parallelism = parallelism;
		}

		// Decides once per present whether the game is in gameplay (see bridge_state::gameplay)
		void update_gameplay(bridge_state &s)
		{
			if (s.frame.tagged)
			{
				s.dlss_streak++;
				s.no_dlss_streak = 0;
			}
			else
			{
				s.no_dlss_streak++;
				s.dlss_streak = 0;
			}

			// NVIDIA: turn DLSS-G off before any window change (alt-tab, minimize, mode switch)
			const bool focused = s.swapchain_hwnd == nullptr ||
				(GetForegroundWindow() == s.swapchain_hwnd && !IsIconic(s.swapchain_hwnd));
			if (focused != s.window_focused)
			{
				s.window_focused = focused;
				LOG_INFO("Game window %s.", focused ? "is in front again" : "lost focus; frame generation pauses");
			}
			if (!focused)
				s.dlss_streak = 0;

			if (!s.gameplay && focused && s.dlss_streak >= k_warmup_frames)
			{
				s.gameplay = true;
				LOG_INFO("DLSS has run for %u frames: gameplay detected, frame generation may start.", k_warmup_frames);
			}
			else if (s.gameplay && (!focused || s.no_dlss_streak >= k_off_after_frames))
			{
				s.gameplay = false;
				LOG_INFO("%s: frame generation pauses.", focused ? "No DLSS for a few frames (loading screen or menu)" : "Window not in front");
			}
		}

		// DLSS-G must be off while the window or swap chain changes
		void dlssg_off_for_swapchain_change(bridge_state &s)
		{
			s.force_mode_off = true;
			if (s.dlssg_options_valid && s.applied_mode != sl::DLSSGMode::eOff)
				apply_dlssg_options(s, true);
		}
	}

	// ------------------------------------------------------------------------------------------------
	// Proxies
	// ------------------------------------------------------------------------------------------------

	VkResult create_swapchain(VkDevice device, const VkSwapchainCreateInfoKHR *create_info, const VkAllocationCallbacks *allocator, VkSwapchainKHR *swapchain)
	{
		bridge_state &s = S();
		{
			const std::lock_guard<std::recursive_mutex> lock(s.mutex);
			dlssg_off_for_swapchain_change(s);
		}

		LOG_INFO("Creating swap chain %ux%u through Streamline...", create_info->imageExtent.width, create_info->imageExtent.height);
		const VkResult result = g_api.CreateSwapchainKHR(device, create_info, allocator, swapchain);

		const std::lock_guard<std::recursive_mutex> lock(s.mutex);
		s.force_mode_off = false;
		if (result == VK_SUCCESS)
		{
			s.swapchains.push_back(*swapchain);
			s.swapchain_active = true;
			s.swapchain_width = create_info->imageExtent.width;
			s.swapchain_height = create_info->imageExtent.height;
			s.swapchain_format = create_info->imageFormat;
			s.swapchain_color_space = create_info->imageColorSpace;
			s.swapchain_hwnd = nullptr;
			for (const vk::surface_record &surface : vk::game_surfaces())
				if (surface.surface == create_info->surface)
					s.swapchain_hwnd = surface.hwnd;
			s.gameplay = false; // new swap chain: warm up again
			s.dlss_streak = 0;
			s.applied_reflex_mode = -1; // Reflex is set up per swap chain on Vulkan
			LOG_INFO("Swap chain %ux%u (format %d, color space %d) created through Streamline.",
				s.swapchain_width, s.swapchain_height, static_cast<int>(s.swapchain_format), static_cast<int>(s.swapchain_color_space));
			if (s.swapchain_format == VK_FORMAT_R16G16B16A16_SFLOAT)
				LOG_WARN("The swap chain is FP16 (scRGB). DLSS-G may refuse to generate frames for it; use the game's HDR10 output.");
		}
		else
		{
			LOG_ERROR("vkCreateSwapchainKHR through Streamline failed (%d).", static_cast<int>(result));
		}
		return result;
	}

	void destroy_swapchain(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks *allocator)
	{
		bridge_state &s = S();
		{
			const std::lock_guard<std::recursive_mutex> lock(s.mutex);
			dlssg_off_for_swapchain_change(s);
		}
		LOG_INFO("Destroying swap chain %p through Streamline...", reinterpret_cast<void *>(swapchain));
		g_api.DestroySwapchainKHR(device, swapchain, allocator);
		LOG_INFO("Swap chain destroyed.");
		const std::lock_guard<std::recursive_mutex> lock(s.mutex);
		s.force_mode_off = false;
		s.gameplay = false;
		s.dlss_streak = 0;
		// Games often destroy the old swap chain after creating its replacement (oldSwapchain)
		s.swapchains.erase(std::remove(s.swapchains.begin(), s.swapchains.end(), swapchain), s.swapchains.end());
		s.swapchain_active = !s.swapchains.empty();
	}

	VkResult get_swapchain_images(VkDevice device, VkSwapchainKHR swapchain, uint32_t *count, VkImage *images)
	{
		return g_api.GetSwapchainImagesKHR(device, swapchain, count, images);
	}

	VkResult acquire_next_image(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t *index)
	{
		return g_api.AcquireNextImageKHR(device, swapchain, timeout, semaphore, fence, index);
	}

	VkResult device_wait_idle(VkDevice device)
	{
		return g_api.DeviceWaitIdle(device);
	}

	bool surface_proxies_ready()
	{
		return S().surfaces_ready.load() && g_api.CreateWin32SurfaceKHR != nullptr && g_api.DestroySurfaceKHR != nullptr;
	}

	VkResult create_win32_surface(VkInstance instance, const VkWin32SurfaceCreateInfoKHR *create_info, const VkAllocationCallbacks *allocator, VkSurfaceKHR *surface)
	{
		return g_api.CreateWin32SurfaceKHR(instance, create_info, allocator, surface);
	}

	void destroy_surface(VkInstance instance, VkSurfaceKHR surface, const VkAllocationCallbacks *allocator)
	{
		g_api.DestroySurfaceKHR(instance, surface, allocator);
	}

	// ------------------------------------------------------------------------------------------------
	// Per frame
	// ------------------------------------------------------------------------------------------------

	namespace
	{
		sl::float4x4 identity()
		{
			sl::float4x4 m;
			m.setRow(0, { 1, 0, 0, 0 });
			m.setRow(1, { 0, 1, 0, 0 });
			m.setRow(2, { 0, 0, 1, 0 });
			m.setRow(3, { 0, 0, 0, 1 });
			return m;
		}

		// Row-major, row-vector projection (D3D style), depth range [0, 1], optionally reversed.
		sl::float4x4 perspective(float fov_y, float aspect, float near_plane, float far_plane, bool inverted)
		{
			const float y = 1.0f / std::tan(fov_y * 0.5f);
			const float x = y / aspect;
			float a, b;
			if (inverted)
			{
				a = near_plane / (near_plane - far_plane);
				b = -far_plane * near_plane / (near_plane - far_plane);
			}
			else
			{
				a = far_plane / (far_plane - near_plane);
				b = -near_plane * far_plane / (far_plane - near_plane);
			}
			sl::float4x4 m;
			m.setRow(0, { x, 0, 0, 0 });
			m.setRow(1, { 0, y, 0, 0 });
			m.setRow(2, { 0, 0, a, 1 });
			m.setRow(3, { 0, 0, b, 0 });
			return m;
		}

		sl::Constants build_constants(const dlss_inputs &in, uint32_t mvec_width, uint32_t mvec_height, bool depth_inverted, bool reset)
		{
			const settings &cfg = get_settings();
			const float fov = cfg.camera_fov_deg.load() * 3.14159265358979f / 180.0f;
			const float aspect = in.render_height != 0 ? static_cast<float>(in.render_width) / static_cast<float>(in.render_height) : 16.0f / 9.0f;
			const float near_plane = cfg.camera_near.load();
			const float far_plane = cfg.camera_far.load();

			sl::Constants c {};
			// RDR2 does not give DLSS its camera matrices. DLSS-G gets an approximate projection built
			// from the settings and "no camera movement" between frames: all motion is in the vectors.
			c.cameraViewToClip = perspective(fov, aspect, near_plane, far_plane, depth_inverted);
			sl::matrixFullInvert(c.clipToCameraView, c.cameraViewToClip);
			c.clipToLensClip = identity();
			c.clipToPrevClip = identity();
			c.prevClipToClip = identity();
			c.jitterOffset = { in.jitter_x, in.jitter_y };
			// NGX scales vectors into pixels, Streamline wants them normalized to the image
			c.mvecScale = { in.mvec_scale_x / static_cast<float>(std::max(1u, mvec_width)), in.mvec_scale_y / static_cast<float>(std::max(1u, mvec_height)) };
			c.cameraPinholeOffset = { 0.0f, 0.0f };
			c.cameraPos = { 0.0f, 0.0f, 0.0f };
			c.cameraUp = { 0.0f, 1.0f, 0.0f };
			c.cameraRight = { 1.0f, 0.0f, 0.0f };
			c.cameraFwd = { 0.0f, 0.0f, 1.0f };
			c.cameraNear = near_plane;
			c.cameraFar = far_plane;
			c.cameraFOV = fov;
			c.cameraAspectRatio = aspect;
			c.depthInverted = depth_inverted ? sl::Boolean::eTrue : sl::Boolean::eFalse;
			c.cameraMotionIncluded = sl::Boolean::eTrue;
			c.motionVectors3D = sl::Boolean::eFalse;
			c.reset = reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
			c.orthographicProjection = sl::Boolean::eFalse;
			c.motionVectorsDilated = sl::Boolean::eFalse;
			c.motionVectorsJittered = in.mvec_jittered ? sl::Boolean::eTrue : sl::Boolean::eFalse;
			return c;
		}

		VkImageUsageFlags guess_game_usage(VkFormat format)
		{
			// The game's images are sampled by DLSS; storage and copy usage are not known. Streamline uses
			// these flags only to create views and copies.
			const bool depth = format == VK_FORMAT_D32_SFLOAT || format == VK_FORMAT_D32_SFLOAT_S8_UINT ||
				format == VK_FORMAT_D24_UNORM_S8_UINT || format == VK_FORMAT_D16_UNORM || format == VK_FORMAT_X8_D24_UNORM_PACK32;
			return VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
				(depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
		}

		void begin_frame_markers(bridge_state &s)
		{
			if (!s.frame.simulation_start_sent)
			{
				set_marker(sl::PCLMarker::eSimulationStart, s.frame.token);
				s.frame.simulation_start_sent = true;
			}
			if (!s.frame.simulation_end_sent)
			{
				set_marker(sl::PCLMarker::eSimulationEnd, s.frame.token);
				set_marker(sl::PCLMarker::eRenderSubmitStart, s.frame.token);
				s.frame.simulation_end_sent = true;
			}
		}
	}

	void on_dlss_evaluate(VkCommandBuffer cmd, const dlss_inputs &in)
	{
		bridge_state &s = S();
		const std::lock_guard<std::recursive_mutex> lock(s.mutex);
		if (!s.device_attached || s.frame.token == nullptr)
			return;

		// One set of inputs and constants per frame (Streamline must not get constants twice)
		if (s.frame.tagged)
		{
			s.extra_evaluates++;
			return;
		}

		begin_frame_markers(s);

		const settings &cfg = get_settings();
		const bool depth_inverted = cfg.depth_inverted.load() >= 0 ? cfg.depth_inverted.load() == 1 : (in.flags_known ? in.depth_inverted : true);
		const VkImageLayout game_layout = static_cast<VkImageLayout>(cfg.input_layout.load());

		bool reset = in.reset;
		if (in.render_width != s.last_render_width || in.render_height != s.last_render_height)
		{
			reset = true;
			s.last_render_width = in.render_width;
			s.last_render_height = in.render_height;
		}

		int mode = cfg.input_mode.load();
		if (mode == static_cast<int>(input_mode::copy) && !s.copier.ready() && !s.copier_failed)
		{
			std::vector<uint32_t> families = { s.graphics_family };
			if (s.compute_family != s.graphics_family)
				families.push_back(s.compute_family);
			if (!s.copier.initialize(s.device, s.physical_device, families))
			{
				s.copier_failed = true;
				LOG_WARN("Falling back to tagging the game's images directly.");
			}
		}
		if (mode == static_cast<int>(input_mode::copy) && !s.copier.ready())
			mode = static_cast<int>(input_mode::tag_now);

		sl::Resource depth_resource(sl::ResourceType::eTex2d, nullptr, nullptr, nullptr, 0);
		sl::Resource mvec_resource(sl::ResourceType::eTex2d, nullptr, nullptr, nullptr, 0);
		sl::Extent depth_extent {}, mvec_extent {};
		sl::ResourceLifecycle lifecycle = sl::ResourceLifecycle::eValidUntilPresent;

		input_copier::output copied;
		if (mode == static_cast<int>(input_mode::copy))
		{
			input_copier::source src;
			src.depth_view = in.depth.view;
			src.mvec_view = in.mvec.view;
			src.layout = game_layout;
			src.depth_x = in.depth_rect.x;
			src.depth_y = in.depth_rect.y;
			src.depth_width = in.depth_rect.width;
			src.depth_height = in.depth_rect.height;
			src.mvec_x = in.mvec_rect.x;
			src.mvec_y = in.mvec_rect.y;
			src.mvec_width = in.mvec_rect.width;
			src.mvec_height = in.mvec_rect.height;
			if (!s.copier.record(cmd, src, copied))
			{
				s.extra_evaluates++;
				return;
			}

			const auto fill = [&copied](sl::Resource &r, const input_copier::copy_image &img) {
				r.native = reinterpret_cast<void *>(img.image);
				r.view = reinterpret_cast<void *>(img.view);
				r.state = static_cast<uint32_t>(copied.layout);
				r.width = img.width;
				r.height = img.height;
				r.nativeFormat = static_cast<uint32_t>(img.format);
				r.mipLevels = 1;
				r.arrayLayers = 1;
				r.flags = 0;
				r.usage = copied.usage;
			};
			fill(depth_resource, copied.depth);
			fill(mvec_resource, copied.mvec);
			depth_extent = { 0, 0, copied.depth.width, copied.depth.height };
			mvec_extent = { 0, 0, copied.mvec.width, copied.mvec.height };
			lifecycle = sl::ResourceLifecycle::eValidUntilPresent;
		}
		else
		{
			const auto fill = [game_layout](sl::Resource &r, const dlss_image &img) {
				r.native = reinterpret_cast<void *>(img.image);
				r.view = reinterpret_cast<void *>(img.view);
				r.state = static_cast<uint32_t>(game_layout);
				r.width = img.width;
				r.height = img.height;
				r.nativeFormat = static_cast<uint32_t>(img.format);
				r.mipLevels = std::max(1u, img.range.levelCount == VK_REMAINING_MIP_LEVELS ? 1u : img.range.levelCount);
				r.arrayLayers = std::max(1u, img.range.layerCount == VK_REMAINING_ARRAY_LAYERS ? 1u : img.range.layerCount);
				r.flags = 0;
				r.usage = guess_game_usage(img.format);
			};
			fill(depth_resource, in.depth);
			fill(mvec_resource, in.mvec);
			depth_extent = { static_cast<uint32_t>(in.depth_rect.y), static_cast<uint32_t>(in.depth_rect.x), in.depth_rect.width, in.depth_rect.height };
			mvec_extent = { static_cast<uint32_t>(in.mvec_rect.y), static_cast<uint32_t>(in.mvec_rect.x), in.mvec_rect.width, in.mvec_rect.height };
			lifecycle = mode == static_cast<int>(input_mode::tag_now) ? sl::ResourceLifecycle::eOnlyValidNow : sl::ResourceLifecycle::eValidUntilPresent;
		}

		const sl::ResourceTag tags[2] = {
			sl::ResourceTag(&depth_resource, sl::kBufferTypeDepth, lifecycle, &depth_extent),
			sl::ResourceTag(&mvec_resource, sl::kBufferTypeMotionVectors, lifecycle, &mvec_extent),
		};
		sl::Result result = g_api.SetTagForFrame(*s.frame.token, k_viewport, tags, 2, reinterpret_cast<sl::CommandBuffer *>(cmd));
		if (result != sl::Result::eOk)
			LOG_WARN_ONCE("slSetTagForFrame failed: %s", sl::getResultAsStr(result));

		const sl::Constants constants = build_constants(in, in.mvec_rect.width, in.mvec_rect.height, depth_inverted, reset);
		result = g_api.SetConstants(constants, *s.frame.token, k_viewport);
		if (result != sl::Result::eOk)
			LOG_WARN_ONCE("slSetConstants failed: %s", sl::getResultAsStr(result));

		s.frame.tagged = true;
		s.dlss_frames++;
		if (!s.first_dlss_logged)
		{
			s.first_dlss_logged = true;
			LOG_INFO("First DLSS frame from the game: render %ux%u, motion vectors %ux%u.", s.last_render_width, s.last_render_height, in.mvec_rect.width, in.mvec_rect.height);
		}
		s.mvec_width = in.mvec_rect.width;
		s.mvec_height = in.mvec_rect.height;
		s.depth_inverted = depth_inverted;
		s.effective_input_mode = mode;
	}

	namespace
	{
		// After Streamline's present returned: latency markers, Reflex sleep, DLSS-G state for the overlay
		void after_present(bridge_state &s, sl::FrameToken *presented, sl::FrameToken *next)
		{
			set_marker(sl::PCLMarker::ePresentEnd, presented);

			if (get_settings().reflex_sleep && g_api.ReflexSleep != nullptr && next != nullptr)
				g_api.ReflexSleep(*next);

			const std::lock_guard<std::recursive_mutex> lock(s.mutex);
			if (s.frame.token == next && !s.frame.simulation_start_sent)
			{
				set_marker(sl::PCLMarker::eSimulationStart, next);
				s.frame.simulation_start_sent = true;
			}

			if (g_api.DLSSGGetState != nullptr && (s.frame.index % 30) == 0)
			{
				sl::DLSSGState state {};
				if (g_api.DLSSGGetState(k_viewport, state, nullptr) == sl::Result::eOk)
				{
					const bool changed = !s.dlssg_state_valid || state.status != s.dlssg_state.status;
					s.dlssg_state = state;
					s.dlssg_state_valid = true;
					if (changed && state.status != sl::DLSSGStatus::eOk)
						LOG_WARN("DLSS-G status: %s", dlssg_status_to_string(static_cast<uint32_t>(state.status)));
				}
			}
		}
	}

	VkResult present(VkQueue queue, const VkPresentInfoKHR *present_info)
	{
		bridge_state &s = S();
		ngx::poll_install();

		sl::FrameToken *presented = nullptr;
		sl::FrameToken *next = nullptr;
		{
			const std::lock_guard<std::recursive_mutex> lock(s.mutex);
			if (s.frame.token != nullptr)
			{
				if (!s.frame.tagged)
				{
					// No DLSS this frame (menu, loading screen, DLSS off in game): nothing to generate from
					const sl::ResourceTag tags[2] = {
						sl::ResourceTag(nullptr, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent),
						sl::ResourceTag(nullptr, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent),
					};
					g_api.SetTagForFrame(*s.frame.token, k_viewport, tags, 2, nullptr);
					s.frames_without_dlss++;
				}
				s.last_frame_had_dlss = s.frame.tagged;
				update_gameplay(s);

				apply_reflex_options(s);
				apply_dlssg_options(s);

				begin_frame_markers(s);
				set_marker(sl::PCLMarker::eRenderSubmitEnd, s.frame.token);
				set_marker(sl::PCLMarker::ePresentStart, s.frame.token);
				presented = s.frame.token;

				// Advance before presenting, so DLSS evaluations recorded on other threads in the
				// meantime already belong to the next frame
				s.frame.index++;
				s.frame.token = nullptr;
				g_api.GetNewFrameToken(s.frame.token, &s.frame.index);
				s.frame.simulation_start_sent = false;
				s.frame.simulation_end_sent = false;
				s.frame.tagged = false;
				next = s.frame.token;

				s.copier.end_frame();
			}
		}

		const VkResult result = g_api.QueuePresentKHR(queue, present_info);
		if (presented != nullptr)
			after_present(s, presented, next);
		return result;
	}

	// ------------------------------------------------------------------------------------------------
	// Overlay
	// ------------------------------------------------------------------------------------------------

	status get_status()
	{
		bridge_state &s = S();
		const std::lock_guard<std::recursive_mutex> lock(s.mutex);

		status st;
		st.state = s.state;
		st.message = s.message;
		st.device_attached = s.device_attached;
		st.native_optical_flow = s.native_optical_flow;
		st.swapchain_active = s.swapchain_active;
		st.swapchain_width = s.swapchain_width;
		st.swapchain_height = s.swapchain_height;
		st.swapchain_format = static_cast<int>(s.swapchain_format);
		st.swapchain_color_space = static_cast<int>(s.swapchain_color_space);
		st.dlssg_state_valid = s.dlssg_state_valid;
		st.dlssg_status = static_cast<uint32_t>(s.dlssg_state.status);
		st.frames_actually_presented = s.dlssg_state.numFramesActuallyPresented;
		st.max_frames_to_generate = s.dlssg_state.numFramesToGenerateMax;
		st.min_width_or_height = s.dlssg_state.minWidthOrHeight;
		st.vram_bytes = s.dlssg_state.estimatedVRAMUsageInBytes;
		st.frame_index = s.frame.index;
		st.dlss_frames = s.dlss_frames;
		st.frames_without_dlss = s.frames_without_dlss;
		st.extra_evaluates = s.extra_evaluates;
		st.last_frame_had_dlss = s.last_frame_had_dlss;
		st.gameplay = s.gameplay;
		st.window_focused = s.window_focused;
		st.dlss_streak = s.dlss_streak;
		st.render_width = s.last_render_width;
		st.render_height = s.last_render_height;
		st.mvec_width = s.mvec_width;
		st.mvec_height = s.mvec_height;
		st.depth_inverted = s.depth_inverted;
		st.effective_input_mode = s.effective_input_mode;
		st.copier_ready = s.copier.ready();
		st.sl_version_major = s.version.versionSL.major;
		st.sl_version_minor = s.version.versionSL.minor;
		st.sl_version_build = s.version.versionSL.build;
		return st;
	}

	const char *dlssg_status_to_string(uint32_t value)
	{
		if (value == static_cast<uint32_t>(sl::DLSSGStatus::eOk))
			return "OK";
		if (value & static_cast<uint32_t>(sl::DLSSGStatus::eFailResolutionTooLow))
			return "resolution too low";
		if (value & static_cast<uint32_t>(sl::DLSSGStatus::eFailReflexNotDetectedAtRuntime))
			return "Reflex not detected";
		if (value & static_cast<uint32_t>(sl::DLSSGStatus::eFailHDRFormatNotSupported))
			return "HDR format not supported";
		if (value & static_cast<uint32_t>(sl::DLSSGStatus::eFailCommonConstantsInvalid))
			return "camera constants invalid";
		if (value & static_cast<uint32_t>(sl::DLSSGStatus::eFailGetCurrentBackBufferIndexNotCalled))
			return "back buffer index not queried";
		return "unknown failure";
	}
}
