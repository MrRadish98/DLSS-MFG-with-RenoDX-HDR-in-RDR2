// SPDX-License-Identifier: MIT
// Hooks on the Vulkan loader (vulkan-1.dll).
//
// ReShade runs as a Vulkan layer, so the game's calls go: RDR2 -> vulkan-1.dll -> ReShade layer -> driver.
// These hooks sit in front of the loader and send the game's (and only the game's) swap chain calls to
// Streamline's proxies, which is the same place a game with native Streamline puts them. Streamline then
// calls back into vulkan-1.dll, so ReShade and RenoDX see Streamline's real swap chain and every frame
// it presents, exactly like in a game that ships DLSS Frame Generation.
#pragma once

#include "common.hpp"

namespace dlssg::vk
{
	// Original (unhooked) loader entry points.
	struct loader_functions
	{
		PFN_vkGetInstanceProcAddr GetInstanceProcAddr = nullptr;
		PFN_vkGetDeviceProcAddr GetDeviceProcAddr = nullptr;
		PFN_vkCreateDevice CreateDevice = nullptr;
		PFN_vkDestroyDevice DestroyDevice = nullptr;
		PFN_vkEnumeratePhysicalDevices EnumeratePhysicalDevices = nullptr;
		PFN_vkCreateWin32SurfaceKHR CreateWin32SurfaceKHR = nullptr;
		PFN_vkDestroySurfaceKHR DestroySurfaceKHR = nullptr;
		PFN_vkCreateSwapchainKHR CreateSwapchainKHR = nullptr;
		PFN_vkDestroySwapchainKHR DestroySwapchainKHR = nullptr;
		PFN_vkGetSwapchainImagesKHR GetSwapchainImagesKHR = nullptr;
		PFN_vkAcquireNextImageKHR AcquireNextImageKHR = nullptr;
		PFN_vkAcquireNextImage2KHR AcquireNextImage2KHR = nullptr;
		PFN_vkQueuePresentKHR QueuePresentKHR = nullptr;
		PFN_vkDeviceWaitIdle DeviceWaitIdle = nullptr;

		// Not hooked, only used by the addon itself
		PFN_vkGetPhysicalDeviceProperties GetPhysicalDeviceProperties = nullptr;
		PFN_vkGetPhysicalDeviceFeatures2 GetPhysicalDeviceFeatures2 = nullptr;
		PFN_vkGetPhysicalDeviceQueueFamilyProperties GetPhysicalDeviceQueueFamilyProperties = nullptr;
		PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties = nullptr;
		PFN_vkGetPhysicalDeviceFormatProperties GetPhysicalDeviceFormatProperties = nullptr;
		PFN_vkEnumerateDeviceExtensionProperties EnumerateDeviceExtensionProperties = nullptr;
	};

	// What the loader's vkGetDeviceProcAddr returned for the game (normally ReShade's layer functions).
	struct device_functions
	{
		PFN_vkDestroyDevice DestroyDevice = nullptr;
		PFN_vkCreateSwapchainKHR CreateSwapchainKHR = nullptr;
		PFN_vkDestroySwapchainKHR DestroySwapchainKHR = nullptr;
		PFN_vkGetSwapchainImagesKHR GetSwapchainImagesKHR = nullptr;
		PFN_vkAcquireNextImageKHR AcquireNextImageKHR = nullptr;
		PFN_vkAcquireNextImage2KHR AcquireNextImage2KHR = nullptr;
		PFN_vkQueuePresentKHR QueuePresentKHR = nullptr;
		PFN_vkDeviceWaitIdle DeviceWaitIdle = nullptr;
	};

	struct device_data
	{
		VkDevice device = VK_NULL_HANDLE;
		VkPhysicalDevice physical_device = VK_NULL_HANDLE;
		VkInstance instance = VK_NULL_HANDLE;
		device_functions next;
		// True when the device was created with Streamline's requirements and slSetVulkanInfo succeeded.
		bool streamline = false;
	};

	struct surface_record
	{
		VkInstance instance = VK_NULL_HANDLE;
		VkSurfaceKHR surface = VK_NULL_HANDLE;
		HINSTANCE hinstance = nullptr;
		HWND hwnd = nullptr;
	};

	// Installs the loader hooks. Called from ReShade's create_device event, i.e. while the game's
	// vkCreateInstance is running and before it can create a device.
	bool install();
	// Removes all hooks (addon unload).
	void uninstall();
	bool installed();

	const loader_functions &loader();

	// True when the code address belongs to one of the configured game modules.
	bool is_game_caller(const void *return_address);

	device_data *find_device(void *key);
	template <typename T>
	inline device_data *find_device_for(T handle) { return find_device(dispatch_key(handle)); }

	std::vector<surface_record> game_surfaces();

	// While set on the current thread, vkCreateWin32SurfaceKHR returns this existing surface instead of
	// creating one. Used to register surfaces the game created before Streamline was ready.
	void set_surface_to_reuse(VkSurfaceKHR surface);

	// Statistics for the overlay
	struct stats
	{
		uint32_t game_presents = 0;
		uint32_t routed_presents = 0;
		bool device_seen = false;
		bool device_is_nvidia = false;
		bool device_edited = false;
	};
	stats get_stats();
}
