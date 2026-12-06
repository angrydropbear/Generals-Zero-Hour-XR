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
** vk_probe.cpp - can a small job overtake a long one on this GPU?
**
** GeneralsX @feature Vulkan 06/12/2026 A measurement, not part of the
** renderer: it runs only when debug.gxvk.probe (GXVK_PROBE) is set, once,
** before the renderer's own device exists, on devices of its own that it
** destroys again. Included by vk_pipeline.cpp.
**
** The question behind it: a display thread would hand the headset a small
** composite at every refresh (72 a second) while the game's world pictures,
** about 14 ms of GPU work each, are on the same GPU. If the composite has to
** queue behind a world picture it comes late. So: a "world" job of about
** 14 ms is kept running back to back (with the pause a 45 a second game
** leaves), a "composite" job (two eye sized passes, one cheap quad each) is
** submitted every 13.9 ms, and the time from its submission to its end is
** what is reported, for each way the two could be kept apart:
**
**   one queue                         both on the same queue
**   two queues, priority 0 and 1      one device, the composite's queue higher
**   two queues, equal priority        one device
**   two devices                       default priorities
**   two devices, world low            the world's device at low global priority
**   two devices, composite high       the composite's device at high global priority
*/

#include <algorithm>
#include <mutex>

// The app points stderr at its log file only after the renderer's device is
// made, so on the headset these lines go to the system log as well.
#if defined(__ANDROID__)
#include <android/log.h>
#define gxvkProbeSay(...) 	do { 		gxvkLog(__VA_ARGS__); 		__android_log_print(ANDROID_LOG_INFO, "gx-xr", "[gxvk] " __VA_ARGS__); 	} while (0)
#else
#define gxvkProbeSay(...) gxvkLog(__VA_ARGS__)
#endif

struct GXVkProbeFns {
#define GXVK_MEMBER(name) PFN_##name name = nullptr;
	GXVK_DEVICE_FUNCTIONS(GXVK_MEMBER)
#undef GXVK_MEMBER
	PFN_vkDestroyDevice vkDestroyDevice = nullptr;
	PFN_vkDeviceWaitIdle vkDeviceWaitIdle = nullptr;
	PFN_vkDestroyPipeline vkDestroyPipeline = nullptr;
	PFN_vkDestroyPipelineLayout vkDestroyPipelineLayout = nullptr;
	PFN_vkDestroyCommandPool vkDestroyCommandPool = nullptr;
	PFN_vkDestroyFence vkDestroyFence = nullptr;
};

struct GXVkProbeTarget {
	VkImage image = VK_NULL_HANDLE;
	VkDeviceMemory memory = VK_NULL_HANDLE;
	VkImageView view = VK_NULL_HANDLE;
	uint32_t width = 0, height = 0;
};

struct GXVkProbeDevice {
	VkPhysicalDevice physical = VK_NULL_HANDLE;
	VkDevice device = VK_NULL_HANDLE;
	GXVkProbeFns f;
	uint32_t queues = 0;
	VkQueue queue[2] = {};
	std::mutex lock[2]; // a queue is one thread's at a time
	VkCommandPool pool = VK_NULL_HANDLE;
	VkPipelineLayout layout = VK_NULL_HANDLE;
	VkPipeline pipeline = VK_NULL_HANDLE;
	std::vector<GXVkProbeTarget> targets;
	std::vector<VkFence> fences;
};

static double gxvkProbeNow()
{
	return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

static void gxvkProbeDestroy(GXVkProbeDevice &d)
{
	if (!d.device) return;
	GXVkProbeFns &f = d.f;
	if (f.vkDeviceWaitIdle) f.vkDeviceWaitIdle(d.device);
	for (VkFence fence : d.fences) f.vkDestroyFence(d.device, fence, nullptr);
	for (GXVkProbeTarget &t : d.targets) {
		if (t.view) f.vkDestroyImageView(d.device, t.view, nullptr);
		if (t.image) f.vkDestroyImage(d.device, t.image, nullptr);
		if (t.memory) f.vkFreeMemory(d.device, t.memory, nullptr);
	}
	if (d.pipeline) f.vkDestroyPipeline(d.device, d.pipeline, nullptr);
	if (d.layout) f.vkDestroyPipelineLayout(d.device, d.layout, nullptr);
	if (d.pool) f.vkDestroyCommandPool(d.device, d.pool, nullptr);
	f.vkDestroyDevice(d.device, nullptr);
	d.device = VK_NULL_HANDLE;
	d.targets.clear();
	d.fences.clear();
	d.pool = VK_NULL_HANDLE;
	d.layout = VK_NULL_HANDLE;
	d.pipeline = VK_NULL_HANDLE;
}

// globalPriority: 0 says nothing about it, else a VkQueueGlobalPriorityEXT.
static bool gxvkProbeCreate(GXVkProbeDevice &d, VkPhysicalDevice physical, uint32_t family, uint32_t queues, float first,
                            float second, int globalPriority, const char *priorityExtension)
{
	d.physical = physical;
	d.queues = queues;
	const float priorities[2] = {first, second};
	VkDeviceQueueGlobalPriorityCreateInfoEXT global{VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_EXT};
	global.globalPriority = (VkQueueGlobalPriorityEXT)globalPriority;
	VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
	queue.queueFamilyIndex = family;
	queue.queueCount = queues;
	queue.pQueuePriorities = priorities;
	const char *extensions[1] = {priorityExtension};
	VkPhysicalDeviceVulkan13Features want13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
	want13.dynamicRendering = VK_TRUE;
	VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
	info.pNext = &want13;
	info.queueCreateInfoCount = 1;
	info.pQueueCreateInfos = &queue;
	if (globalPriority && priorityExtension) {
		queue.pNext = &global;
		info.enabledExtensionCount = 1;
		info.ppEnabledExtensionNames = extensions;
	}
	const VkResult created = vkCreateDevice(physical, &info, nullptr, &d.device);
	if (created != VK_SUCCESS) {
		gxvkProbeSay("probe: a device with %u queue(s), global priority %d: VkResult %d", queues, globalPriority, (int)created);
		d.device = VK_NULL_HANDLE;
		return false;
	}
	GXVkProbeFns &f = d.f;
#define GXVK_LOAD(name) \
	f.name = (PFN_##name)vkGetDeviceProcAddr(d.device, #name); \
	if (!f.name) { gxvkProbeSay("probe: no %s", #name); return false; }
	GXVK_DEVICE_FUNCTIONS(GXVK_LOAD)
	GXVK_LOAD(vkDestroyDevice)
	GXVK_LOAD(vkDeviceWaitIdle)
	GXVK_LOAD(vkDestroyPipeline)
	GXVK_LOAD(vkDestroyPipelineLayout)
	GXVK_LOAD(vkDestroyCommandPool)
	GXVK_LOAD(vkDestroyFence)
#undef GXVK_LOAD
	for (uint32_t i = 0; i < queues; i++) f.vkGetDeviceQueue(d.device, family, i, &d.queue[i]);

	VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
	pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	pool.queueFamilyIndex = family;
	if (!gxvkOk(f.vkCreateCommandPool(d.device, &pool, nullptr, &d.pool), "probe: vkCreateCommandPool")) return false;

	// One triangle over the whole target, blended, so every draw shades every
	// pixel; the fragment shader's loop sets how much each pixel costs.
	static const char *const vertexSource =
		"#version 450\n"
		"void main() {\n"
		"  vec2 p = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));\n"
		"  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
		"}\n";
	static const char *const fragmentSource =
		"#version 450\n"
		"layout(push_constant) uniform P { int iterations; float seed; } p;\n"
		"layout(location = 0) out vec4 o;\n"
		"void main() {\n"
		"  vec2 q = gl_FragCoord.xy * 0.013 + p.seed;\n"
		"  float a = 0.0;\n"
		"  for (int i = 0; i < p.iterations; i++) a += sin(q.x + float(i) * 0.7 + a) * cos(q.y * 1.3 - a);\n"
		"  o = vec4(fract(a), fract(a * 0.5), 0.25, 0.5);\n"
		"}\n";
	std::vector<uint32_t> vertexCode, fragmentCode;
	if (!gxvkCompileGLSL(false, vertexSource, vertexCode) || !gxvkCompileGLSL(true, fragmentSource, fragmentCode)) return false;
	VkShaderModule modules[2] = {};
	VkShaderModuleCreateInfo module{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
	module.codeSize = vertexCode.size() * 4;
	module.pCode = vertexCode.data();
	if (!gxvkOk(f.vkCreateShaderModule(d.device, &module, nullptr, &modules[0]), "probe: vkCreateShaderModule")) return false;
	module.codeSize = fragmentCode.size() * 4;
	module.pCode = fragmentCode.data();
	if (!gxvkOk(f.vkCreateShaderModule(d.device, &module, nullptr, &modules[1]), "probe: vkCreateShaderModule")) {
		f.vkDestroyShaderModule(d.device, modules[0], nullptr);
		return false;
	}

	VkPushConstantRange range{VK_SHADER_STAGE_FRAGMENT_BIT, 0, 8};
	VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
	layout.pushConstantRangeCount = 1;
	layout.pPushConstantRanges = &range;
	bool ok = gxvkOk(f.vkCreatePipelineLayout(d.device, &layout, nullptr, &d.layout), "probe: vkCreatePipelineLayout");

	VkPipelineShaderStageCreateInfo stages[2] = {};
	for (int i = 0; i < 2; i++) {
		stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		stages[i].stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
		stages[i].module = modules[i];
		stages[i].pName = "main";
	}
	VkPipelineVertexInputStateCreateInfo vertexInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
	VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
	assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
	viewport.viewportCount = viewport.scissorCount = 1;
	VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
	raster.polygonMode = VK_POLYGON_MODE_FILL;
	raster.cullMode = VK_CULL_MODE_NONE;
	raster.lineWidth = 1.0f;
	VkPipelineMultisampleStateCreateInfo samples{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
	samples.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
	VkPipelineColorBlendAttachmentState attachment{};
	attachment.blendEnable = VK_TRUE;
	attachment.srcColorBlendFactor = attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
	attachment.dstColorBlendFactor = attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
	attachment.colorBlendOp = attachment.alphaBlendOp = VK_BLEND_OP_ADD;
	attachment.colorWriteMask = 0xf;
	VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
	blend.attachmentCount = 1;
	blend.pAttachments = &attachment;
	const VkDynamicState dynamicStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
	VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
	dynamic.dynamicStateCount = 2;
	dynamic.pDynamicStates = dynamicStates;
	const VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
	VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
	rendering.colorAttachmentCount = 1;
	rendering.pColorAttachmentFormats = &format;
	VkGraphicsPipelineCreateInfo pipeline{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
	pipeline.pNext = &rendering;
	pipeline.stageCount = 2;
	pipeline.pStages = stages;
	pipeline.pVertexInputState = &vertexInput;
	pipeline.pInputAssemblyState = &assembly;
	pipeline.pViewportState = &viewport;
	pipeline.pRasterizationState = &raster;
	pipeline.pMultisampleState = &samples;
	pipeline.pColorBlendState = &blend;
	pipeline.pDynamicState = &dynamic;
	pipeline.layout = d.layout;
	ok = ok && gxvkOk(f.vkCreateGraphicsPipelines(d.device, VK_NULL_HANDLE, 1, &pipeline, nullptr, &d.pipeline),
	                  "probe: vkCreateGraphicsPipelines");
	f.vkDestroyShaderModule(d.device, modules[0], nullptr);
	f.vkDestroyShaderModule(d.device, modules[1], nullptr);
	return ok;
}

// A colour target; the index of it in d.targets, or -1.
static int gxvkProbeTargetCreate(GXVkProbeDevice &d, uint32_t width, uint32_t height)
{
	GXVkProbeFns &f = d.f;
	GXVkProbeTarget t;
	t.width = width;
	t.height = height;
	VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	image.imageType = VK_IMAGE_TYPE_2D;
	image.format = VK_FORMAT_R8G8B8A8_UNORM;
	image.extent = {width, height, 1};
	image.mipLevels = image.arrayLayers = 1;
	image.samples = VK_SAMPLE_COUNT_1_BIT;
	image.tiling = VK_IMAGE_TILING_OPTIMAL;
	image.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
	if (!gxvkOk(f.vkCreateImage(d.device, &image, nullptr, &t.image), "probe: vkCreateImage")) return -1;
	d.targets.push_back(t); // from here on gxvkProbeDestroy cleans up
	GXVkProbeTarget &kept = d.targets.back();
	VkMemoryRequirements needs{};
	f.vkGetImageMemoryRequirements(d.device, kept.image, &needs);
	VkPhysicalDeviceMemoryProperties memory{};
	vkGetPhysicalDeviceMemoryProperties(d.physical, &memory);
	uint32_t type = UINT32_MAX;
	for (uint32_t i = 0; i < memory.memoryTypeCount && type == UINT32_MAX; i++) {
		if ((needs.memoryTypeBits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) type = i;
	}
	if (type == UINT32_MAX) return -1;
	VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	alloc.allocationSize = needs.size;
	alloc.memoryTypeIndex = type;
	if (!gxvkOk(f.vkAllocateMemory(d.device, &alloc, nullptr, &kept.memory), "probe: vkAllocateMemory")) return -1;
	if (!gxvkOk(f.vkBindImageMemory(d.device, kept.image, kept.memory, 0), "probe: vkBindImageMemory")) return -1;
	VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	view.image = kept.image;
	view.viewType = VK_IMAGE_VIEW_TYPE_2D;
	view.format = image.format;
	view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
	if (!gxvkOk(f.vkCreateImageView(d.device, &view, nullptr, &kept.view), "probe: vkCreateImageView")) return -1;
	return (int)d.targets.size() - 1;
}

// Records (anew) a job: `passes` render passes over the target, `draws` whole
// target draws in each. The buffer can be submitted again and again.
static bool gxvkProbeRecord(GXVkProbeDevice &d, VkCommandBuffer &cmd, int target, int passes, int draws, int iterations)
{
	GXVkProbeFns &f = d.f;
	if (!cmd) {
		VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
		alloc.commandPool = d.pool;
		alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		alloc.commandBufferCount = 1;
		if (!gxvkOk(f.vkAllocateCommandBuffers(d.device, &alloc, &cmd), "probe: vkAllocateCommandBuffers")) return false;
	} else {
		f.vkResetCommandBuffer(cmd, 0);
	}
	const GXVkProbeTarget &t = d.targets[(size_t)target];
	VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	if (!gxvkOk(f.vkBeginCommandBuffer(cmd, &begin), "probe: vkBeginCommandBuffer")) return false;
	VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
	barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
	barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.image = t.image;
	barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
	f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr,
	                       0, nullptr, 1, &barrier);
	for (int pass = 0; pass < passes; pass++) {
		VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
		color.imageView = t.view;
		color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		color.loadOp = pass ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
		color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
		rendering.renderArea = {{0, 0}, {t.width, t.height}};
		rendering.layerCount = 1;
		rendering.colorAttachmentCount = 1;
		rendering.pColorAttachments = &color;
		f.vkCmdBeginRendering(cmd, &rendering);
		const VkViewport viewport{0, 0, (float)t.width, (float)t.height, 0, 1};
		f.vkCmdSetViewport(cmd, 0, 1, &viewport);
		f.vkCmdSetScissor(cmd, 0, 1, &rendering.renderArea);
		f.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, d.pipeline);
		for (int draw = 0; draw < draws; draw++) {
			struct { int32_t iterations; float seed; } constants = {iterations, (float)(pass * 31 + draw) * 0.37f};
			f.vkCmdPushConstants(cmd, d.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 8, &constants);
			f.vkCmdDraw(cmd, 3, 1, 0, 0);
		}
		f.vkCmdEndRendering(cmd);
	}
	return gxvkOk(f.vkEndCommandBuffer(cmd), "probe: vkEndCommandBuffer");
}

static VkFence gxvkProbeFence(GXVkProbeDevice &d)
{
	VkFence fence = VK_NULL_HANDLE;
	VkFenceCreateInfo info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
	if (d.f.vkCreateFence(d.device, &info, nullptr, &fence) == VK_SUCCESS) d.fences.push_back(fence);
	return fence;
}

// Submits the job and waits for its end; the time that took, in ms.
static double gxvkProbeRun(GXVkProbeDevice &d, int queue, VkCommandBuffer cmd, VkFence fence)
{
	GXVkProbeFns &f = d.f;
	VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
	submit.commandBufferCount = 1;
	submit.pCommandBuffers = &cmd;
	const double start = gxvkProbeNow();
	{
		std::lock_guard<std::mutex> hold(d.lock[queue]);
		if (f.vkQueueSubmit(d.queue[queue], 1, &submit, fence) != VK_SUCCESS) return -1.0;
	}
	f.vkWaitForFences(d.device, 1, &fence, VK_TRUE, 5000000000ull);
	const double end = gxvkProbeNow();
	f.vkResetFences(d.device, 1, &fence);
	return end - start;
}

static double gxvkProbeMedian(std::vector<double> values, double part = 0.5)
{
	if (values.empty()) return 0.0;
	std::sort(values.begin(), values.end());
	return values[std::min(values.size() - 1, (size_t)(part * (double)values.size()))];
}

struct GXVkProbeJob {
	GXVkProbeDevice *device = nullptr;
	int queue = 0;
	int target = -1;
	VkCommandBuffer cmd = VK_NULL_HANDLE;
	VkFence fence = VK_NULL_HANDLE;
	double run() { return gxvkProbeRun(*device, queue, cmd, fence); }
};

// The world job: sized so that it takes about 14 ms on its own.
static bool gxvkProbeWorld(GXVkProbeJob &job, GXVkProbeDevice &d, int queue, int &draws)
{
	job.device = &d;
	job.queue = queue;
	job.target = gxvkProbeTargetCreate(d, 2048, 2048);
	job.fence = gxvkProbeFence(d);
	if (job.target < 0 || !job.fence) return false;
	if (draws <= 0) {
		// Three rounds: the GPU's clock rises with the load, so the first is short of the truth.
		draws = 4;
		for (int round = 0; round < 3; round++) {
			if (!gxvkProbeRecord(d, job.cmd, job.target, 3, draws, 16)) return false;
			std::vector<double> times;
			for (int i = 0; i < 6; i++) times.push_back(job.run());
			const double took = gxvkProbeMedian(times);
			if (took <= 0.0) return false;
			draws = std::max(1, std::min(400, (int)std::lround((double)draws * 14.0 / took)));
		}
	}
	return gxvkProbeRecord(d, job.cmd, job.target, 3, draws, 16);
}

// The composite job: two eye sized passes, one cheap draw each.
static bool gxvkProbeComposite(GXVkProbeJob &job, GXVkProbeDevice &d, int queue)
{
	job.device = &d;
	job.queue = queue;
	job.target = gxvkProbeTargetCreate(d, 1920, 2011);
	job.fence = gxvkProbeFence(d);
	if (job.target < 0 || !job.fence) return false;
	return gxvkProbeRecord(d, job.cmd, job.target, 2, 1, 1);
}

static void gxvkProbeBeside(const char *name, GXVkProbeJob &world, GXVkProbeJob &composite)
{
	const int frames = 150;
	const double period = 1000.0 / 72.0;
	std::vector<double> alone, worldAlone;
	for (int i = 0; i < 12; i++) worldAlone.push_back(world.run());
	for (int i = 0; i < 24; i++) alone.push_back(composite.run());

	std::atomic<bool> stop{false};
	std::vector<double> worldTimes;
	std::thread worldThread([&]() {
		while (!stop.load()) {
			worldTimes.push_back(world.run());
			std::this_thread::sleep_for(std::chrono::milliseconds(8)); // 14 + 8 ms: 45 a second
		}
	});
	std::vector<double> beside;
	const auto first = std::chrono::steady_clock::now();
	for (int i = 0; i < frames; i++) {
		std::this_thread::sleep_until(first + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
			std::chrono::duration<double, std::milli>(period * (double)i)));
		beside.push_back(composite.run());
	}
	stop.store(true);
	worldThread.join();

	int over3 = 0, over6 = 0, over10 = 0;
	for (double t : beside) {
		over3 += t > 3.0;
		over6 += t > 6.0;
		over10 += t > 10.0;
	}
	gxvkProbeSay("probe %s: composite alone %.2f ms, world alone %.2f ms; beside the world: composite median %.2f, 9 in 10 within %.2f, "
	        "longest %.2f ms; of %d over 3 ms %d, over 6 ms %d, over 10 ms %d; world %d done, median %.2f ms",
	        name, gxvkProbeMedian(alone), gxvkProbeMedian(worldAlone), gxvkProbeMedian(beside), gxvkProbeMedian(beside, 0.9),
	        gxvkProbeMedian(beside, 1.0), frames, over3, over6, over10, (int)worldTimes.size(), gxvkProbeMedian(worldTimes));
}

static void gxvkQueueProbe(VkPhysicalDevice physical, uint32_t family)
{
	uint32_t familyCount = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(physical, &familyCount, nullptr);
	std::vector<VkQueueFamilyProperties> families(familyCount);
	vkGetPhysicalDeviceQueueFamilyProperties(physical, &familyCount, families.data());
	const uint32_t offered = family < familyCount ? families[family].queueCount : 1;
	uint32_t extCount = 0;
	vkEnumerateDeviceExtensionProperties(physical, nullptr, &extCount, nullptr);
	std::vector<VkExtensionProperties> available(extCount);
	vkEnumerateDeviceExtensionProperties(physical, nullptr, &extCount, available.data());
	const char *priorityExtension = nullptr;
	for (const VkExtensionProperties &ext : available) {
		if (strcmp(ext.extensionName, "VK_KHR_global_priority") == 0) priorityExtension = "VK_KHR_global_priority";
	}
	for (const VkExtensionProperties &ext : available) {
		if (!priorityExtension && strcmp(ext.extensionName, "VK_EXT_global_priority") == 0) priorityExtension = "VK_EXT_global_priority";
	}
	gxvkProbeSay("probe: %u queue families, family %u offers %u queue(s), global priority by %s", familyCount, family, offered,
	        priorityExtension ? priorityExtension : "nothing");

	int draws = 0;
	// One device: one queue, then two queues with the composite's the higher.
	{
		GXVkProbeDevice d;
		GXVkProbeJob world, composite, compositeHigh;
		const uint32_t queues = offered >= 2 ? 2 : 1;
		if (gxvkProbeCreate(d, physical, family, queues, 0.0f, 1.0f, 0, nullptr) && gxvkProbeWorld(world, d, 0, draws) &&
		    gxvkProbeComposite(composite, d, 0)) {
			gxvkProbeSay("probe: the world job is 3 passes of %d draws over 2048x2048", draws);
			gxvkProbeBeside("one queue", world, composite);
			if (queues == 2 && gxvkProbeComposite(compositeHigh, d, 1)) gxvkProbeBeside("two queues, priority 0 and 1", world, compositeHigh);
		}
		gxvkProbeDestroy(d);
	}
	if (draws <= 0) {
		gxvkProbeSay("probe: could not be run");
		return;
	}
	if (offered >= 2) {
		GXVkProbeDevice d;
		GXVkProbeJob world, composite;
		if (gxvkProbeCreate(d, physical, family, 2, 1.0f, 1.0f, 0, nullptr) && gxvkProbeWorld(world, d, 0, draws) &&
		    gxvkProbeComposite(composite, d, 1)) {
			gxvkProbeBeside("two queues, equal priority", world, composite);
		}
		gxvkProbeDestroy(d);
	}
	// Two devices. Global priority: 128 low, 256 medium (what a device gets unasked), 512 high.
	const struct { const char *name; int world, composite; } pairs[] = {
		{"two devices", 0, 0},
		{"two devices, world low", 128, 0},
		{"two devices, world low, composite medium", 128, 256},
		{"two devices, composite high", 0, 512},
	};
	for (const auto &pair : pairs) {
		if ((pair.world || pair.composite) && !priorityExtension) continue;
		GXVkProbeDevice worldDevice, compositeDevice;
		GXVkProbeJob world, composite;
		if (gxvkProbeCreate(worldDevice, physical, family, 1, 1.0f, 1.0f, pair.world, priorityExtension) &&
		    gxvkProbeCreate(compositeDevice, physical, family, 1, 1.0f, 1.0f, pair.composite, priorityExtension) &&
		    gxvkProbeWorld(world, worldDevice, 0, draws) && gxvkProbeComposite(composite, compositeDevice, 0)) {
			gxvkProbeBeside(pair.name, world, composite);
		}
		gxvkProbeDestroy(worldDevice);
		gxvkProbeDestroy(compositeDevice);
	}
	gxvkProbeSay("probe: done");
}
