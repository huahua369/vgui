#pragma once

#include <SDL3/SDL.h>
#include <SDL3/SDL_gpu.h>
#include <vulkan/vulkan.h>

// OVG's shared SPIR-V requires scalar UBO layouts and DrawParameters.
inline SDL_GPUDevice* create_offscreen_vulkan_device(bool debugmode)
{
	VkPhysicalDeviceVulkan12Features features12 = {};
	features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
	features12.scalarBlockLayout = VK_TRUE;
	VkPhysicalDeviceVulkan11Features features11 = {};
	features11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
	features11.pNext = &features12;
	features11.shaderDrawParameters = VK_TRUE;

	SDL_GPUVulkanOptions vulkan = {};
	vulkan.vulkan_api_version = VK_API_VERSION_1_2;
	vulkan.feature_list = &features11;
	const SDL_PropertiesID props = SDL_CreateProperties();
	if (!props) return nullptr;
	SDL_GPUDevice* device = nullptr;
	if (SDL_SetStringProperty(props, SDL_PROP_GPU_DEVICE_CREATE_NAME_STRING, "vulkan") &&
		SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_DEBUGMODE_BOOLEAN, debugmode) &&
		SDL_SetBooleanProperty(props, SDL_PROP_GPU_DEVICE_CREATE_SHADERS_SPIRV_BOOLEAN, true) &&
		SDL_SetPointerProperty(props, SDL_PROP_GPU_DEVICE_CREATE_VULKAN_OPTIONS_POINTER, &vulkan))
	{
		device = SDL_CreateGPUDeviceWithProperties(props);
	}
	SDL_DestroyProperties(props);
	return device;
}
