// SPDX-License-Identifier: MIT
// Copies RDR2's DLSS depth and motion vector images into addon-owned images with a small compute pass,
// recorded into the game's command buffer right after its DLSS evaluation.
//
// Why: Streamline reads its inputs at present time. By then RDR2 may have changed the layout of its own
// images or reused them, and we do not know their usage flags. The copies have a fixed format, a known
// layout (SHADER_READ_ONLY_OPTIMAL) and live until the next frame overwrites them.
#pragma once

#include "common.hpp"

namespace dlssg
{
	class input_copier
	{
	public:
		struct source
		{
			VkImageView depth_view = VK_NULL_HANDLE;
			VkImageView mvec_view = VK_NULL_HANDLE;
			VkImageLayout layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			int32_t depth_x = 0, depth_y = 0;
			uint32_t depth_width = 0, depth_height = 0;
			int32_t mvec_x = 0, mvec_y = 0;
			uint32_t mvec_width = 0, mvec_height = 0;
		};

		struct copy_image
		{
			VkImage image = VK_NULL_HANDLE;
			VkImageView view = VK_NULL_HANDLE;
			VkDeviceMemory memory = VK_NULL_HANDLE;
			VkFormat format = VK_FORMAT_UNDEFINED;
			uint32_t width = 0;
			uint32_t height = 0;
		};

		struct output
		{
			copy_image depth;
			copy_image mvec;
			VkImageLayout layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			VkImageUsageFlags usage = 0;
		};

		// 'queue_families' lists the families that read the copies (game graphics + Streamline compute).
		bool initialize(VkDevice device, VkPhysicalDevice physical_device, const std::vector<uint32_t> &queue_families);
		// Destroys everything. The device must be idle.
		void destroy();
		bool ready() const { return _ready; }

		// Records the copy into 'cmd'. Returns false if nothing was recorded.
		bool record(VkCommandBuffer cmd, const source &src, output &out);
		// Called once per presented frame: switches to the other set of images and frees retired ones.
		void end_frame();

	private:
		struct slot
		{
			copy_image depth;
			copy_image mvec;
		};
		struct retired
		{
			copy_image img;
			uint64_t free_after_frame = 0;
		};

		bool create_pipeline();
		bool create_image(copy_image &img, VkFormat format, uint32_t width, uint32_t height, const char *debug_name);
		void destroy_image(copy_image &img);
		void retire(copy_image &img);
		uint32_t find_memory_type(uint32_t type_bits, VkMemoryPropertyFlags flags) const;

		bool _ready = false;
		VkDevice _device = VK_NULL_HANDLE;
		VkPhysicalDevice _physical_device = VK_NULL_HANDLE;
		std::vector<uint32_t> _queue_families;
		VkPhysicalDeviceMemoryProperties _memory_properties = {};

		VkSampler _sampler = VK_NULL_HANDLE;
		VkDescriptorSetLayout _set_layout = VK_NULL_HANDLE;
		VkPipelineLayout _pipeline_layout = VK_NULL_HANDLE;
		VkPipeline _pipeline = VK_NULL_HANDLE;

		slot _slots[2];
		uint32_t _current_slot = 0;
		uint64_t _frame = 0;
		std::vector<retired> _retired;
		std::mutex _mutex;

		struct
		{
			PFN_vkCreateImage CreateImage;
			PFN_vkDestroyImage DestroyImage;
			PFN_vkGetImageMemoryRequirements GetImageMemoryRequirements;
			PFN_vkAllocateMemory AllocateMemory;
			PFN_vkFreeMemory FreeMemory;
			PFN_vkBindImageMemory BindImageMemory;
			PFN_vkCreateImageView CreateImageView;
			PFN_vkDestroyImageView DestroyImageView;
			PFN_vkCreateSampler CreateSampler;
			PFN_vkDestroySampler DestroySampler;
			PFN_vkCreateDescriptorSetLayout CreateDescriptorSetLayout;
			PFN_vkDestroyDescriptorSetLayout DestroyDescriptorSetLayout;
			PFN_vkCreatePipelineLayout CreatePipelineLayout;
			PFN_vkDestroyPipelineLayout DestroyPipelineLayout;
			PFN_vkCreateShaderModule CreateShaderModule;
			PFN_vkDestroyShaderModule DestroyShaderModule;
			PFN_vkCreateComputePipelines CreateComputePipelines;
			PFN_vkDestroyPipeline DestroyPipeline;
			PFN_vkCmdPipelineBarrier CmdPipelineBarrier;
			PFN_vkCmdBindPipeline CmdBindPipeline;
			PFN_vkCmdPushDescriptorSetKHR CmdPushDescriptorSetKHR;
			PFN_vkCmdPushConstants CmdPushConstants;
			PFN_vkCmdDispatch CmdDispatch;
			PFN_vkSetDebugUtilsObjectNameEXT SetDebugUtilsObjectNameEXT;
		} _vk = {};
	};
}
