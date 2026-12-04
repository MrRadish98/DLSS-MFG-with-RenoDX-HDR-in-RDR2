// SPDX-License-Identifier: MIT
#include "input_copy.hpp"
#include "log.hpp"
#include "vk_hooks.hpp"
#include "shaders/copy_inputs_spv.h"

#include <algorithm>

namespace dlssg
{
	static constexpr VkFormat k_depth_format = VK_FORMAT_R32_SFLOAT;
	static constexpr VkFormat k_mvec_format = VK_FORMAT_R16G16_SFLOAT;
	static constexpr VkImageUsageFlags k_usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	// Retired images are kept alive this many presented frames before they are destroyed.
	static constexpr uint64_t k_retire_frames = 8;

	struct push_constants
	{
		int32_t depth_rect[4];
		int32_t mvec_rect[4];
	};

	bool input_copier::initialize(VkDevice device, VkPhysicalDevice physical_device, const std::vector<uint32_t> &queue_families)
	{
		const std::lock_guard<std::mutex> lock(_mutex);
		if (_ready)
			return true;

		_device = device;
		_physical_device = physical_device;
		_queue_families = queue_families;
		std::sort(_queue_families.begin(), _queue_families.end());
		_queue_families.erase(std::unique(_queue_families.begin(), _queue_families.end()), _queue_families.end());

		// The loader's vkGetDeviceProcAddr hands out ReShade's layer functions, same as for the game
		const auto gdpa = vk::loader().GetDeviceProcAddr;
#define LOAD(name) _vk.name = reinterpret_cast<PFN_vk##name>(gdpa(device, "vk" #name))
		LOAD(CreateImage);
		LOAD(DestroyImage);
		LOAD(GetImageMemoryRequirements);
		LOAD(AllocateMemory);
		LOAD(FreeMemory);
		LOAD(BindImageMemory);
		LOAD(CreateImageView);
		LOAD(DestroyImageView);
		LOAD(CreateSampler);
		LOAD(DestroySampler);
		LOAD(CreateDescriptorSetLayout);
		LOAD(DestroyDescriptorSetLayout);
		LOAD(CreatePipelineLayout);
		LOAD(DestroyPipelineLayout);
		LOAD(CreateShaderModule);
		LOAD(DestroyShaderModule);
		LOAD(CreateComputePipelines);
		LOAD(DestroyPipeline);
		LOAD(CmdPipelineBarrier);
		LOAD(CmdBindPipeline);
		LOAD(CmdPushDescriptorSetKHR);
		LOAD(CmdPushConstants);
		LOAD(CmdDispatch);
		LOAD(SetDebugUtilsObjectNameEXT); // optional
#undef LOAD

		if (_vk.CreateImage == nullptr || _vk.CmdPushDescriptorSetKHR == nullptr || _vk.CreateComputePipelines == nullptr || _vk.CmdDispatch == nullptr)
		{
			LOG_WARN("Input copy disabled: required Vulkan functions are missing (is VK_KHR_push_descriptor enabled?).");
			return false;
		}

		vk::loader().GetPhysicalDeviceMemoryProperties(physical_device, &_memory_properties);

		// The copy writes R32_SFLOAT and R16G16_SFLOAT storage images
		for (const VkFormat format : { k_depth_format, k_mvec_format })
		{
			VkFormatProperties props = {};
			vk::loader().GetPhysicalDeviceFormatProperties(physical_device, format, &props);
			if ((props.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) == 0 ||
				(props.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) == 0)
			{
				LOG_WARN("Input copy disabled: format %d cannot be used as a storage image on this GPU.", static_cast<int>(format));
				return false;
			}
		}

		if (!create_pipeline())
		{
			destroy();
			return false;
		}

		_ready = true;
		LOG_INFO("Input copy pass ready.");
		return true;
	}

	bool input_copier::create_pipeline()
	{
		VkSamplerCreateInfo sampler_info { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
		sampler_info.magFilter = VK_FILTER_NEAREST;
		sampler_info.minFilter = VK_FILTER_NEAREST;
		sampler_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
		sampler_info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		sampler_info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		sampler_info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		sampler_info.maxLod = 0.0f;
		if (_vk.CreateSampler(_device, &sampler_info, nullptr, &_sampler) != VK_SUCCESS)
		{
			LOG_ERROR("Input copy: vkCreateSampler failed.");
			return false;
		}

		const VkSampler samplers[1] = { _sampler };
		VkDescriptorSetLayoutBinding bindings[4] = {};
		for (uint32_t i = 0; i < 4; ++i)
		{
			bindings[i].binding = i;
			bindings[i].descriptorCount = 1;
			bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
			bindings[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
			bindings[i].pImmutableSamplers = i < 2 ? samplers : nullptr;
		}

		VkDescriptorSetLayoutCreateInfo set_layout_info { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
		set_layout_info.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
		set_layout_info.bindingCount = 4;
		set_layout_info.pBindings = bindings;
		if (_vk.CreateDescriptorSetLayout(_device, &set_layout_info, nullptr, &_set_layout) != VK_SUCCESS)
		{
			LOG_ERROR("Input copy: vkCreateDescriptorSetLayout failed.");
			return false;
		}

		const VkPushConstantRange push_range { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push_constants) };
		VkPipelineLayoutCreateInfo pipeline_layout_info { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
		pipeline_layout_info.setLayoutCount = 1;
		pipeline_layout_info.pSetLayouts = &_set_layout;
		pipeline_layout_info.pushConstantRangeCount = 1;
		pipeline_layout_info.pPushConstantRanges = &push_range;
		if (_vk.CreatePipelineLayout(_device, &pipeline_layout_info, nullptr, &_pipeline_layout) != VK_SUCCESS)
		{
			LOG_ERROR("Input copy: vkCreatePipelineLayout failed.");
			return false;
		}

		VkShaderModuleCreateInfo module_info { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
		module_info.codeSize = sizeof(k_copy_inputs_spv);
		module_info.pCode = k_copy_inputs_spv;
		VkShaderModule module = VK_NULL_HANDLE;
		if (_vk.CreateShaderModule(_device, &module_info, nullptr, &module) != VK_SUCCESS)
		{
			LOG_ERROR("Input copy: vkCreateShaderModule failed.");
			return false;
		}

		VkComputePipelineCreateInfo pipeline_info { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
		pipeline_info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		pipeline_info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
		pipeline_info.stage.module = module;
		pipeline_info.stage.pName = "main";
		pipeline_info.layout = _pipeline_layout;
		const VkResult result = _vk.CreateComputePipelines(_device, VK_NULL_HANDLE, 1, &pipeline_info, nullptr, &_pipeline);
		_vk.DestroyShaderModule(_device, module, nullptr);
		if (result != VK_SUCCESS)
		{
			LOG_ERROR("Input copy: vkCreateComputePipelines failed (%d).", static_cast<int>(result));
			return false;
		}
		return true;
	}

	uint32_t input_copier::find_memory_type(uint32_t type_bits, VkMemoryPropertyFlags flags) const
	{
		for (uint32_t i = 0; i < _memory_properties.memoryTypeCount; ++i)
			if ((type_bits & (1u << i)) != 0 && (_memory_properties.memoryTypes[i].propertyFlags & flags) == flags)
				return i;
		return UINT32_MAX;
	}

	bool input_copier::create_image(copy_image &img, VkFormat format, uint32_t width, uint32_t height, const char *debug_name)
	{
		VkImageCreateInfo image_info { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
		image_info.imageType = VK_IMAGE_TYPE_2D;
		image_info.format = format;
		image_info.extent = { width, height, 1 };
		image_info.mipLevels = 1;
		image_info.arrayLayers = 1;
		image_info.samples = VK_SAMPLE_COUNT_1_BIT;
		image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
		image_info.usage = k_usage;
		image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		if (_queue_families.size() > 1)
		{
			// Read by the game's graphics queue family and by Streamline's queues
			image_info.sharingMode = VK_SHARING_MODE_CONCURRENT;
			image_info.queueFamilyIndexCount = static_cast<uint32_t>(_queue_families.size());
			image_info.pQueueFamilyIndices = _queue_families.data();
		}
		else
		{
			image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		}

		if (_vk.CreateImage(_device, &image_info, nullptr, &img.image) != VK_SUCCESS)
		{
			LOG_ERROR("Input copy: vkCreateImage(%ux%u) failed.", width, height);
			return false;
		}

		VkMemoryRequirements reqs = {};
		_vk.GetImageMemoryRequirements(_device, img.image, &reqs);
		VkMemoryAllocateInfo alloc_info { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
		alloc_info.allocationSize = reqs.size;
		alloc_info.memoryTypeIndex = find_memory_type(reqs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
		if (alloc_info.memoryTypeIndex == UINT32_MAX ||
			_vk.AllocateMemory(_device, &alloc_info, nullptr, &img.memory) != VK_SUCCESS ||
			_vk.BindImageMemory(_device, img.image, img.memory, 0) != VK_SUCCESS)
		{
			LOG_ERROR("Input copy: memory allocation for %ux%u image failed.", width, height);
			destroy_image(img);
			return false;
		}

		VkImageViewCreateInfo view_info { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
		view_info.image = img.image;
		view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
		view_info.format = format;
		view_info.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
		if (_vk.CreateImageView(_device, &view_info, nullptr, &img.view) != VK_SUCCESS)
		{
			LOG_ERROR("Input copy: vkCreateImageView failed.");
			destroy_image(img);
			return false;
		}

		if (_vk.SetDebugUtilsObjectNameEXT != nullptr)
		{
			VkDebugUtilsObjectNameInfoEXT name_info { VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT };
			name_info.objectType = VK_OBJECT_TYPE_IMAGE;
			name_info.objectHandle = reinterpret_cast<uint64_t>(img.image);
			name_info.pObjectName = debug_name;
			_vk.SetDebugUtilsObjectNameEXT(_device, &name_info);
		}

		img.format = format;
		img.width = width;
		img.height = height;
		return true;
	}

	void input_copier::destroy_image(copy_image &img)
	{
		if (img.view != VK_NULL_HANDLE)
			_vk.DestroyImageView(_device, img.view, nullptr);
		if (img.image != VK_NULL_HANDLE)
			_vk.DestroyImage(_device, img.image, nullptr);
		if (img.memory != VK_NULL_HANDLE)
			_vk.FreeMemory(_device, img.memory, nullptr);
		img = {};
	}

	void input_copier::retire(copy_image &img)
	{
		if (img.image == VK_NULL_HANDLE)
			return;
		_retired.push_back({ img, _frame + k_retire_frames });
		img = {};
	}

	bool input_copier::record(VkCommandBuffer cmd, const source &src, output &out)
	{
		const std::lock_guard<std::mutex> lock(_mutex);
		if (!_ready || src.depth_view == VK_NULL_HANDLE || src.mvec_view == VK_NULL_HANDLE ||
			src.depth_width == 0 || src.depth_height == 0 || src.mvec_width == 0 || src.mvec_height == 0)
			return false;

		slot &s = _slots[_current_slot];

		// (Re)create the copies when the game's render resolution grew
		if (s.depth.width < src.depth_width || s.depth.height < src.depth_height)
		{
			retire(s.depth);
			if (!create_image(s.depth, k_depth_format, src.depth_width, src.depth_height, "DLSSG-RDR2 depth copy"))
				return false;
		}
		if (s.mvec.width < src.mvec_width || s.mvec.height < src.mvec_height)
		{
			retire(s.mvec);
			if (!create_image(s.mvec, k_mvec_format, src.mvec_width, src.mvec_height, "DLSSG-RDR2 motion vector copy"))
				return false;
		}

		const VkImageSubresourceRange color_range { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

		// Everything the game wrote before (depth and motion vectors) must be visible to the compute pass.
		// The copies are overwritten completely, so their old contents are discarded (UNDEFINED).
		VkMemoryBarrier memory_barrier { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
		memory_barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
		memory_barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

		VkImageMemoryBarrier to_general[2] = {};
		for (int i = 0; i < 2; ++i)
		{
			to_general[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			to_general[i].srcAccessMask = 0;
			to_general[i].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
			to_general[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
			to_general[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
			to_general[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			to_general[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			to_general[i].image = i == 0 ? s.depth.image : s.mvec.image;
			to_general[i].subresourceRange = color_range;
		}
		_vk.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
			1, &memory_barrier, 0, nullptr, 2, to_general);

		_vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, _pipeline);

		VkDescriptorImageInfo image_infos[4] = {};
		image_infos[0] = { VK_NULL_HANDLE, src.depth_view, src.layout };
		image_infos[1] = { VK_NULL_HANDLE, src.mvec_view, src.layout };
		image_infos[2] = { VK_NULL_HANDLE, s.depth.view, VK_IMAGE_LAYOUT_GENERAL };
		image_infos[3] = { VK_NULL_HANDLE, s.mvec.view, VK_IMAGE_LAYOUT_GENERAL };

		VkWriteDescriptorSet writes[4] = {};
		for (uint32_t i = 0; i < 4; ++i)
		{
			writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			writes[i].dstBinding = i;
			writes[i].descriptorCount = 1;
			writes[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
			writes[i].pImageInfo = &image_infos[i];
		}
		_vk.CmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, _pipeline_layout, 0, 4, writes);

		push_constants pc = {
			{ src.depth_x, src.depth_y, static_cast<int32_t>(src.depth_width), static_cast<int32_t>(src.depth_height) },
			{ src.mvec_x, src.mvec_y, static_cast<int32_t>(src.mvec_width), static_cast<int32_t>(src.mvec_height) },
		};
		_vk.CmdPushConstants(cmd, _pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);

		const uint32_t width = std::max(src.depth_width, src.mvec_width);
		const uint32_t height = std::max(src.depth_height, src.mvec_height);
		_vk.CmdDispatch(cmd, (width + 7) / 8, (height + 7) / 8, 1);

		// Leave the copies readable for Streamline (sampling or copying, on any queue at present time)
		VkImageMemoryBarrier to_read[2] = {};
		for (int i = 0; i < 2; ++i)
		{
			to_read[i] = to_general[i];
			to_read[i].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
			to_read[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
			to_read[i].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
			to_read[i].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		}
		_vk.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
			0, nullptr, 0, nullptr, 2, to_read);

		out.depth = s.depth;
		out.depth.width = src.depth_width; // valid area, not the allocation size
		out.depth.height = src.depth_height;
		out.mvec = s.mvec;
		out.mvec.width = src.mvec_width;
		out.mvec.height = src.mvec_height;
		out.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		out.usage = k_usage;
		return true;
	}

	void input_copier::end_frame()
	{
		const std::lock_guard<std::mutex> lock(_mutex);
		if (!_ready)
			return;

		++_frame;
		_current_slot ^= 1;

		for (auto it = _retired.begin(); it != _retired.end();)
		{
			if (_frame >= it->free_after_frame)
			{
				destroy_image(it->img);
				it = _retired.erase(it);
			}
			else
			{
				++it;
			}
		}
	}

	void input_copier::destroy()
	{
		// Called with the device idle (vkDestroyDevice) or right after a failed initialization
		for (retired &r : _retired)
			destroy_image(r.img);
		_retired.clear();
		for (slot &s : _slots)
		{
			destroy_image(s.depth);
			destroy_image(s.mvec);
		}

		if (_pipeline != VK_NULL_HANDLE)
			_vk.DestroyPipeline(_device, _pipeline, nullptr);
		if (_pipeline_layout != VK_NULL_HANDLE)
			_vk.DestroyPipelineLayout(_device, _pipeline_layout, nullptr);
		if (_set_layout != VK_NULL_HANDLE)
			_vk.DestroyDescriptorSetLayout(_device, _set_layout, nullptr);
		if (_sampler != VK_NULL_HANDLE)
			_vk.DestroySampler(_device, _sampler, nullptr);
		_pipeline = VK_NULL_HANDLE;
		_pipeline_layout = VK_NULL_HANDLE;
		_set_layout = VK_NULL_HANDLE;
		_sampler = VK_NULL_HANDLE;
		_ready = false;
	}
}
