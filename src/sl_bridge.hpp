// SPDX-License-Identifier: MIT
// Streamline (NVIDIA's SDK that hosts DLSS Frame Generation) running in manual hooking mode.
//
// Flow:
//   1. vkCreateDevice (game)  -> ensure_initialized() loads sl.interposer.dll and calls slInit
//                             -> edit_device() adds the queues, extensions and features DLSS-G/Reflex need
//                             -> on_device_created() calls slSetVulkanInfo and fetches Streamline's proxies
//   2. Swap chain calls (game) -> Streamline proxies (DLSS-G owns the real swap chain from here on)
//   3. NGX DLSS evaluate (game) -> on_dlss_evaluate(): depth + motion vectors are tagged, constants set
//   4. vkQueuePresentKHR (game) -> present(): latency markers, options, then Streamline's present
#pragma once

#include "common.hpp"

#include <memory>

namespace dlssg::sl_bridge
{
	// --- Device creation ---

	struct device_edit;
	struct device_edit_deleter
	{
		void operator()(device_edit *edit) const;
	};
	using device_edit_ptr = std::unique_ptr<device_edit, device_edit_deleter>;

	// Loads Streamline and calls slInit. Safe to call repeatedly; only the first call does work.
	bool ensure_initialized();
	bool is_initialized();

	// Returns the game's VkDeviceCreateInfo with Streamline's requirements added, or null if DLSS-G cannot run.
	device_edit_ptr edit_device(VkPhysicalDevice physical_device, const VkDeviceCreateInfo *create_info);
	const VkDeviceCreateInfo *edited_create_info(device_edit *edit);
	// Puts back feature flags that were raised in the game's own structures for the vkCreateDevice call.
	void restore_game_structures(device_edit *edit);

	// Tells Streamline about the new device. Returns true when DLSS-G is ready to attach to swap chains.
	bool on_device_created(device_edit *edit, VkInstance instance, VkPhysicalDevice physical_device, VkDevice device);
	// Called before the device is destroyed. Shuts Streamline down.
	void on_device_destroyed(VkDevice device);
	// Called when Streamline was initialized but no device could be attached.
	void on_device_attach_failed();

	// --- Streamline's Vulkan proxies (valid after on_device_created returned true) ---

	VkResult create_swapchain(VkDevice device, const VkSwapchainCreateInfoKHR *create_info, const VkAllocationCallbacks *allocator, VkSwapchainKHR *swapchain);
	void destroy_swapchain(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks *allocator);
	VkResult get_swapchain_images(VkDevice device, VkSwapchainKHR swapchain, uint32_t *count, VkImage *images);
	VkResult acquire_next_image(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t *index);
	VkResult present(VkQueue queue, const VkPresentInfoKHR *present_info);
	VkResult device_wait_idle(VkDevice device);

	bool surface_proxies_ready();
	VkResult create_win32_surface(VkInstance instance, const VkWin32SurfaceCreateInfoKHR *create_info, const VkAllocationCallbacks *allocator, VkSurfaceKHR *surface);
	void destroy_surface(VkInstance instance, VkSurfaceKHR surface, const VkAllocationCallbacks *allocator);

	// --- DLSS inputs (from the NGX hooks) ---

	struct dlss_image
	{
		VkImage image = VK_NULL_HANDLE;
		VkImageView view = VK_NULL_HANDLE;
		VkFormat format = VK_FORMAT_UNDEFINED;
		uint32_t width = 0;
		uint32_t height = 0;
		VkImageSubresourceRange range = {};
	};

	struct rect
	{
		int32_t x = 0;
		int32_t y = 0;
		uint32_t width = 0;
		uint32_t height = 0;
	};

	struct dlss_inputs
	{
		dlss_image depth;
		dlss_image mvec;
		rect depth_rect; // area of the depth image that holds the rendered frame
		rect mvec_rect;  // area of the motion vector image that holds valid vectors
		uint32_t render_width = 0;
		uint32_t render_height = 0;
		uint32_t output_width = 0;
		uint32_t output_height = 0;
		float jitter_x = 0.0f;
		float jitter_y = 0.0f;
		float mvec_scale_x = 1.0f;
		float mvec_scale_y = 1.0f;
		bool reset = false;
		bool flags_known = false;    // true when the DLSS feature creation flags were captured
		bool depth_inverted = false; // from NVSDK_NGX_DLSS_Feature_Flags_DepthInverted
		bool mvec_jittered = false;  // from NVSDK_NGX_DLSS_Feature_Flags_MVJittered
	};

	// Called right after the game's DLSS Super Resolution evaluation was recorded into 'cmd'.
	void on_dlss_evaluate(VkCommandBuffer cmd, const dlss_inputs &inputs);

	// --- Overlay ---

	enum class load_state
	{
		not_attempted,
		missing_files,
		foreign_streamline,
		signature_failed,
		load_failed,
		init_failed,
		dlssg_unavailable,
		initialized,
	};

	struct status
	{
		load_state state = load_state::not_attempted;
		std::string message;
		bool device_attached = false;
		bool native_optical_flow = false;
		bool swapchain_active = false;
		uint32_t swapchain_width = 0;
		uint32_t swapchain_height = 0;
		int swapchain_format = 0;
		int swapchain_color_space = 0;
		uint32_t dlssg_status = 0;
		bool dlssg_state_valid = false;
		uint32_t frames_actually_presented = 0;
		uint32_t max_frames_to_generate = 0;
		uint32_t min_width_or_height = 0;
		uint64_t vram_bytes = 0;
		uint64_t frame_index = 0;
		uint64_t dlss_frames = 0;
		uint64_t frames_without_dlss = 0;
		uint64_t extra_evaluates = 0;
		bool last_frame_had_dlss = false;
		bool gameplay = false;       // frame generation allowed (DLSS ran long enough, window in front)
		bool window_focused = true;
		uint32_t dlss_streak = 0;
		uint32_t render_width = 0;
		uint32_t render_height = 0;
		uint32_t mvec_width = 0;
		uint32_t mvec_height = 0;
		bool depth_inverted = false;
		int effective_input_mode = 0;
		bool copier_ready = false;
		uint32_t sl_version_major = 0;
		uint32_t sl_version_minor = 0;
		uint32_t sl_version_build = 0;
	};

	status get_status();
	const char *dlssg_status_to_string(uint32_t status);
}
