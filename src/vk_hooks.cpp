// SPDX-License-Identifier: MIT
#include "vk_hooks.hpp"
#include "hooks.hpp"
#include "log.hpp"
#include "ngx_hooks.hpp"
#include "settings.hpp"
#include "sl_bridge.hpp"

#include <algorithm>
#include <cstring>
#include <memory>
#include <unordered_map>

namespace dlssg::vk
{
	static loader_functions s_loader;
	static bool s_installed = false;

	static spin_lock s_device_mutex;
	static std::unordered_map<void *, std::unique_ptr<device_data>> s_devices;

	static spin_lock s_misc_mutex; // physical device -> instance map, surfaces, stats
	static std::unordered_map<VkPhysicalDevice, VkInstance> s_physical_device_instances;
	static std::vector<surface_record> s_surfaces;
	static stats s_stats;

	static thread_local VkSurfaceKHR t_surface_to_reuse = VK_NULL_HANDLE;

	struct module_range
	{
		uintptr_t begin;
		uintptr_t end;
	};
	static std::vector<module_range> s_game_modules;

	// --- Helpers ---

	static module_range range_of_module(HMODULE module)
	{
		const auto base = reinterpret_cast<const uint8_t *>(module);
		const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
		const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
		return { reinterpret_cast<uintptr_t>(base), reinterpret_cast<uintptr_t>(base) + nt->OptionalHeader.SizeOfImage };
	}

	static void compute_game_modules()
	{
		s_game_modules.clear();

		std::string list = get_settings().game_modules;
		size_t start = 0;
		while (start <= list.size())
		{
			size_t end = list.find(',', start);
			if (end == std::string::npos)
				end = list.size();
			std::string name = list.substr(start, end - start);
			name.erase(0, name.find_first_not_of(" \t"));
			name.erase(name.find_last_not_of(" \t") + 1);
			if (!name.empty())
			{
				if (const HMODULE module = GetModuleHandleW(widen(name).c_str()))
				{
					s_game_modules.push_back(range_of_module(module));
					LOG_INFO("Routing Vulkan calls from %s through Streamline.", name.c_str());
				}
				else
				{
					LOG_WARN("Game module '%s' is not loaded in this process.", name.c_str());
				}
			}
			start = end + 1;
		}

		if (s_game_modules.empty())
		{
			const HMODULE exe = GetModuleHandleW(nullptr);
			s_game_modules.push_back(range_of_module(exe));
			LOG_WARN("None of the configured game modules were found, using the main executable (%s).", narrow(module_file_name(exe)).c_str());
		}
	}

	bool is_game_caller(const void *return_address)
	{
		const auto address = reinterpret_cast<uintptr_t>(return_address);
		for (const module_range &range : s_game_modules)
			if (address >= range.begin && address < range.end)
				return true;
		return false;
	}

	device_data *find_device(void *key)
	{
		if (key == nullptr)
			return nullptr;
		const spin_guard lock(s_device_mutex, "devices");
		const auto it = s_devices.find(key);
		return it != s_devices.end() ? it->second.get() : nullptr;
	}

	std::vector<surface_record> game_surfaces()
	{
		const spin_guard lock(s_misc_mutex, "surfaces");
		return s_surfaces;
	}

	void set_surface_to_reuse(VkSurfaceKHR surface)
	{
		t_surface_to_reuse = surface;
	}

	stats get_stats()
	{
		const spin_guard lock(s_misc_mutex, "surfaces");
		return s_stats;
	}

	const loader_functions &loader()
	{
		return s_loader;
	}

	bool installed()
	{
		return s_installed;
	}

	static VkInstance instance_of(VkPhysicalDevice physical_device)
	{
		const spin_guard lock(s_misc_mutex, "surfaces");
		if (const auto it = s_physical_device_instances.find(physical_device); it != s_physical_device_instances.end())
			return it->second;
		// Fall back to the instance the game created its window surface with
		return s_surfaces.empty() ? VK_NULL_HANDLE : s_surfaces.back().instance;
	}

	// --- Instance level hooks ---

	static VkResult VKAPI_CALL hook_vkEnumeratePhysicalDevices(VkInstance instance, uint32_t *count, VkPhysicalDevice *physical_devices)
	{
		const VkResult result = s_loader.EnumeratePhysicalDevices(instance, count, physical_devices);
		if ((result == VK_SUCCESS || result == VK_INCOMPLETE) && physical_devices != nullptr && count != nullptr)
		{
			const spin_guard lock(s_misc_mutex, "surfaces");
			for (uint32_t i = 0; i < *count; ++i)
				s_physical_device_instances[physical_devices[i]] = instance;
		}
		return result;
	}

	static VkResult VKAPI_CALL hook_vkCreateWin32SurfaceKHR(VkInstance instance, const VkWin32SurfaceCreateInfoKHR *create_info, const VkAllocationCallbacks *allocator, VkSurfaceKHR *surface)
	{
		// Streamline is being shown a surface the game created earlier (see sl_bridge::on_device_created)
		if (t_surface_to_reuse != VK_NULL_HANDLE)
		{
			*surface = t_surface_to_reuse;
			return VK_SUCCESS;
		}

		const bool game = is_game_caller(DLSSG_RETURN_ADDRESS());
		const bool proxied = game && sl_bridge::surface_proxies_ready();
		if (game)
			LOG_INFO("Game creates a window surface (window %p)%s...", reinterpret_cast<void *>(create_info->hwnd), proxied ? " through Streamline" : "");

		VkResult result;
		if (proxied)
			result = sl_bridge::create_win32_surface(instance, create_info, allocator, surface); // Streamline records the window
		else
			result = s_loader.CreateWin32SurfaceKHR(instance, create_info, allocator, surface);
		if (game)
			LOG_INFO("Window surface created: %p (result %d).", result == VK_SUCCESS ? reinterpret_cast<void *>(*surface) : nullptr, static_cast<int>(result));

		if (game && result == VK_SUCCESS)
		{
			const spin_guard lock(s_misc_mutex, "surfaces");
			s_surfaces.push_back({ instance, *surface, create_info->hinstance, create_info->hwnd });
		}
		return result;
	}

	static void VKAPI_CALL hook_vkDestroySurfaceKHR(VkInstance instance, VkSurfaceKHR surface, const VkAllocationCallbacks *allocator)
	{
		const bool game = is_game_caller(DLSSG_RETURN_ADDRESS());
		if (game)
			LOG_INFO("Game destroys window surface %p...", reinterpret_cast<void *>(surface));
		if (game)
		{
			const spin_guard lock(s_misc_mutex, "surfaces");
			s_surfaces.erase(std::remove_if(s_surfaces.begin(), s_surfaces.end(),
				[surface](const surface_record &r) { return r.surface == surface; }), s_surfaces.end());
		}

		if (game && sl_bridge::surface_proxies_ready())
			sl_bridge::destroy_surface(instance, surface, allocator);
		else
			s_loader.DestroySurfaceKHR(instance, surface, allocator);
		if (game)
			LOG_INFO("Window surface destroyed.");
	}

	static bool is_nvidia(VkPhysicalDevice physical_device)
	{
		VkPhysicalDeviceProperties props = {};
		s_loader.GetPhysicalDeviceProperties(physical_device, &props);
		return props.vendorID == 0x10DE;
	}

	static void fill_device_functions(device_data &data)
	{
		const auto gdpa = s_loader.GetDeviceProcAddr;
#define LOAD(name) data.next.name = reinterpret_cast<PFN_vk##name>(gdpa(data.device, "vk" #name))
		LOAD(DestroyDevice);
		LOAD(CreateSwapchainKHR);
		LOAD(DestroySwapchainKHR);
		LOAD(GetSwapchainImagesKHR);
		LOAD(AcquireNextImageKHR);
		LOAD(AcquireNextImage2KHR);
		LOAD(QueuePresentKHR);
		LOAD(DeviceWaitIdle);
#undef LOAD
	}

	static VkResult VKAPI_CALL hook_vkCreateDevice(VkPhysicalDevice physical_device, const VkDeviceCreateInfo *create_info, const VkAllocationCallbacks *allocator, VkDevice *device)
	{
		const bool game = is_game_caller(DLSSG_RETURN_ADDRESS());
		const settings &cfg = get_settings();

		bool already_attached = false;
		{
			const spin_guard lock(s_device_mutex, "devices");
			for (const auto &entry : s_devices)
				already_attached |= entry.second->streamline;
		}

		sl_bridge::device_edit_ptr edit;
		bool nvidia = false;
		if (game && cfg.enabled && !already_attached)
		{
			nvidia = is_nvidia(physical_device);
			if (!nvidia)
				LOG_INFO("Device is not an NVIDIA GPU, DLSS Frame Generation stays off.");
			else if (sl_bridge::ensure_initialized())
				edit = sl_bridge::edit_device(physical_device, create_info);

			const spin_guard lock(s_misc_mutex, "surfaces");
			s_stats.device_seen = true;
			s_stats.device_is_nvidia = nvidia;
			s_stats.device_edited = edit != nullptr;
		}

		VkResult result = s_loader.CreateDevice(physical_device, edit ? sl_bridge::edited_create_info(edit.get()) : create_info, allocator, device);
		if (edit)
			sl_bridge::restore_game_structures(edit.get());

		if (result != VK_SUCCESS && edit)
		{
			LOG_ERROR("vkCreateDevice with Streamline's requirements failed (%d). Retrying without frame generation.", static_cast<int>(result));
			edit.reset();
			sl_bridge::on_device_attach_failed();
			{
				const spin_guard lock(s_misc_mutex, "surfaces");
				s_stats.device_edited = false;
			}
			result = s_loader.CreateDevice(physical_device, create_info, allocator, device);
		}
		else if (game && cfg.enabled && !already_attached && nvidia && !edit && sl_bridge::is_initialized())
		{
			sl_bridge::on_device_attach_failed();
		}

		if (result != VK_SUCCESS)
			return result;

		auto data = std::make_unique<device_data>();
		data->device = *device;
		data->physical_device = physical_device;
		data->instance = instance_of(physical_device);
		fill_device_functions(*data);
		device_data *const data_ptr = data.get();
		{
			const spin_guard lock(s_device_mutex, "devices");
			s_devices[dispatch_key(*device)] = std::move(data);
		}

		if (edit)
		{
			if (data_ptr->instance == VK_NULL_HANDLE)
			{
				LOG_ERROR("Could not find the VkInstance of the game's GPU; DLSS Frame Generation stays off.");
				sl_bridge::on_device_attach_failed();
			}
			else
			{
				data_ptr->streamline = sl_bridge::on_device_created(edit.get(), data_ptr->instance, physical_device, *device);
			}
		}

		// NGX is usually loaded right after the device is created
		ngx::poll_install();
		return VK_SUCCESS;
	}

	// --- Device level hooks ---

	static void VKAPI_CALL hook_vkDestroyDevice(VkDevice device, const VkAllocationCallbacks *allocator)
	{
		PFN_vkDestroyDevice next = s_loader.DestroyDevice;
		std::unique_ptr<device_data> data;
		{
			const spin_guard lock(s_device_mutex, "devices");
			if (const auto it = s_devices.find(dispatch_key(device)); it != s_devices.end())
			{
				data = std::move(it->second);
				s_devices.erase(it);
			}
		}

		if (data != nullptr)
		{
			if (data->streamline)
				sl_bridge::on_device_destroyed(device);
			if (data->next.DestroyDevice != nullptr)
				next = data->next.DestroyDevice;
		}
		next(device, allocator);
	}

	// Routes a call to Streamline when it comes from the game and Streamline owns the device.
	static bool route(device_data *data, const void *return_address)
	{
		return data != nullptr && data->streamline && is_game_caller(return_address);
	}

	static VkResult VKAPI_CALL hook_vkCreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR *create_info, const VkAllocationCallbacks *allocator, VkSwapchainKHR *swapchain)
	{
		device_data *const data = find_device_for(device);
		if (route(data, DLSSG_RETURN_ADDRESS()))
			return sl_bridge::create_swapchain(device, create_info, allocator, swapchain);
		const auto next = data != nullptr && data->next.CreateSwapchainKHR != nullptr ? data->next.CreateSwapchainKHR : s_loader.CreateSwapchainKHR;
		return next(device, create_info, allocator, swapchain);
	}

	static void VKAPI_CALL hook_vkDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks *allocator)
	{
		device_data *const data = find_device_for(device);
		if (route(data, DLSSG_RETURN_ADDRESS()))
			return sl_bridge::destroy_swapchain(device, swapchain, allocator);
		const auto next = data != nullptr && data->next.DestroySwapchainKHR != nullptr ? data->next.DestroySwapchainKHR : s_loader.DestroySwapchainKHR;
		next(device, swapchain, allocator);
	}

	static VkResult VKAPI_CALL hook_vkGetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR swapchain, uint32_t *count, VkImage *images)
	{
		device_data *const data = find_device_for(device);
		if (route(data, DLSSG_RETURN_ADDRESS()))
			return sl_bridge::get_swapchain_images(device, swapchain, count, images);
		const auto next = data != nullptr && data->next.GetSwapchainImagesKHR != nullptr ? data->next.GetSwapchainImagesKHR : s_loader.GetSwapchainImagesKHR;
		return next(device, swapchain, count, images);
	}

	static VkResult VKAPI_CALL hook_vkAcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t *index)
	{
		device_data *const data = find_device_for(device);
		if (route(data, DLSSG_RETURN_ADDRESS()))
			return sl_bridge::acquire_next_image(device, swapchain, timeout, semaphore, fence, index);
		const auto next = data != nullptr && data->next.AcquireNextImageKHR != nullptr ? data->next.AcquireNextImageKHR : s_loader.AcquireNextImageKHR;
		return next(device, swapchain, timeout, semaphore, fence, index);
	}

	static VkResult VKAPI_CALL hook_vkAcquireNextImage2KHR(VkDevice device, const VkAcquireNextImageInfoKHR *acquire_info, uint32_t *index)
	{
		device_data *const data = find_device_for(device);
		if (route(data, DLSSG_RETURN_ADDRESS()) && acquire_info != nullptr)
		{
			// Streamline only intercepts vkAcquireNextImageKHR, so translate
			LOG_INFO_ONCE("Game uses vkAcquireNextImage2KHR; translating it to vkAcquireNextImageKHR for Streamline.");
			return sl_bridge::acquire_next_image(device, acquire_info->swapchain, acquire_info->timeout, acquire_info->semaphore, acquire_info->fence, index);
		}
		const auto next = data != nullptr && data->next.AcquireNextImage2KHR != nullptr ? data->next.AcquireNextImage2KHR : s_loader.AcquireNextImage2KHR;
		return next(device, acquire_info, index);
	}

	static VkResult VKAPI_CALL hook_vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR *present_info)
	{
		device_data *const data = find_device_for(queue);
		const bool game = is_game_caller(DLSSG_RETURN_ADDRESS());
		if (game)
		{
			const spin_guard lock(s_misc_mutex, "surfaces");
			s_stats.game_presents++;
			if (data != nullptr && data->streamline)
				s_stats.routed_presents++;
		}

		if (game && data != nullptr && data->streamline)
			return sl_bridge::present(queue, present_info);

		if (game)
			ngx::poll_install();

		const auto next = data != nullptr && data->next.QueuePresentKHR != nullptr ? data->next.QueuePresentKHR : s_loader.QueuePresentKHR;
		return next(queue, present_info);
	}

	static VkResult VKAPI_CALL hook_vkDeviceWaitIdle(VkDevice device)
	{
		device_data *const data = find_device_for(device);
		if (route(data, DLSSG_RETURN_ADDRESS()))
		{
			static std::atomic<int> s_logged { 0 };
			const bool log = s_logged.fetch_add(1) < 20;
			if (log)
				LOG_INFO("Game waits for the GPU (vkDeviceWaitIdle through Streamline)...");
			const VkResult result = sl_bridge::device_wait_idle(device);
			if (log)
				LOG_INFO("GPU idle (result %d).", static_cast<int>(result));
			return result;
		}
		const auto next = data != nullptr && data->next.DeviceWaitIdle != nullptr ? data->next.DeviceWaitIdle : s_loader.DeviceWaitIdle;
		return next(device);
	}

	// --- Proc address hooks ---

	static PFN_vkVoidFunction VKAPI_CALL hook_vkGetDeviceProcAddr(VkDevice device, const char *name);
	static PFN_vkVoidFunction VKAPI_CALL hook_vkGetInstanceProcAddr(VkInstance instance, const char *name);

	struct named_hook
	{
		const char *name;
		PFN_vkVoidFunction function;
	};

	static PFN_vkVoidFunction find_hook(const named_hook *table, size_t count, const char *name)
	{
		for (size_t i = 0; i < count; ++i)
			if (std::strcmp(table[i].name, name) == 0)
				return table[i].function;
		return nullptr;
	}

	static const named_hook k_device_hooks[] = {
		{ "vkGetDeviceProcAddr", reinterpret_cast<PFN_vkVoidFunction>(&hook_vkGetDeviceProcAddr) },
		{ "vkDestroyDevice", reinterpret_cast<PFN_vkVoidFunction>(&hook_vkDestroyDevice) },
		{ "vkCreateSwapchainKHR", reinterpret_cast<PFN_vkVoidFunction>(&hook_vkCreateSwapchainKHR) },
		{ "vkDestroySwapchainKHR", reinterpret_cast<PFN_vkVoidFunction>(&hook_vkDestroySwapchainKHR) },
		{ "vkGetSwapchainImagesKHR", reinterpret_cast<PFN_vkVoidFunction>(&hook_vkGetSwapchainImagesKHR) },
		{ "vkAcquireNextImageKHR", reinterpret_cast<PFN_vkVoidFunction>(&hook_vkAcquireNextImageKHR) },
		{ "vkAcquireNextImage2KHR", reinterpret_cast<PFN_vkVoidFunction>(&hook_vkAcquireNextImage2KHR) },
		{ "vkQueuePresentKHR", reinterpret_cast<PFN_vkVoidFunction>(&hook_vkQueuePresentKHR) },
		{ "vkDeviceWaitIdle", reinterpret_cast<PFN_vkVoidFunction>(&hook_vkDeviceWaitIdle) },
	};

	static const named_hook k_instance_hooks[] = {
		{ "vkGetInstanceProcAddr", reinterpret_cast<PFN_vkVoidFunction>(&hook_vkGetInstanceProcAddr) },
		{ "vkCreateDevice", reinterpret_cast<PFN_vkVoidFunction>(&hook_vkCreateDevice) },
		{ "vkEnumeratePhysicalDevices", reinterpret_cast<PFN_vkVoidFunction>(&hook_vkEnumeratePhysicalDevices) },
		{ "vkDestroySurfaceKHR", reinterpret_cast<PFN_vkVoidFunction>(&hook_vkDestroySurfaceKHR) },
	};

	static PFN_vkVoidFunction VKAPI_CALL hook_vkGetDeviceProcAddr(VkDevice device, const char *name)
	{
		const PFN_vkVoidFunction original = s_loader.GetDeviceProcAddr(device, name);
		if (original == nullptr || name == nullptr)
			return original;

		// Streamline, NGX, ReShade and everyone else get the real functions
		if (!is_game_caller(DLSSG_RETURN_ADDRESS()))
			return original;

		if (const PFN_vkVoidFunction hook = find_hook(k_device_hooks, std::size(k_device_hooks), name))
			return hook;
		return original;
	}

	static PFN_vkVoidFunction VKAPI_CALL hook_vkGetInstanceProcAddr(VkInstance instance, const char *name)
	{
		const PFN_vkVoidFunction original = s_loader.GetInstanceProcAddr(instance, name);
		if (original == nullptr || name == nullptr)
			return original;

		// Handed out to every caller: when Streamline resolves this function, it must end up in the hook
		// so existing surfaces can be shown to it (the hook passes everything else straight through).
		if (std::strcmp(name, "vkCreateWin32SurfaceKHR") == 0)
			return reinterpret_cast<PFN_vkVoidFunction>(&hook_vkCreateWin32SurfaceKHR);

		if (!is_game_caller(DLSSG_RETURN_ADDRESS()))
			return original;

		if (const PFN_vkVoidFunction hook = find_hook(k_instance_hooks, std::size(k_instance_hooks), name))
			return hook;
		if (const PFN_vkVoidFunction hook = find_hook(k_device_hooks, std::size(k_device_hooks), name))
			return hook;
		return original;
	}

	// --- Install ---

	bool install()
	{
		if (s_installed)
			return true;

		const HMODULE module = GetModuleHandleW(L"vulkan-1.dll");
		if (module == nullptr)
		{
			LOG_ERROR("vulkan-1.dll is not loaded; cannot install hooks.");
			return false;
		}
		if (!hooks::initialize())
			return false;

		compute_game_modules();

		const auto get = [module](const char *name) { return reinterpret_cast<void *>(GetProcAddress(module, name)); };

		s_loader.GetPhysicalDeviceProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(get("vkGetPhysicalDeviceProperties"));
		s_loader.GetPhysicalDeviceFeatures2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(get("vkGetPhysicalDeviceFeatures2"));
		s_loader.GetPhysicalDeviceQueueFamilyProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(get("vkGetPhysicalDeviceQueueFamilyProperties"));
		s_loader.GetPhysicalDeviceMemoryProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(get("vkGetPhysicalDeviceMemoryProperties"));
		s_loader.GetPhysicalDeviceFormatProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties>(get("vkGetPhysicalDeviceFormatProperties"));
		s_loader.EnumerateDeviceExtensionProperties = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(get("vkEnumerateDeviceExtensionProperties"));

		bool ok = s_loader.GetPhysicalDeviceProperties != nullptr && s_loader.GetPhysicalDeviceFeatures2 != nullptr &&
			s_loader.GetPhysicalDeviceQueueFamilyProperties != nullptr && s_loader.GetPhysicalDeviceMemoryProperties != nullptr &&
			s_loader.GetPhysicalDeviceFormatProperties != nullptr && s_loader.EnumerateDeviceExtensionProperties != nullptr;

#define HOOK(name) hooks::create(get("vk" #name), &hook_vk##name, &s_loader.name, "vk" #name)
		// Required
		ok = ok && HOOK(GetInstanceProcAddr);
		ok = ok && HOOK(GetDeviceProcAddr);
		ok = ok && HOOK(CreateDevice);
		ok = ok && HOOK(DestroyDevice);
		ok = ok && HOOK(EnumeratePhysicalDevices);
		ok = ok && HOOK(CreateWin32SurfaceKHR);
		ok = ok && HOOK(DestroySurfaceKHR);
		ok = ok && HOOK(CreateSwapchainKHR);
		ok = ok && HOOK(DestroySwapchainKHR);
		ok = ok && HOOK(GetSwapchainImagesKHR);
		ok = ok && HOOK(AcquireNextImageKHR);
		ok = ok && HOOK(QueuePresentKHR);
		ok = ok && HOOK(DeviceWaitIdle);
		// Optional
		if (ok)
			HOOK(AcquireNextImage2KHR);
#undef HOOK

		if (!ok)
		{
			LOG_ERROR("Failed to hook the Vulkan loader; DLSS Frame Generation is disabled.");
			uninstall();
			return false;
		}

		ngx::install_load_library_hook();
		ngx::poll_install();

		s_installed = true;
		LOG_INFO("Vulkan loader hooks installed.");
		return true;
	}

	void uninstall()
	{
		hooks::uninstall_all();
		s_loader = {};
		s_installed = false;
		{
			const spin_guard lock(s_device_mutex, "devices");
			s_devices.clear();
		}
		{
			const spin_guard lock(s_misc_mutex, "surfaces");
			s_physical_device_instances.clear();
			s_surfaces.clear();
		}
	}
}
