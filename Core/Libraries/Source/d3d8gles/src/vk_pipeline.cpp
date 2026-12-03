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
// GXVK_SHADERC: this build carries a GLSL compiler (shaderc's C interface).
#if defined(GXVK_SHADERC)
#include <shaderc/shaderc.h>
#endif

#include "gx_fixedfunction.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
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

// A host-visible buffer, mapped for its whole life.
struct GXVkBuffer {
	VkBuffer buffer = VK_NULL_HANDLE;
	VkDeviceMemory memory = VK_NULL_HANDLE;
	uint8_t *mapped = nullptr;
	VkDeviceSize size = 0;
	unsigned usedSubmit = 0; // serial of the last submission that drew from it
};

// One generated fixed-function shader pair. vs is null if it failed to build.
struct GXVkProgram {
	gxff::ProgramDesc desc;
	VkShaderModule vs = VK_NULL_HANDLE;
	VkShaderModule fs = VK_NULL_HANDLE;
	uint32_t id = 0;
};

// Direct3D state that Vulkan takes as dynamic state, in Direct3D's own terms.
struct GXVkDynamicState {
	DWORD zEnable, zWrite, zFunc, zBias, cullMode;
	DWORD stencilEnable, stencilFunc, stencilRef, stencilMask, stencilFail, stencilZFail, stencilPass, stencilWriteMask;
	DWORD vpX, vpY, vpW, vpH;
	float vpMinZ, vpMaxZ;
	unsigned topology;
	bool operator==(const GXVkDynamicState &) const = default;
};

static VkCompareOp gxvkCompareOp(DWORD cmp)
{
	switch (cmp) {
	case D3DCMP_NEVER: return VK_COMPARE_OP_NEVER;
	case D3DCMP_LESS: return VK_COMPARE_OP_LESS;
	case D3DCMP_EQUAL: return VK_COMPARE_OP_EQUAL;
	case D3DCMP_LESSEQUAL: return VK_COMPARE_OP_LESS_OR_EQUAL;
	case D3DCMP_GREATER: return VK_COMPARE_OP_GREATER;
	case D3DCMP_NOTEQUAL: return VK_COMPARE_OP_NOT_EQUAL;
	case D3DCMP_GREATEREQUAL: return VK_COMPARE_OP_GREATER_OR_EQUAL;
	case D3DCMP_ALWAYS: default: return VK_COMPARE_OP_ALWAYS;
	}
}

static VkBlendFactor gxvkBlendFactor(DWORD blend)
{
	switch (blend) {
	case D3DBLEND_ZERO: return VK_BLEND_FACTOR_ZERO;
	case D3DBLEND_ONE: return VK_BLEND_FACTOR_ONE;
	case D3DBLEND_SRCCOLOR: return VK_BLEND_FACTOR_SRC_COLOR;
	case D3DBLEND_INVSRCCOLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
	case D3DBLEND_SRCALPHA: return VK_BLEND_FACTOR_SRC_ALPHA;
	case D3DBLEND_INVSRCALPHA: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
	case D3DBLEND_DESTALPHA: return VK_BLEND_FACTOR_DST_ALPHA;
	case D3DBLEND_INVDESTALPHA: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
	case D3DBLEND_DESTCOLOR: return VK_BLEND_FACTOR_DST_COLOR;
	case D3DBLEND_INVDESTCOLOR: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
	case D3DBLEND_SRCALPHASAT: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
	default: return VK_BLEND_FACTOR_ONE;
	}
}

static VkStencilOp gxvkStencilOp(DWORD op)
{
	switch (op) {
	case D3DSTENCILOP_KEEP: return VK_STENCIL_OP_KEEP;
	case D3DSTENCILOP_ZERO: return VK_STENCIL_OP_ZERO;
	case D3DSTENCILOP_REPLACE: return VK_STENCIL_OP_REPLACE;
	case D3DSTENCILOP_INCRSAT: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
	case D3DSTENCILOP_DECRSAT: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
	case D3DSTENCILOP_INVERT: return VK_STENCIL_OP_INVERT;
	case D3DSTENCILOP_INCR: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
	case D3DSTENCILOP_DECR: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
	default: return VK_STENCIL_OP_KEEP;
	}
}

static VkPrimitiveTopology gxvkTopology(unsigned primType)
{
	switch (primType) {
	case D3DPT_POINTLIST: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
	case D3DPT_LINELIST: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
	case D3DPT_LINESTRIP: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
	case D3DPT_TRIANGLESTRIP: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
	case D3DPT_TRIANGLEFAN: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
	case D3DPT_TRIANGLELIST: default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	}
}

// Topology is dynamic within a class; the class is part of the pipeline.
static unsigned gxvkTopologyClass(unsigned primType)
{
	switch (primType) {
	case D3DPT_POINTLIST: return 0;
	case D3DPT_LINELIST: case D3DPT_LINESTRIP: return 1;
	default: return 2;
	}
}

// GLSL to SPIR-V. Returns false (after logging the compiler's message and the
// source) if the shader does not compile or this build has no compiler.
static bool gxvkCompileGLSL(bool fragment, const std::string &source, std::vector<uint32_t> &spirv)
{
#if defined(GXVK_SHADERC)
	static shaderc_compiler_t s_compiler = shaderc_compiler_initialize();
	static shaderc_compile_options_t s_options = [] {
		shaderc_compile_options_t options = shaderc_compile_options_initialize();
		shaderc_compile_options_set_target_env(options, shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_3);
		shaderc_compile_options_set_optimization_level(options, shaderc_optimization_level_performance);
		return options;
	}();
	shaderc_compilation_result_t result = shaderc_compile_into_spv(s_compiler, source.c_str(), source.size(),
		fragment ? shaderc_glsl_fragment_shader : shaderc_glsl_vertex_shader,
		fragment ? "fixed-function.frag" : "fixed-function.vert", "main", s_options);
	const bool ok = shaderc_result_get_compilation_status(result) == shaderc_compilation_status_success;
	if (ok) {
		const uint32_t *words = (const uint32_t *)shaderc_result_get_bytes(result);
		spirv.assign(words, words + shaderc_result_get_length(result) / 4);
	} else {
		gxvkLog("shader compile FAILED:\n%s--- source ---\n%s", shaderc_result_get_error_message(result), source.c_str());
	}
	shaderc_result_release(result);
	return ok;
#else
	(void)fragment; (void)source; (void)spirv;
	static bool s_said = false;
	if (!s_said) gxvkLog("this build has no GLSL compiler (GXVK_SHADERC): nothing can be drawn");
	s_said = true;
	return false;
#endif
}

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
	void drawIndexed(WebGLDevice *dev, unsigned primType, unsigned minIndex, unsigned numVertices,
	                 unsigned startIndex, unsigned primCount) override;
	void draw(WebGLDevice *dev, unsigned primType, unsigned startVertex, unsigned primCount) override;
	void drawUP(WebGLDevice *dev, unsigned primType, unsigned primCount, const void *vertexData, unsigned stride) override;
	void drawIndexedUP(WebGLDevice *dev, unsigned primType, unsigned minVertexIdx, unsigned numVertices,
	                   unsigned primCount, const void *indexData, unsigned indexFormat,
	                   const void *vertexData, unsigned stride) override;
	void present() override;
	void setRenderTarget(WebGLDevice *, WebGLTexture *tex) override { if (tex) notYet("setRenderTarget(texture)"); }
	void readbackRenderTarget(WebGLTexture *) override { notYet("readbackRenderTarget"); }
	void debugSampleRenderTarget(WebGLTexture *, const char *) override {}
	void releaseTexture(GLTextureState &state) override { state.backend = nullptr; state.name = state.fbo = 0; }
	void releaseBuffer(GLBufferState &state) override
	{
		// Commands already recorded may still read it: destroyed after the next submit.
		if (state.backend) m_retired.push_back((GXVkBuffer *)state.backend);
		state.backend = nullptr;
		state.name = 0;
	}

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
	unsigned programCount() const { return (unsigned)m_programs.size(); }
	unsigned pipelineCount() const { return (unsigned)m_pipelines.size(); }
	unsigned drawCount() const { return m_draws; }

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

	// Draw path.
	bool createDrawResources();
	bool createBuffer(GXVkBuffer &out, VkDeviceSize size, VkBufferUsageFlags usage);
	void destroyBuffer(GXVkBuffer &buffer);
	// Space in this submission's streaming buffer. reserveRing() makes room
	// for a whole draw up front (submitting what is recorded if it must), so
	// ringAlloc() never has to in the middle of one.
	bool reserveRing(VkDeviceSize bytes);
	VkDeviceSize ringAlloc(VkDeviceSize bytes, VkDeviceSize align);
	GXVkBuffer *ensureBuffer(GLBufferState &state, const std::vector<BYTE> &bits);
	GXVkProgram *getProgram(const gxff::ProgramDesc &desc);
	VkPipeline getPipeline(WebGLDevice *dev, GXVkProgram *program, unsigned primType);
	void applyDynamicState(WebGLDevice *dev, unsigned primType);
	void applyBlocks(WebGLDevice *dev, const gxff::ProgramDesc &desc);
	void applyVertexInput(const gxff::FVFLayout &layout, unsigned fvf, unsigned stride);
	void drawCommon(WebGLDevice *dev, unsigned primType, unsigned primCount, unsigned fvf, unsigned stride,
	                VkBuffer vertexBuffer, VkDeviceSize vertexOffset, VkBuffer indexBuffer, VkDeviceSize indexOffset,
	                unsigned indexFormat, unsigned first, int baseVertex);

	void notYet(const char *what)
	{
		if (m_notYetCalls++ < 16) gxvkLog("not implemented yet: %s", what);
	}

	bool m_ready = false;
	unsigned m_notYetCalls = 0;
	unsigned m_frame = 0;
	unsigned m_draws = 0;

	PFN_vkCmdPushDescriptorSetKHR m_pushDescriptorSet = nullptr;
	PFN_vkCmdSetVertexInputEXT m_setVertexInput = nullptr;
	VkDeviceSize m_uniformAlign = 256;

	VkDescriptorSetLayout m_blockSetLayout = VK_NULL_HANDLE;   // set 0: the two uniform blocks
	VkDescriptorSetLayout m_textureSetLayout = VK_NULL_HANDLE; // set 1: samplers, pushed
	VkPipelineLayout m_layout = VK_NULL_HANDLE;
	VkDescriptorPool m_descriptorPool = VK_NULL_HANDLE;
	VkDescriptorSet m_blockSet = VK_NULL_HANDLE;

	// Uniform blocks and DrawPrimitiveUP data for the commands being recorded.
	GXVkBuffer m_ring;
	VkDeviceSize m_ringHead = 0;
	static constexpr VkDeviceSize kRingSize = 16u << 20;

	std::unordered_map<uint64_t, GXVkProgram *> m_programs;
	std::unordered_map<uint64_t, VkPipeline> m_pipelines;
	std::vector<GXVkBuffer *> m_retired;
	unsigned m_submitSerial = 1;

	// The uniform blocks as the next draw wants them. Fields a program does
	// not read keep their last value, so they never cause an upload.
	gxff::SceneBlock m_scene{};
	gxff::ObjectBlock m_object{};

	// What the command buffer being recorded has bound. Forgotten whenever a
	// new one begins.
	struct Bound {
		bool dynamicValid = false;
		GXVkDynamicState dynamic{};
		VkPipeline pipeline = VK_NULL_HANDLE;
		uint64_t vertexInput = ~0ull;
		VkBuffer vertexBuffer = VK_NULL_HANDLE, indexBuffer = VK_NULL_HANDLE;
		VkDeviceSize vertexOffset = 0, indexOffset = 0;
		VkIndexType indexType = VK_INDEX_TYPE_UINT16;
		bool sceneValid = false, objectValid = false, blocksBound = false;
		uint32_t sceneAt = 0, objectAt = 0;
		gxff::SceneBlock scene;
		gxff::ObjectBlock object;
	} m_bound;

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

	// Two extensions the draw path is built on; both are on the Quest 3 and on
	// current desktop drivers. Push descriptors bind textures without
	// descriptor-set bookkeeping; dynamic vertex input keeps the vertex format
	// out of the pipeline key.
	const char *extensions[] = {VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME};
	uint32_t extCount = 0;
	vkEnumerateDeviceExtensionProperties(m_physical, nullptr, &extCount, nullptr);
	std::vector<VkExtensionProperties> available(extCount);
	vkEnumerateDeviceExtensionProperties(m_physical, nullptr, &extCount, available.data());
	for (const char *name : extensions) {
		bool found = false;
		for (const VkExtensionProperties &ext : available) found = found || strcmp(ext.extensionName, name) == 0;
		if (!found) {
			gxvkLog("device lacks %s", name);
			return false;
		}
	}
	VkPhysicalDeviceProperties props{};
	vkGetPhysicalDeviceProperties(m_physical, &props);
	m_uniformAlign = props.limits.minUniformBufferOffsetAlignment ? props.limits.minUniformBufferOffsetAlignment : 1;

	VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT wantVertexInput{
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT};
	wantVertexInput.vertexInputDynamicState = VK_TRUE;
	VkPhysicalDeviceVulkan13Features want13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &wantVertexInput};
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
	info.enabledExtensionCount = 2;
	info.ppEnabledExtensionNames = extensions;
	if (!gxvkOk(vkCreateDevice(m_physical, &info, nullptr, &m_device), "vkCreateDevice")) return false;
	vkGetDeviceQueue(m_device, m_queueFamily, 0, &m_queue);
	m_pushDescriptorSet = (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(m_device, "vkCmdPushDescriptorSetKHR");
	m_setVertexInput = (PFN_vkCmdSetVertexInputEXT)vkGetDeviceProcAddr(m_device, "vkCmdSetVertexInputEXT");
	if (!m_pushDescriptorSet || !m_setVertexInput) {
		gxvkLog("extension entry points missing");
		return false;
	}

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
	          createBackbuffer((uint32_t)backbufferWidth, (uint32_t)backbufferHeight) && createDrawResources();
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
	m_bound = Bound{}; // a new command buffer has nothing bound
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
	// The GPU is idle: the streaming buffer is free again and buffers that
	// were replaced or released while commands still named them can go.
	m_ringHead = 0;
	m_bound = Bound{};
	m_submitSerial++;
	for (GXVkBuffer *buffer : m_retired) {
		destroyBuffer(*buffer);
		delete buffer;
	}
	m_retired.clear();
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

// ---------------------------------------------------------------------------
// Draw path: resources
// ---------------------------------------------------------------------------

bool GXVkPipeline::createBuffer(GXVkBuffer &out, VkDeviceSize size, VkBufferUsageFlags usage)
{
	out = GXVkBuffer{};
	VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	info.size = size;
	info.usage = usage;
	info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	if (!gxvkOk(vkCreateBuffer(m_device, &info, nullptr, &out.buffer), "vkCreateBuffer")) return false;
	VkMemoryRequirements need{};
	vkGetBufferMemoryRequirements(m_device, out.buffer, &need);
	VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	alloc.allocationSize = need.size;
	void *mapped = nullptr;
	const bool ok =
		findMemoryType(need.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
		               alloc.memoryTypeIndex) &&
		gxvkOk(vkAllocateMemory(m_device, &alloc, nullptr, &out.memory), "vkAllocateMemory(buffer)") &&
		gxvkOk(vkBindBufferMemory(m_device, out.buffer, out.memory, 0), "vkBindBufferMemory") &&
		gxvkOk(vkMapMemory(m_device, out.memory, 0, VK_WHOLE_SIZE, 0, &mapped), "vkMapMemory(buffer)");
	if (!ok) {
		destroyBuffer(out);
		return false;
	}
	out.mapped = (uint8_t *)mapped;
	out.size = size;
	return true;
}

void GXVkPipeline::destroyBuffer(GXVkBuffer &buffer)
{
	if (buffer.buffer) vkDestroyBuffer(m_device, buffer.buffer, nullptr);
	if (buffer.memory) vkFreeMemory(m_device, buffer.memory, nullptr); // also unmaps
	buffer = GXVkBuffer{};
}

bool GXVkPipeline::createDrawResources()
{
	// Set 0: the scene and object uniform blocks, both read from the streaming
	// buffer at an offset given when the set is bound.
	VkDescriptorSetLayoutBinding blocks[2]{};
	for (uint32_t i = 0; i < 2; i++) {
		blocks[i].binding = i;
		blocks[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		blocks[i].descriptorCount = 1;
		blocks[i].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
	}
	VkDescriptorSetLayoutCreateInfo blockLayout{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
	blockLayout.bindingCount = 2;
	blockLayout.pBindings = blocks;
	if (!gxvkOk(vkCreateDescriptorSetLayout(m_device, &blockLayout, nullptr, &m_blockSetLayout), "block set layout")) return false;

	// Set 1: the textures, pushed straight into the command buffer.
	VkDescriptorSetLayoutBinding samplers[3]{};
	for (uint32_t i = 0; i < 3; i++) {
		samplers[i].binding = i; // gxff::kBindTex0, kBindTex1, kBindShroud
		samplers[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		samplers[i].descriptorCount = 1;
		samplers[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
	}
	VkDescriptorSetLayoutCreateInfo textureLayout{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
	textureLayout.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
	textureLayout.bindingCount = 3;
	textureLayout.pBindings = samplers;
	if (!gxvkOk(vkCreateDescriptorSetLayout(m_device, &textureLayout, nullptr, &m_textureSetLayout), "texture set layout")) return false;

	const VkDescriptorSetLayout sets[] = {m_blockSetLayout, m_textureSetLayout};
	VkPushConstantRange push{VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(gxff::DrawBlock)};
	VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
	layout.setLayoutCount = 2;
	layout.pSetLayouts = sets;
	layout.pushConstantRangeCount = 1;
	layout.pPushConstantRanges = &push;
	if (!gxvkOk(vkCreatePipelineLayout(m_device, &layout, nullptr, &m_layout), "vkCreatePipelineLayout")) return false;

	if (!createBuffer(m_ring, kRingSize, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
	                                     VK_BUFFER_USAGE_INDEX_BUFFER_BIT)) return false;

	VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2};
	VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
	pool.maxSets = 1;
	pool.poolSizeCount = 1;
	pool.pPoolSizes = &poolSize;
	if (!gxvkOk(vkCreateDescriptorPool(m_device, &pool, nullptr, &m_descriptorPool), "vkCreateDescriptorPool")) return false;
	VkDescriptorSetAllocateInfo alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
	alloc.descriptorPool = m_descriptorPool;
	alloc.descriptorSetCount = 1;
	alloc.pSetLayouts = &m_blockSetLayout;
	if (!gxvkOk(vkAllocateDescriptorSets(m_device, &alloc, &m_blockSet), "vkAllocateDescriptorSets")) return false;

	const VkDescriptorBufferInfo ranges[2] = {{m_ring.buffer, 0, sizeof(gxff::SceneBlock)},
	                                          {m_ring.buffer, 0, sizeof(gxff::ObjectBlock)}};
	VkWriteDescriptorSet writes[2]{};
	for (uint32_t i = 0; i < 2; i++) {
		writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[i].dstSet = m_blockSet;
		writes[i].dstBinding = i;
		writes[i].descriptorCount = 1;
		writes[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		writes[i].pBufferInfo = &ranges[i];
	}
	vkUpdateDescriptorSets(m_device, 2, writes, 0, nullptr);
	return true;
}

bool GXVkPipeline::reserveRing(VkDeviceSize bytes)
{
	// Every draw may also upload both uniform blocks.
	const VkDeviceSize need = bytes + sizeof(gxff::SceneBlock) + sizeof(gxff::ObjectBlock) + 2 * m_uniformAlign + 64;
	if (need > kRingSize) return false;
	if (m_ringHead + need > kRingSize) submitAndWait(); // empties the ring; the pass reopens with its contents kept
	return true;
}

VkDeviceSize GXVkPipeline::ringAlloc(VkDeviceSize bytes, VkDeviceSize align)
{
	const VkDeviceSize at = (m_ringHead + align - 1) / align * align;
	m_ringHead = at + bytes;
	return at;
}

// The Vulkan buffer behind a Direct3D vertex or index buffer, brought up to
// date with its CPU bytes.
//
// Commands are recorded now and run at submit, so a write must never change
// bytes an already-recorded draw will read. Direct3D's lock flags say when
// that could happen: NOOVERWRITE promises it does not (write in place);
// DISCARD says the caller is starting over, so if this submission already
// drew from the buffer it gets fresh storage. The fresh storage is filled
// with ALL the CPU bytes, not just the new range: the engine still draws
// ranges it wrote before the discard (see the note in
// WebGLPipeline::ensureVBUploaded).
GXVkBuffer *GXVkPipeline::ensureBuffer(GLBufferState &state, const std::vector<BYTE> &bits)
{
	if (bits.empty()) return nullptr;
	GXVkBuffer *buffer = (GXVkBuffer *)state.backend;
	const bool inUse = buffer && buffer->usedSubmit == m_submitSerial;
	bool fresh = false;
	if (!buffer || buffer->size < bits.size() || (state.dirty && state.pendingDiscard && inUse)) {
		if (buffer) m_retired.push_back(buffer);
		buffer = new GXVkBuffer();
		if (!createBuffer(*buffer, bits.size(), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT)) {
			delete buffer;
			state.backend = nullptr;
			return nullptr;
		}
		state.backend = buffer;
		fresh = true;
	}
	if (fresh || state.dirty) {
		const bool haveRange = state.dirtyBegin < state.dirtyEnd && state.dirtyEnd <= bits.size();
		if (fresh || !haveRange || state.pendingDiscard) {
			memcpy(buffer->mapped, bits.data(), bits.size());
		} else {
			memcpy(buffer->mapped + state.dirtyBegin, bits.data() + state.dirtyBegin, state.dirtyEnd - state.dirtyBegin);
		}
		state.dirty = false;
		state.pendingDiscard = false;
		state.allocated = true;
		state.clearRange();
	}
	buffer->usedSubmit = m_submitSerial;
	return buffer;
}

GXVkProgram *GXVkPipeline::getProgram(const gxff::ProgramDesc &desc)
{
	const auto found = m_programs.find(desc.key);
	if (found != m_programs.end()) return found->second;

	GXVkProgram *program = new GXVkProgram();
	program->desc = desc;
	program->id = (uint32_t)m_programs.size() + 1;
	m_programs[desc.key] = program; // kept even if it fails, so a bad shader is reported once

	std::string vertex, fragment;
	gxff::generateShaders(desc, &vertex, &fragment);
	std::vector<uint32_t> vertexSpirv, fragmentSpirv;
	if (!gxvkCompileGLSL(false, vertex, vertexSpirv) || !gxvkCompileGLSL(true, fragment, fragmentSpirv)) return program;

	VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
	info.codeSize = vertexSpirv.size() * 4;
	info.pCode = vertexSpirv.data();
	VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
	if (!gxvkOk(vkCreateShaderModule(m_device, &info, nullptr, &vs), "vkCreateShaderModule(vertex)")) return program;
	info.codeSize = fragmentSpirv.size() * 4;
	info.pCode = fragmentSpirv.data();
	if (!gxvkOk(vkCreateShaderModule(m_device, &info, nullptr, &fs), "vkCreateShaderModule(fragment)")) {
		vkDestroyShaderModule(m_device, vs, nullptr);
		return program;
	}
	program->vs = vs;
	program->fs = fs;
	return program;
}

// A pipeline is the shader pair plus the state Vulkan cannot change on the
// fly on this hardware: blending, the colour write mask and the kind of
// primitive. Everything else is dynamic state (applyDynamicState).
VkPipeline GXVkPipeline::getPipeline(WebGLDevice *dev, GXVkProgram *program, unsigned primType)
{
	const bool blend = dev->getRenderState(D3DRS_ALPHABLENDENABLE) != 0;
	DWORD src = blend ? dev->getRenderState(D3DRS_SRCBLEND) : 0;
	DWORD dst = blend ? dev->getRenderState(D3DRS_DESTBLEND) : 0;
	if (blend && !src) src = D3DBLEND_ONE;
	if (blend && !dst) dst = D3DBLEND_ZERO;
	const uint32_t mask = dev->getRenderState(D3DRS_COLORWRITEENABLE) & 0xF;
	const unsigned topologyClass = gxvkTopologyClass(primType);
	const uint64_t key = ((uint64_t)program->id << 32) | ((uint64_t)topologyClass << 24) | ((uint64_t)mask << 16) |
	                     ((uint64_t)(blend ? 1 : 0) << 15) | ((uint64_t)(src & 0x1F) << 8) | (uint64_t)(dst & 0x1F);
	const auto found = m_pipelines.find(key);
	if (found != m_pipelines.end()) return found->second;

	VkPipelineShaderStageCreateInfo stages[2]{};
	stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
	stages[0].module = program->vs;
	stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
	stages[1].module = program->fs;
	stages[0].pName = stages[1].pName = "main";

	VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
	assembly.topology = topologyClass == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST :
	                    topologyClass == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

	VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
	viewport.viewportCount = 1;
	viewport.scissorCount = 1;

	VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
	raster.polygonMode = VK_POLYGON_MODE_FILL;
	// With the viewport flipped (applyDynamicState) a triangle has the same
	// winding on screen as in Direct3D, so this never changes: Direct3D's
	// D3DCULL_CW removes clockwise triangles, which are the back faces here.
	raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
	raster.lineWidth = 1.0f;

	VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
	multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

	VkPipelineDepthStencilStateCreateInfo depthStencil{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
	depthStencil.maxDepthBounds = 1.0f;

	VkPipelineColorBlendAttachmentState attachment{};
	attachment.blendEnable = blend ? VK_TRUE : VK_FALSE;
	attachment.srcColorBlendFactor = attachment.srcAlphaBlendFactor = gxvkBlendFactor(src);
	attachment.dstColorBlendFactor = attachment.dstAlphaBlendFactor = gxvkBlendFactor(dst);
	attachment.colorBlendOp = attachment.alphaBlendOp = VK_BLEND_OP_ADD;
	attachment.colorWriteMask = mask; // D3DCOLORWRITEENABLE_* and VK_COLOR_COMPONENT_* are the same bits
	VkPipelineColorBlendStateCreateInfo colorBlend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
	colorBlend.attachmentCount = 1;
	colorBlend.pAttachments = &attachment;

	const VkDynamicState dynamicStates[] = {
		VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE,
		VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
		VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, VK_DYNAMIC_STATE_DEPTH_BIAS,
		VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
		VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_VERTEX_INPUT_EXT,
	};
	VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
	dynamic.dynamicStateCount = sizeof(dynamicStates) / sizeof(dynamicStates[0]);
	dynamic.pDynamicStates = dynamicStates;

	VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
	rendering.colorAttachmentCount = 1;
	rendering.pColorAttachmentFormats = &m_backColor.format;
	rendering.depthAttachmentFormat = rendering.stencilAttachmentFormat = m_backDepth.format;

	VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
	info.pNext = &rendering;
	info.stageCount = 2;
	info.pStages = stages;
	info.pInputAssemblyState = &assembly;
	info.pViewportState = &viewport;
	info.pRasterizationState = &raster;
	info.pMultisampleState = &multisample;
	info.pDepthStencilState = &depthStencil;
	info.pColorBlendState = &colorBlend;
	info.pDynamicState = &dynamic;
	info.layout = m_layout;
	VkPipeline pipeline = VK_NULL_HANDLE;
	gxvkOk(vkCreateGraphicsPipelines(m_device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline), "vkCreateGraphicsPipelines");
	m_pipelines[key] = pipeline; // null on failure: logged once, draws skipped
	return pipeline;
}

// ---------------------------------------------------------------------------
// Draw path: per-draw state
// ---------------------------------------------------------------------------

void GXVkPipeline::applyDynamicState(WebGLDevice *dev, unsigned primType)
{
	const D3DVIEWPORT8 &vp = dev->getViewport();
	GXVkDynamicState s{};
	s.zEnable = dev->getRenderState(D3DRS_ZENABLE);
	s.zWrite = dev->getRenderState(D3DRS_ZWRITEENABLE);
	s.zFunc = dev->getRenderState(D3DRS_ZFUNC);
	s.zBias = dev->getRenderState(D3DRS_ZBIAS);
	s.cullMode = dev->getRenderState(D3DRS_CULLMODE);
	s.stencilEnable = dev->getRenderState(D3DRS_STENCILENABLE);
	s.stencilFunc = dev->getRenderState(D3DRS_STENCILFUNC);
	s.stencilRef = dev->getRenderState(D3DRS_STENCILREF);
	s.stencilMask = dev->getRenderState(D3DRS_STENCILMASK);
	s.stencilFail = dev->getRenderState(D3DRS_STENCILFAIL);
	s.stencilZFail = dev->getRenderState(D3DRS_STENCILZFAIL);
	s.stencilPass = dev->getRenderState(D3DRS_STENCILPASS);
	s.stencilWriteMask = dev->getRenderState(D3DRS_STENCILWRITEMASK);
	s.vpX = vp.X;
	s.vpY = vp.Y;
	s.vpW = vp.Width;
	s.vpH = vp.Height;
	s.vpMinZ = vp.MinZ;
	s.vpMaxZ = vp.MaxZ;
	s.topology = primType;
	if (m_bound.dynamicValid && s == m_bound.dynamic) return;
	m_bound.dynamic = s;
	m_bound.dynamicValid = true;

	// Direct3D's viewport, with the height negated so +Y in clip space is up
	// as Direct3D has it. The image comes out top row first on every target.
	const VkViewport viewport{(float)vp.X, (float)(vp.Y + vp.Height), (float)vp.Width, -(float)vp.Height, vp.MinZ, vp.MaxZ};
	vkCmdSetViewport(m_cmd, 0, 1, &viewport);
	const VkRect2D scissor{{0, 0}, {m_backColor.width, m_backColor.height}}; // Direct3D 8 has no scissor
	vkCmdSetScissor(m_cmd, 0, 1, &scissor);

	vkCmdSetCullMode(m_cmd, s.cullMode == D3DCULL_CW ? VK_CULL_MODE_BACK_BIT :
	                        s.cullMode == D3DCULL_CCW ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_NONE);
	vkCmdSetPrimitiveTopology(m_cmd, gxvkTopology(primType));

	vkCmdSetDepthTestEnable(m_cmd, s.zEnable ? VK_TRUE : VK_FALSE);
	vkCmdSetDepthWriteEnable(m_cmd, s.zWrite ? VK_TRUE : VK_FALSE);
	vkCmdSetDepthCompareOp(m_cmd, gxvkCompareOp(s.zFunc ? s.zFunc : D3DCMP_LESSEQUAL));
	// Direct3D 8 ZBIAS 0..16 pulls towards the viewer (same numbers as the
	// GLES backend's glPolygonOffset(-1, -2 * zbias)).
	vkCmdSetDepthBiasEnable(m_cmd, s.zBias ? VK_TRUE : VK_FALSE);
	vkCmdSetDepthBias(m_cmd, -(float)s.zBias * 2.0f, 0.0f, -1.0f);

	// Reference and masks pass through as Direct3D gave them (low 8 bits of
	// the reference; a mask of 0 is a real value meaning "compare no bits").
	vkCmdSetStencilTestEnable(m_cmd, s.stencilEnable ? VK_TRUE : VK_FALSE);
	vkCmdSetStencilOp(m_cmd, VK_STENCIL_FACE_FRONT_AND_BACK, gxvkStencilOp(s.stencilFail), gxvkStencilOp(s.stencilPass),
	                  gxvkStencilOp(s.stencilZFail), gxvkCompareOp(s.stencilFunc));
	vkCmdSetStencilCompareMask(m_cmd, VK_STENCIL_FACE_FRONT_AND_BACK, s.stencilMask);
	vkCmdSetStencilWriteMask(m_cmd, VK_STENCIL_FACE_FRONT_AND_BACK, s.stencilWriteMask);
	vkCmdSetStencilReference(m_cmd, VK_STENCIL_FACE_FRONT_AND_BACK, s.stencilRef & 0xFFu);
}

void GXVkPipeline::applyBlocks(WebGLDevice *dev, const gxff::ProgramDesc &desc)
{
	// Only what this program reads is refreshed; the rest keeps its last
	// value, so a run of 2D draws never re-uploads because a light changed.
	const gxff::FVFLayout &l = desc.layout;
	if (l.xyzrhw) {
		const D3DVIEWPORT8 &vp = dev->getViewport();
		m_scene.viewportPos[0] = (float)vp.X;
		m_scene.viewportPos[1] = (float)vp.Y;
		m_scene.viewportPos[2] = (float)vp.Width;
		m_scene.viewportPos[3] = (float)vp.Height;
	} else {
		// Direct3D's row-major matrices, copied as they are, are the
		// column-major matrices GLSL wants for column vectors.
		memcpy(m_scene.view, &dev->getTransform(D3DTS_VIEW), sizeof(m_scene.view));
		memcpy(m_scene.proj, &dev->getTransform(D3DTS_PROJECTION), sizeof(m_scene.proj));
	}
	if (desc.fog) {
		gxff::argbToFloats(dev->getRenderState(D3DRS_FOGCOLOR), m_scene.fogColor);
		m_scene.fogParams[0] = gxff::dwordToFloat(dev->getRenderState(D3DRS_FOGSTART));
		m_scene.fogParams[1] = gxff::dwordToFloat(dev->getRenderState(D3DRS_FOGEND));
	}

	if (desc.stageReadsTexture[0] && (desc.stage[0].xform || desc.stage[0].texgen))
		memcpy(m_object.texMat0, &dev->getTransform(D3DTS_TEXTURE0), sizeof(m_object.texMat0));
	if (desc.stageReadsTexture[1] && (desc.stage[1].xform || desc.stage[1].texgen))
		memcpy(m_object.texMat1, &dev->getTransform((D3DTRANSFORMSTATETYPE)(D3DTS_TEXTURE0 + 1)), sizeof(m_object.texMat1));
	gxff::argbToFloats(dev->getRenderState(D3DRS_TEXTUREFACTOR), m_object.tFactor);
	if (desc.alphaTest) m_object.alphaRef = (float)(dev->getRenderState(D3DRS_ALPHAREF) & 0xFF) / 255.0f;
	if (desc.lighting) {
		const D3DMATERIAL8 &material = dev->getMaterial();
		memcpy(m_object.matDiffuse, &material.Diffuse, 16);
		memcpy(m_object.matAmbient, &material.Ambient, 16);
		memcpy(m_object.matEmissive, &material.Emissive, 16);
		gxff::argbToFloats(dev->getRenderState(D3DRS_AMBIENT), m_object.globalAmbient);
		int n = 0;
		for (unsigned i = 0; i < WebGLDevice::kMaxLights && n < 4; i++) {
			if (!dev->isLightEnabled(i)) continue;
			const D3DLIGHT8 &light = dev->getLight(i);
			m_object.lightType[n] = light.Type == D3DLIGHT_POINT ? 1 : 0;
			memcpy(m_object.lightDir[n], &light.Direction, 12);
			memcpy(m_object.lightPos[n], &light.Position, 12);
			memcpy(m_object.lightDiffuse[n], &light.Diffuse, 16);
			memcpy(m_object.lightAmbient[n], &light.Ambient, 16);
			m_object.lightAtten[n][0] = light.Range;
			m_object.lightAtten[n][1] = light.Attenuation0 > 0 ? light.Attenuation0 : 1.0f;
			m_object.lightAtten[n][2] = light.Attenuation1;
			m_object.lightAtten[n][3] = light.Attenuation2;
			n++;
		}
		m_object.numLights = n;
	}

	bool rebind = !m_bound.blocksBound;
	if (!m_bound.sceneValid || memcmp(&m_scene, &m_bound.scene, sizeof(m_scene)) != 0) {
		m_bound.sceneAt = (uint32_t)ringAlloc(sizeof(m_scene), m_uniformAlign);
		memcpy(m_ring.mapped + m_bound.sceneAt, &m_scene, sizeof(m_scene));
		m_bound.scene = m_scene;
		m_bound.sceneValid = rebind = true;
	}
	if (!m_bound.objectValid || memcmp(&m_object, &m_bound.object, sizeof(m_object)) != 0) {
		m_bound.objectAt = (uint32_t)ringAlloc(sizeof(m_object), m_uniformAlign);
		memcpy(m_ring.mapped + m_bound.objectAt, &m_object, sizeof(m_object));
		m_bound.object = m_object;
		m_bound.objectValid = rebind = true;
	}
	if (rebind) {
		const uint32_t offsets[2] = {m_bound.sceneAt, m_bound.objectAt};
		vkCmdBindDescriptorSets(m_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_layout, 0, 1, &m_blockSet, 2, offsets);
		m_bound.blocksBound = true;
	}
}

void GXVkPipeline::applyVertexInput(const gxff::FVFLayout &l, unsigned fvf, unsigned stride)
{
	const uint64_t key = ((uint64_t)fvf << 32) | stride;
	if (m_bound.vertexInput == key) return;
	m_bound.vertexInput = key;

	VkVertexInputBindingDescription2EXT binding{VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT};
	binding.stride = stride;
	binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
	binding.divisor = 1;

	VkVertexInputAttributeDescription2EXT attributes[6];
	uint32_t count = 0;
	auto add = [&](uint32_t location, VkFormat format, int offset) {
		VkVertexInputAttributeDescription2EXT &a = attributes[count++];
		a = VkVertexInputAttributeDescription2EXT{VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT};
		a.location = location;
		a.format = format;
		a.offset = (uint32_t)offset;
	};
	add(gxff::kLocPos, l.xyzrhw ? VK_FORMAT_R32G32B32A32_SFLOAT : VK_FORMAT_R32G32B32_SFLOAT, l.posOffset);
	if (l.hasNormal) add(gxff::kLocNormal, VK_FORMAT_R32G32B32_SFLOAT, l.normalOffset);
	// D3DCOLOR is BGRA in memory; read as RGBA here, the shader swaps (.zyxw).
	if (l.hasDiffuse) add(gxff::kLocColor0, VK_FORMAT_R8G8B8A8_UNORM, l.diffuseOffset);
	if (l.hasSpecular) add(gxff::kLocColor1, VK_FORMAT_R8G8B8A8_UNORM, l.specularOffset);
	static const VkFormat floats[5] = {VK_FORMAT_UNDEFINED, VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT,
	                                   VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT};
	for (int i = 0; i < l.texCount && i < 2; i++) add(gxff::kLocUV0 + i, floats[l.texSize[i]], l.texOffset[i]);
	m_setVertexInput(m_cmd, 1, &binding, count, attributes);
}

void GXVkPipeline::drawCommon(WebGLDevice *dev, unsigned primType, unsigned primCount, unsigned fvf, unsigned stride,
                              VkBuffer vertexBuffer, VkDeviceSize vertexOffset, VkBuffer indexBuffer,
                              VkDeviceSize indexOffset, unsigned indexFormat, unsigned first, int baseVertex)
{
	gxff::ProgramDesc desc;
	if (!gxff::describeProgram(dev, fvf, false, &desc)) {
		static bool s_warned = false;
		if (!s_warned) gxvkLog("unsupported FVF 0x%x", fvf);
		s_warned = true;
		return;
	}
	if (stride == 0) stride = (unsigned)desc.layout.stride;
	if (desc.stageReadsTexture[0] || desc.stageReadsTexture[1]) {
		notYet("textured draw");
		return;
	}
	GXVkProgram *program = getProgram(desc);
	if (!program->vs) return;
	const VkPipeline pipeline = getPipeline(dev, program, primType);
	if (pipeline == VK_NULL_HANDLE) return;

	beginPass();
	if (!m_inPass) return;
	if (m_bound.pipeline != pipeline) {
		vkCmdBindPipeline(m_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
		m_bound.pipeline = pipeline;
	}
	applyDynamicState(dev, primType);
	applyBlocks(dev, desc);
	applyVertexInput(desc.layout, fvf, stride);

	// The world matrix changes on nearly every draw: a push constant.
	if (!desc.layout.xyzrhw) {
		vkCmdPushConstants(m_cmd, m_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 64, &dev->getTransform(D3DTS_WORLD));
	}

	if (m_bound.vertexBuffer != vertexBuffer || m_bound.vertexOffset != vertexOffset) {
		vkCmdBindVertexBuffers(m_cmd, 0, 1, &vertexBuffer, &vertexOffset);
		m_bound.vertexBuffer = vertexBuffer;
		m_bound.vertexOffset = vertexOffset;
	}
	const uint32_t count = gxff::primVertexCount(primType, primCount);
	if (indexFormat != 0) {
		const VkIndexType type = indexFormat == D3DFMT_INDEX32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
		if (m_bound.indexBuffer != indexBuffer || m_bound.indexOffset != indexOffset || m_bound.indexType != type) {
			vkCmdBindIndexBuffer(m_cmd, indexBuffer, indexOffset, type);
			m_bound.indexBuffer = indexBuffer;
			m_bound.indexOffset = indexOffset;
			m_bound.indexType = type;
		}
		vkCmdDrawIndexed(m_cmd, count, 1, first, baseVertex, 0);
	} else {
		vkCmdDraw(m_cmd, count, 1, first, 0);
	}
	m_draws++;
}

// ---------------------------------------------------------------------------
// Draw path: Direct3D entry points
// ---------------------------------------------------------------------------

void GXVkPipeline::drawIndexed(WebGLDevice *dev, unsigned primType, unsigned /*minIndex*/, unsigned /*numVertices*/,
                               unsigned startIndex, unsigned primCount)
{
	if (!m_ready) return;
	WebGLVertexBuffer *vb = dev->getStream0();
	WebGLIndexBuffer *ib = dev->getIndices();
	if (!vb || !ib || !reserveRing(0)) return;
	GXVkBuffer *vertices = ensureBuffer(vb->m_gl, vb->m_bits);
	GXVkBuffer *indices = ensureBuffer(ib->m_gl, ib->m_bits);
	if (!vertices || !indices) return;
	const unsigned fvf = dev->getFVF() ? dev->getFVF() : vb->m_fvf;
	drawCommon(dev, primType, primCount, fvf, dev->getStream0Stride(), vertices->buffer, 0, indices->buffer, 0,
	           ib->m_format, startIndex, (int)dev->getBaseVertexIndex());
}

void GXVkPipeline::draw(WebGLDevice *dev, unsigned primType, unsigned startVertex, unsigned primCount)
{
	if (!m_ready) return;
	WebGLVertexBuffer *vb = dev->getStream0();
	if (!vb || !reserveRing(0)) return;
	GXVkBuffer *vertices = ensureBuffer(vb->m_gl, vb->m_bits);
	if (!vertices) return;
	const unsigned fvf = dev->getFVF() ? dev->getFVF() : vb->m_fvf;
	drawCommon(dev, primType, primCount, fvf, dev->getStream0Stride(), vertices->buffer, 0, VK_NULL_HANDLE, 0, 0,
	           startVertex, 0);
}

void GXVkPipeline::drawUP(WebGLDevice *dev, unsigned primType, unsigned primCount, const void *vertexData, unsigned stride)
{
	if (!m_ready || !vertexData) return;
	const unsigned fvf = dev->getFVF();
	gxff::FVFLayout l;
	if (!gxff::parseFVF(fvf, &l)) return;
	if (stride == 0) stride = (unsigned)l.stride;
	const VkDeviceSize bytes = (VkDeviceSize)gxff::primVertexCount(primType, primCount) * stride;
	if (!reserveRing(bytes + 16)) return;
	const VkDeviceSize at = ringAlloc(bytes, 4);
	memcpy(m_ring.mapped + at, vertexData, (size_t)bytes);
	drawCommon(dev, primType, primCount, fvf, stride, m_ring.buffer, at, VK_NULL_HANDLE, 0, 0, 0, 0);
}

void GXVkPipeline::drawIndexedUP(WebGLDevice *dev, unsigned primType, unsigned minVertexIdx, unsigned numVertices,
                                 unsigned primCount, const void *indexData, unsigned indexFormat,
                                 const void *vertexData, unsigned stride)
{
	if (!m_ready || !vertexData || !indexData) return;
	const unsigned fvf = dev->getFVF();
	gxff::FVFLayout l;
	if (!gxff::parseFVF(fvf, &l)) return;
	if (stride == 0) stride = (unsigned)l.stride;
	const VkDeviceSize vertexBytes = (VkDeviceSize)(minVertexIdx + numVertices) * stride;
	const VkDeviceSize indexBytes = (VkDeviceSize)gxff::primVertexCount(primType, primCount) *
	                                (indexFormat == D3DFMT_INDEX32 ? 4 : 2);
	if (!reserveRing(vertexBytes + indexBytes + 32)) return;
	const VkDeviceSize vertexAt = ringAlloc(vertexBytes, 4);
	memcpy(m_ring.mapped + vertexAt, vertexData, (size_t)vertexBytes);
	const VkDeviceSize indexAt = ringAlloc(indexBytes, 4);
	memcpy(m_ring.mapped + indexAt, indexData, (size_t)indexBytes);
	drawCommon(dev, primType, primCount, fvf, stride, m_ring.buffer, vertexAt, m_ring.buffer, indexAt, indexFormat, 0, 0);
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
