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
** vk_pipeline.cpp - the native Vulkan backend (GXPipeline, gx_pipeline.h).
**
** GeneralsX @feature Vulkan 03/12/2026 Textually included at the end of
** d3d8gles.cpp when GX_VULKAN is defined, like gles_pipeline.cpp, so it can
** read the device and resource internals directly. Targets Vulkan 1.3 (the
** Quest 3 driver and any current desktop driver).
**
** Conventions that differ from the GLES backend, on purpose:
**  - Direct3D and Vulkan both put the framebuffer origin at the top left, so
**    viewports, scissors and clear rectangles pass through with no Y flip.
**  - Nothing here is implicit state: every pass is begun and ended explicitly
**    by beginPass()/endPass(), the only two places that would change if this
**    moved from dynamic rendering to render-pass objects.
**
** Status: device bring-up, the backbuffer, clear, present and readback.
** Draws, textures, render targets and the XR passes are not implemented yet;
** each logs once when first reached.
*/

#include <vulkan/vulkan.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static int g_gxvkValidationErrors = 0;

static void gxvkLog(const char *fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	fputs("[gxvk] ", stderr);
	vfprintf(stderr, fmt, args);
	fputc('\n', stderr);
	va_end(args);
}

static bool gxvkOk(VkResult result, const char *what)
{
	if (result == VK_SUCCESS) return true;
	gxvkLog("%s failed: VkResult %d", what, (int)result);
	return false;
}

static VKAPI_ATTR VkBool32 VKAPI_CALL gxvkDebugCallback(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
	VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT *data, void *)
{
	const bool error = (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0;
	if (error) g_gxvkValidationErrors++;
	gxvkLog("validation %s: %s", error ? "ERROR" : "warning", data && data->pMessage ? data->pMessage : "");
	return VK_FALSE;
}

// An image the backend owns, with the layout it is currently in.
struct GXVkImage {
	VkImage image = VK_NULL_HANDLE;
	VkDeviceMemory memory = VK_NULL_HANDLE;
	VkImageView view = VK_NULL_HANDLE;
	VkFormat format = VK_FORMAT_UNDEFINED;
	VkImageAspectFlags aspect = 0;
	VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
	uint32_t width = 0, height = 0;
};

class GXVkPipeline final : public GXPipeline {
public:
	static GXVkPipeline *get()
	{
		static GXVkPipeline *s_instance = nullptr;
		if (!s_instance) s_instance = new GXVkPipeline();
		return s_instance;
	}

	// ---- GXPipeline -------------------------------------------------------
	bool initContext(int backbufferWidth, int backbufferHeight, SDL_Window *window) override;
	void resize(int backbufferWidth, int backbufferHeight) override;
	void clear(WebGLDevice *dev, unsigned flags, uint32_t argbColor, float z, unsigned stencil) override;
	void drawIndexed(WebGLDevice *, unsigned, unsigned, unsigned, unsigned, unsigned) override { notYet("drawIndexed"); }
	void draw(WebGLDevice *, unsigned, unsigned, unsigned) override { notYet("draw"); }
	void drawUP(WebGLDevice *, unsigned, unsigned, const void *, unsigned) override { notYet("drawUP"); }
	void drawIndexedUP(WebGLDevice *, unsigned, unsigned, unsigned, unsigned, const void *, unsigned,
	                   const void *, unsigned) override { notYet("drawIndexedUP"); }
	void present() override;
	void setRenderTarget(WebGLDevice *, WebGLTexture *tex) override { if (tex) notYet("setRenderTarget(texture)"); }
	void readbackRenderTarget(WebGLTexture *) override { notYet("readbackRenderTarget"); }
	void debugSampleRenderTarget(WebGLTexture *, const char *) override {}
	void releaseTexture(GLTextureState &state) override { state.backend = nullptr; state.name = state.fbo = 0; }
	void releaseBuffer(GLBufferState &state) override { state.backend = nullptr; state.name = 0; }

	void beginXRFrame(bool, bool) override { notYet("beginXRFrame"); }
	void requireXRFullWorld() override {}
	unsigned xrOrdinarySkipped() const override { return 0; }
	bool beginXRUI(bool) override { return false; }
	bool xrSplitReady() const override { return false; }
	GXImageHandle imageHandle(GXImage, int) const override { return 0; }
	void setShroudTexture(WebGLTexture *, const float *) override {}
	void setShroudFold(bool) override {}
	bool shroudFoldAvailable() override { return false; }
	void configureXRMultiview(void *(*)(const char *)) override {}
	bool beginXRStereo(int, int, const float *, const float *, const float *, float, const float *, bool, bool) override
	{
		notYet("beginXRStereo");
		return false;
	}
	void endXRStereo() override {}
	bool xrStereoMultiview() const override { return false; }
	bool xrStereoAtlas() const override { return false; }
	void drawXRDecorations(const float *, int) override {}
	void drawXRHandShadow(const float *, int, const float *, const float *, int, float, float) override {}
	// Nothing shares this backend's state, so there is nothing to forget.
	void invalidateCachedGLState() override {}

	// ---- Test rig and diagnostics ----------------------------------------
	// The finished backbuffer as tightly packed RGBA8, top row first.
	bool readBackbuffer(std::vector<uint8_t> &rgba, int &width, int &height);
	unsigned notYetCalls() const { return m_notYetCalls; }

private:
	GXVkPipeline() = default;

	bool createInstance();
	bool pickPhysicalDevice();
	bool createDevice();
	bool createBackbuffer(uint32_t width, uint32_t height);
	void destroyBackbuffer();
	bool createImage(GXVkImage &out, uint32_t width, uint32_t height, VkFormat format,
	                 VkImageUsageFlags usage, VkImageAspectFlags aspect);
	void destroyImage(GXVkImage &image);
	bool findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags wanted, uint32_t &index) const;
	VkFormat pickDepthStencilFormat() const;

	bool beginCommands();          // start recording this frame's command buffer if it is not open
	bool submitAndWait();          // end the pass and the buffer, submit, block until the GPU is done
	void beginPass();              // open a rendering pass on the current target, keeping its contents
	void endPass();
	void transition(GXVkImage &image, VkImageLayout to);

	void notYet(const char *what)
	{
		if (m_notYetCalls++ < 16) gxvkLog("not implemented yet: %s", what);
	}

	bool m_ready = false;
	unsigned m_notYetCalls = 0;
	unsigned m_frame = 0;

	VkInstance m_instance = VK_NULL_HANDLE;
	VkDebugUtilsMessengerEXT m_messenger = VK_NULL_HANDLE;
	VkPhysicalDevice m_physical = VK_NULL_HANDLE;
	VkPhysicalDeviceMemoryProperties m_memory{};
	VkDevice m_device = VK_NULL_HANDLE;
	uint32_t m_queueFamily = 0;
	VkQueue m_queue = VK_NULL_HANDLE;
	VkCommandPool m_pool = VK_NULL_HANDLE;
	VkCommandBuffer m_cmd = VK_NULL_HANDLE;
	VkFence m_fence = VK_NULL_HANDLE;
	bool m_recording = false;
	bool m_inPass = false;

	GXVkImage m_backColor;
	GXVkImage m_backDepth;
};

// ---------------------------------------------------------------------------
// Bring-up
// ---------------------------------------------------------------------------

bool GXVkPipeline::createInstance()
{
	// Validation is opt-in (GXVK_VALIDATION=1): the test rig turns it on, a
	// headset build never pays for it by accident.
	const char *wantValidation = getenv("GXVK_VALIDATION");
	bool validation = wantValidation && wantValidation[0] == '1';
	bool debugUtils = false;
	if (validation) {
		uint32_t count = 0;
		vkEnumerateInstanceLayerProperties(&count, nullptr);
		std::vector<VkLayerProperties> layers(count);
		vkEnumerateInstanceLayerProperties(&count, layers.data());
		bool found = false;
		for (const VkLayerProperties &layer : layers) {
			found = found || strcmp(layer.layerName, "VK_LAYER_KHRONOS_validation") == 0;
		}
		if (!found) {
			gxvkLog("GXVK_VALIDATION=1 but VK_LAYER_KHRONOS_validation is not installed");
			return false; // asked-for checking that silently does nothing is worse than failing
		}
		uint32_t extCount = 0;
		vkEnumerateInstanceExtensionProperties(nullptr, &extCount, nullptr);
		std::vector<VkExtensionProperties> exts(extCount);
		vkEnumerateInstanceExtensionProperties(nullptr, &extCount, exts.data());
		for (const VkExtensionProperties &ext : exts) {
			debugUtils = debugUtils || strcmp(ext.extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == 0;
		}
	}

	VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
	app.pApplicationName = "GeneralsX";
	app.pEngineName = "d3d8gles-vk";
	app.apiVersion = VK_API_VERSION_1_3;

	const char *layerNames[] = {"VK_LAYER_KHRONOS_validation"};
	const char *extNames[] = {VK_EXT_DEBUG_UTILS_EXTENSION_NAME};
	VkDebugUtilsMessengerCreateInfoEXT messenger{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
	messenger.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
	// Not the "general" type: that is the loader reporting on every layer
	// manifest installed on the machine, other programs' broken ones included.
	messenger.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
	messenger.pfnUserCallback = gxvkDebugCallback;

	VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
	info.pApplicationInfo = &app;
	if (validation) {
		info.enabledLayerCount = 1;
		info.ppEnabledLayerNames = layerNames;
		if (debugUtils) {
			info.enabledExtensionCount = 1;
			info.ppEnabledExtensionNames = extNames;
			info.pNext = &messenger; // also covers instance creation itself
		}
	}
	if (!gxvkOk(vkCreateInstance(&info, nullptr, &m_instance), "vkCreateInstance")) return false;

	if (validation && debugUtils) {
		auto create = (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(m_instance, "vkCreateDebugUtilsMessengerEXT");
		if (create) create(m_instance, &messenger, nullptr, &m_messenger);
	}
	gxvkLog("instance created (validation %s)", validation ? "ON" : "off");
	return true;
}

bool GXVkPipeline::pickPhysicalDevice()
{
	uint32_t count = 0;
	vkEnumeratePhysicalDevices(m_instance, &count, nullptr);
	std::vector<VkPhysicalDevice> devices(count);
	vkEnumeratePhysicalDevices(m_instance, &count, devices.data());

	int bestScore = -1;
	for (VkPhysicalDevice candidate : devices) {
		VkPhysicalDeviceProperties props{};
		vkGetPhysicalDeviceProperties(candidate, &props);
		if (props.apiVersion < VK_API_VERSION_1_3) continue;

		uint32_t familyCount = 0;
		vkGetPhysicalDeviceQueueFamilyProperties(candidate, &familyCount, nullptr);
		std::vector<VkQueueFamilyProperties> families(familyCount);
		vkGetPhysicalDeviceQueueFamilyProperties(candidate, &familyCount, families.data());
		int family = -1;
		for (uint32_t i = 0; i < familyCount && family < 0; i++) {
			if (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) family = (int)i;
		}
		if (family < 0) continue;

		const int score = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2 :
		                  props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 1 : 0;
		if (score > bestScore) {
			bestScore = score;
			m_physical = candidate;
			m_queueFamily = (uint32_t)family;
		}
	}
	if (m_physical == VK_NULL_HANDLE) {
		gxvkLog("no Vulkan 1.3 device with a graphics queue (%u devices seen)", count);
		return false;
	}
	VkPhysicalDeviceProperties props{};
	vkGetPhysicalDeviceProperties(m_physical, &props);
	vkGetPhysicalDeviceMemoryProperties(m_physical, &m_memory);
	gxvkLog("device: %s, Vulkan %u.%u.%u", props.deviceName, VK_API_VERSION_MAJOR(props.apiVersion),
	        VK_API_VERSION_MINOR(props.apiVersion), VK_API_VERSION_PATCH(props.apiVersion));
	return true;
}

bool GXVkPipeline::createDevice()
{
	VkPhysicalDeviceVulkan13Features have13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
	VkPhysicalDeviceVulkan11Features have11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &have13};
	VkPhysicalDeviceFeatures2 have{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &have11};
	vkGetPhysicalDeviceFeatures2(m_physical, &have);
	if (!have13.dynamicRendering) {
		gxvkLog("device lacks dynamicRendering");
		return false;
	}

	VkPhysicalDeviceVulkan13Features want13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
	want13.dynamicRendering = VK_TRUE;
	VkPhysicalDeviceVulkan11Features want11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &want13};
	want11.multiview = have11.multiview; // the stereo world pass
	VkPhysicalDeviceFeatures2 want{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &want11};

	const float priority = 1.0f;
	VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
	queue.queueFamilyIndex = m_queueFamily;
	queue.queueCount = 1;
	queue.pQueuePriorities = &priority;

	VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
	info.pNext = &want;
	info.queueCreateInfoCount = 1;
	info.pQueueCreateInfos = &queue;
	if (!gxvkOk(vkCreateDevice(m_physical, &info, nullptr, &m_device), "vkCreateDevice")) return false;
	vkGetDeviceQueue(m_device, m_queueFamily, 0, &m_queue);

	VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
	pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	pool.queueFamilyIndex = m_queueFamily;
	if (!gxvkOk(vkCreateCommandPool(m_device, &pool, nullptr, &m_pool), "vkCreateCommandPool")) return false;

	VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
	alloc.commandPool = m_pool;
	alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	alloc.commandBufferCount = 1;
	if (!gxvkOk(vkAllocateCommandBuffers(m_device, &alloc, &m_cmd), "vkAllocateCommandBuffers")) return false;

	VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
	return gxvkOk(vkCreateFence(m_device, &fence, nullptr, &m_fence), "vkCreateFence");
}

bool GXVkPipeline::findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags wanted, uint32_t &index) const
{
	for (uint32_t i = 0; i < m_memory.memoryTypeCount; i++) {
		if ((typeBits & (1u << i)) && (m_memory.memoryTypes[i].propertyFlags & wanted) == wanted) {
			index = i;
			return true;
		}
	}
	return false;
}

VkFormat GXVkPipeline::pickDepthStencilFormat() const
{
	// D24S8 is what the GLES backend uses; fall back to D32F+S8 where a
	// desktop driver does not offer it.
	const VkFormat candidates[] = {VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT};
	for (VkFormat format : candidates) {
		VkFormatProperties props{};
		vkGetPhysicalDeviceFormatProperties(m_physical, format, &props);
		if (props.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) return format;
	}
	return VK_FORMAT_UNDEFINED;
}

bool GXVkPipeline::createImage(GXVkImage &out, uint32_t width, uint32_t height, VkFormat format,
                               VkImageUsageFlags usage, VkImageAspectFlags aspect)
{
	out = GXVkImage{};
	out.format = format;
	out.aspect = aspect;
	out.width = width;
	out.height = height;

	VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	info.imageType = VK_IMAGE_TYPE_2D;
	info.format = format;
	info.extent = {width, height, 1};
	info.mipLevels = 1;
	info.arrayLayers = 1;
	info.samples = VK_SAMPLE_COUNT_1_BIT;
	info.tiling = VK_IMAGE_TILING_OPTIMAL;
	info.usage = usage;
	info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (!gxvkOk(vkCreateImage(m_device, &info, nullptr, &out.image), "vkCreateImage")) return false;

	VkMemoryRequirements need{};
	vkGetImageMemoryRequirements(m_device, out.image, &need);
	VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	alloc.allocationSize = need.size;
	if (!findMemoryType(need.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, alloc.memoryTypeIndex)) {
		gxvkLog("no device-local memory type for a %ux%u image", width, height);
		return false;
	}
	if (!gxvkOk(vkAllocateMemory(m_device, &alloc, nullptr, &out.memory), "vkAllocateMemory(image)")) return false;
	if (!gxvkOk(vkBindImageMemory(m_device, out.image, out.memory, 0), "vkBindImageMemory")) return false;

	VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	view.image = out.image;
	view.viewType = VK_IMAGE_VIEW_TYPE_2D;
	view.format = format;
	view.subresourceRange = {aspect, 0, 1, 0, 1};
	return gxvkOk(vkCreateImageView(m_device, &view, nullptr, &out.view), "vkCreateImageView");
}

void GXVkPipeline::destroyImage(GXVkImage &image)
{
	if (image.view) vkDestroyImageView(m_device, image.view, nullptr);
	if (image.image) vkDestroyImage(m_device, image.image, nullptr);
	if (image.memory) vkFreeMemory(m_device, image.memory, nullptr);
	image = GXVkImage{};
}

bool GXVkPipeline::createBackbuffer(uint32_t width, uint32_t height)
{
	const VkFormat depthFormat = pickDepthStencilFormat();
	if (depthFormat == VK_FORMAT_UNDEFINED) {
		gxvkLog("no depth-stencil format available");
		return false;
	}
	// RGBA8 like the GLES backend's owned target. Sampled: the XR host draws
	// it on a panel. Transfer source: readback and captures.
	if (!createImage(m_backColor, width, height, VK_FORMAT_R8G8B8A8_UNORM,
	                 VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
	                 VK_IMAGE_ASPECT_COLOR_BIT)) return false;
	return createImage(m_backDepth, width, height, depthFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
	                   VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
}

void GXVkPipeline::destroyBackbuffer()
{
	destroyImage(m_backColor);
	destroyImage(m_backDepth);
}

bool GXVkPipeline::initContext(int backbufferWidth, int backbufferHeight, SDL_Window *)
{
	if (m_ready) return true;
	if (backbufferWidth <= 0 || backbufferHeight <= 0) return false;
	m_ready = createInstance() && pickPhysicalDevice() && createDevice() &&
	          createBackbuffer((uint32_t)backbufferWidth, (uint32_t)backbufferHeight);
	gxvkLog("initContext %dx%d: %s", backbufferWidth, backbufferHeight, m_ready ? "ready" : "FAILED");
	return m_ready;
}

void GXVkPipeline::resize(int backbufferWidth, int backbufferHeight)
{
	if (!m_ready || backbufferWidth <= 0 || backbufferHeight <= 0) return;
	if ((uint32_t)backbufferWidth == m_backColor.width && (uint32_t)backbufferHeight == m_backColor.height) return;
	if (m_recording) submitAndWait();
	destroyBackbuffer();
	m_ready = createBackbuffer((uint32_t)backbufferWidth, (uint32_t)backbufferHeight);
}

// ---------------------------------------------------------------------------
// Frame recording
// ---------------------------------------------------------------------------

bool GXVkPipeline::beginCommands()
{
	if (m_recording) return true;
	VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	if (!gxvkOk(vkBeginCommandBuffer(m_cmd, &begin), "vkBeginCommandBuffer")) return false;
	m_recording = true;
	return true;
}

bool GXVkPipeline::submitAndWait()
{
	if (!m_recording) return true;
	endPass();
	m_recording = false;
	if (!gxvkOk(vkEndCommandBuffer(m_cmd), "vkEndCommandBuffer")) return false;

	VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
	submit.commandBufferCount = 1;
	submit.pCommandBuffers = &m_cmd;
	if (!gxvkOk(vkQueueSubmit(m_queue, 1, &submit, m_fence), "vkQueueSubmit")) return false;
	// Blocking on the GPU every frame is bring-up behaviour: it keeps the one
	// command buffer trivially reusable. Frames in flight replace it later.
	const bool done = gxvkOk(vkWaitForFences(m_device, 1, &m_fence, VK_TRUE, 5000000000ull), "vkWaitForFences");
	vkResetFences(m_device, 1, &m_fence);
	vkResetCommandBuffer(m_cmd, 0);
	return done;
}

void GXVkPipeline::transition(GXVkImage &image, VkImageLayout to)
{
	if (image.layout == to) return;
	// Stage and access for each layout this backend uses.
	struct Use { VkPipelineStageFlags stage; VkAccessFlags access; };
	const auto useOf = [](VkImageLayout layout) -> Use {
		switch (layout) {
		case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
			return {VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
			        VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT};
		case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
			return {VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
			        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT};
		case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
			return {VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT};
		case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
			return {VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT};
		case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
			return {VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT};
		default: // UNDEFINED: nothing to wait for, contents are not kept
			return {VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0};
		}
	};
	const Use from = useOf(image.layout), dest = useOf(to);

	VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
	barrier.srcAccessMask = from.access;
	barrier.dstAccessMask = dest.access;
	barrier.oldLayout = image.layout;
	barrier.newLayout = to;
	barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.image = image.image;
	barrier.subresourceRange = {image.aspect, 0, 1, 0, 1};
	vkCmdPipelineBarrier(m_cmd, from.stage, dest.stage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
	image.layout = to;
}

void GXVkPipeline::beginPass()
{
	if (m_inPass || !beginCommands()) return;
	transition(m_backColor, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
	transition(m_backDepth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);

	VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
	color.imageView = m_backColor.view;
	color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
	color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	VkRenderingAttachmentInfo depth = color;
	depth.imageView = m_backDepth.view;
	depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

	VkRenderingInfo info{VK_STRUCTURE_TYPE_RENDERING_INFO};
	info.renderArea = {{0, 0}, {m_backColor.width, m_backColor.height}};
	info.layerCount = 1;
	info.colorAttachmentCount = 1;
	info.pColorAttachments = &color;
	info.pDepthAttachment = &depth;
	info.pStencilAttachment = &depth;
	vkCmdBeginRendering(m_cmd, &info);
	m_inPass = true;
}

void GXVkPipeline::endPass()
{
	if (!m_inPass) return;
	vkCmdEndRendering(m_cmd);
	m_inPass = false;
}

// ---------------------------------------------------------------------------
// Direct3D entry points
// ---------------------------------------------------------------------------

void GXVkPipeline::clear(WebGLDevice *dev, unsigned flags, uint32_t argb, float z, unsigned stencil)
{
	if (!m_ready) return;

	// Direct3D clears the viewport region only. Same origin as Vulkan: no flip.
	const D3DVIEWPORT8 &vp = dev->getViewport();
	const int64_t x0 = vp.X, y0 = vp.Y;
	const int64_t x1 = x0 + vp.Width < m_backColor.width ? x0 + vp.Width : m_backColor.width;
	const int64_t y1 = y0 + vp.Height < m_backColor.height ? y0 + vp.Height : m_backColor.height;
	if (x1 <= x0 || y1 <= y0) return;

	VkClearAttachment attachments[2]{};
	uint32_t count = 0;
	if (flags & D3DCLEAR_TARGET) {
		VkClearAttachment &color = attachments[count++];
		color.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		color.colorAttachment = 0;
		color.clearValue.color.float32[0] = (float)((argb >> 16) & 0xFF) / 255.0f;
		color.clearValue.color.float32[1] = (float)((argb >> 8) & 0xFF) / 255.0f;
		color.clearValue.color.float32[2] = (float)(argb & 0xFF) / 255.0f;
		// The backbuffer is always cleared opaque, whatever alpha the caller
		// passed: callers reuse unrelated values there (see the long note in
		// WebGLPipeline::clear). Texture render targets keep the real alpha.
		color.clearValue.color.float32[3] = 1.0f;
	}
	if (flags & (D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL)) {
		VkClearAttachment &depth = attachments[count++];
		if (flags & D3DCLEAR_ZBUFFER) depth.aspectMask |= VK_IMAGE_ASPECT_DEPTH_BIT;
		if (flags & D3DCLEAR_STENCIL) depth.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
		depth.clearValue.depthStencil = {z, (uint32_t)stencil};
	}
	if (count == 0) return;

	beginPass();
	if (!m_inPass) return;
	VkClearRect rect{};
	rect.rect = {{(int32_t)x0, (int32_t)y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}};
	rect.layerCount = 1;
	vkCmdClearAttachments(m_cmd, count, attachments, 1, &rect);
}

void GXVkPipeline::present()
{
	if (!m_ready) return;
	submitAndWait();
	m_frame++;
}

// ---------------------------------------------------------------------------
// Test rig and diagnostics
// ---------------------------------------------------------------------------

bool GXVkPipeline::readBackbuffer(std::vector<uint8_t> &rgba, int &width, int &height)
{
	if (!m_ready) return false;
	if (!submitAndWait()) return false; // anything still recorded must land first
	width = (int)m_backColor.width;
	height = (int)m_backColor.height;
	const VkDeviceSize bytes = (VkDeviceSize)width * height * 4;

	VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	info.size = bytes;
	info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	VkBuffer buffer = VK_NULL_HANDLE;
	VkDeviceMemory memory = VK_NULL_HANDLE;
	if (!gxvkOk(vkCreateBuffer(m_device, &info, nullptr, &buffer), "vkCreateBuffer(readback)")) return false;
	VkMemoryRequirements need{};
	vkGetBufferMemoryRequirements(m_device, buffer, &need);
	VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	alloc.allocationSize = need.size;
	bool ok = findMemoryType(need.memoryTypeBits,
	                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, alloc.memoryTypeIndex) &&
	          gxvkOk(vkAllocateMemory(m_device, &alloc, nullptr, &memory), "vkAllocateMemory(readback)") &&
	          gxvkOk(vkBindBufferMemory(m_device, buffer, memory, 0), "vkBindBufferMemory(readback)");

	if (ok && beginCommands()) {
		const VkImageLayout before = m_backColor.layout;
		transition(m_backColor, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		VkBufferImageCopy region{};
		region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
		region.imageExtent = {m_backColor.width, m_backColor.height, 1};
		vkCmdCopyImageToBuffer(m_cmd, m_backColor.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &region);
		if (before != VK_IMAGE_LAYOUT_UNDEFINED) transition(m_backColor, before);
		ok = submitAndWait();
	} else {
		ok = false;
	}

	void *mapped = nullptr;
	if (ok && gxvkOk(vkMapMemory(m_device, memory, 0, bytes, 0, &mapped), "vkMapMemory(readback)")) {
		rgba.resize((size_t)bytes);
		memcpy(rgba.data(), mapped, (size_t)bytes);
		vkUnmapMemory(m_device, memory);
	} else {
		ok = false;
	}
	if (buffer) vkDestroyBuffer(m_device, buffer, nullptr);
	if (memory) vkFreeMemory(m_device, memory, nullptr);
	return ok;
}

// C entry points for the test rig (scripts/qa/vk-rig-test.cpp).
extern "C" bool gxvk_ReadBackbuffer(unsigned char *rgba, int capacityBytes, int *width, int *height)
{
	std::vector<uint8_t> pixels;
	int w = 0, h = 0;
	if (!GXVkPipeline::get()->readBackbuffer(pixels, w, h)) return false;
	if (width) *width = w;
	if (height) *height = h;
	if (!rgba || capacityBytes < (int)pixels.size()) return false;
	memcpy(rgba, pixels.data(), pixels.size());
	return true;
}
extern "C" int gxvk_ValidationErrors() { return g_gxvkValidationErrors; }
extern "C" unsigned gxvk_NotYetCalls() { return GXVkPipeline::get()->notYetCalls(); }
