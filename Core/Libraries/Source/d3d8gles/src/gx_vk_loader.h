/*
**	Command & Conquer Generals Zero Hour(tm)
**	Copyright 2025 Electronic Arts Inc.
**
**	This program is free software: you can redistribute it and/or modify
**	it under the terms of the GNU General Public License as published by
**	the Free Software Foundation, either version 3 of the License, or
**	(at your option) any later version.
**
**	This program is distributed in the hope that it will be useful,
**	but WITHOUT ANY WARRANTY; without even the implied warranty of
**	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
**	GNU General Public License for more details.
**
**	You should have received a copy of the GNU General Public License
**	along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

/*
** gx_vk_loader.h - every Vulkan function the backend calls, fetched at run time.
**
** GeneralsX @feature Vulkan 04/12/2026 The app is built for Android API 28,
** whose libvulkan.so exports Vulkan 1.1 only: a direct call to a 1.3 function
** would not link, although the headset's driver has it. So nothing here links
** against the Vulkan library. It is opened by name, and each function is asked
** for through vkGetInstanceProcAddr / vkGetDeviceProcAddr (the device-level
** ones then skip the loader's dispatch, too).
**
** The functions keep their usual names, as pointers. A call to one that is
** not in the lists below does not compile: add it to the right list.
**
** Include this instead of <vulkan/vulkan.h>, in one translation unit.
*/

#pragma once

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#endif

// Asked of the library before any instance exists.
#define GXVK_GLOBAL_FUNCTIONS(X) \
	X(vkCreateInstance) \
	X(vkEnumerateInstanceExtensionProperties) \
	X(vkEnumerateInstanceLayerProperties)

// Asked of the instance: physical-device queries and device creation.
#define GXVK_INSTANCE_FUNCTIONS(X) \
	X(vkCreateDevice) \
	X(vkEnumerateDeviceExtensionProperties) \
	X(vkEnumeratePhysicalDevices) \
	X(vkGetDeviceProcAddr) \
	X(vkGetPhysicalDeviceFeatures2) \
	X(vkGetPhysicalDeviceFormatProperties) \
	X(vkGetPhysicalDeviceMemoryProperties) \
	X(vkGetPhysicalDeviceProperties) \
	X(vkGetPhysicalDeviceProperties2) \
	X(vkGetPhysicalDeviceQueueFamilyProperties)

// Asked of the device. Core up to Vulkan 1.3 only; extension functions are
// fetched where the extension is enabled.
#define GXVK_DEVICE_FUNCTIONS(X) \
	X(vkAllocateCommandBuffers) \
	X(vkAllocateDescriptorSets) \
	X(vkAllocateMemory) \
	X(vkBeginCommandBuffer) \
	X(vkBindBufferMemory) \
	X(vkBindImageMemory) \
	X(vkCmdBeginRendering) \
	X(vkCmdBindDescriptorSets) \
	X(vkCmdBindIndexBuffer) \
	X(vkCmdBindPipeline) \
	X(vkCmdBindVertexBuffers) \
	X(vkCmdBlitImage) \
	X(vkCmdClearAttachments) \
	X(vkCmdClearColorImage) \
	X(vkCmdCopyImage) \
	X(vkCmdCopyBufferToImage) \
	X(vkCmdCopyImageToBuffer) \
	X(vkCmdDraw) \
	X(vkCmdDrawIndexed) \
	X(vkCmdEndRendering) \
	X(vkCmdPipelineBarrier) \
	X(vkCmdPushConstants) \
	X(vkCmdResetQueryPool) \
	X(vkCmdSetCullMode) \
	X(vkCmdSetDepthBias) \
	X(vkCmdSetDepthBiasEnable) \
	X(vkCmdSetDepthCompareOp) \
	X(vkCmdSetDepthTestEnable) \
	X(vkCmdSetDepthWriteEnable) \
	X(vkCmdSetPrimitiveTopology) \
	X(vkCmdSetScissor) \
	X(vkCmdSetStencilCompareMask) \
	X(vkCmdSetStencilOp) \
	X(vkCmdSetStencilReference) \
	X(vkCmdSetStencilTestEnable) \
	X(vkCmdSetStencilWriteMask) \
	X(vkCmdSetViewport) \
	X(vkCmdWriteTimestamp) \
	X(vkCreateBuffer) \
	X(vkCreateCommandPool) \
	X(vkCreateDescriptorPool) \
	X(vkCreateDescriptorSetLayout) \
	X(vkCreateFence) \
	X(vkCreateGraphicsPipelines) \
	X(vkCreateImage) \
	X(vkCreateImageView) \
	X(vkCreatePipelineCache) \
	X(vkCreatePipelineLayout) \
	X(vkCreateQueryPool) \
	X(vkCreateSampler) \
	X(vkCreateShaderModule) \
	X(vkDestroyBuffer) \
	X(vkDestroyImage) \
	X(vkDestroyImageView) \
	X(vkDestroyPipelineCache) \
	X(vkDestroyShaderModule) \
	X(vkEndCommandBuffer) \
	X(vkFreeMemory) \
	X(vkGetBufferMemoryRequirements) \
	X(vkGetDeviceQueue) \
	X(vkGetFenceStatus) \
	X(vkGetImageMemoryRequirements) \
	X(vkGetPipelineCacheData) \
	X(vkGetQueryPoolResults) \
	X(vkMapMemory) \
	X(vkMergePipelineCaches) \
	X(vkQueueSubmit) \
	X(vkResetCommandBuffer) \
	X(vkResetFences) \
	X(vkUpdateDescriptorSets) \
	X(vkWaitForFences)

static PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
#define GXVK_DECLARE(name) static PFN_##name name = nullptr;
GXVK_GLOBAL_FUNCTIONS(GXVK_DECLARE)
GXVK_INSTANCE_FUNCTIONS(GXVK_DECLARE)
GXVK_DEVICE_FUNCTIONS(GXVK_DECLARE)
#undef GXVK_DECLARE

// Each returns the name of the first function it could not find, or null if
// it found them all.

// Opens the Vulkan library. Call once, before anything else.
static const char *gxvkLoadLibrary()
{
	if (!vkGetInstanceProcAddr) {
#if defined(_WIN32)
		const HMODULE library = LoadLibraryA("vulkan-1.dll");
		if (library) vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(library, "vkGetInstanceProcAddr");
#else
		void *library = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
		if (library) vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(library, "vkGetInstanceProcAddr");
#endif
	}
	if (!vkGetInstanceProcAddr) return "vkGetInstanceProcAddr";
#define GXVK_LOAD(name) \
	name = (PFN_##name)vkGetInstanceProcAddr(VK_NULL_HANDLE, #name); \
	if (!name) return #name;
	GXVK_GLOBAL_FUNCTIONS(GXVK_LOAD)
#undef GXVK_LOAD
	return nullptr;
}

static const char *gxvkLoadInstanceFunctions(VkInstance instance)
{
#define GXVK_LOAD(name) \
	name = (PFN_##name)vkGetInstanceProcAddr(instance, #name); \
	if (!name) return #name;
	GXVK_INSTANCE_FUNCTIONS(GXVK_LOAD)
#undef GXVK_LOAD
	return nullptr;
}

static const char *gxvkLoadDeviceFunctions(VkDevice device)
{
#define GXVK_LOAD(name) \
	name = (PFN_##name)vkGetDeviceProcAddr(device, #name); \
	if (!name) return #name;
	GXVK_DEVICE_FUNCTIONS(GXVK_LOAD)
#undef GXVK_LOAD
	return nullptr;
}
