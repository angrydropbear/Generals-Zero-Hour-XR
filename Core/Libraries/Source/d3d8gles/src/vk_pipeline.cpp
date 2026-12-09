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

#include "gx_vk_loader.h" // <vulkan/vulkan.h>, with every function fetched at run time
// GXVK_GLSLANG: this build carries a GLSL compiler (glslang's C interface).
// The same one on the desktop rig (the Vulkan SDK's) and on Android (vcpkg's).
#if defined(GXVK_GLSLANG)
#include <glslang/Include/glslang_c_interface.h>
#include <glslang/Public/resource_limits_c.h>
#endif

#include "gx_fixedfunction.h"
#include "gx_vk_memory.h"
#include "XRWorldElision.h"
#include "XRStereoPolicy.h"
#include "XRHandShadowShader.h" // GX_XR_HAND_SHADOW_CAPSULES
#include "gxvk_host.h"
#include "gx_item_stream.h"

#if defined(__ANDROID__)
#include <pthread.h>
#include <unistd.h>
#endif
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

// Counted from whichever thread the validation layer reports on.
static std::atomic<int> g_gxvkValidationErrors{0};

static void gxvkLog(const char *fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	fputs("[gxvk] ", stderr);
	vfprintf(stderr, fmt, args);
	fputc('\n', stderr);
	va_end(args);
}

// A number chosen at launch: an Android system property (adb shell setprop),
// an environment variable elsewhere. If it is not set (or set to nothing):
// unset, 0 for most.
static int gxvkSetting(const char *property, const char *environment, int unset = 0)
{
	char value[96] = {0};
#if defined(__ANDROID__)
	(void)environment;
	__system_property_get(property, value); // PROP_VALUE_MAX is 92
#else
	(void)property;
	const char *found = getenv(environment);
	if (found) snprintf(value, sizeof(value), "%s", found);
#endif
	return value[0] ? atoi(value) : unset;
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

#if defined(GX_NO_GLES)
// Which part of the engine is drawing (d3d8gles_SetDrawCategory). This lives
// in the GLES backend's file; a build without that backend (the desktop rig)
// gets the same thing here.
enum GeneralsXDrawCategory {
	GX_DRAWCAT_OTHER = 0,
	GX_DRAWCAT_MODELS,
	GX_DRAWCAT_SORTED,
	GX_DRAWCAT_2D,
	GX_DRAWCAT_TERRAIN,
	GX_DRAWCAT_SHADOWS,
	GX_DRAWCAT_SKIN,
	GX_DRAWCAT_COUNT
};
static int s_gxDrawCategory = GX_DRAWCAT_OTHER;
extern "C" int d3d8gles_SetDrawCategory(int category)
{
	const int prev = s_gxDrawCategory;
	s_gxDrawCategory = (category >= 0 && category < GX_DRAWCAT_COUNT) ? category : GX_DRAWCAT_OTHER;
	return prev;
}
#endif

// An image the backend owns, with the layout it is currently in.
// A piece of one of the backend's blocks of device memory
// (GXVkPipeline::allocateMemory). block is 0 while nothing is held.
struct GXVkMemory {
	VkDeviceMemory memory = VK_NULL_HANDLE;
	VkDeviceSize offset = 0, size = 0;
	uint8_t *mapped = nullptr; // where the piece starts, for memory the CPU can write
	uint32_t block = 0;
};

struct GXVkImage {
	VkImage image = VK_NULL_HANDLE;
	GXVkMemory memory; // none for an image somebody else made (a runtime's swapchain image)
	VkImageView view = VK_NULL_HANDLE;
	VkFormat format = VK_FORMAT_UNDEFINED;
	VkImageAspectFlags aspect = 0;
	VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
	uint32_t width = 0, height = 0;
	uint32_t levels = 1;
	uint32_t layers = 1;
};

// The image behind a Direct3D texture.
struct GXVkTexture {
	GXVkImage image;
	unsigned usedSubmit = 0;     // generation (m_submitSerial) of the last commands that sampled it or drew into it
	unsigned usedSubmission = 0; // m_submissionSerial then: still the current one while those commands are not handed over
	// Made to be drawn into as well as sampled. Outside a pass on it, its image
	// is always in SHADER_READ_ONLY layout.
	bool renderTarget = false;
	// The view a pass attaches, when image.view cannot be it (a view that
	// rearranges channels may not be an attachment). Null: use image.view.
	VkImageView targetView = VK_NULL_HANDLE;
	// A host texture the display thread may still draw from (vk_display.cpp):
	// how many publications name it, and whether the host has let go of it.
	unsigned displayRefs = 0;
	bool displayOrphan = false;
};

// A host-visible buffer, mapped for its whole life.
struct GXVkBuffer {
	VkBuffer buffer = VK_NULL_HANDLE;
	GXVkMemory memory;
	uint8_t *mapped = nullptr;
	VkDeviceSize size = 0;
	unsigned usedSubmit = 0; // generation (m_submitSerial) of the last commands that drew from it
	unsigned displayRefs = 0; // as GXVkTexture's: a host mesh the display thread may still draw
	bool displayOrphan = false;
};

// Adds the time a scope takes to a total, on the frames that are sampled.
struct GXVkTimed {
	uint64_t *total;
	std::chrono::steady_clock::time_point began;
	GXVkTimed(bool sampling, uint64_t &into) : total(sampling ? &into : nullptr)
	{
		if (total) began = std::chrono::steady_clock::now();
	}
	~GXVkTimed()
	{
		if (total)
			*total += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - began).count();
	}
	GXVkTimed(const GXVkTimed &) = delete;
	GXVkTimed &operator=(const GXVkTimed &) = delete;
};

// Splits one stretch of code into parts: mark(part) adds the time since the
// mark before it to that part. Idle unless the frame is one of the few whose
// draws are measured in detail (a clock reading per mark is too much for
// every frame).
struct GXVkLaps {
	uint64_t *parts;
	std::chrono::steady_clock::time_point last;
	GXVkLaps(bool measuring, uint64_t *into) : parts(measuring ? into : nullptr)
	{
		if (parts) last = std::chrono::steady_clock::now();
	}
	void mark(int part)
	{
		if (!parts) return;
		const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
		parts[part] += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(now - last).count();
		last = now;
	}
};

// One generated fixed-function shader pair. vs is null if it failed to build.
struct GXVkProgram {
	gxff::ProgramDesc desc;
	VkShaderModule vs = VK_NULL_HANDLE;
	VkShaderModule fs = VK_NULL_HANDLE;
	uint32_t id = 0;
};

// What rule 4 of the queue in display mode carries from count to count
// (vk_display.cpp, gxvkOrderChoice): counts of the game keeping up running,
// how many of them end rule 3, and counts since rule 3 was given up.
struct GXVkOrder {
	unsigned calm = 0, hold = 2, quiet = 1000;
};

// The game's thread's waits for the GPU's fences in display mode, as each
// count of frames of eyes takes them (vk_display.cpp, gxvkWindowChoice; times
// in ns, steady clock). A wait still running when a count ends is split there:
// what went before goes to that count, the rest to the next.
struct GXVkWaitClock {
	bool running = false;
	int64_t since = 0;  // the running wait, from when it is not taken yet
	int64_t waited = 0; // finished waits, and parts of the running one, not taken yet
	void begin(int64_t now)
	{
		running = true;
		since = now;
	}
	void end(int64_t now)
	{
		if (running && now > since) waited += now - since;
		running = false;
	}
	int64_t take(int64_t now)
	{
		if (running && now > since) {
			waited += now - since;
			since = now;
		}
		const int64_t taken = waited;
		waited = 0;
		return taken;
	}
};

// Whether a draw with the device's blend state only multiplies what is in the
// picture already (cloud shadows on the terrain, the second pass of a road):
// its own colour is taken times nothing, or times the picture's. Where the
// terrain folds the shroud into its draws the picture has the shroud in it,
// and the shroud times such a draw's outcome is that outcome: it takes no
// fold. (Asked of the terrain's draws only: a mesh marked for folding is
// drawn as before.)
static bool gxvkMultiplies(WebGLDevice *dev)
{
	if (!dev->getRenderState(D3DRS_ALPHABLENDENABLE)) return false;
	const unsigned src = dev->getRenderState(D3DRS_SRCBLEND);
	return src == D3DBLEND_ZERO || src == D3DBLEND_DESTCOLOR;
}

// One draw as Direct3D asked for it, with its buffers and textures resolved.
// Recorded once for the frame and, in the stereo world pass, again for the eyes.
struct GXVkDraw {
	unsigned primType = 0, primCount = 0, fvf = 0, stride = 0;
	VkBuffer vertexBuffer = VK_NULL_HANDLE, indexBuffer = VK_NULL_HANDLE;
	VkDeviceSize vertexOffset = 0, indexOffset = 0;
	unsigned indexFormat = 0, first = 0;
	int baseVertex = 0;
	GXVkTexture *textures[3] = {nullptr, nullptr, nullptr};
	VkSampler samplers[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
};

// The hand shadow's own uniform block (set 0, binding 3): the hand as up to
// 24 capsules in board-local units, xyz and radius.
static const char *const kGxvkHandBlock =
	"layout(std140, set=0, binding=3) uniform HandBlock {\n"
	"  vec4 capA[24];\n"
	"  vec4 capB[24];\n"
	"  float metre;\n"
	"  float strength;\n"
	"  int capCount;\n"
	"};\n";
struct GXVkHandBlock {
	float capA[24][4];
	float capB[24][4];
	float metre, strength;
	int32_t capCount;
	int32_t pad;
};
static_assert(GX_XR_HAND_SHADOW_CAPSULES == 24 && sizeof(GXVkHandBlock) == 784, "HandBlock must match its std140 layout");

// Direct3D state that Vulkan takes as dynamic state, in Direct3D's own terms.
struct GXVkDynamicState {
	DWORD zEnable, zWrite, zFunc, zBias, cullMode;
	DWORD stencilEnable, stencilFunc, stencilRef, stencilMask, stencilFail, stencilZFail, stencilPass, stencilWriteMask;
	DWORD vpX, vpY, vpW, vpH;
	float vpMinZ, vpMaxZ;
	unsigned topology;
	bool operator==(const GXVkDynamicState &) const = default;
};

// ---------------------------------------------------------------------------
// Commands, as they are noted down
// ---------------------------------------------------------------------------
//
// GeneralsX @feature Vulkan 05/12/2026 Every command the backend records into
// the frame's command buffer or the eyes' is first one of these: what the
// driver's call needs, by value, nothing pointing anywhere. Without a
// recording thread the call is made on the spot; with one
// (GXVkPipeline::m_stream) the item is handed to it and it makes the call.
// Either way GXVkPipeline::play is the one place that makes it, so the driver
// is given the same calls in the same order.
struct GXVkRecBindPipeline {
	enum { kOp = 1 };
	VkCommandBuffer cmd;
	VkPipeline pipeline;
};
struct GXVkRecDynamic {
	enum { kOp = 2 };
	VkCommandBuffer cmd;
	GXVkDynamicState state;
	VkExtent2D target;
};
struct GXVkRecDepthBias {
	enum { kOp = 3 };
	VkCommandBuffer cmd;
	float constant, clamp, slope;
};
struct GXVkRecBlocks {
	enum { kOp = 4 };
	VkCommandBuffer cmd;
	uint32_t offsets[4];
};
struct GXVkRecTexture {
	enum { kOp = 5 };
	VkCommandBuffer cmd;
	VkPipelineLayout layout;
	uint32_t set, binding;
	VkSampler sampler;
	VkImageView view;
};
// Handed over only as far as its bytes go (GXVkPipeline::recordConstants).
struct GXVkRecConstants {
	enum { kOp = 6 };
	VkCommandBuffer cmd;
	VkPipelineLayout layout;
	uint32_t stages, offset, size;
	uint8_t data[128];
};
struct GXVkRecVertexBuffer {
	enum { kOp = 7 };
	VkCommandBuffer cmd;
	VkBuffer buffer;
	VkDeviceSize offset;
};
struct GXVkRecIndexBuffer {
	enum { kOp = 8 };
	VkCommandBuffer cmd;
	VkBuffer buffer;
	VkDeviceSize offset;
	VkIndexType type;
};
struct GXVkRecDraw {
	enum { kOp = 9 };
	VkCommandBuffer cmd;
	uint32_t count, first;
};
struct GXVkRecDrawIndexed {
	enum { kOp = 10 };
	VkCommandBuffer cmd;
	uint32_t count, first;
	int32_t baseVertex;
};
struct GXVkRecVertexPart {
	uint32_t location;
	VkFormat format;
	uint32_t offset;
};
struct GXVkRecVertexInput {
	enum { kOp = 11 };
	VkCommandBuffer cmd;
	uint32_t stride, count;
	GXVkRecVertexPart parts[6];
};
// A pass with one or two colour images and a depth-stencil image.
struct GXVkRecBeginRendering {
	enum { kOp = 12 };
	VkCommandBuffer cmd;
	VkRect2D area;
	uint32_t layers, viewMask, colorCount;
	VkRenderingAttachmentInfo colors[2], depth, stencil;
	int rate; // the foveation pattern: 0 none, 1 a density map, 2 a shading rate image
	VkImageView rateView;
	VkExtent2D rateTexel;
};
struct GXVkRecEndRendering {
	enum { kOp = 13 };
	VkCommandBuffer cmd;
};
struct GXVkRecBarrier {
	enum { kOp = 14 };
	VkCommandBuffer cmd;
	VkPipelineStageFlags from, to;
	VkImageMemoryBarrier barrier;
};
struct GXVkRecClear {
	enum { kOp = 15 };
	VkCommandBuffer cmd;
	uint32_t count;
	VkClearAttachment attachments[3];
	VkClearRect rect;
};
struct GXVkRecCopyImage {
	enum { kOp = 16 };
	VkCommandBuffer cmd;
	VkImage from, to; // TRANSFER_SRC and TRANSFER_DST layouts
	VkImageCopy region;
};
struct GXVkRecViewport {
	enum { kOp = 17 };
	VkCommandBuffer cmd;
	VkViewport viewport;
	VkRect2D scissor;
};
struct GXVkRecDepthState {
	enum { kOp = 18 };
	VkCommandBuffer cmd;
	VkBool32 test, write;
	VkCompareOp compare;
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

// ---------------------------------------------------------------------------
// Compiled shaders, kept between runs
// ---------------------------------------------------------------------------
// Compiling GLSL takes long enough on the headset to be felt as a hitch the
// first time a combination of render states is drawn. Each result is
// therefore kept, keyed by a hash of its source, in one file that is only
// ever added to, in the folder GXVK_CACHE_DIR names (the app's own cache
// folder: the XR boot sets it). Until that is set nothing is kept.
struct GXVkShaderCache {
	struct Record {
		uint32_t magic, words;
		uint64_t key, check;
	};
	static constexpr uint32_t kMagic = 0x53584747; // "GGXS"

	std::unordered_map<uint64_t, std::vector<uint32_t>> known;
	std::string path;
	bool loaded = false;
	unsigned compiled = 0, reused = 0;

	static uint64_t hash(const void *bytes, size_t count, uint64_t h = 1469598103934665603ull)
	{
		const uint8_t *at = (const uint8_t *)bytes;
		for (size_t i = 0; i < count; i++) h = (h ^ at[i]) * 1099511628211ull; // FNV-1a
		return h;
	}
	static uint64_t key(bool fragment, const std::string &source)
	{
		// Change the tag whenever the compiler's settings below change.
		static const char tag[] = "gxvk: glslang to SPIR-V 1.6 for Vulkan 1.3, #1";
		const uint8_t stage = fragment ? 1 : 0;
		return hash(source.data(), source.size(), hash(&stage, 1, hash(tag, sizeof(tag))));
	}
	static void write(FILE *file, uint64_t key, const std::vector<uint32_t> &spirv)
	{
		const Record record{kMagic, (uint32_t)spirv.size(), key, hash(spirv.data(), spirv.size() * 4)};
		fwrite(&record, sizeof(record), 1, file);
		fwrite(spirv.data(), 4, spirv.size(), file);
	}
	void load()
	{
		if (loaded) return;
		const char *folder = getenv("GXVK_CACHE_DIR");
		if (!folder || !*folder) return; // not known yet: ask again next time
		loaded = true;
		path = std::string(folder) + "/gxvk-shaders.bin";
		FILE *file = fopen(path.c_str(), "rb");
		if (!file) return;
		// A record that does not check out ends the reading: a run that was
		// killed while adding one leaves half a record at the end.
		long good = 0;
		Record record;
		while (fread(&record, sizeof(record), 1, file) == 1) {
			if (record.magic != kMagic || record.words == 0 || record.words >= (1u << 20)) break;
			std::vector<uint32_t> spirv(record.words);
			if (fread(spirv.data(), 4, record.words, file) != record.words ||
			    hash(spirv.data(), spirv.size() * 4) != record.check)
				break;
			known[record.key] = std::move(spirv);
			good = ftell(file);
		}
		fseek(file, 0, SEEK_END);
		const bool whole = good == ftell(file);
		fclose(file);
		if (!whole) {
			// Written again without the damage, so that what is added later can be read.
			file = fopen(path.c_str(), "wb");
			if (file) {
				for (const auto &each : known) write(file, each.first, each.second);
				fclose(file);
			}
		}
		gxvkLog("shader cache: %u compiled shaders read from %s%s", (unsigned)known.size(), path.c_str(),
		        whole ? "" : " (its damaged end was dropped)");
	}
	bool find(uint64_t key, std::vector<uint32_t> &spirv)
	{
		load();
		const auto found = known.find(key);
		if (found == known.end()) return false;
		spirv = found->second;
		reused++;
		return true;
	}
	void add(uint64_t key, const std::vector<uint32_t> &spirv)
	{
		compiled++;
		if (!loaded) return;
		known[key] = spirv;
		if (FILE *file = fopen(path.c_str(), "ab")) {
			write(file, key, spirv);
			fclose(file);
		}
	}
};
static GXVkShaderCache g_gxvkShaders;

// GLSL to SPIR-V. Returns false (after logging the compiler's message and the
// source) if the shader does not compile or this build has no compiler.
static bool gxvkCompileGLSL(bool fragment, const std::string &source, std::vector<uint32_t> &spirv)
{
#if defined(GXVK_GLSLANG)
	const uint64_t cacheKey = GXVkShaderCache::key(fragment, source);
	if (g_gxvkShaders.find(cacheKey, spirv)) return true;
	static const bool s_started = glslang_initialize_process() != 0;
	if (!s_started) return false;
	const glslang_stage_t stage = fragment ? GLSLANG_STAGE_FRAGMENT : GLSLANG_STAGE_VERTEX;
	glslang_input_t input{};
	input.language = GLSLANG_SOURCE_GLSL;
	input.stage = stage;
	input.client = GLSLANG_CLIENT_VULKAN;
	input.client_version = GLSLANG_TARGET_VULKAN_1_3;
	input.target_language = GLSLANG_TARGET_SPV;
	input.target_language_version = GLSLANG_TARGET_SPV_1_6;
	input.code = source.c_str();
	input.default_version = 450;
	input.default_profile = GLSLANG_NO_PROFILE;
	input.messages = GLSLANG_MSG_DEFAULT_BIT;
	input.resource = glslang_default_resource();

	// The drivers do their own optimising; the SPIR-V goes to them as generated.
	bool ok = false;
	std::string log;
	glslang_shader_t *shader = glslang_shader_create(&input);
	glslang_program_t *program = nullptr;
	if (!shader || !glslang_shader_preprocess(shader, &input) || !glslang_shader_parse(shader, &input)) {
		if (shader) log = glslang_shader_get_info_log(shader);
	} else {
		program = glslang_program_create();
		glslang_program_add_shader(program, shader);
		if (!glslang_program_link(program, GLSLANG_MSG_SPV_RULES_BIT | GLSLANG_MSG_VULKAN_RULES_BIT)) {
			log = glslang_program_get_info_log(program);
		} else {
			glslang_program_SPIRV_generate(program, stage);
			const size_t words = glslang_program_SPIRV_get_size(program);
			spirv.resize(words);
			if (words) glslang_program_SPIRV_get(program, spirv.data());
			ok = words != 0;
			if (!ok && glslang_program_SPIRV_get_messages(program)) log = glslang_program_SPIRV_get_messages(program);
		}
	}
	if (!ok) gxvkLog("shader compile FAILED:\n%s--- source ---\n%s", log.c_str(), source.c_str());
	if (ok) g_gxvkShaders.add(cacheKey, spirv);
	if (program) glslang_program_delete(program);
	if (shader) glslang_shader_delete(shader);
	return ok;
#else
	(void)fragment; (void)source; (void)spirv;
	static bool s_said = false;
	if (!s_said) gxvkLog("this build has no GLSL compiler (GXVK_GLSLANG): nothing can be drawn");
	s_said = true;
	return false;
#endif
}

#include "vk_probe.cpp" // debug.gxvk.probe: can a small job overtake a long one on this GPU?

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
	void setRenderTarget(WebGLDevice *dev, WebGLTexture *tex) override;
	void readbackRenderTarget(WebGLTexture *tex) override;
	void debugSampleRenderTarget(WebGLTexture *, const char *) override {}
	void releaseTexture(GLTextureState &state) override
	{
		// As with buffers: recorded commands may still sample it.
		GXVkTexture *texture = (GXVkTexture *)state.backend;
		if (texture && texture == m_target) {
			// Released while still the render target: later draws go to the backbuffer.
			endPass();
			m_target = nullptr;
			m_bound.dynamicValid = false;
		}
		if (texture) m_retiredTextures.push_back(texture);
		state.backend = nullptr;
		state.name = state.fbo = 0;
	}
	void releaseBuffer(GLBufferState &state) override
	{
		// Commands already recorded may still read it: destroyed after the next submit.
		if (state.backend) m_retired.push_back((GXVkBuffer *)state.backend);
		state.backend = nullptr;
		state.name = 0;
	}

	void beginXRFrame(bool split, bool elideOrdinaryWorld) override;
	void requireXRFullWorld() override { m_xrElision.requireFullWorld(); }
	unsigned xrOrdinarySkipped() const override { return m_xrElision.publishedSkipped; }
	bool beginXRUI(bool elideWorldCopy) override;
	bool xrSplitReady() const override { return m_xrSplitReady; }
	// The images as names for gxvk_HostDraw (gxvk_host.h); 0 while one is not
	// valid. Only a host with a Vulkan session can use them: an OpenGL ES host
	// would take them for GL texture names, and it is never given this backend.
	GXImageHandle imageHandle(GXImage which, int eye) const override
	{
		if (!xrImage(which, eye, nullptr)) return 0;
		switch (which) {
		case GXImage::Composed: return GXVK_HOST_IMAGE_COMPOSED;
		case GXImage::World: return GXVK_HOST_IMAGE_WORLD;
		case GXImage::UI: return GXVK_HOST_IMAGE_UI;
		case GXImage::Stereo: return GXVK_HOST_IMAGE_STEREO;
		}
		return 0;
	}
	// The shroud folded into the base draw: the engine names the texture and
	// its world-to-UV mapping once per scene, then marks the draws to fold.
	void setShroudTexture(WebGLTexture *tex, const float *worldToUV) override
	{
		pollShroudMarker();
		if (tex != m_shroudTexture) {
			if (tex) tex->AddRef();
			if (m_shroudTexture) m_shroudTexture->Release();
			m_shroudTexture = tex;
			m_last.valid = false;
		}
		if (worldToUV) memcpy(m_shroudST, worldToUV, sizeof(m_shroudST));
	}
	void setShroudFold(bool active) override { m_shroudFold = active; }
	bool shroudFoldAvailable() override { return !m_shroudFoldDisabled; }
	// The terrain's shroud pass folded into its other draws (HeightMap.cpp):
	// only with a shroud texture to fold, or the terrain would go without.
	bool terrainShroudFold() override { return m_terrainFold > 0 && !m_shroudFoldDisabled && m_shroudTexture; }
	void configureXRMultiview(void *(*)(const char *)) override {}
	// The stereo world pass: from begin to end, every world draw is recorded
	// a second time for the two eyes. Here that is always one pass over a
	// two-layer image (multiview), whichever arrangement the caller asks for.
	bool beginXRStereo(int width, int height, const float *leftClip, const float *rightClip, const float *board,
	                   float aspect, const float *camera, bool atlas, bool multiview) override;
	void endXRStereo() override;
	bool xrStereoMultiview() const override { return m_eyeColor.image != VK_NULL_HANDLE; }
	bool xrStereoAtlas() const override { return false; }
	bool dumpXRStereo(const char *prefix) override;
	// The stereo-pass switches belong to the OpenGL ES backend's own paths
	// (which framebuffer stays bound, when uniforms are sent); nothing here
	// has an equivalent to switch.
	void setXRPerf(unsigned) override {}
	unsigned long long drawTotal() const override { return m_drawTotal; }
	void setXREyeAxes(const float *xy4) override
	{
		for (int i = 0; i < 4; i++) m_eyeAxes[i] = xy4 && std::isfinite(xy4[i]) ? std::max(-0.9f, std::min(0.9f, xy4[i])) : 0.0f;
	}
	// The backend's own draws into the eye images, after the world is in them.
	void drawXRDecorations(const float *vertices, int count) override;
	void drawXRHandShadow(const float *xyz, int count, const float *capA, const float *capB, int capCount, float metre,
	                      float strength) override;
	// Nothing shares this backend's state, so there is nothing to forget.
	void invalidateCachedGLState() override {}

	// ---- Test rig and diagnostics ----------------------------------------
	// The finished backbuffer as tightly packed RGBA8, top row first.
	bool readBackbuffer(std::vector<uint8_t> &rgba, int &width, int &height);
	// The finished backbuffer as gxvk_capture.ppm in the app's own files folder.
	void writeCapture();
	// One of the images the XR host is given, as RGBA8, top row first. False
	// if that image is not available now (the same rule the host will see).
	bool readXRImage(GXImage which, int eye, std::vector<uint8_t> &rgba, int &width, int &height);
	unsigned notYetCalls() const { return m_notYetCalls; }
	unsigned gpuWaits() const { return m_waitsEver; }
	// <name>.ppm in the app's own files folder. Needs no device.
	void writePPM(const char *name, const std::vector<uint8_t> &rgba, int width, int height);
	// How many allocations of device memory are held (for the rig).
	unsigned memoryAllocations() const
	{
		unsigned count = 0;
		for (const MemoryBlock &block : m_memoryBlocks) count += block.memory != VK_NULL_HANDLE;
		return count;
	}

	// ---- The XR host (gxvk_host.h, vk_host.cpp) ----------------------------
	bool createDeviceNow(const GXVkDeviceHooks *hooks, GXVkDeviceInfo *info);
	unsigned hostProgram(const char *vertex, const char *fragment, const int *attributeFloats, int attributeCount);
	unsigned hostTexture(unsigned name, int width, int height, const unsigned char *rgba, bool mipmaps);
	void hostDeleteTexture(unsigned name);
	unsigned hostMesh(unsigned name, const void *vertices, int vertexBytes, const uint32_t *indices, int indexCount);
	void hostDeleteMesh(unsigned name);
	bool hostBeginEye(VkImage image, VkFormat format, int width, int height, const float *clear);
	// ---- The display thread (gxvk_host.h, vk_display.cpp) -------------------
	int displayMode() const { return m_present; }
	void displayPublish(void *payload, void (*release)(void *));
	void *displayAcquire(unsigned *serial);
	bool displayBegin();
	bool displayBeginEye(VkImage image, VkFormat format, int width, int height, const float *clear);
	void displayDraw(const GXVkHostDraw &draw);
	void displayClearDepth();
	void displayEndEye();
	bool displaySubmit();
	void displayRest();
	void displayIdle();
	int displayWaitEyes(int microseconds);
	void displayAfterFrame();
	void displayGateStats(unsigned *out);
	void displayWarmTest(unsigned *out, bool wait);
	void displayWarmTestBusy(bool busy) { m_warmTestBusy.store(busy); }
	void displayForgetImages();
	bool displayReadEye(VkImage image, std::vector<uint8_t> &rgba, int &width, int &height);
	void queueLock() { m_gate.lock(); }
	void queueUnlock() { m_gate.unlock(); }
	void hostDraw(const GXVkHostDraw &draw);
	void hostClearDepth();
	bool hostEndEye();
	void hostForgetImages();
	VkImage testEyeImage(VkFormat format, int width, int height);
	bool readEyeImage(VkImage image, std::vector<uint8_t> &rgba, int &width, int &height);
	unsigned programCount() const { return (unsigned)m_programs.size(); }
	unsigned pipelineCount() const { return (unsigned)m_pipelines.size(); }

	// ---- Pipelines the driver has compiled, kept between runs ----
	// Making a pipeline is where the driver compiles shaders for the GPU, and
	// on the headset that is long enough to be felt the first time a
	// combination of states is drawn. The driver's own cache of that work is
	// written beside the compiled shaders (GXVK_CACHE_DIR) and handed back to
	// it in the next run. The driver checks that the data is its own (GPU and
	// driver version) and ignores it otherwise.
	VkPipelineCache pipelineCache()
	{
		if (!m_pipelineCache) {
			VkPipelineCacheCreateInfo info{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
			if (!gxvkOk(vkCreatePipelineCache(m_device, &info, nullptr, &m_pipelineCache), "vkCreatePipelineCache"))
				m_pipelineCache = VK_NULL_HANDLE; // pipelines are made without one
		}
		// The folder may be named after the first pipelines are made (the XR
		// host draws before the game boots): what the file holds is then added.
		if (m_pipelineCache && m_pipelineCachePath.empty()) {
			const char *folder = getenv("GXVK_CACHE_DIR");
			if (folder && *folder) {
				m_pipelineCachePath = std::string(folder) + "/gxvk-pipelines.bin";
				std::vector<uint8_t> data;
				if (FILE *file = fopen(m_pipelineCachePath.c_str(), "rb")) {
					fseek(file, 0, SEEK_END);
					const long size = ftell(file);
					fseek(file, 0, SEEK_SET);
					if (size > 0 && size < (64 << 20)) {
						data.resize((size_t)size);
						if (fread(data.data(), 1, data.size(), file) != data.size()) data.clear();
					}
					fclose(file);
				}
				if (!data.empty()) {
					VkPipelineCacheCreateInfo info{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
					info.initialDataSize = data.size();
					info.pInitialData = data.data();
					VkPipelineCache kept = VK_NULL_HANDLE;
					if (vkCreatePipelineCache(m_device, &info, nullptr, &kept) == VK_SUCCESS && kept) {
						if (vkMergePipelineCaches(m_device, m_pipelineCache, 1, &kept) == VK_SUCCESS) m_pipelineCacheRead = data.size();
						vkDestroyPipelineCache(m_device, kept, nullptr);
					}
				}
				gxvkLog("pipeline cache: %u KB read from %s", (unsigned)(m_pipelineCacheRead >> 10), m_pipelineCachePath.c_str());
			}
		}
		return m_pipelineCache;
	}
	// Writes the driver's cache out. Returns the bytes written, 0 if none.
	size_t savePipelineCache()
	{
		m_pipelinesSaved = m_pipelinesMade;
		m_pipelineSaveFrame = m_frame;
		if (!m_pipelineCache || m_pipelineCachePath.empty()) return 0;
		size_t size = 0;
		if (vkGetPipelineCacheData(m_device, m_pipelineCache, &size, nullptr) != VK_SUCCESS || size == 0) return 0;
		std::vector<uint8_t> data(size);
		if (vkGetPipelineCacheData(m_device, m_pipelineCache, &size, data.data()) != VK_SUCCESS || size == 0) return 0;
		// Written beside it and moved into place, so a run killed in the middle leaves the file before.
		const std::string part = m_pipelineCachePath + ".part";
		FILE *file = fopen(part.c_str(), "wb");
		if (!file) return 0;
		bool ok = fwrite(data.data(), 1, size, file) == size;
		ok = fclose(file) == 0 && ok;
#if defined(_WIN32)
		if (ok) remove(m_pipelineCachePath.c_str()); // rename does not replace a file there
#endif
		if (!ok || rename(part.c_str(), m_pipelineCachePath.c_str()) != 0) {
			remove(part.c_str());
			return 0;
		}
		return size;
	}
	// For the rig: the cache as a new run would find it.
	void forgetPipelineCache()
	{
		if (m_pipelineCache) vkDestroyPipelineCache(m_device, m_pipelineCache, nullptr);
		m_pipelineCache = VK_NULL_HANDLE;
		m_pipelineCachePath.clear();
		m_pipelineCacheRead = 0;
	}
	size_t pipelineCacheRead() const { return m_pipelineCacheRead; }
	unsigned pipelinesMade() const { return m_pipelinesMade; }
	unsigned drawCount() const { return m_draws; }
	// The recording thread as the scheduler knows it (0: there is none, or it
	// has no such name here), and what debug.gxvk.thread was set to.
	unsigned recorderThread(int *setting) const
	{
		if (setting) *setting = m_threadSetting;
		return m_recorderThread.load();
	}

private:
	GXVkPipeline() = default;

	bool createInstance();
	bool pickPhysicalDevice();
	bool createDevice();
	// Which of the images the host may be given is valid now, and for the
	// stereo image which layer is that eye's. One rule for imageHandle and
	// readXRImage.
	const GXVkImage *xrImage(GXImage which, int eye, uint32_t *layer) const;
	bool createBackbuffer(uint32_t width, uint32_t height);
	void destroyBackbuffer();
	bool createImage(GXVkImage &out, uint32_t width, uint32_t height, VkFormat format,
	                 VkImageUsageFlags usage, VkImageAspectFlags aspect, uint32_t levels = 1,
	                 const VkComponentMapping *swizzle = nullptr, uint32_t layers = 1);

	// Textures.
	bool beginUpload(); // start recording the upload command buffer if it is not open
	uint8_t *stagingAlloc(VkDeviceSize bytes, VkBuffer *buffer, VkDeviceSize *offset);
	GXVkTexture *ensureTexture(WebGLTexture *texture, bool asTarget = false);
	bool uploadTexture(WebGLTexture *texture, GXVkTexture *target);
	void destroyTexture(GXVkTexture &texture);
	// Render targets.
	GXVkImage &targetColor() { return m_target ? m_target->image : m_backColor; }
	GXVkImage *targetDepth();
	// Copies level 0 of a colour image out as it is stored, top row first.
	bool readImage(GXVkImage &image, std::vector<uint8_t> &bytes, uint32_t layer = 0);
	VkSampler getSampler(WebGLDevice *dev, unsigned stage, bool hasMips);
	bool formatSupports(VkFormat format, VkFormatFeatureFlags features) const;
	void destroyImage(GXVkImage &image);
	bool findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags wanted, uint32_t &index) const;
	// Device memory comes from the driver in blocks, and images and buffers
	// get pieces of them (gx_vk_memory.h says why). Images and buffers never
	// share a block; anything large gets memory of its own.
	struct MemoryBlock {
		VkDeviceMemory memory = VK_NULL_HANDLE; // null: an unused slot
		uint32_t type = 0;
		bool mapped = false;    // buffers: the whole block stays mapped
		bool dedicated = false; // made for one image or buffer
		uint8_t *base = nullptr;
		GXVkFreeSpace space;
	};
	static constexpr VkDeviceSize kImageBlock = 64ull << 20, kBufferBlock = 32ull << 20;
	bool newMemoryBlock(VkDeviceSize size, uint32_t type, bool mapped, bool dedicated, uint32_t &index);
	bool allocateMemory(const VkMemoryRequirements &need, VkMemoryPropertyFlags wanted, GXVkMemory &out, const char *what);
	void releaseMemory(GXVkMemory &memory);
	std::vector<MemoryBlock> m_memoryBlocks;
	VkFormat pickDepthStencilFormat() const;

	bool beginCommands();          // start recording this frame's command buffer if it is not open
	bool submit();                 // end the pass and the buffers and hand them to the GPU, without waiting
	bool waitForGpu();             // block until the GPU is done with everything handed over
	bool submitAndWait();          // both: to read a result back, or before destroying what commands may name
	void settleIfDue();            // the frame boundary, taken by the first thing the next frame records or writes
	bool frameBoundary();          // hand over what is recorded and start the next generation
	void nextGeneration();
	void openGeneration(bool otherHalf);
	bool finishOldest();
	VkCommandBuffer freshCommands(bool upload);
	VkFence freshFence();
	void beginPass();              // open a rendering pass on the current target, keeping its contents
	void endPass();
	// again: the image is used the same way as before, by commands that must
	// not start until the earlier ones are done with it (two eyes drawn into
	// one depth buffer by submissions nothing waits between).
	void transition(VkCommandBuffer cmd, GXVkImage &image, VkImageLayout to, bool again = false);
	void transition(GXVkImage &image, VkImageLayout to) { transition(m_cmd, image, to); }
	// The eyes' pass, in its own command buffer (see m_eyeCmd).
	bool beginEyePass();
	void endEyePass();
	void destroyEyes();

	// ---- The recording thread ---------------------------------------------
	// debug.gxvk.thread (GXVK_THREAD elsewhere). At 0 the driver's call for
	// every command of the frame's command buffer and of the eyes' is made
	// on the thread that asks for it, the game's. Above 0 a second thread
	// makes those calls: the game's thread notes each command down
	// (record) and goes on to work out the next draw while the driver is
	// still busy with this one. The driver is given the same calls in the
	// same order either way (play).
	//
	// What a driver must never be given is two threads at one command buffer,
	// or at the pool its buffers come from. So everything else that touches
	// them (beginning, ending and resetting a buffer, taking one from the
	// pool, the few commands that have no item) first waits until the thread
	// has caught up (caughtUp); from there until the next command is noted
	// down the thread only looks for work. The upload commands have a pool of
	// their own and stay with the game's thread.
	//
	//   1  the thread is named to the headset's runtime as a renderer's helper
	//   2  it is left to the system's scheduler (the default since build 31:
	//      on the Quest 3 a match with seven computer players went from 36
	//      to 46 frames a second, a quiet one lost nothing, and naming the
	//      thread, 1 and 3, did no better)
	//   3  it is named as the renderer, and the game's thread as the application
	GXItemStream *m_stream = nullptr; // null: no recording thread
	int m_threadSetting = 0;
	std::atomic<unsigned> m_recorderThread{0}; // as the scheduler knows it (gettid), where there is such a thing
	std::atomic<bool> m_recorderStarted{false};
	void startRecorder();
	void caughtUp()
	{
		if (m_stream) m_stream->drain();
	}
	// For a command that has no item: the buffer, once it is this thread's.
	VkCommandBuffer direct(VkCommandBuffer cmd)
	{
		caughtUp();
		return cmd;
	}
	// commit: false while more of the same draw follows. Whatever is noted
	// down is handed over at the latest by the draw's own command.
	template<class Item> void record(const Item &item, bool commit = true)
	{
		if (!m_stream || item.cmd == m_uploadCmd) {
			play(item);
			return;
		}
		memcpy(m_stream->put(Item::kOp, (uint32_t)((sizeof(Item) + 7) / 8)), &item, sizeof(Item));
		if (commit) m_stream->commit();
	}
	void recordConstants(VkCommandBuffer cmd, VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t offset,
	                     uint32_t size, const void *data);
	void replay(uint32_t op, const uint64_t *words); // the recording thread's side
	void play(const GXVkRecBindPipeline &r) { vkCmdBindPipeline(r.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, r.pipeline); }
	void play(const GXVkRecDynamic &r) { emitDynamicState(r.cmd, r.state, r.target); }
	void play(const GXVkRecDepthBias &r)
	{
		vkCmdSetDepthBiasEnable(r.cmd, VK_TRUE);
		vkCmdSetDepthBias(r.cmd, r.constant, r.clamp, r.slope);
	}
	void play(const GXVkRecBlocks &r)
	{
		vkCmdBindDescriptorSets(r.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_layout, 0, 1, &m_blockSet, 4, r.offsets);
	}
	void play(const GXVkRecTexture &r)
	{
		const VkDescriptorImageInfo image{r.sampler, r.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
		VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
		write.dstBinding = r.binding;
		write.descriptorCount = 1;
		write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		write.pImageInfo = &image;
		m_pushDescriptorSet(r.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, r.layout, r.set, 1, &write);
	}
	void play(const GXVkRecVertexBuffer &r) { vkCmdBindVertexBuffers(r.cmd, 0, 1, &r.buffer, &r.offset); }
	void play(const GXVkRecIndexBuffer &r) { vkCmdBindIndexBuffer(r.cmd, r.buffer, r.offset, r.type); }
	void play(const GXVkRecDraw &r) { vkCmdDraw(r.cmd, r.count, 1, r.first, 0); }
	void play(const GXVkRecDrawIndexed &r) { vkCmdDrawIndexed(r.cmd, r.count, 1, r.first, r.baseVertex, 0); }
	void play(const GXVkRecVertexInput &r)
	{
		VkVertexInputBindingDescription2EXT binding{VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT};
		binding.stride = r.stride;
		binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
		binding.divisor = 1;
		VkVertexInputAttributeDescription2EXT attributes[6];
		for (uint32_t i = 0; i < r.count; i++) {
			attributes[i] = VkVertexInputAttributeDescription2EXT{VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT};
			attributes[i].location = r.parts[i].location;
			attributes[i].format = r.parts[i].format;
			attributes[i].offset = r.parts[i].offset;
		}
		m_setVertexInput(r.cmd, 1, &binding, r.count, attributes);
	}
	void play(const GXVkRecBeginRendering &r)
	{
		VkRenderingInfo info{VK_STRUCTURE_TYPE_RENDERING_INFO};
		info.renderArea = r.area;
		info.layerCount = r.layers;
		info.viewMask = r.viewMask;
		info.colorAttachmentCount = r.colorCount;
		info.pColorAttachments = r.colors;
		info.pDepthAttachment = &r.depth;
		info.pStencilAttachment = &r.stencil;
		VkRenderingFragmentDensityMapAttachmentInfoEXT density{VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_DENSITY_MAP_ATTACHMENT_INFO_EXT};
		VkRenderingFragmentShadingRateAttachmentInfoKHR rate{VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR};
		if (r.rate == 1) {
			density.imageView = r.rateView;
			density.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
			info.pNext = &density;
		} else if (r.rate == 2) {
			rate.imageView = r.rateView;
			rate.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
			rate.shadingRateAttachmentTexelSize = r.rateTexel;
			info.pNext = &rate;
		}
		vkCmdBeginRendering(r.cmd, &info);
	}
	void play(const GXVkRecEndRendering &r) { vkCmdEndRendering(r.cmd); }
	void play(const GXVkRecBarrier &r) { vkCmdPipelineBarrier(r.cmd, r.from, r.to, 0, 0, nullptr, 0, nullptr, 1, &r.barrier); }
	void play(const GXVkRecClear &r) { vkCmdClearAttachments(r.cmd, r.count, r.attachments, 1, &r.rect); }
	void play(const GXVkRecCopyImage &r)
	{
		vkCmdCopyImage(r.cmd, r.from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, r.to, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
		               &r.region);
	}
	void play(const GXVkRecViewport &r)
	{
		vkCmdSetViewport(r.cmd, 0, 1, &r.viewport);
		vkCmdSetScissor(r.cmd, 0, 1, &r.scissor);
	}
	void play(const GXVkRecDepthState &r)
	{
		vkCmdSetDepthTestEnable(r.cmd, r.test);
		vkCmdSetDepthWriteEnable(r.cmd, r.write);
		vkCmdSetDepthCompareOp(r.cmd, r.compare);
	}
	// The stream's counts as of the last statistics line.
	struct StreamSeen {
		uint64_t items = 0, busyNanos = 0, drains = 0, drainNanos = 0, wakes = 0, fullWaits = 0;
	} m_streamSeen;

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
	struct Bound;
	VkPipeline getPipeline(WebGLDevice *dev, GXVkProgram *program, unsigned primType, unsigned fvf, unsigned stride,
	                       bool eyes = false, bool eyeShadow = false);
	VkPipeline buildPipeline(VkShaderModule vs, VkShaderModule fs, unsigned topologyClass,
	                         const VkPipelineColorBlendAttachmentState &blend, uint32_t colorCount,
	                         const VkFormat *colorFormats, uint32_t viewMask,
	                         const VkPipelineVertexInputStateCreateInfo *vertexInput = nullptr);
	void applyDynamicState(WebGLDevice *dev, unsigned primType, VkCommandBuffer cmd, Bound &bound, bool eyes,
	                       bool eyeShadow);
	void emitDynamicState(VkCommandBuffer cmd, const GXVkDynamicState &state, VkExtent2D target);
	VkPipeline eyeOverlayPipeline(VkPipeline &cached, bool &failed, const char *name, const std::string &vertex,
	                              const std::string &fragment, const VkPipelineColorBlendAttachmentState &blend);
	void drawEyeOverlay(VkPipeline pipeline, const float *vertices, uint32_t count, uint32_t floatsPerVertex,
	                    bool depthWrite, bool pulledForward, const struct GXVkHandBlock *hand = nullptr);
	void updateBlocks(WebGLDevice *dev, const gxff::ProgramDesc &desc); // into the streaming buffer, if changed
	void bindBlocks(VkCommandBuffer cmd, Bound &bound);
	void applyVertexInput(const gxff::FVFLayout &layout, unsigned fvf, unsigned stride, VkCommandBuffer cmd, Bound &bound);
	void recordDraw(WebGLDevice *dev, VkCommandBuffer cmd, Bound &bound, const gxff::ProgramDesc &desc,
	                VkPipeline pipeline, const GXVkDraw &draw, bool eyes, bool eyeShadow);
	void drawCommon(WebGLDevice *dev, unsigned primType, unsigned primCount, unsigned fvf, unsigned stride,
	                VkBuffer vertexBuffer, VkDeviceSize vertexOffset, VkBuffer indexBuffer, VkDeviceSize indexOffset,
	                unsigned indexFormat, unsigned first, int baseVertex);

	void notYet(const char *what)
	{
		if (m_notYetCalls++ < 16) gxvkLog("not implemented yet: %s", what);
	}

	// Same switch as the GLES backend, for comparing the two shroud paths: a
	// file named gx_shroud_twopass.txt in the game's working directory turns
	// the fold off. Looked for once every 60 scenes.
	void pollShroudMarker()
	{
		if ((m_shroudMarkerPoll++ % 60) != 0) return;
		FILE *marker = fopen("gx_shroud_twopass.txt", "r");
		const bool disabled = marker != nullptr;
		if (marker) fclose(marker);
		if (disabled != m_shroudFoldDisabled || m_shroudMarkerPoll == 1)
			gxvkLog("shroud %s", disabled ? "two-pass (marker)" : "single-pass fold");
		m_shroudFoldDisabled = disabled;
	}

	WebGLTexture *m_shroudTexture = nullptr; // holds a reference
	float m_shroudST[4] = {0, 0, 0, 0};      // scale xy, offset zw
	bool m_shroudFold = false, m_shroudFoldDisabled = false;
	unsigned m_shroudMarkerPoll = 0;
	// debug.gxvk.terrainfold: the terrain is drawn without its last pass, the
	// shroud multiplied over all of it again (82 thousand triangles of 378
	// thousand in a frame of a skirmish at the widest zoom, build 40); the
	// shroud is folded into the draws before it instead. Off unless asked for.
	int m_terrainFold = 0;
	// debug.gxvk.skippass, for measuring what the terrain's passes cost: its
	// blended draws are left out, 1: those that multiply by the picture
	// (cloud shadows), 2: those that multiply the picture by their colour (the
	// shroud pass, a road's second pass), 4: the others that write depth (the
	// pass of the blend tiles; a bridge's too, not the three-way tiles).
	int m_skipPass = 0;
	VkSampler m_shroudSampler = VK_NULL_HANDLE;

	bool m_ready = false;
	// The instance and device exist. They may be made ahead of everything
	// else (createDeviceNow), by whoever m_hooks names.
	bool m_deviceReady = false;
	GXVkDeviceHooks m_hooks{};
	float m_anisotropy = 1.0f; // the most the device filters with; 1 = not at all
	unsigned m_notYetCalls = 0;
	unsigned m_frame = 0;
	unsigned m_draws = 0;
	unsigned long long m_drawTotal = 0; // the same count, for readers outside (drawTotal)
	unsigned m_statsFrame = 0, m_statsDraws = 0; // as of the last statistics line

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
	// In parts of kRingHalf, one more than m_flightDepth (two, the halves,
	// unless in display mode): a generation fills one while the GPU may still
	// read the others (see m_flights).
	VkDeviceSize m_ringHead = 0, m_ringBase = 0;
	static constexpr VkDeviceSize kRingSize = 16u << 20, kRingHalf = kRingSize / 2;

	std::unordered_map<uint64_t, GXVkProgram *> m_programs;
	std::unordered_map<uint64_t, VkPipeline> m_pipelines;
	VkPipelineCache m_pipelineCache = VK_NULL_HANDLE;
	std::string m_pipelineCachePath; // empty until the folder is known
	size_t m_pipelineCacheRead = 0;
	unsigned m_pipelinesMade = 0, m_pipelinesSaved = 0, m_pipelineSaveFrame = 0;
	std::vector<GXVkBuffer *> m_retired;
	std::vector<GXVkTexture *> m_retiredTextures;
	// The generation: one frame's worth of commands, from one frame boundary
	// (settleIfDue) to the next. A frame is handed to the GPU in several
	// submissions (the game's commands at present, then each eye the host
	// draws) and none of them is waited for there. Two generations may be with
	// the GPU or on their way: the one being recorded and the one before it.
	// At a boundary the backend waits for the one before THAT, which has
	// nearly always finished long ago, so the game's thread does not stop for
	// the GPU at all unless the GPU is more than a frame behind.
	//
	// In display mode there may be three (m_flightDepth 2): a frame's commands
	// are held back there for the display thread's eyes, up to a refresh, and
	// with two the game's thread stood waiting for a frame that had not even
	// begun on the GPU (heavy match, build 38: 0.9 ms a frame against 0.4 with
	// the switch off).
	//
	// What follows from it:
	//  - A buffer or texture whose usedSubmit is above m_doneSerial may still
	//    be read by commands that are recorded or running. Buffer bytes are
	//    written straight into mapped memory, so such a buffer gets fresh
	//    storage for any write that is not a NOOVERWRITE append (ensureBuffer).
	//  - Texture uploads are commands themselves and run in the order they are
	//    handed over, so a texture is only replaced when draws of the very
	//    submission being recorded sample it (usedSubmission): the uploads of
	//    a submission run ahead of its draws.
	//  - Each generation has its own part of the streaming buffer and its own
	//    staging chunks, and what it retires is destroyed when the GPU has
	//    finished it.
	unsigned m_submitSerial = 1;
	unsigned m_doneSerial = 0;       // every generation up to this one is finished on the GPU
	unsigned m_submissionSerial = 1; // counts submit(): see GXVkTexture::usedSubmission

	struct Submission {
		VkFence fence = VK_NULL_HANDLE;
		VkCommandBuffer buffers[3]{};
		uint32_t count = 0;
		uint32_t uploads = 0; // bit i: buffers[i] is one of the upload pool's
		uint64_t serial = 0;  // display mode: its place in the order the game handed things over
		bool present = false; // display mode: it is a Present's (a whole frame's picture)
	};
	std::vector<Submission> m_inFlight; // the generation being recorded: what it has handed over so far
	// A generation before, as it was left at its boundary.
	struct Flight {
		unsigned serial = 0; // its m_submitSerial
		std::vector<Submission> submissions;
		std::vector<GXVkBuffer *> retired;
		std::vector<GXVkTexture *> retiredTextures;
		std::vector<GXVkBuffer *> staging;
	};
	// Those that may still be with the GPU, oldest first: m_flightDepth at most.
	// (debug.gxvk.flights; 1 unless in display mode, where it is 2.)
	std::vector<Flight> m_flights;
	size_t m_flightDepth = 1;
	bool finish(std::vector<Submission> &submissions);
	void release(std::vector<GXVkBuffer *> &retired, std::vector<GXVkTexture *> &retiredTextures, std::vector<GXVkBuffer *> &staging);
	std::vector<VkCommandBuffer> m_freeCommands, m_freeUploadCommands; // by pool
	std::vector<VkFence> m_freeFences;
	static constexpr size_t kMostInFlight = 16;
	bool m_settleDue = false;
	// While the host starts a recording of its own: it draws what the game
	// has just handed over, so the wait is not taken there.
	bool m_hostRecording = false;
	unsigned m_hostEyesInFlight = 0;
	uint64_t m_waitNanos = 0; // spent in waitForGpu since the last statistics line
	unsigned m_waits = 0;
	unsigned m_waitsEver = 0;
	// Where a frame's time goes in the backend, measured on one frame in eight.
	bool m_sampling = false;
	unsigned m_sampledFrames = 0;
	uint64_t m_nsDraws = 0, m_nsUploads = 0, m_nsPresent = 0;
	unsigned m_buffersReplaced = 0, m_texturesReplaced = 0;
	uint64_t m_bufferBytesCopied = 0;
	// What the last draw was worked out to, and everything it was worked out
	// from. Most draws follow one that differs only in its world matrix and
	// its buffers (the parts of a model, the tiles of the terrain): they take
	// this over instead of describing the shader and finding the textures,
	// samplers, program and pipeline again. Anything else different, on the
	// device's side (drawStateSerial) or here, and the draw goes the long way.
	struct LastDraw {
		bool valid = false;
		const void *device = nullptr;
		uint64_t stateSerial = 0;
		uint32_t generation = 0, submission = 0;
		unsigned fvf = 0, strideAsked = 0, stride = 0, primType = 0;
		int category = 0;
		const GXVkTexture *target = nullptr;
		const WebGLTexture *shroudTexture = nullptr;
		bool xrUI = false, stereoActive = false, shroudFold = false;
		gxff::ProgramDesc desc, eyeDesc;
		WebGLTexture *sources[3] = {nullptr, nullptr, nullptr};
		GXVkTexture *textures[3] = {nullptr, nullptr, nullptr};
		VkSampler samplers[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
		bool stereoDraw = false, shadow = false, flatFound = false;
		VkPipeline pipeline = VK_NULL_HANDLE, eyePipeline = VK_NULL_HANDLE;
	} m_last;
	unsigned m_texturesFilled = 0;
	uint64_t m_textureBytesFilled = 0; // level 0 only
	// One frame in 64 has its draws timed part by part (GXVkLaps).
	enum { kLapDescribe, kLapTextures, kLapBlocks, kLapLookup, kLapCommands, kLapReuse, kLapCount };
	bool m_detail = false;
	uint64_t m_nsLaps[kLapCount] = {}, m_nsDetail = 0;
	unsigned m_detailDraws = 0;
	// How many commands of each kind the draws took since the last statistics
	// line: what a draw costs is mostly how many of these it needs.
	struct Ops {
		unsigned recorded = 0, pipelines = 0, dynamic = 0, blocks = 0, scenes = 0, objects = 0, textures = 0, worlds = 0,
		         shrouds = 0, vertexBuffers = 0, indexBuffers = 0, reused = 0, draws = 0;
		unsigned passes = 0, loads = 0, depthLoads = 0, eyePasses = 0, eyeDepthLost = 0; // rendering passes begun; how many read colour, or depth or stencil, back first
	} m_ops;
	VkDeviceSize m_ringLast = 0; // what the stretch before this one used of it (see m_eyeDepthKept)
	VkDeviceSize m_ringMost = 0; // the most of the streaming buffer used between two waits, since the last statistics line
	bool m_hostDrawDropped = false;

	// Texture uploads are recorded apart from the draws and submitted ahead
	// of them, so an upload in the middle of a frame never splits a pass.
	VkCommandBuffer m_uploadCmd = VK_NULL_HANDLE;
	bool m_uploading = false;
	std::vector<GXVkBuffer *> m_staging; // texel data on its way to images: this generation's chunks
	GXVkBuffer *m_stagingSpare = nullptr; // one chunk of the ordinary size that no generation is using
	VkDeviceSize m_stagingHead = 0;
	static constexpr VkDeviceSize kStagingChunk = 8u << 20;
	std::unordered_map<uint32_t, VkSampler> m_samplers;

	// The uniform blocks as the next draw wants them. Fields a program does
	// not read keep their last value, so they never cause an upload.
	gxff::SceneBlock m_scene{};
	gxff::ObjectBlock m_object{};

	gxff::StereoBlock m_stereo{};

	// The blocks as last written to the streaming buffer, and where. Forgotten
	// at every submit, which empties that buffer.
	struct Blocks {
		bool sceneValid = false, objectValid = false, stereoValid = false;
		uint32_t sceneAt = 0, objectAt = 0, stereoAt = 0;
		uint32_t handAt = 0; // the hand shadow's block, written when one is drawn
		gxff::SceneBlock scene;
		gxff::ObjectBlock object;
	} m_blocks;

	// What a command buffer being recorded has bound. Forgotten whenever a new
	// one begins. One for the frame's commands, one for the eyes'.
	struct Bound {
		bool dynamicValid = false;
		GXVkDynamicState dynamic{};
		// What the dynamic state was last worked out from: with all of it
		// unchanged the state is too (applyDynamicState).
		const void *dynamicDevice = nullptr;
		uint64_t dynamicSerial = 0;
		unsigned dynamicTopology = 0, dynamicEyes = ~0u;
		const void *dynamicTarget = nullptr;
		VkPipeline pipeline = VK_NULL_HANDLE;
		uint64_t vertexInput = ~0ull;
		VkBuffer vertexBuffer = VK_NULL_HANDLE, indexBuffer = VK_NULL_HANDLE;
		VkDeviceSize vertexOffset = 0, indexOffset = 0;
		VkIndexType indexType = VK_INDEX_TYPE_UINT16;
		VkImageView textureView[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
		VkSampler textureSampler[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
		bool blocksBound = false;
		uint32_t sceneAt = 0, objectAt = 0, stereoAt = 0, handAt = 0;
	} m_bound, m_eyeBound;

	VkInstance m_instance = VK_NULL_HANDLE;
	VkDebugUtilsMessengerEXT m_messenger = VK_NULL_HANDLE;
	VkPhysicalDevice m_physical = VK_NULL_HANDLE;
	VkPhysicalDeviceMemoryProperties m_memory{};
	VkDevice m_device = VK_NULL_HANDLE;
	uint32_t m_queueFamily = 0;
	VkQueue m_queue = VK_NULL_HANDLE;
	VkCommandPool m_pool = VK_NULL_HANDLE;       // the frame's command buffers and the eyes'
	VkCommandPool m_uploadPool = VK_NULL_HANDLE; // the upload command buffers
	VkCommandBuffer m_cmd = VK_NULL_HANDLE;
	bool m_recording = false;
	bool m_inPass = false;

	GXVkImage m_backColor;
	GXVkImage m_backDepth;

	// XR split: after beginXRUI every draw to the backbuffer also goes to
	// m_xrUILayer (second colour attachment), and m_xrWorld holds the frame as
	// it was just before the UI.
	bool uiPass() const { return m_xrUI && !m_target; }
	bool m_xrSplitRequested = false, m_xrUI = false, m_xrSplitReady = false, m_xrWorldValid = false;
	GXWorldElision m_xrElision;
	GXVkImage m_xrWorld, m_xrUILayer;

	// Stereo world pass. The eyes' draws go into a command buffer of their
	// own, as one pass that stays open while the frame's own passes come and
	// go: on a tile-based GPU every pass that is closed and reopened costs a
	// full store and reload of its images. It is submitted after the frame's
	// commands, so a texture the frame drew into is finished before an eye
	// draw samples it. Both eyes are the two layers of one image.
	bool m_multiview = false; // the device can do it
	VkCommandBuffer m_eyeCmd = VK_NULL_HANDLE;
	bool m_eyeRecording = false, m_eyeInPass = false;
	bool m_eyeClear = false; // the next pass on the eye images starts them empty
	GXVkImage m_eyeColor, m_eyeDepth;
	// Nothing reads the eyes' depth once their pass has ended, so it is not
	// written back to memory, unless the pass may have to be taken up again
	// within the frame: when the look at what the pass covered is due
	// (endXRStereo), when captures are on, when the frame before used more
	// than half of what the streaming buffer holds (a full buffer ends the
	// pass), and for a while after any frame in which it happened unforeseen.
	// Such an unforeseen pass starts from empty depth and is counted
	// (Ops::eyeDepthLost): it takes a frame that streams over twice what the
	// one before it did.
	bool m_eyeDepthKept = false;
	unsigned m_eyeKeepDepthFrames = 0, m_eyePassesThisFrame = 0;
	// Fixed foveation of the eye images (debug.gxvk.foveation, GXVK_FOVEATION
	// elsewhere): 0 none; 1 to 3 by density map, low to high (away from where
	// the eye looks straight ahead the image is drawn at a half, then a
	// quarter of its resolution each way); 11 to 13 the same pattern by
	// shading rate (only the shading is done less often there: edges of
	// triangles keep their resolution). The device is made with the one asked
	// for, if it has it. m_eyeRate holds the pattern, a layer for each eye.
	int m_foveation = 0;
	bool m_densityMap = false, m_shadingRate = false;
	VkExtent2D m_rateTexel{16, 16}; // image pixels to one texel of the pattern
	uint32_t m_rateLayers = 2;
	GXVkImage m_eyeRate;
	bool m_eyeRateValid = false, m_eyeRateTried = false; // tried: for this size and these axes
	float m_eyeAxes[4] = {0, 0, 0, 0}, m_eyeRateAxes[4] = {0, 0, 0, 0};
	bool buildEyeRate();
	// A clear of a whole target that arrives before its pass has begun is the
	// pass's way of starting, instead of reading the target back first.
	struct LoadClear {
		bool color = false, depth = false, stencil = false;
		VkClearColorValue colorValue{};
		float z = 1.0f;
		uint32_t stencilValue = 0;
	} m_loadClear;
	bool m_uiLayerClear = false; // the next pass starts the UI layer transparent
	bool m_xrStereoActive = false; // between beginXRStereo and endXRStereo
	bool m_xrStereoReady = false;  // the eye images hold this frame's world
	bool m_xrStereoSeen = false;   // beginXRStereo was called this frame
	// Whether the eye images have been seen to really hold something: read
	// back once, then trusted; while they do not, read again every 120 passes.
	bool m_xrStereoCoverage = false;
	unsigned m_xrStereoProbeWait = 0;
	unsigned m_xrStereoDraws = 0, m_xrStereoPasses = 0;
	int m_captureEvery = 0; // debug.gxvk.capture
	// The vertex layout of the game's draws is part of each pipeline. It used
	// to be set while drawing (VK_EXT_vertex_input_dynamic_state), and on the
	// Quest 3's driver that drew colours and texture coordinates from the
	// wrong place in the vertex after a while: the interface black or red,
	// smoke black, terrain blends missing (seen 2026-12-04, builds 18 and 19;
	// the same frames were right on a desktop driver). Setting the layout
	// again at every draw cured it as well, so the driver loses it somewhere
	// between draws.
	//
	// debug.gxvk.cautious (GXVK_CAUTIOUS elsewhere), for finding such faults:
	//   2  nothing is taken as still bound from one draw to the next
	//   4  the vertex layout is set while drawing, as it used to be
	//   8  every frame boundary waits for the GPU to finish everything, as
	//      build 21 did: one generation in flight, not two
	//  16  every draw is worked out from the device's state, as up to build
	//      22: no reuse of the draw before when nothing changed (m_last)
	//  32  the eyes' depth is written back to memory after every pass, as up
	//      to build 24
	//  64  every pass reads its target back before a clear, as up to build 24
	// 128  nothing is drawn into the eye images (for measuring what the rest
	//      of a frame costs the GPU: the picture is wrong on purpose)
	// 256  the world is cut off at the board's edges by clip planes in the
	//      vertex shader, not pixel by pixel. The same picture, and on the
	//      Quest 3 less than half the speed (28 frames a second against 65,
	//      GPU 29 ms against 12.6 at zoom 3, build 26): kept for other GPUs
	enum {
		kCautiousNothingCarried = 2, kLayoutWhileDrawing = 4, kWaitEachFrame = 8, kNoReuse = 16,
		kEyeDepthStored = 32, kTargetsReadBack = 64, kNoEyeDraws = 128, kBoardClipPlanes = 256,
	};
	bool m_clipPlanes = false; // the device has six clip distances for a vertex shader
	int m_cautious = 0;
	std::unordered_map<uint64_t, uint32_t> m_vertexLayoutIds; // fvf and stride -> a number for the pipeline key
	VkPipeline m_decorPipeline = VK_NULL_HANDLE, m_handPipeline = VK_NULL_HANDLE;
	bool m_decorFailed = false, m_handFailed = false;

	// The XR host's own drawing (vk_host.cpp).
	struct HostProgram {
		VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
		VkVertexInputAttributeDescription attributes[4]{};
		uint32_t attributeCount = 0, stride = 0;
		bool sampler2D = false, samplerArray = false; // what its texture must be
	};
	struct HostMesh {
		GXVkBuffer *vertices = nullptr, *indices = nullptr;
		uint32_t indexCount = 0;
	};
	// A swapchain image, or one of the rig's stand-ins (then memory is ours).
	struct HostEye {
		GXVkImage image;
		bool own = false;
	};
	bool createHostResources();
	VkPipeline hostPipeline(unsigned program, int blend, bool colorWrite, VkFormat format);
	VkPipeline makeHostPipeline(const HostProgram &source, int blend, bool colorWrite, VkFormat format, VkFormat depthFormat,
	                            VkPipelineCache cache);
	void retireHostTexture(GXVkTexture *texture)
	{
		if (texture->displayRefs > 0) texture->displayOrphan = true; // goes when the last publication naming it has
		else m_retiredTextures.push_back(texture);
	}
	void retireHostBuffer(GXVkBuffer *buffer)
	{
		if (buffer->displayRefs > 0) buffer->displayOrphan = true;
		else m_retired.push_back(buffer);
	}
	GXVkImage *hostSampled(unsigned texture, VkSampler *sampler);
	VkDescriptorSetLayout m_hostSetLayout = VK_NULL_HANDLE;
	VkPipelineLayout m_hostLayout = VK_NULL_HANDLE;
	VkSampler m_hostLinear = VK_NULL_HANDLE, m_hostTrilinear = VK_NULL_HANDLE;
	bool m_hostFailed = false;
	std::vector<HostProgram> m_hostPrograms; // a program's name is its index + 1
	std::unordered_map<unsigned, GXVkTexture *> m_hostTextures;
	std::unordered_map<unsigned, HostMesh> m_hostMeshes;
	unsigned m_hostTextureNext = 1, m_hostMeshNext = 1;
	std::unordered_map<uint64_t, VkPipeline> m_hostPipelines;
	std::unordered_map<uint64_t, HostEye> m_hostEyes; // by VkImage
	GXVkImage m_hostDepth;
	bool m_hostInPass = false;
	HostEye *m_hostEye = nullptr; // the one being drawn
	unsigned m_hostEyesDrawn = 0;
	int m_hostCaptureDue = 0; // eyes still to be written out after a capture frame

	// ---- Display mode (debug.gxvk.present, vk_display.cpp) -----------------
	// A second thread, the host's display thread, draws the eyes at every
	// refresh from what the game's thread last published. One queue serves
	// both: m_gate is held around every use of it.
	struct Pictures {
		GXVkImage stereo, ui, world, composed; // no image: not valid in that frame
		int refs = 0;                          // counted on the game's thread only
	};
	struct Publication {
		Pictures *pictures = nullptr;
		std::unordered_map<unsigned, GXVkTexture *> textures;
		std::unordered_map<unsigned, HostMesh> meshes;
		uint64_t need = 0; // usable once the submission with this serial is on the queue
		void *payload = nullptr;
		void (*release)(void *) = nullptr;
		int uses = 0; // the display thread's: frames of its own, still with the GPU, that drew from this
		unsigned serial = 0;
	};
	struct DisplayFrame {
		VkCommandBuffer cmd = VK_NULL_HANDLE;
		VkFence fence = VK_NULL_HANDLE;
		Publication *publication = nullptr;
		bool busy = false;
		int64_t submitted = 0; // steady clock, ns
	};
	struct DisplayEye {
		VkImageView view = VK_NULL_HANDLE;
		VkFormat format = VK_FORMAT_UNDEFINED;
		uint32_t width = 0, height = 0;
	};
	// Warm work (debug.gxvk.warm): a command buffer of blits of the display
	// thread's own, with the number of blits it was recorded with.
	struct WarmSlot {
		VkCommandBuffer cmd = VK_NULL_HANDLE;
		VkFence fence = VK_NULL_HANDLE;
		bool busy = false;
		int blits = 0;
	};
	static constexpr int kDisplayFrames = 4;
	static constexpr int kWarmSlots = 2;
	static constexpr VkDeviceSize kDisplayVertexBytes = 1u << 20; // a frame's share of the vertex buffer
	// Everything in here is the display thread's alone.
	struct Display {
		bool ready = false, failed = false, open = false, inPass = false, dropped = false;
		VkCommandPool pool = VK_NULL_HANDLE;
		VkPipelineCache cache = VK_NULL_HANDLE;
		DisplayFrame frames[kDisplayFrames];
		int frame = -1;
		VkBuffer vertices = VK_NULL_HANDLE;
		VkDeviceMemory vertexMemory = VK_NULL_HANDLE;
		uint8_t *vertexMapped = nullptr;
		VkDeviceSize vertexHead = 0, vertexEnd = 0;
		VkImage depth = VK_NULL_HANDLE;
		VkDeviceMemory depthMemory = VK_NULL_HANDLE;
		VkImageView depthView = VK_NULL_HANDLE;
		VkFormat depthFormat = VK_FORMAT_UNDEFINED;
		uint32_t depthWidth = 0, depthHeight = 0;
		std::unordered_map<uint64_t, DisplayEye> eyes; // by VkImage
		std::unordered_map<uint64_t, VkPipeline> pipelines;
		std::vector<HostProgram> programs;
		Publication *current = nullptr;
		std::vector<Publication *> retiring; // not current any more, still drawn from by a frame with the GPU
		VkPipeline bound = VK_NULL_HANDLE;
		VkFormat eyeFormat = VK_FORMAT_UNDEFINED;
		uint32_t eyeWidth = 0, eyeHeight = 0;
		unsigned submitted = 0, taken = 0, reported = 0;
		// Warm work, made the first time it is wanted. from is cleared once and
		// stays a blit's source; to stays a blit's destination.
		bool warmReady = false, warmFailed = false, warmCleared = false;
		WarmSlot warm[kWarmSlots];
		VkImage warmFrom = VK_NULL_HANDLE, warmTo = VK_NULL_HANDLE;
		VkDeviceMemory warmFromMemory = VK_NULL_HANDLE, warmToMemory = VK_NULL_HANDLE;
		VkQueryPool warmQueries = VK_NULL_HANDLE; // two timestamps a slot, when the queue has them
		int warmBlits = 0;      // for the next warm command buffer
		int warmLastBlits = 0;  // of the last one handed over
		int64_t warmLast = -1;  // microseconds the last one measured took on the GPU; -1 none yet
		unsigned warmSent = 0, warmSkipped = 0; // handed over; not, for want of a free slot
		uint64_t warmMicros = 0; // all that was measured
	} m_display;
	bool displayCreate();
	void displayCollect(bool wait);
	bool displayWarmCreate();
	int displayWarmRecord();
	bool displayWarmSubmit(int slot);
	void displayWarmMeasured(WarmSlot &slot, int index);
	VkPipeline displayPipeline(unsigned program, int blend, bool colorWrite, VkFormat format);
	// The game's thread's side.
	bool displayQueueSubmit(Submission &sent);
	bool displaySend(const Submission &sent);
	// why and thread: only for the trace (PRESENT_ON). why: 0 behind the eyes,
	// 1 the display thread's watch after the frame's end, 2 sent after waiting
	// in vain, 3 a refresh without eyes or the display thread coming to rest.
	void displayFlushParked(bool all, int why, uint32_t thread);
	void displayBeforeWait(const std::vector<Submission> &submissions);
	void displayCapture();
	void displayDropPictures(Pictures *pictures);
	void displayRetireImage(GXVkImage &image);
	void displayReclaim();
	int m_present = 0;
	std::mutex m_gate; // the queue, and what follows up to m_sentSerial
	std::condition_variable m_gateTaken;
	// A frame's commands handed over at Present are not put on the queue at
	// once but right behind the display thread's next eyes, unless those were
	// put there only just now (m_gateWindow): the queue runs strictly in order,
	// and eyes that land behind a world picture wait for all of it.
	std::vector<Submission> m_parked;
	int64_t m_parkedSince = 0, m_lastComposite = 0; // steady clock, ns
	int64_t m_gateWindow = 4000000;
	bool m_gatePresent = false; // the submission being made is a Present's
	unsigned m_gateHeld = 0, m_gateDirect = 0, m_gateForced = 0;
	// debug.gxvk.gateone, the rule of the queue in display mode. From 2 on: a
	// Present goes onto the queue only when the GPU has finished everything of
	// the game's that is there, and only in the window after the eyes; the
	// display thread watches for that moment while the window is open
	// (displayAfterFrame). Where it may follow the eyes is what differs:
	// 2: not before the end of their frame (m_gateShut). The runtime takes a
	//    frame for finished when the queue has come as far as the frame's end,
	//    so a world picture put there behind the eyes makes every frame as late
	//    as itself (measured, build 36: 12 ms a frame against 2 ms). Right for
	//    game frames that fit between two frames of eyes (lighter match: no
	//    runtime drops, against 2 to 4 in 30 s with rule 3).
	// 3: right behind them, before their frame's end (as build 36 had it). The
	//    runtime then sees frames as long as the game's and wakes the display
	//    thread that much earlier. Right for game frames that are longer on the
	//    GPU than a refresh: eyes wait behind those whatever the order, and it
	//    is the earlier wake-up that lets them wait (heavy match: 0 to 5
	//    runtime drops in 30 s, against 66 to 137 with rule 2).
	// 4 (as it is unless set): the renderer takes rule 3 while the game falls
	//    behind the refresh and the eyes keep finding its commands before them
	//    on the queue, rule 2 otherwise (m_gateLong, gxvkOrderChoice).
	// 1: between two frames of eyes at most one Present goes onto the queue (a
	// second one waits for the eyes after), right behind the eyes. 0: right
	// behind the eyes, or at once inside the window.
	int m_gateOne = 4;
	bool m_gateShut = false; // eyes are on the queue and their frame has not ended
	bool m_gateLong = false; // rule 4 has taken rule 3
	// The window after the eyes while rule 3 holds (debug.gxvk.gatelong).
	// Measured in the heavy match, builds 38 and 39: with 7 ms the runtime
	// dropped 12, 5, 10 and 8 frames in 30 s, with 4 ms 5, 7 and 8. What the
	// wider window is good for, less waiting of the game's thread for frames
	// that were held back, the third generation does better (m_flightDepth).
	// Build 40, a match played by hand at the widest zoom with frames of 13 ms
	// on the GPU: 56.5 pictures a second with 4 ms, 61.4 with 8 ms, 63.1 with
	// 11 ms, the runtime dropping 0, 4 and 0 frames in 30 s; the heavy match
	// with 11 ms: 10 dropped. So 11 ms: while rule 3 holds, a frame goes onto
	// the queue whenever the GPU is free of the game's commands, but for the
	// last 3 ms before the next eyes.
	// Build 41 had it so, measured in 30 s: with frames of 12 ms on the GPU and
	// the game waiting for the GPU, 63.3 pictures a second and no frame dropped
	// by the runtime, against 57.1 and none with 4 ms. In the heavy match, the
	// game held up by its own CPU at 21 ms a frame and its frames taking 9.4 ms
	// on the GPU: 46.4 pictures and 11 dropped, against 46.7 and 2 with 4 ms
	// (build 40: 10 with 11 ms, 5 and 7 with 4 ms). In the lighter match, the
	// game at 72 a second, its frames 9.2 ms on the GPU, rule 3 still held from
	// the run-in: the runtime dropped 2 to 5 frames every second for 22 s, and
	// 280 to 315 frames of eyes in 360 found the game's commands unfinished, so
	// rule 4 never saw the game keeping up and never gave rule 3 up (build 40,
	// with 4 ms: no drops, rule 3 given up after two counts). So the wide window
	// pays only where the game waits for the GPU, and costs drops elsewhere.
	// The rule now (debug.gxvk.gatewide, m_gateWideMode): it is the window
	// under rule 3 only while the game's thread waits for the GPU, which is
	// taken from the last count of 72 frames of eyes: the thread spent at least
	// a fifth of the count's time blocked on the GPU's fences (finish: at its
	// frame boundaries, and wherever else it waits for the GPU; m_gpuWait,
	// gxvkWindowChoice); and never with one generation in flight (m_flightDepth
	// 1), where a boundary waits for the generation that ended at the boundary
	// before, which the gate itself may have held back for the eyes until
	// moments before.
	// 0: never, the window is m_gateWindow. 1: always (as build 41). 2 (as it
	// is unless set): while m_gateWide.
	int64_t m_gateWindowLong = 11000000;
	int m_gateWideMode = 2;
	bool m_gateWide = false; // the last count found the game's thread waiting for the GPU
	bool gateBehind() const { return m_gateOne == 3 || (m_gateOne >= 4 && m_gateLong); }
	// Whether the window now is the wide one (as the rules above decide it).
	bool gateWideNow() const { return gateBehind() && m_gateWindow > 0 && (m_gateWideMode == 1 || (m_gateWideMode == 2 && m_gateWide)); }
	int64_t gateWindow() const { return gateWideNow() ? m_gateWindowLong : m_gateWindow; }
	// What rule 4 goes by, counted over 72 frames of eyes at a time: the game's
	// Presents, and the eyes that found commands of the game's unfinished. And
	// what the window under rule 3 goes by: when the count began (steady
	// clock, ns; 0 before the first and after the display thread rests), and
	// the game's thread's waits for the GPU's fences, clocked by that thread
	// (finish) and taken by the count (both with m_gpuWaitLock held), then
	// kept in m_gpuWaitAllNs (m_gate held).
	unsigned m_orderEyes = 0, m_orderPresents = 0, m_orderBusy = 0;
	int64_t m_orderSince = 0;
	std::mutex m_gpuWaitLock; // taken after m_gate, never before it
	GXVkWaitClock m_gpuWait;
	int64_t m_gpuWaitAllNs = 0;
	int64_t gpuWaitTake(int64_t now)
	{
		std::lock_guard<std::mutex> hold(m_gpuWaitLock);
		return m_gpuWait.take(now);
	}
	GXVkOrder m_order;
	unsigned m_pubDropped = 0; // publications that went back untaken for want of room (m_published is held)
	unsigned m_orderBusyAll = 0, m_orderChanges = 0;
	VkFence m_worldFence = VK_NULL_HANDLE; // the game's last submission on the queue, until it is known to be finished
	// debug.gxvk.warm: microseconds of work of no use that the display thread
	// puts on the queue behind its eyes while the game hands over nothing (0:
	// never). Measured in the heavy match: the runtime dropped frames only in
	// the seconds when the GPU's clock fell from 640 to 350 MHz, which it did
	// while the game's thread stalled on the CPU for 100 to 300 ms with the
	// eyes alone on the GPU; the game's first frames after took twice as long
	// on the GPU, and the eyes behind them were late. So the GPU is kept busy
	// through such a stall: after debug.gxvk.warmafter frames of eyes with no
	// Present of the game's on the queue, and with the GPU done with the
	// game's commands; debug.gxvk.warmmost times in a row at most, so that a
	// loading screen or a paused game does not burn power for ever.
	// debug.gxvk.warmblits: so many blits each time instead of as many as take
	// the time asked for by the GPU's timestamps (16 if the queue has none).
	int m_warm = 0, m_warmAfter = 2, m_warmMost = 72, m_warmFixed = 0;
	bool m_warmTimed = false; // the queue has timestamps: the warm work is measured
	double m_warmTickNs = 0;     // VkPhysicalDeviceLimits::timestampPeriod
	uint64_t m_warmTickMask = 0; // the bits of a timestamp that count
	// m_gate held for writing: frames of eyes on the queue since a Present of
	// the game's went there, and warm submissions since. Read without it to
	// decide whether to record warm work at all.
	std::atomic<unsigned> m_warmEyes{0}, m_warmRun{0};
	// m_gate held: the fence of the warm work handed over last, until it is
	// known to be finished (displayWarmIdle). While it is not, a Present of
	// the game's does not go onto the queue behind it but waits for the next
	// eyes (measured, build 44, heavy match: some 200 times in 100 s a Present
	// went on within 9 ms of warm work, its frame started that much later and
	// the eyes behind it were late; most of the drops left were there).
	// m_warmWaited counts the Presents that waited for that reason alone.
	VkFence m_warmFence = VK_NULL_HANDLE;
	unsigned m_warmWaited = 0;
	std::atomic<bool> m_warmTestBusy{false}; // the rig: warm work counts as on the GPU (gxvk_TestWarmBusy)
	bool displayWarmIdle();
	bool displayGpuIdle(uint32_t thread); // thread: for the trace (GAME_DONE)
	void displayForget(const std::vector<VkFence> &fences);
	// What went onto the queue since the display thread's last eyes, and how
	// often its eyes found more than one submission before them.
	unsigned m_sinceComposite = 0, m_presentsSinceComposite = 0;
	unsigned m_gateOther = 0, m_gateStacked = 0, m_gateMost = 0;
	uint64_t m_sendSerial = 0;              // the game's thread's count of its submissions
	std::atomic<uint64_t> m_sentSerial{0};  // the last of them that is on the queue
	bool m_sendFailed = false;              // one of them did not get there: m_sentSerial stands still
	Pictures *m_pictures = nullptr; // what the last Present produced
	bool m_stereoHanded = false;    // the eye images of this frame are m_pictures' now
	std::vector<GXVkImage> m_eyePool, m_flatPool;
	std::mutex m_published; // the two lists below
	std::vector<Publication *> m_pubPending, m_pubReturned;
	unsigned m_pubSerial = 0;
	// debug.gxvk.trace 1 (GXVK_TRACE elsewhere): what happened around each
	// refresh, event by event, with one clock (gxvkNanos), for a look at the
	// frames the runtime drops (vk_display.cpp, gxvk_Trace; the kinds are
	// GXVK_TRACE_* in gxvk_host.h). A ring of the newest records, written by
	// any thread without a lock: each takes the next index. Off, there is no
	// ring and a trace point is one test of m_trace.
	struct TraceRecord {
		int64_t ns;
		uint32_t kind;
		uint32_t thread; // 0 the game's, 1 the display thread, 2 another
		int64_t a, b, c;
	};
	static constexpr uint64_t kTraceRecords = 1u << 17;
	TraceRecord *m_trace = nullptr; // set once, before any thread but the first exists
	std::atomic<uint64_t> m_traceNext{0};
	int64_t m_traceEyesSent = 0; // the display thread's: when the eyes handed over last went on (their EYES_SENT), 0 once traced
public:
	// The time of the record, or 0 with the trace off.
	int64_t trace(uint32_t kind, uint32_t thread, int64_t a = 0, int64_t b = 0, int64_t c = 0)
	{
		return m_trace ? traceWrite(kind, thread, a, b, c) : 0;
	}
	int64_t traceWrite(uint32_t kind, uint32_t thread, int64_t a, int64_t b, int64_t c);
	bool traceOn() const { return m_trace != nullptr; }
	int traceDump(const char *path);
	void traceEyesDone(int64_t waitedMicros);
private:
	std::mutex m_hostProgramLock; // m_hostPrograms, which the display thread copies

	// The texture draws go to; null for the backbuffer.
	GXVkTexture *m_target = nullptr;
	// Depth-stencil for texture targets, one per size, shared by every texture
	// of that size (the GLES backend shares one renderbuffer the same way).
	std::unordered_map<uint64_t, GXVkImage> m_targetDepths;
};

// ---------------------------------------------------------------------------
// Bring-up
// ---------------------------------------------------------------------------

bool GXVkPipeline::createInstance()
{
	// Validation is opt-in (GXVK_VALIDATION=1): the test rig turns it on, a
	// headset build never pays for it by accident.
	if (const char *missing = gxvkLoadLibrary()) {
		gxvkLog("no usable Vulkan library: %s not found", missing);
		return false;
	}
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
	// An OpenXR runtime creates the instance itself, adding what it needs.
	const VkResult created = m_hooks.createInstance ?
		(VkResult)m_hooks.createInstance(m_hooks.user, reinterpret_cast<void *>(vkGetInstanceProcAddr), &info,
		                                 reinterpret_cast<void **>(&m_instance)) :
		vkCreateInstance(&info, nullptr, &m_instance);
	if (!gxvkOk(created, m_hooks.createInstance ? "the host's instance creation" : "vkCreateInstance")) return false;
	if (const char *missing = gxvkLoadInstanceFunctions(m_instance)) {
		gxvkLog("the Vulkan instance has no %s", missing);
		return false;
	}

	if (validation && debugUtils) {
		auto create = (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(m_instance, "vkCreateDebugUtilsMessengerEXT");
		if (create) create(m_instance, &messenger, nullptr, &m_messenger);
	}
	gxvkLog("instance created%s (validation %s)", m_hooks.createInstance ? " by the host" : "", validation ? "ON" : "off");
	return true;
}

bool GXVkPipeline::pickPhysicalDevice()
{
	uint32_t count = 0;
	std::vector<VkPhysicalDevice> devices;
	if (m_hooks.physicalDevice) {
		// An OpenXR runtime says which device its headset is on.
		VkPhysicalDevice named = VK_NULL_HANDLE;
		if (!gxvkOk((VkResult)m_hooks.physicalDevice(m_hooks.user, m_instance, reinterpret_cast<void **>(&named)),
		            "the host's device choice") || named == VK_NULL_HANDLE) return false;
		devices.push_back(named);
		count = 1;
	} else {
		vkEnumeratePhysicalDevices(m_instance, &count, nullptr);
		devices.resize(count);
		vkEnumeratePhysicalDevices(m_instance, &count, devices.data());
	}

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
	// A measurement on devices of its own (vk_probe.cpp), then the renderer starts as ever.
	if (gxvkSetting("debug.gxvk.probe", "GXVK_PROBE")) gxvkQueueProbe(m_physical, m_queueFamily);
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
	const char *extensions[3] = {VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME, nullptr};
	const char *const required[] = {extensions[0], extensions[1]};
	uint32_t extCount = 0;
	vkEnumerateDeviceExtensionProperties(m_physical, nullptr, &extCount, nullptr);
	std::vector<VkExtensionProperties> available(extCount);
	vkEnumerateDeviceExtensionProperties(m_physical, nullptr, &extCount, available.data());
	for (const char *name : required) {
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

	// Fixed foveation: what the device has of the two ways, and the one asked for.
	const auto hasExtension = [&available](const char *name) {
		for (const VkExtensionProperties &ext : available) {
			if (strcmp(ext.extensionName, name) == 0) return true;
		}
		return false;
	};
	const bool densityExt = hasExtension(VK_EXT_FRAGMENT_DENSITY_MAP_EXTENSION_NAME);
	const bool rateExt = hasExtension(VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME);
	VkPhysicalDeviceFragmentDensityMapFeaturesEXT haveDensity{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_FEATURES_EXT};
	VkPhysicalDeviceFragmentShadingRateFeaturesKHR haveRate{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR};
	VkPhysicalDeviceFragmentDensityMapPropertiesEXT densityProps{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_PROPERTIES_EXT};
	VkPhysicalDeviceFragmentShadingRatePropertiesKHR rateProps{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_PROPERTIES_KHR};
	{
		VkPhysicalDeviceFeatures2 more{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
		VkPhysicalDeviceProperties2 moreProps{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
		if (densityExt) {
			more.pNext = &haveDensity;
			moreProps.pNext = &densityProps;
		}
		if (rateExt) {
			haveRate.pNext = more.pNext;
			more.pNext = &haveRate;
			rateProps.pNext = moreProps.pNext;
			moreProps.pNext = &rateProps;
		}
		if (more.pNext) {
			vkGetPhysicalDeviceFeatures2(m_physical, &more);
			vkGetPhysicalDeviceProperties2(m_physical, &moreProps);
		}
		haveDensity.pNext = haveRate.pNext = nullptr;
	}
	VkFormatProperties densityFormat{}, rateFormat{};
	vkGetPhysicalDeviceFormatProperties(m_physical, VK_FORMAT_R8G8_UNORM, &densityFormat);
	vkGetPhysicalDeviceFormatProperties(m_physical, VK_FORMAT_R8_UINT, &rateFormat);
	const bool densityUsable = densityExt && haveDensity.fragmentDensityMap && haveDensity.fragmentDensityMapNonSubsampledImages &&
		have11.multiview && (densityFormat.optimalTilingFeatures & VK_FORMAT_FEATURE_FRAGMENT_DENSITY_MAP_BIT_EXT) &&
		(densityFormat.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT);
	const bool rateUsable = rateExt && haveRate.pipelineFragmentShadingRate && haveRate.attachmentFragmentShadingRate &&
		have11.multiview && (rateFormat.optimalTilingFeatures & VK_FORMAT_FEATURE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR) &&
		(rateFormat.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) &&
		rateProps.minFragmentShadingRateAttachmentTexelSize.width > 0 && rateProps.minFragmentShadingRateAttachmentTexelSize.height > 0;
	m_foveation = gxvkSetting("debug.gxvk.foveation", "GXVK_FOVEATION");
	m_densityMap = m_foveation >= 1 && m_foveation <= 3 && densityUsable;
	m_shadingRate = m_foveation >= 11 && m_foveation <= 13 && rateUsable;
	if (m_densityMap) {
		const VkExtent2D least = densityProps.minFragmentDensityTexelSize, most = densityProps.maxFragmentDensityTexelSize;
		m_rateTexel = {std::max(16u, least.width), std::max(16u, least.height)};
		if (most.width) m_rateTexel.width = std::min(m_rateTexel.width, most.width);
		if (most.height) m_rateTexel.height = std::min(m_rateTexel.height, most.height);
		m_rateLayers = 2;
	} else if (m_shadingRate) {
		m_rateTexel = rateProps.minFragmentShadingRateAttachmentTexelSize;
		m_rateLayers = rateProps.layeredShadingRateAttachments ? 2 : 1;
	}
	gxvkLog("device: fixed foveation by density map %s (pattern texel %ux%u to %ux%u), by shading rate %s (texel %ux%u to %ux%u, up to %ux%u pixels a shade, a layer for each eye %s)",
	        densityUsable ? "possible" : "not possible", densityProps.minFragmentDensityTexelSize.width,
	        densityProps.minFragmentDensityTexelSize.height, densityProps.maxFragmentDensityTexelSize.width,
	        densityProps.maxFragmentDensityTexelSize.height, rateUsable ? "possible" : "not possible",
	        rateProps.minFragmentShadingRateAttachmentTexelSize.width, rateProps.minFragmentShadingRateAttachmentTexelSize.height,
	        rateProps.maxFragmentShadingRateAttachmentTexelSize.width, rateProps.maxFragmentShadingRateAttachmentTexelSize.height,
	        rateProps.maxFragmentSize.width, rateProps.maxFragmentSize.height, rateProps.layeredShadingRateAttachments ? "yes" : "no");
	if (m_foveation) {
		gxvkLog("debug.gxvk.foveation %d: %s", m_foveation,
		        m_densityMap ? "the eye images are drawn through a density map" :
		        m_shadingRate ? "the eye images are shaded at a rate set by an attachment" : "not available here, the eye images stay as they are");
	}

	VkPhysicalDeviceFragmentDensityMapFeaturesEXT wantDensity{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_FEATURES_EXT};
	wantDensity.fragmentDensityMap = wantDensity.fragmentDensityMapNonSubsampledImages = VK_TRUE;
	VkPhysicalDeviceFragmentShadingRateFeaturesKHR wantRate{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR};
	wantRate.pipelineFragmentShadingRate = wantRate.attachmentFragmentShadingRate = VK_TRUE;
	VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT wantVertexInput{
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT};
	wantVertexInput.vertexInputDynamicState = VK_TRUE;
	if (m_densityMap) wantVertexInput.pNext = &wantDensity;
	if (m_shadingRate) wantVertexInput.pNext = &wantRate;
	VkPhysicalDeviceVulkan13Features want13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &wantVertexInput};
	want13.dynamicRendering = VK_TRUE;
	want13.shaderDemoteToHelperInvocation = VK_TRUE; // what `discard` compiles to; required of every 1.3 device
	VkPhysicalDeviceVulkan11Features want11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &want13};
	want11.multiview = have11.multiview; // the stereo world pass
	m_multiview = have11.multiview != VK_FALSE;
	VkPhysicalDeviceFeatures2 want{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &want11};
	// The host's text panels are read at a slant.
	want.features.samplerAnisotropy = have.features.samplerAnisotropy;
	// The board's edges as clip planes (gxff::ProgramDesc::stereoClip).
	m_clipPlanes = have.features.shaderClipDistance != VK_FALSE && props.limits.maxClipDistances >= 6;
	want.features.shaderClipDistance = m_clipPlanes ? VK_TRUE : VK_FALSE;
	gxvkLog("device: clip planes in the vertex shader %s (%u at most; used only with debug.gxvk.cautious 256)",
	        m_clipPlanes ? "yes" : "no", props.limits.maxClipDistances);
	m_anisotropy = have.features.samplerAnisotropy ? std::min(props.limits.maxSamplerAnisotropy, 16.0f) : 1.0f;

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
	if (m_densityMap) extensions[info.enabledExtensionCount++] = VK_EXT_FRAGMENT_DENSITY_MAP_EXTENSION_NAME;
	if (m_shadingRate) extensions[info.enabledExtensionCount++] = VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME;
	const VkResult created = m_hooks.createDevice ?
		(VkResult)m_hooks.createDevice(m_hooks.user, reinterpret_cast<void *>(vkGetInstanceProcAddr), m_physical, &info,
		                               reinterpret_cast<void **>(&m_device)) :
		vkCreateDevice(m_physical, &info, nullptr, &m_device);
	if (!gxvkOk(created, m_hooks.createDevice ? "the host's device creation" : "vkCreateDevice")) return false;
	if (const char *missing = gxvkLoadDeviceFunctions(m_device)) {
		gxvkLog("the Vulkan device has no %s", missing);
		return false;
	}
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
	// Two pools: a pool and its buffers are one thread's at a time, and the
	// upload commands are recorded by the game's thread while the recording
	// thread may be busy with the others (see m_stream).
	if (!gxvkOk(vkCreateCommandPool(m_device, &pool, nullptr, &m_pool), "vkCreateCommandPool")) return false;
	if (!gxvkOk(vkCreateCommandPool(m_device, &pool, nullptr, &m_uploadPool), "vkCreateCommandPool(upload)")) return false;
	m_cmd = freshCommands(false);
	m_eyeCmd = freshCommands(false);
	m_uploadCmd = freshCommands(true);
	if (!m_cmd || !m_eyeCmd || !m_uploadCmd) return false;
	m_threadSetting = gxvkSetting("debug.gxvk.thread", "GXVK_THREAD", 2);
	if (m_threadSetting > 0) startRecorder();
	// Display mode (vk_display.cpp): off unless asked for.
	m_present = gxvkSetting("debug.gxvk.present", "GXVK_PRESENT") > 0 ? 1 : 0;
	if (gxvkSetting("debug.gxvk.trace", "GXVK_TRACE") == 1 && !m_trace) {
		m_trace = new TraceRecord[kTraceRecords](); // all zero: a record not yet written has no time
		gxvkLog("debug.gxvk.trace: the newest %u events of display mode are kept for gxvk_TraceDump", (unsigned)kTraceRecords);
	}
	m_gateWindow = (int64_t)gxvkSetting("debug.gxvk.gate", "GXVK_GATE", 4000) * 1000;
	m_gateOne = gxvkSetting("debug.gxvk.gateone", "GXVK_GATEONE", 4);
	m_gateWindowLong = (int64_t)gxvkSetting("debug.gxvk.gatelong", "GXVK_GATELONG", 11000) * 1000;
	m_gateWideMode = std::min(2, std::max(0, gxvkSetting("debug.gxvk.gatewide", "GXVK_GATEWIDE", 2)));
	m_terrainFold = gxvkSetting("debug.gxvk.terrainfold", "GXVK_TERRAINFOLD");
	m_skipPass = gxvkSetting("debug.gxvk.skippass", "GXVK_SKIPPASS");
	if (m_terrainFold > 0) gxvkLog("debug.gxvk.terrainfold: the terrain's shroud pass is folded into its other draws");
	if (m_skipPass) gxvkLog("debug.gxvk.skippass %d: passes of the terrain are LEFT OUT, the picture is wrong", m_skipPass);
	if (m_present)
		gxvkLog("debug.gxvk.present: the eyes are drawn by a display thread; a frame's commands wait for its next eyes unless those were handed over at most %d us before%s",
		        (int)(m_gateWindow / 1000),
		        m_gateOne >= 4 ? "; only when the GPU has finished the game's commands before them; after the end of the eyes' frame, or right behind the eyes while the game's frames are longer than a refresh" :
		        m_gateOne == 3 ? "; right behind the eyes, and only when the GPU has finished the game's commands before them" :
		        m_gateOne == 2 ? "; after the end of the eyes' frame, and only when the GPU has finished the game's commands before them" :
		        m_gateOne ? "; one frame's commands at most between two frames of eyes" : "");
	if (m_present && m_gateOne >= 3 && m_gateWindow > 0)
		gxvkLog("debug.gxvk.gatelong %d, debug.gxvk.gatewide %d: right behind the eyes the window is %d us %s",
		        (int)(m_gateWindowLong / 1000), m_gateWideMode, (int)(m_gateWindowLong / 1000),
		        m_gateWideMode == 1 ? "always" : m_gateWideMode == 2 ? "while the game's thread waits for the GPU, otherwise as above" : "never, it is as above");
	if (m_present) {
		m_warm = std::min(12000, std::max(0, gxvkSetting("debug.gxvk.warm", "GXVK_WARM")));
		m_warmAfter = std::min(72, std::max(1, gxvkSetting("debug.gxvk.warmafter", "GXVK_WARMAFTER", 2)));
		m_warmMost = std::min(7200, std::max(1, gxvkSetting("debug.gxvk.warmmost", "GXVK_WARMMOST", 72)));
		m_warmFixed = std::min(512, std::max(0, gxvkSetting("debug.gxvk.warmblits", "GXVK_WARMBLITS")));
	}
	if (m_warm > 0) {
		VkFormatProperties format{};
		vkGetPhysicalDeviceFormatProperties(m_physical, VK_FORMAT_R8G8B8A8_UNORM, &format);
		const VkFormatFeatureFlags need =
			VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
		if ((format.optimalTilingFeatures & need) != need) {
			gxvkLog("debug.gxvk.warm: the device cannot blit RGBA8 images with filtering; no warm work");
			m_warm = 0;
		}
	}
	if (m_warm > 0) {
		uint32_t familyCount = 0;
		vkGetPhysicalDeviceQueueFamilyProperties(m_physical, &familyCount, nullptr);
		std::vector<VkQueueFamilyProperties> families(familyCount);
		vkGetPhysicalDeviceQueueFamilyProperties(m_physical, &familyCount, families.data());
		const uint32_t bits = m_queueFamily < familyCount ? families[m_queueFamily].timestampValidBits : 0;
		VkPhysicalDeviceProperties props{};
		vkGetPhysicalDeviceProperties(m_physical, &props);
		m_warmTickNs = props.limits.timestampPeriod;
		m_warmTickMask = bits >= 64 ? ~0ull : bits ? (1ull << bits) - 1 : 0;
		m_warmTimed = bits > 0 && m_warmTickNs > 0;
		if (!m_warmTimed && m_warmFixed == 0) m_warmFixed = 16;
		if (m_warmFixed == 0)
			gxvkLog("debug.gxvk.warm %d: while the game hands over nothing, after %d frames of eyes and %d times in a row at most, blits that take %d us on the GPU go behind the eyes (their number set by the GPU's timestamps)",
			        m_warm, m_warmAfter, m_warmMost, m_warm);
		else
			gxvkLog("debug.gxvk.warm %d: while the game hands over nothing, after %d frames of eyes and %d times in a row at most, %d blits go behind the eyes (%s)",
			        m_warm, m_warmAfter, m_warmMost, m_warmFixed,
			        m_warmTimed ? "debug.gxvk.warmblits; their time is measured, not aimed at" : "the queue has no timestamps; their time is not known");
	}
	m_deviceReady = true;
	return true;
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

bool GXVkPipeline::newMemoryBlock(VkDeviceSize size, uint32_t type, bool mapped, bool dedicated, uint32_t &index)
{
	MemoryBlock block;
	VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	alloc.allocationSize = size;
	alloc.memoryTypeIndex = type;
	// Quiet on failure: the caller may have a smaller request to fall back on.
	if (vkAllocateMemory(m_device, &alloc, nullptr, &block.memory) != VK_SUCCESS) return false;
	if (mapped) {
		void *base = nullptr;
		if (!gxvkOk(vkMapMemory(m_device, block.memory, 0, VK_WHOLE_SIZE, 0, &base), "vkMapMemory(block)")) {
			vkFreeMemory(m_device, block.memory, nullptr);
			return false;
		}
		block.base = (uint8_t *)base;
	}
	block.type = type;
	block.mapped = mapped;
	block.dedicated = dedicated;
	block.space = GXVkFreeSpace(size);
	for (index = 0; index < m_memoryBlocks.size(); index++) {
		if (m_memoryBlocks[index].memory == VK_NULL_HANDLE) break;
	}
	if (index == m_memoryBlocks.size()) m_memoryBlocks.emplace_back();
	m_memoryBlocks[index] = std::move(block);
	return true;
}

bool GXVkPipeline::allocateMemory(const VkMemoryRequirements &need, VkMemoryPropertyFlags wanted, GXVkMemory &out, const char *what)
{
	out = GXVkMemory{};
	uint32_t type = 0;
	if (!findMemoryType(need.memoryTypeBits, wanted, type)) {
		gxvkLog("no memory type for %s (%llu bytes)", what, (unsigned long long)need.size);
		return false;
	}
	const bool mapped = (wanted & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
	const VkDeviceSize blockSize = mapped ? kBufferBlock : kImageBlock;
	uint32_t index = 0;
	uint64_t offset = 0;
	bool found = false;
	if (need.size <= blockSize / 4) {
		for (index = 0; index < m_memoryBlocks.size() && !found; index++) {
			MemoryBlock &block = m_memoryBlocks[index];
			found = block.memory != VK_NULL_HANDLE && !block.dedicated && block.type == type && block.mapped == mapped &&
			        block.space.take(need.size, need.alignment, offset);
			if (found) break;
		}
		if (!found && newMemoryBlock(blockSize, type, mapped, false, index)) {
			found = m_memoryBlocks[index].space.take(need.size, need.alignment, offset);
			uint32_t shared = 0, own = 0;
			for (const MemoryBlock &block : m_memoryBlocks) {
				if (block.memory != VK_NULL_HANDLE) (block.dedicated ? own : shared)++;
			}
			gxvkLog("memory: a new %u MB block for %s; %u blocks, and %u large allocations of their own",
			        (unsigned)(blockSize >> 20), mapped ? "buffers" : "images", shared, own);
		}
	}
	if (!found) {
		// Too large to share a block (or the driver had no room for another
		// block): memory of exactly this size.
		if (!newMemoryBlock(need.size, type, mapped, true, index)) {
			gxvkLog("out of device memory: %s of %llu bytes, with %u blocks held", what, (unsigned long long)need.size,
			        (unsigned)m_memoryBlocks.size());
			return false;
		}
		m_memoryBlocks[index].space.take(need.size, 1, offset);
	}
	const MemoryBlock &block = m_memoryBlocks[index];
	out.memory = block.memory;
	out.offset = offset;
	out.size = need.size;
	out.mapped = block.base ? block.base + offset : nullptr;
	out.block = index + 1;
	return true;
}

// The image or buffer that used it must be destroyed already.
void GXVkPipeline::releaseMemory(GXVkMemory &memory)
{
	if (memory.block && memory.block <= m_memoryBlocks.size()) {
		MemoryBlock &block = m_memoryBlocks[memory.block - 1];
		block.space.give(memory.offset, memory.size);
		if (block.space.empty()) {
			// One empty block of a kind is kept for the next request; more go back to the driver.
			bool spare = block.dedicated;
			for (const MemoryBlock &other : m_memoryBlocks) {
				if (&other != &block && other.memory != VK_NULL_HANDLE && !other.dedicated && other.type == block.type &&
				    other.mapped == block.mapped && other.space.empty())
					spare = true;
			}
			if (spare) {
				vkFreeMemory(m_device, block.memory, nullptr); // also unmaps
				block = MemoryBlock{};
			}
		}
	}
	memory = GXVkMemory{};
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
                               VkImageUsageFlags usage, VkImageAspectFlags aspect, uint32_t levels,
                               const VkComponentMapping *swizzle, uint32_t layers)
{
	out = GXVkImage{};
	out.format = format;
	out.aspect = aspect;
	out.width = width;
	out.height = height;
	out.levels = levels;
	out.layers = layers;

	VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	info.imageType = VK_IMAGE_TYPE_2D;
	info.format = format;
	info.extent = {width, height, 1};
	info.mipLevels = levels;
	info.arrayLayers = layers;
	info.samples = VK_SAMPLE_COUNT_1_BIT;
	info.tiling = VK_IMAGE_TILING_OPTIMAL;
	info.usage = usage;
	info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (!gxvkOk(vkCreateImage(m_device, &info, nullptr, &out.image), "vkCreateImage")) return false;

	VkMemoryRequirements need{};
	vkGetImageMemoryRequirements(m_device, out.image, &need);
	if (!allocateMemory(need, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, out.memory, "an image")) return false;
	if (!gxvkOk(vkBindImageMemory(m_device, out.image, out.memory.memory, out.memory.offset), "vkBindImageMemory")) return false;

	VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	view.image = out.image;
	view.viewType = layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
	view.format = format;
	if (swizzle) view.components = *swizzle;
	view.subresourceRange = {aspect, 0, levels, 0, layers};
	return gxvkOk(vkCreateImageView(m_device, &view, nullptr, &out.view), "vkCreateImageView");
}

void GXVkPipeline::destroyImage(GXVkImage &image)
{
	if (image.view) vkDestroyImageView(m_device, image.view, nullptr);
	if (image.image) vkDestroyImage(m_device, image.image, nullptr);
	releaseMemory(image.memory);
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
	// The XR layers are the backbuffer's size: made again when next needed.
	destroyImage(m_xrWorld);
	destroyImage(m_xrUILayer);
	m_xrUI = m_xrSplitReady = m_xrWorldValid = false;
}

bool GXVkPipeline::initContext(int backbufferWidth, int backbufferHeight, SDL_Window *)
{
	if (m_ready) return true;
	if (backbufferWidth <= 0 || backbufferHeight <= 0) return false;
	m_captureEvery = gxvkSetting("debug.gxvk.capture", "GXVK_CAPTURE");
	m_cautious = gxvkSetting("debug.gxvk.cautious", "GXVK_CAUTIOUS");
	if (m_cautious) {
		gxvkLog("debug.gxvk.cautious %d:%s%s%s", m_cautious, (m_cautious & kCautiousNothingCarried) ? " nothing carried from draw to draw;" : "",
		        (m_cautious & kLayoutWhileDrawing) ? " vertex layout set while drawing;" : "",
		        (m_cautious & kWaitEachFrame) ? " every frame waits for the GPU;" : "");
		if (m_cautious & kNoReuse) gxvkLog("debug.gxvk.cautious: every draw worked out afresh");
		if (m_cautious & kEyeDepthStored) gxvkLog("debug.gxvk.cautious: the eyes' depth written back after every pass");
		if (m_cautious & kTargetsReadBack) gxvkLog("debug.gxvk.cautious: targets read back before a clear");
		if (m_cautious & kNoEyeDraws) gxvkLog("debug.gxvk.cautious: NOTHING DRAWN INTO THE EYE IMAGES (a measurement, not a picture)");
		if (m_cautious & kBoardClipPlanes) gxvkLog("debug.gxvk.cautious: the board's edges cut by clip planes");
	}
	m_ready = (m_deviceReady || (createInstance() && pickPhysicalDevice() && createDevice())) &&
	          createBackbuffer((uint32_t)backbufferWidth, (uint32_t)backbufferHeight) && createDrawResources();
	gxvkLog("initContext %dx%d: %s", backbufferWidth, backbufferHeight, m_ready ? "ready" : "FAILED");
	return m_ready;
}

void GXVkPipeline::resize(int backbufferWidth, int backbufferHeight)
{
	if (!m_ready || backbufferWidth <= 0 || backbufferHeight <= 0) return;
	if ((uint32_t)backbufferWidth == m_backColor.width && (uint32_t)backbufferHeight == m_backColor.height) return;
	submitAndWait(); // nothing recorded or running may still name the old images
	destroyBackbuffer();
	m_ready = createBackbuffer((uint32_t)backbufferWidth, (uint32_t)backbufferHeight);
}

// ---------------------------------------------------------------------------
// Frame recording
// ---------------------------------------------------------------------------

bool GXVkPipeline::beginCommands()
{
	if (m_recording) return true;
	settleIfDue();
	caughtUp(); // the eyes' commands may be on their way into a buffer of the same pool
	VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	if (!gxvkOk(vkBeginCommandBuffer(m_cmd, &begin), "vkBeginCommandBuffer")) return false;
	m_recording = true;
	m_bound = Bound{}; // a new command buffer has nothing bound
	return true;
}

VkCommandBuffer GXVkPipeline::freshCommands(bool upload)
{
	std::vector<VkCommandBuffer> &spare = upload ? m_freeUploadCommands : m_freeCommands;
	if (!spare.empty()) {
		const VkCommandBuffer commands = spare.back();
		spare.pop_back();
		return commands;
	}
	if (!upload) caughtUp(); // the pool is the recording thread's while it has work
	VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
	alloc.commandPool = upload ? m_uploadPool : m_pool;
	alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	alloc.commandBufferCount = 1;
	VkCommandBuffer commands = VK_NULL_HANDLE;
	return gxvkOk(vkAllocateCommandBuffers(m_device, &alloc, &commands), "vkAllocateCommandBuffers") ? commands : VK_NULL_HANDLE;
}

VkFence GXVkPipeline::freshFence()
{
	if (!m_freeFences.empty()) {
		const VkFence fence = m_freeFences.back();
		m_freeFences.pop_back();
		return fence;
	}
	VkFenceCreateInfo info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
	VkFence fence = VK_NULL_HANDLE;
	return gxvkOk(vkCreateFence(m_device, &info, nullptr, &fence), "vkCreateFence") ? fence : VK_NULL_HANDLE;
}

bool GXVkPipeline::submit()
{
	if (!m_recording && !m_uploading && !m_eyeRecording) return true;
	endPass();
	endEyePass();
	caughtUp(); // every command is in its buffer before the buffers are closed
	// Uploads first: every draw recorded here expects its textures filled.
	// The eyes last: their draws sample what the frame's passes drew.
	Submission sent;
	VkCommandBuffer *recorder[3]{};
	bool ok = true;
	if (m_uploading) {
		m_uploading = false;
		ok = gxvkOk(vkEndCommandBuffer(m_uploadCmd), "vkEndCommandBuffer(upload)") && ok;
		recorder[sent.count] = &m_uploadCmd;
		sent.uploads |= 1u << sent.count;
		sent.buffers[sent.count++] = m_uploadCmd;
	}
	if (m_recording) {
		m_recording = false;
		ok = gxvkOk(vkEndCommandBuffer(m_cmd), "vkEndCommandBuffer") && ok;
		recorder[sent.count] = &m_cmd;
		sent.buffers[sent.count++] = m_cmd;
	}
	if (m_eyeRecording) {
		m_eyeRecording = false;
		ok = gxvkOk(vkEndCommandBuffer(m_eyeCmd), "vkEndCommandBuffer(eyes)") && ok;
		recorder[sent.count] = &m_eyeCmd;
		sent.buffers[sent.count++] = m_eyeCmd;
	}
	if (ok) {
		sent.fence = freshFence();
		ok = sent.fence != VK_NULL_HANDLE;
	}
	if (ok) {
		VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO};
		info.commandBufferCount = sent.count;
		info.pCommandBuffers = sent.buffers;
		ok = m_present ? displayQueueSubmit(sent) : gxvkOk(vkQueueSubmit(m_queue, 1, &info, sent.fence), "vkQueueSubmit");
		if (!ok) m_freeFences.push_back(sent.fence);
	}
	// Whatever records next is a command buffer with nothing bound, and no
	// draw recorded so far is waiting to be handed over any more.
	m_submissionSerial++;
	m_bound = Bound{};
	m_eyeBound = Bound{};
	m_blocks.sceneValid = m_blocks.objectValid = m_blocks.stereoValid = false;
	m_blocks.handAt = 0;
	if (!ok) {
		// Nothing was handed over: the same buffers record again, from empty.
		for (uint32_t i = 0; i < sent.count; i++) vkResetCommandBuffer(sent.buffers[i], 0);
		return false;
	}
	m_inFlight.push_back(sent);

	// The buffers handed over are the GPU's until it has finished them:
	// recording goes on in others. If there are none to be had, or far too
	// much is in flight, everything is waited for now, which also gives back
	// the ones just handed over.
	bool have = true;
	for (uint32_t i = 0; i < sent.count; i++) {
		*recorder[i] = freshCommands((sent.uploads >> i & 1) != 0);
		have = have && *recorder[i] != VK_NULL_HANDLE;
	}
	size_t inFlight = m_inFlight.size();
	for (const Flight &flight : m_flights) inFlight += flight.submissions.size();
	if (have && inFlight < kMostInFlight * m_flightDepth) return true;
	const bool done = waitForGpu();
	for (uint32_t i = 0; i < sent.count; i++) {
		if (*recorder[i] == VK_NULL_HANDLE) *recorder[i] = freshCommands((sent.uploads >> i & 1) != 0);
	}
	return done;
}

// Blocks until the GPU has finished these submissions and takes back their
// command buffers and fences. In display mode the time spent blocked on their
// fences alone (not the wait for one to reach the queue, nor what comes
// after) is clocked in m_gpuWait: what the window after the eyes under rule 3
// goes by. Every wait of the game's thread for the GPU comes through here: at
// a frame boundary (nextGeneration), and in waitForGpu (submitAndWait, a full
// streaming buffer, too much in flight).
static int64_t gxvkNanos(); // vk_display.cpp
bool GXVkPipeline::finish(std::vector<Submission> &submissions)
{
	if (submissions.empty()) return true;
	if (m_present) displayBeforeWait(submissions); // one still waiting for the display thread's eyes is never finished
	caughtUp(); // their buffers are reset: in a pool the recording thread may be at work in
	const auto began = std::chrono::steady_clock::now();
	std::vector<VkFence> fences;
	for (const Submission &sent : submissions) fences.push_back(sent.fence);
	if (m_present) {
		std::lock_guard<std::mutex> hold(m_gpuWaitLock);
		m_gpuWait.begin(gxvkNanos());
	}
	// A wait that runs out is taken again: giving the buffers back while the
	// GPU may still run them is worse than a long pause. After half a minute
	// the device is taken for lost and everything goes on as it can.
	VkResult waited = VK_TIMEOUT;
	for (int tries = 0; tries < 6 && waited == VK_TIMEOUT; tries++) {
		waited = vkWaitForFences(m_device, (uint32_t)fences.size(), fences.data(), VK_TRUE, 5000000000ull);
		if (waited == VK_TIMEOUT)
			gxvkLog("the GPU has not finished %u submissions after %d seconds", (unsigned)fences.size(), (tries + 1) * 5);
	}
	if (m_present) {
		std::lock_guard<std::mutex> hold(m_gpuWaitLock);
		m_gpuWait.end(gxvkNanos());
	}
	const bool done = gxvkOk(waited, "vkWaitForFences");
	if (m_present) displayForget(fences); // the display thread asks after none of them from here on
	vkResetFences(m_device, (uint32_t)fences.size(), fences.data());
	for (const Submission &sent : submissions) {
		for (uint32_t i = 0; i < sent.count; i++) {
			vkResetCommandBuffer(sent.buffers[i], 0);
			((sent.uploads >> i & 1) ? m_freeUploadCommands : m_freeCommands).push_back(sent.buffers[i]);
		}
		m_freeFences.push_back(sent.fence);
	}
	submissions.clear();
	m_waitNanos += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - began).count();
	m_waits++;
	m_waitsEver++;
	return done;
}

// What a generation replaced or released while commands still named it, and
// the staging chunks it filled: called once the GPU has finished it.
void GXVkPipeline::release(std::vector<GXVkBuffer *> &retired, std::vector<GXVkTexture *> &retiredTextures,
                           std::vector<GXVkBuffer *> &staging)
{
	for (GXVkBuffer *buffer : retired) {
		destroyBuffer(*buffer);
		delete buffer;
	}
	retired.clear();
	for (GXVkTexture *texture : retiredTextures) {
		destroyTexture(*texture);
		delete texture;
	}
	retiredTextures.clear();
	// One staging chunk of the ordinary size is kept for the next uploads.
	for (GXVkBuffer *chunk : staging) {
		if (!m_stagingSpare && chunk->size == kStagingChunk) {
			m_stagingSpare = chunk;
			continue;
		}
		destroyBuffer(*chunk);
		delete chunk;
	}
	staging.clear();
}

// The oldest generation that may still be with the GPU is waited for, and
// what it retired is let go of.
bool GXVkPipeline::finishOldest()
{
	if (m_flights.empty()) return true;
	Flight &oldest = m_flights.front();
	const bool done = finish(oldest.submissions);
	release(oldest.retired, oldest.retiredTextures, oldest.staging);
	m_flights.erase(m_flights.begin());
	return done;
}

// The state a generation starts with. Nothing may be recorded and not yet
// handed over when this is called: the streaming buffer starts from empty.
void GXVkPipeline::openGeneration(bool otherHalf)
{
	if (m_ringHead - m_ringBase > m_ringMost) m_ringMost = m_ringHead - m_ringBase;
	m_ringLast = m_ringHead - m_ringBase;
	if (otherHalf) m_ringBase = (m_ringBase + kRingHalf) % (kRingHalf * (VkDeviceSize)(m_flightDepth + 1));
	m_ringHead = m_ringBase;
	if (m_staging.empty() && m_stagingSpare) {
		m_staging.push_back(m_stagingSpare);
		m_stagingSpare = nullptr;
	}
	m_stagingHead = 0;
	m_bound = Bound{};
	m_eyeBound = Bound{};
	m_blocks.sceneValid = m_blocks.objectValid = m_blocks.stereoValid = false;
	m_blocks.handAt = 0;
	m_submitSerial++;
}

// Everything the GPU has been given, every generation. Nothing may be
// recorded and not yet handed over when this is called.
bool GXVkPipeline::waitForGpu()
{
	m_settleDue = false;
	m_hostEyesInFlight = 0;
	bool done = true;
	while (!m_flights.empty()) done = finishOldest() && done;
	done = finish(m_inFlight) && done;
	release(m_retired, m_retiredTextures, m_staging);
	openGeneration(false);
	m_doneSerial = m_submitSerial - 1;
	return done;
}

// A frame boundary: the generation that just ended stays with the GPU, and
// the oldest before it is waited for if there is no room for one more (it has
// nearly always finished), which frees the part of the streaming buffer the
// new generation will fill. Nothing may be recorded and not yet handed over
// when this is called. (In display mode finish clocks the wait for the window
// after the eyes under rule 3.) A wait of more than a millisecond is traced
// (BOUNDARY), all of it.
void GXVkPipeline::nextGeneration()
{
	m_settleDue = false;
	m_hostEyesInFlight = 0;
	if (m_flights.size() >= m_flightDepth) {
		const int64_t began = m_trace ? gxvkNanos() : 0;
		while (m_flights.size() >= m_flightDepth) finishOldest();
		if (m_trace) {
			const int64_t waited = gxvkNanos() - began;
			if (waited > 1000000) trace(GXVK_TRACE_BOUNDARY, 0, waited);
		}
	}
	Flight ended;
	ended.serial = m_submitSerial;
	ended.submissions.swap(m_inFlight);
	ended.retired.swap(m_retired);
	ended.retiredTextures.swap(m_retiredTextures);
	// A staging chunk the generation never wrote to stays for the next one.
	if (m_stagingHead != 0 || m_staging.size() != 1) ended.staging.swap(m_staging);
	// A generation that handed nothing over has nothing with the GPU and its
	// part of the buffer is free. What it retired can go at once, unless
	// commands of a generation before it are still on their way: then it goes
	// when the newest of those has finished.
	const bool idle = ended.submissions.empty();
	if (!idle) {
		m_flights.push_back(std::move(ended));
	} else if (m_flights.empty()) {
		release(ended.retired, ended.retiredTextures, ended.staging);
	} else {
		Flight &newest = m_flights.back();
		newest.retired.insert(newest.retired.end(), ended.retired.begin(), ended.retired.end());
		newest.retiredTextures.insert(newest.retiredTextures.end(), ended.retiredTextures.begin(), ended.retiredTextures.end());
		newest.staging.insert(newest.staging.end(), ended.staging.begin(), ended.staging.end());
	}
	openGeneration(!idle);
	// Every generation before the oldest that may still be with the GPU is finished.
	m_doneSerial = m_flights.empty() ? m_submitSerial - 1 : m_flights.front().serial - 1;
}

bool GXVkPipeline::frameBoundary()
{
	if (m_cautious & kWaitEachFrame) return submitAndWait();
	// Whatever is recorded and not handed over yet (an upload the host made
	// between frames) belongs to the generation that ends here.
	const bool sent = submit();
	nextGeneration();
	return sent;
}

bool GXVkPipeline::submitAndWait()
{
	const bool sent = submit();
	return waitForGpu() && sent;
}

void GXVkPipeline::settleIfDue()
{
	if (m_settleDue && !m_hostRecording) frameBoundary();
}

// ---------------------------------------------------------------------------
// The recording thread
// ---------------------------------------------------------------------------

void GXVkPipeline::startRecorder()
{
	// How long the thread looks for the next command before it sleeps, in
	// microseconds (debug.gxvk.threadspin). Between two draws of a frame the
	// game's thread is away for a few microseconds at a time; a thread asleep
	// by then would have to be woken for every draw.
	int spin = gxvkSetting("debug.gxvk.threadspin", "GXVK_THREADSPIN");
	if (spin <= 0) spin = 200;
	if (spin > 20000) spin = 20000;
	m_stream = new GXItemStream(1u << 19, (unsigned)spin); // 4 MB: several frames' worth
	std::thread([this] {
#if defined(__ANDROID__)
		pthread_setname_np(pthread_self(), "gxvk-record");
		m_recorderThread.store((unsigned)gettid());
#endif
		m_recorderStarted.store(true);
		m_stream->run([this](uint32_t op, const uint64_t *words) { replay(op, words); });
	}).detach();
	// Whoever asks for its id next gets it: the host does, once, right after this.
	while (!m_recorderStarted.load()) std::this_thread::yield();
	gxvkLog("recording thread started (debug.gxvk.thread %d): the driver's command calls are made on it; it looks %d microseconds for more before it sleeps",
	        m_threadSetting, spin);
}

void GXVkPipeline::recordConstants(VkCommandBuffer cmd, VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t offset,
                                   uint32_t size, const void *data)
{
	if (size > sizeof(GXVkRecConstants::data)) return; // no caller has that much
	if (!m_stream || cmd == m_uploadCmd) {
		vkCmdPushConstants(cmd, layout, stages, offset, size, data);
		return;
	}
	GXVkRecConstants head;
	head.cmd = cmd;
	head.layout = layout;
	head.stages = stages;
	head.offset = offset;
	head.size = size;
	const size_t lead = offsetof(GXVkRecConstants, data);
	uint8_t *words = (uint8_t *)m_stream->put(GXVkRecConstants::kOp, (uint32_t)((lead + size + 7) / 8));
	memcpy(words, &head, lead);
	memcpy(words + lead, data, size);
}

void GXVkPipeline::replay(uint32_t op, const uint64_t *words)
{
	switch (op) {
#define GXVK_REPLAY(Item) \
	case Item::kOp: { \
		Item item; \
		memcpy(&item, words, sizeof(Item)); \
		play(item); \
		break; \
	}
	GXVK_REPLAY(GXVkRecBindPipeline)
	GXVK_REPLAY(GXVkRecDynamic)
	GXVK_REPLAY(GXVkRecDepthBias)
	GXVK_REPLAY(GXVkRecBlocks)
	GXVK_REPLAY(GXVkRecTexture)
	GXVK_REPLAY(GXVkRecVertexBuffer)
	GXVK_REPLAY(GXVkRecIndexBuffer)
	GXVK_REPLAY(GXVkRecDraw)
	GXVK_REPLAY(GXVkRecDrawIndexed)
	GXVK_REPLAY(GXVkRecVertexInput)
	GXVK_REPLAY(GXVkRecBeginRendering)
	GXVK_REPLAY(GXVkRecEndRendering)
	GXVK_REPLAY(GXVkRecBarrier)
	GXVK_REPLAY(GXVkRecClear)
	GXVK_REPLAY(GXVkRecCopyImage)
	GXVK_REPLAY(GXVkRecViewport)
	GXVK_REPLAY(GXVkRecDepthState)
#undef GXVK_REPLAY
	case GXVkRecConstants::kOp: {
		const size_t lead = offsetof(GXVkRecConstants, data);
		GXVkRecConstants head;
		memcpy(&head, words, lead);
		vkCmdPushConstants(head.cmd, head.layout, head.stages, head.offset, head.size, (const uint8_t *)words + lead);
		break;
	}
	default:
		break;
	}
}

void GXVkPipeline::transition(VkCommandBuffer cmd, GXVkImage &image, VkImageLayout to, bool again)
{
	if (image.layout == to && !again) return;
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
		case VK_IMAGE_LAYOUT_GENERAL: // the foveation pattern: written once, then read by every eye pass
			return {VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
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
	barrier.subresourceRange = {image.aspect, 0, image.levels, 0, image.layers};
	record(GXVkRecBarrier{cmd, from.stage, dest.stage, barrier});
	image.layout = to;
}

void GXVkPipeline::beginPass()
{
	if (m_inPass || !beginCommands()) return;
	GXVkImage &colorImage = targetColor();
	GXVkImage *depthImage = targetDepth();
	if (!depthImage) return;
	transition(colorImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
	transition(*depthImage, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);

	VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
	color.imageView = m_target && m_target->targetView ? m_target->targetView : colorImage.view;
	color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
	color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	VkRenderingAttachmentInfo depth = color;
	depth.imageView = depthImage->view;
	depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	VkRenderingAttachmentInfo stencil = depth;
	// What a clear asked for before the pass began (see clear and beginXRUI).
	if (m_loadClear.color) {
		color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
		color.clearValue.color = m_loadClear.colorValue;
	}
	if (m_loadClear.depth) {
		depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
		depth.clearValue.depthStencil = {m_loadClear.z, m_loadClear.stencilValue};
	}
	if (m_loadClear.stencil) {
		stencil.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
		stencil.clearValue.depthStencil = {m_loadClear.z, m_loadClear.stencilValue};
	}
	VkRenderingAttachmentInfo colors[2] = {color, color};
	if (uiPass()) {
		transition(m_xrUILayer, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
		colors[1].imageView = m_xrUILayer.view;
		if (m_uiLayerClear) {
			colors[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
			colors[1].clearValue = VkClearValue{};
		}
	}
	m_ops.passes++;
	if (color.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) m_ops.loads++;
	if (depth.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD || stencil.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) m_ops.depthLoads++;

	GXVkRecBeginRendering begin{};
	begin.cmd = m_cmd;
	begin.area = {{0, 0}, {colorImage.width, colorImage.height}};
	begin.layers = 1;
	begin.colorCount = uiPass() ? 2 : 1;
	begin.colors[0] = colors[0];
	begin.colors[1] = colors[1];
	begin.depth = depth;
	begin.stencil = stencil;
	record(begin);
	m_inPass = true;
	if (m_target) {
		m_target->usedSubmit = m_submitSerial;
		m_target->usedSubmission = m_submissionSerial;
	}
}

void GXVkPipeline::endPass()
{
	if (!m_inPass) return;
	record(GXVkRecEndRendering{m_cmd});
	m_inPass = false;
	// A texture target is sampled between its passes; the backbuffer is not.
	if (m_target) transition(m_target->image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

// ---------------------------------------------------------------------------
// Render targets
// ---------------------------------------------------------------------------

GXVkImage *GXVkPipeline::targetDepth()
{
	if (!m_target) return &m_backDepth;
	const uint32_t width = m_target->image.width, height = m_target->image.height;
	const uint64_t key = ((uint64_t)width << 32) | height;
	const auto found = m_targetDepths.find(key);
	if (found != m_targetDepths.end()) return found->second.image ? &found->second : nullptr;
	GXVkImage &image = m_targetDepths[key];
	if (!createImage(image, width, height, m_backDepth.format, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
	                 VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) {
		destroyImage(image); // stays in the map empty: logged once, not retried every draw
		return nullptr;
	}
	return &image;
}

// Direct3D draws into level 0 of a texture. The image is created (or
// recreated) with its CPU bytes as the starting contents, as the GLES backend
// uploads a texture before attaching it. From then on what is drawn is the
// truth: m_gl.fbo tells the Direct3D layer the CPU bytes are behind.
void GXVkPipeline::setRenderTarget(WebGLDevice *, WebGLTexture *texture)
{
	if (!m_ready) return;
	endPass(); // on the old target, which goes back to being sampled
	m_bound.dynamicValid = false; // the scissor follows the target's size

	GXVkTexture *target = nullptr;
	if (texture && !texture->m_levels.empty()) {
		// Every render target the engine makes is A8R8G8B8 or X8R8G8B8.
		if (texture->m_format != D3DFMT_A8R8G8B8 && texture->m_format != D3DFMT_X8R8G8B8) {
			static bool s_warned = false;
			if (!s_warned) gxvkLog("render target format %d is not supported: drawing to the backbuffer", (int)texture->m_format);
			s_warned = true;
		} else {
			target = ensureTexture(texture, true);
			if (target) texture->m_gl.fbo = 1;
		}
	}
	m_target = target;
}

void GXVkPipeline::readbackRenderTarget(WebGLTexture *texture)
{
	if (!m_ready || !texture || texture->m_levels.empty()) return;
	GXVkTexture *target = (GXVkTexture *)texture->m_gl.backend;
	if (!target || !target->renderTarget || !target->image.image) return;
	WebGLSurface *surface = texture->m_levels[0];
	const uint32_t width = target->image.width, height = target->image.height;
	if (surface->m_width != width || surface->m_height != height) return;
	if (surface->m_bits.size() < (size_t)height * surface->m_pitch || (size_t)surface->m_pitch < (size_t)width * 4) return;

	// B8G8R8A8 is Direct3D's A8R8G8B8 byte for byte, and rows are already in
	// Direct3D's order.
	std::vector<uint8_t> bytes;
	if (!readImage(target->image, bytes)) return;
	for (uint32_t y = 0; y < height; y++) {
		memcpy(surface->m_bits.data() + (size_t)y * surface->m_pitch, bytes.data() + (size_t)y * width * 4, (size_t)width * 4);
	}
}

// ---------------------------------------------------------------------------
// XR frame: the composed image, the world before the UI, and the UI alone
// ---------------------------------------------------------------------------

void GXVkPipeline::beginXRFrame(bool split, bool elideOrdinaryWorld)
{
	if (!m_ready) return;
	m_xrElision.configure(split && elideOrdinaryWorld);
	m_xrSplitRequested = split;
	if (m_xrUI) endPass(); // a frame that never reached Present: back to one output
	m_xrUI = false;
	// A frame that went by without a stereo pass: the next one proves itself again.
	if (!m_xrStereoSeen) {
		m_xrStereoCoverage = false;
		m_xrStereoProbeWait = 0;
	}
	m_xrStereoSeen = false;
	m_xrStereoActive = m_xrStereoReady = false;
	m_stereoHanded = false;
	// A skipped render keeps the last published pair; only asking for the
	// composed image alone withdraws it.
	if (!split) m_xrSplitReady = false;
}

// From here to Present, what is drawn to the backbuffer is the UI. Keeps the
// frame as it stands (the world) unless told the stereo pass makes it
// unnecessary, and starts the UI layer transparent.
bool GXVkPipeline::beginXRUI(bool elideWorldCopy)
{
	if (!m_ready || !m_xrSplitRequested || m_xrUI || m_target) return false;
	if (!m_xrUILayer.image) {
		const uint32_t width = m_backColor.width, height = m_backColor.height;
		const bool ok =
			createImage(m_xrWorld, width, height, m_backColor.format,
			            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
			            VK_IMAGE_ASPECT_COLOR_BIT) &&
			createImage(m_xrUILayer, width, height, m_backColor.format,
			            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
			            VK_IMAGE_ASPECT_COLOR_BIT);
		if (!ok) {
			destroyImage(m_xrWorld);
			destroyImage(m_xrUILayer);
			gxvkLog("XR layer images could not be made: the composed image stays the only one");
			return false;
		}
		gxvkLog("XR world and UI layers %ux%u", width, height);
	}
	endPass();
	if (!beginCommands()) return false;

	// Never keep a world that has draws left out of it.
	m_xrWorldValid = m_xrElision.pendingComplete() && !(elideWorldCopy && m_xrStereoReady);
	if (m_xrWorldValid) {
		transition(m_backColor, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		transition(m_xrWorld, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		VkImageCopy region{};
		region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
		region.extent = {m_backColor.width, m_backColor.height, 1};
		record(GXVkRecCopyImage{m_cmd, m_backColor.image, m_xrWorld.image, region});
		transition(m_xrWorld, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	}

	m_xrUI = true;
	m_uiLayerClear = !(m_cautious & kTargetsReadBack);
	beginPass();
	const bool cleared = m_uiLayerClear && m_inPass;
	m_uiLayerClear = false;
	if (!m_inPass) {
		m_xrUI = false;
		return false;
	}
	if (cleared) return true;
	VkClearAttachment transparent{};
	transparent.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	transparent.colorAttachment = 1;
	VkClearRect all{};
	all.rect = {{0, 0}, {m_xrUILayer.width, m_xrUILayer.height}};
	all.layerCount = 1;
	GXVkRecClear clearing{};
	clearing.cmd = m_cmd;
	clearing.count = 1;
	clearing.attachments[0] = transparent;
	clearing.rect = all;
	record(clearing);
	return true;
}

// ---------------------------------------------------------------------------
// XR frame: the world again, once for each eye
// ---------------------------------------------------------------------------

void GXVkPipeline::destroyEyes()
{
	destroyImage(m_eyeColor);
	destroyImage(m_eyeDepth);
	destroyImage(m_eyeRate);
	m_eyeRateValid = m_eyeRateTried = false;
	m_eyeInPass = false;
	m_xrStereoActive = m_xrStereoReady = m_xrStereoCoverage = false;
	m_xrStereoProbeWait = 0;
}

bool GXVkPipeline::beginEyePass()
{
	if (m_eyeInPass) return true;
	if (!m_eyeColor.image || !m_eyeDepth.image) return false;
	if (!m_eyeRecording) {
		settleIfDue();
		caughtUp(); // the frame's commands may be on their way into a buffer of the same pool
		VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
		begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		if (!gxvkOk(vkBeginCommandBuffer(m_eyeCmd, &begin), "vkBeginCommandBuffer(eyes)")) return false;
		m_eyeRecording = true;
		m_eyeBound = Bound{};
	}
	if (!m_blocks.stereoValid) {
		m_blocks.stereoAt = (uint32_t)ringAlloc(sizeof(m_stereo), m_uniformAlign);
		memcpy(m_ring.mapped + m_blocks.stereoAt, &m_stereo, sizeof(m_stereo));
		m_blocks.stereoValid = true;
	}
	transition(m_eyeCmd, m_eyeColor, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
	transition(m_eyeCmd, m_eyeDepth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);

	// Empty means transparent: alpha in an eye image is "the game drew here".
	VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
	color.imageView = m_eyeColor.view;
	color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	color.loadOp = m_eyeClear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
	color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	VkRenderingAttachmentInfo depth = color;
	depth.imageView = m_eyeDepth.view;
	depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	depth.clearValue.depthStencil = {1.0f, 0};
	// A pass taken up again after one that did not keep its depth: defined, and counted.
	if (!m_eyeClear && !m_eyeDepthKept) {
		depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
		m_ops.eyeDepthLost++;
	}
	m_eyeDepthKept = m_eyeKeepDepthFrames > 0 || m_captureEvery > 0 || (m_cautious & kEyeDepthStored) != 0 ||
	                 (!m_xrStereoCoverage && m_xrStereoProbeWait == 0) || m_ringLast > kRingHalf / 2 ||
	                 m_ringHead - m_ringBase > kRingHalf / 2;
	if (!m_eyeDepthKept) depth.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;

	GXVkRecBeginRendering begin{};
	begin.cmd = m_eyeCmd;
	begin.area = {{0, 0}, {m_eyeColor.width, m_eyeColor.height}};
	begin.layers = 1;
	begin.viewMask = 3; // both layers, one draw each
	begin.colorCount = 1;
	begin.colors[0] = color;
	begin.depth = begin.stencil = depth;
	if (m_eyeRateValid && (m_densityMap || m_shadingRate)) {
		begin.rate = m_densityMap ? 1 : 2;
		begin.rateView = m_eyeRate.view;
		begin.rateTexel = m_rateTexel;
	}
	record(begin);
	m_eyeInPass = true;
	m_eyeClear = false;
	m_ops.eyePasses++;
	m_eyePassesThisFrame++;
	return true;
}

void GXVkPipeline::endEyePass()
{
	if (!m_eyeInPass) return;
	record(GXVkRecEndRendering{m_eyeCmd});
	m_eyeInPass = false;
	transition(m_eyeCmd, m_eyeColor, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); // as the XR host samples it
}

// The foveation pattern for the eye images as they are now: full resolution
// around where each eye looks straight ahead, a half and then a quarter each
// way further out. The device reads a density map when a pass that names it
// is begun, so the pattern is finished on the GPU before any such pass is
// recorded: both waits here happen once for a size and a pair of axes.
bool GXVkPipeline::buildEyeRate()
{
	const int level = m_foveation % 10;
	// Distance from the axis, in half-images, where a half and where a quarter begins.
	const float halfFrom = level >= 3 ? 0.40f : level == 2 ? 0.55f : 0.70f;
	const float quarterFrom = level >= 3 ? 0.75f : level == 2 ? 0.90f : 1e9f;
	const uint32_t width = (m_eyeColor.width + m_rateTexel.width - 1) / m_rateTexel.width;
	const uint32_t height = (m_eyeColor.height + m_rateTexel.height - 1) / m_rateTexel.height;
	m_eyeRateValid = false;
	if (!width || !height || level < 1 || level > 3) return false;
	submitAndWait(); // nothing recorded may still name the old pattern
	if (m_eyeRate.width != width || m_eyeRate.height != height || m_eyeRate.layers != m_rateLayers) {
		destroyImage(m_eyeRate);
		const bool made = createImage(m_eyeRate, width, height, m_densityMap ? VK_FORMAT_R8G8_UNORM : VK_FORMAT_R8_UINT,
		                              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
		                                  (m_densityMap ? VK_IMAGE_USAGE_FRAGMENT_DENSITY_MAP_BIT_EXT :
		                                                  VK_IMAGE_USAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR),
		                              VK_IMAGE_ASPECT_COLOR_BIT, 1, nullptr, m_rateLayers);
		if (!made) {
			destroyImage(m_eyeRate);
			gxvkLog("fixed foveation: no %ux%u pattern image, the eye images are drawn whole", width, height);
			return false;
		}
	}
	if (!beginCommands()) return false;
	transition(m_eyeRate, VK_IMAGE_LAYOUT_GENERAL);
	VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
	color.imageView = m_eyeRate.view;
	color.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
	color.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	VkRenderingInfo info{VK_STRUCTURE_TYPE_RENDERING_INFO};
	info.renderArea = {{0, 0}, {width, height}};
	info.layerCount = m_rateLayers;
	info.colorAttachmentCount = 1;
	info.pColorAttachments = &color;
	vkCmdBeginRendering(direct(m_cmd), &info);
	// Each row of each layer as runs of one zone; one clear for each zone.
	std::vector<VkClearRect> runs[3];
	unsigned tiles[3] = {0, 0, 0};
	for (uint32_t layer = 0; layer < m_rateLayers; layer++) {
		// One layer for both eyes: around the middle between their axes.
		const float ax = m_rateLayers == 2 ? m_eyeAxes[layer * 2] : 0.5f * (m_eyeAxes[0] + m_eyeAxes[2]);
		const float ay = m_rateLayers == 2 ? m_eyeAxes[layer * 2 + 1] : 0.5f * (m_eyeAxes[1] + m_eyeAxes[3]);
		const float cx = (ax + 1.0f) * 0.5f * (float)m_eyeColor.width;
		const float cy = (1.0f - ay) * 0.5f * (float)m_eyeColor.height; // the images are top row first
		for (uint32_t y = 0; y < height; y++) {
			const float dy = (((float)y + 0.5f) * (float)m_rateTexel.height - cy) / (0.5f * (float)m_eyeColor.height);
			uint32_t start = 0;
			int zone = -1;
			for (uint32_t x = 0; x <= width; x++) {
				int here = -1;
				if (x < width) {
					const float dx = (((float)x + 0.5f) * (float)m_rateTexel.width - cx) / (0.5f * (float)m_eyeColor.width);
					const float distance = sqrtf(dx * dx + dy * dy);
					here = distance < halfFrom ? 0 : distance < quarterFrom ? 1 : 2;
					tiles[here]++;
				}
				if (here == zone) continue;
				if (zone >= 0) {
					VkClearRect run{};
					run.rect = {{(int32_t)start, (int32_t)y}, {x - start, 1}};
					run.baseArrayLayer = layer;
					run.layerCount = 1;
					runs[zone].push_back(run);
				}
				zone = here;
				start = x;
			}
		}
	}
	for (int zone = 0; zone < 3; zone++) {
		if (runs[zone].empty()) continue;
		VkClearAttachment value{};
		value.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		value.colorAttachment = 0;
		if (m_densityMap) {
			// Density each way: 1, 1/2, 1/4.
			value.clearValue.color.float32[0] = value.clearValue.color.float32[1] = zone == 0 ? 1.0f : zone == 1 ? 0.5f : 0.25f;
		} else {
			// log2 of the width in bits 2 and 3, of the height in bits 0 and 1: 1x1, 2x2, 4x4 pixels a shade.
			value.clearValue.color.uint32[0] = zone == 0 ? 0u : zone == 1 ? 5u : 10u;
		}
		vkCmdClearAttachments(direct(m_cmd), 1, &value, (uint32_t)runs[zone].size(), runs[zone].data());
	}
	vkCmdEndRendering(direct(m_cmd));
	// A density map is read on the CPU side when a pass that names it is
	// begun: what was written is made visible to that read before the wait.
	VkImageMemoryBarrier seen{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
	seen.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	seen.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
	seen.oldLayout = seen.newLayout = VK_IMAGE_LAYOUT_GENERAL;
	seen.srcQueueFamilyIndex = seen.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	seen.image = m_eyeRate.image;
	seen.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, m_rateLayers};
	vkCmdPipelineBarrier(direct(m_cmd), VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 0,
	                     nullptr, 1, &seen);
	if (!submitAndWait()) return false;
	memcpy(m_eyeRateAxes, m_eyeAxes, sizeof(m_eyeAxes));
	m_eyeRateValid = true;
	const unsigned all = tiles[0] + tiles[1] + tiles[2];
	gxvkLog("fixed foveation %d by %s: pattern %ux%u for a %ux%u image, %u layer(s); axes %.2f %.2f and %.2f %.2f; %u%% of the image whole, %u%% at a half each way, %u%% at a quarter",
	        m_foveation, m_densityMap ? "density map" : "shading rate", width, height, m_eyeColor.width, m_eyeColor.height,
	        m_rateLayers, m_eyeAxes[0], m_eyeAxes[1], m_eyeAxes[2], m_eyeAxes[3], all ? 100 * tiles[0] / all : 0,
	        all ? 100 * tiles[1] / all : 0, all ? 100 * tiles[2] / all : 0);
	return true;
}

bool GXVkPipeline::beginXRStereo(int width, int height, const float *left, const float *right, const float *board,
                                 float aspect, const float *camera, bool /*atlas*/, bool /*multiview*/)
{
	m_xrStereoActive = m_xrStereoReady = false;
	m_xrStereoDraws = 0;
	if (!m_ready || !m_multiview || !m_xrSplitRequested || m_target || width < 64 || height < 64 || width > 2560 ||
	    height > 2560 || !left || !right || !board || !camera || !gxXrStereoAspectValid(aspect)) return false;
	for (int i = 0; i < 16; i++) {
		if (!std::isfinite(left[i]) || !std::isfinite(right[i]) || !std::isfinite(board[i]) || !std::isfinite(camera[i]))
			return false;
	}
	if ((uint32_t)width != m_eyeColor.width || (uint32_t)height != m_eyeColor.height) {
		submitAndWait(); // nothing recorded may still name the old images
		destroyEyes();
		const bool ok =
			createImage(m_eyeColor, (uint32_t)width, (uint32_t)height, m_backColor.format,
			            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
			            VK_IMAGE_ASPECT_COLOR_BIT, 1, nullptr, 2) &&
			createImage(m_eyeDepth, (uint32_t)width, (uint32_t)height, m_backDepth.format,
			            VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
			            1, nullptr, 2);
		if (!ok) {
			destroyEyes();
			gxvkLog("stereo world pass: no %dx%d eye images, the flat board stays", width, height);
			return false;
		}
		gxvkLog("stereo world pass: %dx%d for each eye, both eyes in one pass", width, height);
	}
	memcpy(m_stereo.eyes[0], left, sizeof(m_stereo.eyes[0]));
	memcpy(m_stereo.eyes[1], right, sizeof(m_stereo.eyes[1]));
	memcpy(m_stereo.board, board, sizeof(m_stereo.board));
	memcpy(m_stereo.camera, camera, sizeof(m_stereo.camera));
	m_stereo.aspect = aspect;
	m_blocks.stereoValid = false;

	if ((m_densityMap || m_shadingRate) &&
	    (!m_eyeRateTried || memcmp(m_eyeAxes, m_eyeRateAxes, sizeof(m_eyeAxes)) != 0)) {
		// Once for a size and a pair of axes; if it fails the images are drawn whole.
		buildEyeRate();
		m_eyeRateTried = true;
		memcpy(m_eyeRateAxes, m_eyeAxes, sizeof(m_eyeAxes));
	}

	// Opened now, so the images are emptied even if nothing is drawn into them.
	endEyePass();
	m_eyeClear = true;
	if (!reserveRing(0) || !beginEyePass()) return false;
	m_xrStereoActive = m_xrStereoSeen = true;
	return true;
}

void GXVkPipeline::endXRStereo()
{
	if (!m_xrStereoActive) return;
	m_xrStereoActive = false;
	// Draws were recorded, but every one of them may have landed off the board
	// or outside both eyes. The host hides the flat board only for eye images
	// that were seen to hold something: looked at once when a pass first has
	// draws, and again every 120 passes while they stay empty. A pass that is
	// looked at costs a wait for the GPU; one that is trusted costs nothing.
	// The measurement without eye draws shows its empty images all the same.
	if (m_cautious & kNoEyeDraws) m_xrStereoCoverage = true;
	if (m_xrStereoDraws && !m_xrStereoCoverage && m_xrStereoProbeWait == 0) {
		bool covered = true;
		std::vector<uint8_t> pixels;
		for (uint32_t eye = 0; eye < 2; eye++) {
			unsigned alpha = 0, rgb = 0;
			const bool read = readImage(m_eyeColor, pixels, eye);
			for (size_t i = 0; read && i + 3 < pixels.size(); i += 4) {
				alpha += pixels[i + 3] > 0;
				rgb += (pixels[i] | pixels[i + 1] | pixels[i + 2]) != 0;
			}
			const bool valid = read && alpha >= 64;
			covered = covered && valid;
			gxvkLog("stereo world pass: eye %u has %u covered pixels, %u with colour: %s", eye, alpha, rgb,
			        valid ? "visible" : "EMPTY, the flat board stays");
		}
		m_xrStereoCoverage = covered;
		m_xrStereoProbeWait = 120;
	} else if (m_xrStereoProbeWait) {
		m_xrStereoProbeWait--;
	}
	m_xrStereoReady = m_xrStereoDraws > 0 && m_xrStereoCoverage;
	if ((m_xrStereoPasses++ % 600) == 0)
		gxvkLog("stereo world pass %u: %u draws for both eyes, %s", m_xrStereoPasses, m_xrStereoDraws,
		        m_xrStereoReady ? "shown" : "not shown");
}

// ---------------------------------------------------------------------------
// XR frame: the backend's own draws into the eye images
// ---------------------------------------------------------------------------

// The GLES backend's two programs (XRDecorationShader.h, XRHandShadowShader.h)
// in this backend's dialect: both eyes at once, blocks in place of loose
// uniforms. What they compute is the same, line for line.
static const char *const kGxvkEyeVertexHead =
	"#version 450\n"
	"#extension GL_EXT_multiview : require\n"
	"precision highp float;\n"
	"layout(location=0) in vec3 p;\n";
static const char *const kGxvkEyeVertexBody =
	"layout(location=1) out highp vec3 local;\n"
	"void main() {\n"
	"  gl_Position = uXrEyes[gl_ViewIndex] * vec4(p, 1.0);\n"
	"  gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5;\n" // OpenGL's depth range to Vulkan's
	"  local = (uXrBoard * vec4(p, 1.0)).xyz;\n";
static const char *const kGxvkBoardEdges =
	"abs(local.x) > 0.5 || abs(local.y) > uXrAspect * 0.5 || local.z < -0.15 || local.z > "
	GX_XR_BOARD_CEILING_GLSL("uXrBoard");

// The board's frame and cut faces, and the feedback drawn on it (rings, the
// landing dot). They share the world's depth in each eye. Only feedback
// (alpha 1) is cut off at the board's edges; the frame (alpha 0) reaches below.
static std::string gxvkDecorationVertex()
{
	return std::string(kGxvkEyeVertexHead) + "layout(location=1) in vec4 c;\n" + gxff::kStereoBlock +
	       "layout(location=0) out vec4 color;\n" + kGxvkEyeVertexBody + "  color = c;\n}\n";
}
static std::string gxvkDecorationFragment()
{
	return std::string("#version 450\nprecision mediump float;\n") + gxff::kStereoBlock +
	       "layout(location=0) in vec4 color;\n"
	       "layout(location=1) in highp vec3 local;\n"
	       "layout(location=0) out vec4 frag;\n"
	       "void main() {\n"
	       "  if (color.a > 0.5 && (" + kGxvkBoardEdges + ")) discard;\n"
	       "  frag = vec4(color.rgb, 1.0);\n"
	       "}\n";
}

// A soft shadow of the hand, cast straight down onto the terrain: a patch
// draped on the ground, darkened where a capsule of the hand is above it.
static std::string gxvkHandShadowVertex()
{
	return std::string(kGxvkEyeVertexHead) + gxff::kStereoBlock + kGxvkEyeVertexBody + "}\n";
}
static std::string gxvkHandShadowFragment()
{
	return std::string("#version 450\nprecision highp float;\n") + gxff::kStereoBlock + kGxvkHandBlock +
	       "layout(location=1) in highp vec3 local;\n"
	       "layout(location=0) out vec4 frag;\n"
	       "void main() {\n"
	       "  if (" + kGxvkBoardEdges + ") discard;\n"
	       "  float shade = 0.0;\n"
	       "  for (int i = 0; i < 24; ++i) {\n"
	       "    if (i >= capCount) break;\n"
	       "    vec2 pa = local.xy - capA[i].xy, ba = capB[i].xy - capA[i].xy;\n"
	       "    float t = clamp(dot(pa, ba) / max(dot(ba, ba), 1e-9), 0.0, 1.0);\n"
	       "    float d = length(pa - ba * t) - capA[i].w;\n"
	       // Height of this piece of hand above THIS fragment, in metres: hills
	       // catch a tighter, darker shadow than the valley beside them.
	       "    float h = (mix(capA[i].z, capB[i].z, t) - local.z) / metre;\n"
	       "    if (h < -0.015) continue;\n"
	       "    h = max(h, 0.0);\n"
	       "    float pen = (0.0025 + 0.16 * min(h, 0.35)) * metre;\n"
	       "    float dark = mix(0.66, 0.14, smoothstep(0.0, 0.35, h)) * (1.0 - smoothstep(0.35, 0.50, h));\n"
	       "    shade = max(shade, (1.0 - smoothstep(-0.35 * pen, pen, d)) * dark);\n"
	       "  }\n"
	       "  shade *= strength;\n"
	       "  if (shade < 0.004) discard;\n"
	       "  frag = vec4(0.0, 0.0, 0.0, shade);\n"
	       "}\n";
}

VkPipeline GXVkPipeline::eyeOverlayPipeline(VkPipeline &cached, bool &failed, const char *name, const std::string &vertex,
                                            const std::string &fragment, const VkPipelineColorBlendAttachmentState &blend)
{
	if (cached != VK_NULL_HANDLE || failed) return cached;
	std::vector<uint32_t> vertexSpirv, fragmentSpirv;
	VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
	if (gxvkCompileGLSL(false, vertex, vertexSpirv) && gxvkCompileGLSL(true, fragment, fragmentSpirv)) {
		VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
		info.codeSize = vertexSpirv.size() * 4;
		info.pCode = vertexSpirv.data();
		gxvkOk(vkCreateShaderModule(m_device, &info, nullptr, &vs), "vkCreateShaderModule(vertex)");
		info.codeSize = fragmentSpirv.size() * 4;
		info.pCode = fragmentSpirv.data();
		gxvkOk(vkCreateShaderModule(m_device, &info, nullptr, &fs), "vkCreateShaderModule(fragment)");
	}
	// Built for the eye images' formats, which never change: it outlives them.
	const VkFormat format = m_backColor.format;
	if (vs && fs) cached = buildPipeline(vs, fs, gxvkTopologyClass(D3DPT_TRIANGLELIST), blend, 1, &format, 3);
	if (vs) vkDestroyShaderModule(m_device, vs, nullptr);
	if (fs) vkDestroyShaderModule(m_device, fs, nullptr);
	if (cached == VK_NULL_HANDLE) {
		failed = true;
		gxvkLog("the %s pipeline could not be built: it is not drawn", name);
	}
	return cached;
}

// A triangle list of the backend's own, in world coordinates, into both eyes.
void GXVkPipeline::drawEyeOverlay(VkPipeline pipeline, const float *vertices, uint32_t count, uint32_t floatsPerVertex,
                                  bool depthWrite, bool pulledForward, const GXVkHandBlock *hand)
{
	if (m_cautious & kNoEyeDraws) return; // the measurement leaves these out too
	const VkDeviceSize bytes = (VkDeviceSize)count * floatsPerVertex * sizeof(float);
	if (!reserveRing(bytes + sizeof(GXVkHandBlock) + m_uniformAlign + 64) || !beginEyePass()) return;
	if (hand) {
		m_blocks.handAt = (uint32_t)ringAlloc(sizeof(*hand), m_uniformAlign);
		memcpy(m_ring.mapped + m_blocks.handAt, hand, sizeof(*hand));
	}
	const VkDeviceSize at = ringAlloc(bytes, 4);
	memcpy(m_ring.mapped + at, vertices, (size_t)bytes);

	const VkCommandBuffer cmd = m_eyeCmd;
	Bound &bound = m_eyeBound;
	record(GXVkRecBindPipeline{cmd, pipeline}, false);
	bound.pipeline = pipeline;

	GXVkDynamicState state{};
	state.zEnable = TRUE;
	state.zWrite = depthWrite ? TRUE : FALSE;
	state.zFunc = D3DCMP_LESSEQUAL;
	state.cullMode = D3DCULL_NONE;
	state.stencilFunc = D3DCMP_ALWAYS;
	state.stencilFail = state.stencilZFail = state.stencilPass = D3DSTENCILOP_KEEP;
	state.vpW = m_eyeColor.width;
	state.vpH = m_eyeColor.height;
	state.vpMaxZ = 1.0f;
	state.topology = D3DPT_TRIANGLELIST;
	record(GXVkRecDynamic{cmd, state, {m_eyeColor.width, m_eyeColor.height}}, false);
	if (pulledForward) {
		// The GLES backend's glPolygonOffset(-2, -2): a patch lying on the
		// terrain must win against the terrain it lies on.
		record(GXVkRecDepthBias{cmd, -2.0f, 0.0f, -2.0f}, false);
	}
	bound.dynamicValid = false; // not a state Direct3D could have asked for
	bindBlocks(cmd, bound);

	GXVkRecVertexInput input{};
	input.cmd = cmd;
	input.stride = floatsPerVertex * (uint32_t)sizeof(float);
	input.count = floatsPerVertex >= 7 ? 2 : 1;
	input.parts[0] = {0, VK_FORMAT_R32G32B32_SFLOAT, 0};
	input.parts[1] = {1, VK_FORMAT_R32G32B32A32_SFLOAT, 3 * (uint32_t)sizeof(float)};
	record(input, false);
	bound.vertexInput = ~0ull;

	record(GXVkRecVertexBuffer{cmd, m_ring.buffer, at}, false);
	bound.vertexBuffer = m_ring.buffer;
	bound.vertexOffset = at;
	record(GXVkRecDraw{cmd, count, 0});
}

// Seven floats a vertex: position, then colour with alpha saying whether the
// board's edges cut it off.
void GXVkPipeline::drawXRDecorations(const float *vertices, int count)
{
	if (!m_ready || !m_xrStereoReady || !vertices || count <= 0 || count > 200000 || count % 3) return;
	VkPipelineColorBlendAttachmentState blend{};
	blend.colorWriteMask = 0xF;
	const VkPipeline pipeline =
		eyeOverlayPipeline(m_decorPipeline, m_decorFailed, "decoration", gxvkDecorationVertex(), gxvkDecorationFragment(), blend);
	if (pipeline != VK_NULL_HANDLE) drawEyeOverlay(pipeline, vertices, (uint32_t)count, 7, true, false);
}

// The world already in the eye images is multiplied by (1 - shade). Alpha is
// left alone, so what shows of the room is exactly what the world left
// showing. Depth is tested but not written: the patch must not hide the
// feedback drawn after it.
void GXVkPipeline::drawXRHandShadow(const float *xyz, int count, const float *capA, const float *capB, int capCount,
                                    float metre, float strength)
{
	if (!m_ready || !m_xrStereoReady || !xyz || !capA || !capB || count <= 0 || count > 60000 || count % 3 ||
	    capCount <= 0 || capCount > GX_XR_HAND_SHADOW_CAPSULES || !(metre > 0) || !(strength > 0)) return;
	VkPipelineColorBlendAttachmentState blend{};
	blend.blendEnable = VK_TRUE;
	blend.srcColorBlendFactor = VK_BLEND_FACTOR_ZERO;
	blend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
	blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
	blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
	blend.colorBlendOp = blend.alphaBlendOp = VK_BLEND_OP_ADD;
	blend.colorWriteMask = 0xF;
	const VkPipeline pipeline =
		eyeOverlayPipeline(m_handPipeline, m_handFailed, "hand shadow", gxvkHandShadowVertex(), gxvkHandShadowFragment(), blend);
	if (pipeline == VK_NULL_HANDLE) return;

	GXVkHandBlock block{};
	memcpy(block.capA, capA, (size_t)capCount * 4 * sizeof(float));
	memcpy(block.capB, capB, (size_t)capCount * 4 * sizeof(float));
	block.metre = metre;
	block.strength = strength > 1 ? 1.0f : strength;
	block.capCount = capCount;
	drawEyeOverlay(pipeline, xyz, (uint32_t)count, 3, false, true, &block);
}

bool GXVkPipeline::readXRImage(GXImage which, int eye, std::vector<uint8_t> &rgba, int &width, int &height)
{
	uint32_t layer = 0;
	GXVkImage *image = const_cast<GXVkImage *>(xrImage(which, eye, &layer));
	if (!image) return false;
	width = (int)image->width;
	height = (int)image->height;
	return readImage(*image, rgba, layer);
}

const GXVkImage *GXVkPipeline::xrImage(GXImage which, int eye, uint32_t *layer) const
{
	if (!m_ready) return nullptr;
	const GXVkImage *image = nullptr;
	if (layer) *layer = 0;
	switch (which) {
	case GXImage::Composed: image = m_xrElision.composedComplete ? &m_backColor : nullptr; break;
	case GXImage::World:
		image = m_xrWorldValid && !m_xrElision.pendingMissing && m_xrElision.composedComplete ? &m_xrWorld : nullptr;
		break;
	case GXImage::UI: image = &m_xrUILayer; break;
	case GXImage::Stereo:
		// Display mode: at Present this frame's eye images became the pictures'.
		image = m_xrStereoReady && (eye == 0 || eye == 1) ? (m_stereoHanded && m_pictures ? &m_pictures->stereo : &m_eyeColor) : nullptr;
		if (layer) *layer = (uint32_t)eye;
		break;
	default: break;
	}
	return image && image->image ? image : nullptr;
}

// Blocks until the GPU has finished everything recorded so far.
bool GXVkPipeline::readImage(GXVkImage &image, std::vector<uint8_t> &bytes, uint32_t layer)
{
	// The eyes' commands run after the frame's. A copy recorded now would run
	// ahead of them, so whatever is recorded for the eyes is run first.
	if (m_eyeRecording && !submitAndWait()) return false;
	const VkDeviceSize size = (VkDeviceSize)image.width * image.height * 4;
	GXVkBuffer buffer;
	if (!createBuffer(buffer, size, VK_BUFFER_USAGE_TRANSFER_DST_BIT)) return false;
	endPass();
	bool ok = beginCommands();
	if (ok) {
		const VkImageLayout before = image.layout;
		transition(image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		VkBufferImageCopy region{};
		region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, layer, 1};
		region.imageExtent = {image.width, image.height, 1};
		vkCmdCopyImageToBuffer(direct(m_cmd), image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer.buffer, 1, &region);
		if (before != VK_IMAGE_LAYOUT_UNDEFINED) transition(image, before);
		ok = submitAndWait();
	}
	if (ok) bytes.assign(buffer.mapped, buffer.mapped + size);
	destroyBuffer(buffer);
	return ok;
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
	const int64_t targetWidth = targetColor().width, targetHeight = targetColor().height;
	const int64_t x1 = x0 + vp.Width < targetWidth ? x0 + vp.Width : targetWidth;
	const int64_t y1 = y0 + vp.Height < targetHeight ? y0 + vp.Height : targetHeight;
	if (x1 <= x0 || y1 <= y0) return;

	VkClearAttachment attachments[3]{};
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
		color.clearValue.color.float32[3] = m_target ? (float)(argb >> 24) / 255.0f : 1.0f;
		// As glClear does with two draw buffers: the UI layer is cleared too.
		if (uiPass()) {
			attachments[count] = color;
			attachments[count++].colorAttachment = 1;
		}
		// Only a full clear of the backbuffer replaces world pixels that were left out.
		if (!m_target && x0 == 0 && y0 == 0 && vp.Width == m_backColor.width && vp.Height == m_backColor.height)
			m_xrElision.fullClear();
	}
	if (flags & (D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL)) {
		VkClearAttachment &depth = attachments[count++];
		if (flags & D3DCLEAR_ZBUFFER) depth.aspectMask |= VK_IMAGE_ASPECT_DEPTH_BIT;
		if (flags & D3DCLEAR_STENCIL) depth.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
		depth.clearValue.depthStencil = {z, (uint32_t)stencil};
	}
	if (count == 0) return;

	// The whole target, before its pass has begun: the pass starts cleared,
	// and nothing is read back from memory first.
	if (!m_inPass && x0 == 0 && y0 == 0 && x1 == targetWidth && y1 == targetHeight && !(m_cautious & kTargetsReadBack)) {
		m_loadClear = LoadClear();
		m_loadClear.color = (flags & D3DCLEAR_TARGET) != 0;
		m_loadClear.depth = (flags & D3DCLEAR_ZBUFFER) != 0;
		m_loadClear.stencil = (flags & D3DCLEAR_STENCIL) != 0;
		m_loadClear.colorValue = attachments[0].clearValue.color; // the first entry is the colour, if there is one
		m_loadClear.z = z;
		m_loadClear.stencilValue = (uint32_t)stencil;
		beginPass();
		m_loadClear = LoadClear();
		return;
	}

	beginPass();
	if (!m_inPass) return;
	VkClearRect rect{};
	rect.rect = {{(int32_t)x0, (int32_t)y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}};
	rect.layerCount = 1;
	GXVkRecClear clearing{};
	clearing.cmd = m_cmd;
	clearing.count = count;
	for (uint32_t i = 0; i < count; i++) clearing.attachments[i] = attachments[i];
	clearing.rect = rect;
	record(clearing);
}

void GXVkPipeline::present()
{
	if (!m_ready) return;
	// Handed to the GPU and not waited for here (see m_submitSerial).
	{
		GXVkTimed timed(m_sampling, m_nsPresent);
		if (m_present) displayCapture(); // what the display thread will draw from, before the frame is handed over
		m_gatePresent = true;
		submit();
		m_gatePresent = false;
	}
	m_settleDue = true;
	// A frame whose eye pass was taken up again: the next ones keep their depth.
	if (m_eyePassesThisFrame > 1) m_eyeKeepDepthFrames = 600;
	else if (m_eyeKeepDepthFrames) m_eyeKeepDepthFrames--;
	m_eyePassesThisFrame = 0;
	if (m_sampling) m_sampledFrames++;
	m_frame++;
	m_sampling = (m_frame & 7) == 0;
	m_detail = (m_frame & 63) == 32;
	// What this frame produced is what the host may show until the next one.
	m_xrElision.publish(m_xrStereoReady, m_xrUI);
	m_xrSplitReady = m_xrUI;
	m_xrUI = false;

	// What the backend is doing, for the log: early on, then every 600 frames.
	if (m_frame == 1 || m_frame == 60 || m_frame % 600 == 0) {
		const unsigned frames = m_frame - m_statsFrame;
		gxvkLog("frame %u: %u draws a frame, %u shader programs, %u pipelines, %u calls into parts not written yet%s", m_frame,
		        (m_draws - m_statsDraws) / (frames ? frames : 1), programCount(), pipelineCount(), m_notYetCalls,
		        m_cautious == 0 ? "" : "; debug.gxvk.cautious set");
		uint64_t held = 0, used = 0;
		uint32_t blocks = 0;
		for (const MemoryBlock &block : m_memoryBlocks) {
			if (block.memory == VK_NULL_HANDLE) continue;
			blocks++;
			held += block.space.size();
			used += block.space.size() - block.space.freeBytes();
		}
		gxvkLog("frame %u: %u MB of device memory in %u allocations, %u MB of it in use; %u shaders compiled in this run, %u taken from the cache",
		        m_frame, (unsigned)(held >> 20), blocks, (unsigned)(used >> 20), g_gxvkShaders.compiled, g_gxvkShaders.reused);
		gxvkLog("frame %u: %.2f ms a frame spent waiting for the GPU, in %u waits over %u frames; at most %u KB of a generation's %u MB of streaming buffer used",
		        m_frame, (double)m_waitNanos / 1e6 / (frames ? frames : 1), m_waits, frames, (unsigned)(m_ringMost >> 10),
		        (unsigned)(kRingHalf >> 20));
		const double sampled = m_sampledFrames ? (double)m_sampledFrames : 1.0;
		gxvkLog("frame %u: of %u frames measured, %.2f ms a frame recording draws (%.2f ms of it filling textures), %.2f ms handing over at present; %.1f buffers (%u KB) and %.1f textures given new storage a frame",
		        m_frame, m_sampledFrames, (double)m_nsDraws / 1e6 / sampled, (double)m_nsUploads / 1e6 / sampled,
		        (double)m_nsPresent / 1e6 / sampled, (double)m_buffersReplaced / (frames ? frames : 1),
		        (unsigned)(m_bufferBytesCopied / (frames ? frames : 1) >> 10), (double)m_texturesReplaced / (frames ? frames : 1));
		m_waitNanos = 0;
		m_waits = 0;
		m_ringMost = 0;
		m_sampledFrames = 0;
		m_nsDraws = m_nsUploads = m_nsPresent = 0;
		const double per = m_ops.recorded ? 1.0 / (double)m_ops.recorded : 0.0;
		gxvkLog("frame %u: %.0f of 100 draws took over what the draw before had worked out", m_frame,
		        m_ops.draws ? 100.0 * (double)m_ops.reused / (double)m_ops.draws : 0.0);
		gxvkLog("frame %u: per 100 draws recorded (%u a frame, the eyes' included): %.0f pipeline binds, %.0f state sets, %.0f block binds (%.0f scene and %.0f object blocks written), %.0f texture binds, %.0f world matrices, %.0f shroud constants, %.0f vertex and %.0f index buffer binds",
		        m_frame, m_ops.recorded / (frames ? frames : 1), 100.0 * per * m_ops.pipelines, 100.0 * per * m_ops.dynamic,
		        100.0 * per * m_ops.blocks, 100.0 * per * m_ops.scenes, 100.0 * per * m_ops.objects, 100.0 * per * m_ops.textures,
		        100.0 * per * m_ops.worlds, 100.0 * per * m_ops.shrouds, 100.0 * per * m_ops.vertexBuffers,
		        100.0 * per * m_ops.indexBuffers);
		gxvkLog("frame %u: %.1f passes begun a frame on the frame's own targets (%.1f of them reading colour back first, %.1f depth or stencil) and %.2f on the eye images; %u eye passes went on without the depth of the one before%s",
		        m_frame, (double)m_ops.passes / (frames ? frames : 1), (double)m_ops.loads / (frames ? frames : 1),
		        (double)m_ops.depthLoads / (frames ? frames : 1),
		        (double)m_ops.eyePasses / (frames ? frames : 1), m_ops.eyeDepthLost,
		        m_eyeRateValid ? (m_densityMap ? "; eye images foveated by density map" : "; eye images foveated by shading rate") : "");
		m_ops = Ops();
		if (m_detailDraws) {
			const double each = 1.0 / (double)m_detailDraws;
			uint64_t parts = 0;
			for (uint64_t ns : m_nsLaps) parts += ns;
			gxvkLog("frame %u: a draw takes %.0f ns (%u draws timed part by part): %.0f checking for reuse, %.0f describing the shader, %.0f textures and samplers, %.0f uniform blocks, %.0f finding program and pipeline, %.0f recording commands, %.0f the rest (buffers, streamed vertices)",
			        m_frame, each * (double)m_nsDetail, m_detailDraws, each * (double)m_nsLaps[kLapReuse],
			        each * (double)m_nsLaps[kLapDescribe], each * (double)m_nsLaps[kLapTextures], each * (double)m_nsLaps[kLapBlocks],
			        each * (double)m_nsLaps[kLapLookup], each * (double)m_nsLaps[kLapCommands],
			        each * (double)(m_nsDetail > parts ? m_nsDetail - parts : 0));
		}
		gxvkLog("frame %u: %.1f textures filled a frame (%u KB at full size)", m_frame,
		        (double)m_texturesFilled / (frames ? frames : 1), (unsigned)(m_textureBytesFilled / (frames ? frames : 1) >> 10));
		if (m_stream) {
			StreamSeen now;
			now.items = m_stream->itemsPut();
			now.busyNanos = m_stream->busyNanos();
			now.drains = m_stream->drains();
			now.drainNanos = m_stream->drainNanos();
			now.wakes = m_stream->wakes();
			now.fullWaits = m_stream->fullWaits();
			const double each = 1.0 / (double)(frames ? frames : 1);
			gxvkLog("frame %u: recording thread: %.0f commands a frame, %.2f ms a frame making the driver's calls for them; the game's thread waited for it %.1f times a frame, %.2f ms a frame in all; woken %.1f times a frame; its queue was full %u times",
			        m_frame, each * (double)(now.items - m_streamSeen.items), each * (double)(now.busyNanos - m_streamSeen.busyNanos) / 1e6,
			        each * (double)(now.drains - m_streamSeen.drains), each * (double)(now.drainNanos - m_streamSeen.drainNanos) / 1e6,
			        each * (double)(now.wakes - m_streamSeen.wakes), (unsigned)(now.fullWaits - m_streamSeen.fullWaits));
			m_streamSeen = now;
		}
		for (uint64_t &ns : m_nsLaps) ns = 0;
		m_nsDetail = 0;
		m_detailDraws = 0;
		m_texturesFilled = 0;
		m_textureBytesFilled = 0;
		m_buffersReplaced = m_texturesReplaced = 0;
		m_bufferBytesCopied = 0;
		m_statsFrame = m_frame;
		m_statsDraws = m_draws;
	}
	// New pipelines go to the file once the making of them has paused: not
	// more often than every few seconds, and soon after the first frames.
	if (m_pipelinesMade != m_pipelinesSaved && (m_frame == 120 || m_frame - m_pipelineSaveFrame >= 600)) {
		const unsigned made = m_pipelinesMade;
		const size_t written = savePipelineCache();
		if (written) gxvkLog("pipeline cache: %u KB written after %u pipelines made in this run", (unsigned)(written >> 10), made);
	}
	// debug.gxvk.capture = N (GXVK_CAPTURE elsewhere): every Nth frame is
	// written out, so a session with nobody looking can still be checked.
	if (m_captureEvery > 0 && m_frame % (unsigned)m_captureEvery == 0) writeCapture();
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
	const bool ok =
		allocateMemory(need, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, out.memory, "a buffer") &&
		gxvkOk(vkBindBufferMemory(m_device, out.buffer, out.memory.memory, out.memory.offset), "vkBindBufferMemory");
	if (!ok) {
		destroyBuffer(out);
		return false;
	}
	out.mapped = out.memory.mapped; // its block is mapped for as long as it exists
	out.size = size;
	return true;
}

void GXVkPipeline::destroyBuffer(GXVkBuffer &buffer)
{
	if (buffer.buffer) vkDestroyBuffer(m_device, buffer.buffer, nullptr);
	releaseMemory(buffer.memory);
	buffer = GXVkBuffer{};
}

bool GXVkPipeline::createDrawResources()
{
	// Set 0: the scene, object, stereo and hand-shadow uniform blocks, each
	// read from the streaming buffer at an offset given when the set is bound.
	VkDescriptorSetLayoutBinding blocks[4]{};
	for (uint32_t i = 0; i < 4; i++) {
		blocks[i].binding = i;
		blocks[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		blocks[i].descriptorCount = 1;
		blocks[i].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
	}
	VkDescriptorSetLayoutCreateInfo blockLayout{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
	blockLayout.bindingCount = 4;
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

	// (Here and not with the other settings: the streaming buffer's size goes by it.)
	m_flightDepth = (size_t)std::max(1, std::min(3, gxvkSetting("debug.gxvk.flights", "GXVK_FLIGHTS", m_present ? 2 : 1)));
	if (m_flightDepth != 1) gxvkLog("debug.gxvk.flights: %d generations before the one being recorded may be with the GPU", (int)m_flightDepth);
	if (!createBuffer(m_ring, kRingHalf * (VkDeviceSize)(m_flightDepth + 1), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
	                                                                     VK_BUFFER_USAGE_INDEX_BUFFER_BIT)) return false;

	VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 4};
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

	const VkDescriptorBufferInfo ranges[4] = {{m_ring.buffer, 0, sizeof(gxff::SceneBlock)},
	                                          {m_ring.buffer, 0, sizeof(gxff::ObjectBlock)},
	                                          {m_ring.buffer, 0, sizeof(gxff::StereoBlock)},
	                                          {m_ring.buffer, 0, sizeof(GXVkHandBlock)}};
	VkWriteDescriptorSet writes[4]{};
	for (uint32_t i = 0; i < 4; i++) {
		writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[i].dstSet = m_blockSet;
		writes[i].dstBinding = i;
		writes[i].descriptorCount = 1;
		writes[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		writes[i].pBufferInfo = &ranges[i];
	}
	vkUpdateDescriptorSets(m_device, 4, writes, 0, nullptr);
	return true;
}

bool GXVkPipeline::reserveRing(VkDeviceSize bytes)
{
	// Every draw may also upload the uniform blocks.
	const VkDeviceSize need = bytes + sizeof(gxff::SceneBlock) + sizeof(gxff::ObjectBlock) + sizeof(gxff::StereoBlock) +
	                          3 * m_uniformAlign + 64;
	if (need > kRingHalf) return false;
	// The wait for the frame before empties the buffer: it is taken before
	// this draw has a place in it, not by something the draw does later.
	settleIfDue();
	if (m_ringHead + need > m_ringBase + kRingHalf) submitAndWait(); // empties the ring; the pass reopens with its contents kept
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
// Commands are recorded now and run later, so a write must never change
// bytes an already-recorded draw will read. Direct3D's lock flags say when
// that could happen: NOOVERWRITE promises it does not (write in place);
// DISCARD says the caller is starting over, and a lock with neither flag
// promises nothing: after either, if commands that are recorded or may still
// be running drew from the buffer, it gets fresh storage. The fresh storage is filled
// with ALL the CPU bytes, not just the new range: the engine still draws
// ranges it wrote before the discard (see the note in
// WebGLPipeline::ensureVBUploaded).
GXVkBuffer *GXVkPipeline::ensureBuffer(GLBufferState &state, const std::vector<BYTE> &bits)
{
	if (bits.empty()) return nullptr;
	settleIfDue(); // first, so that what the generation before last drew from counts as free
	GXVkBuffer *buffer = (GXVkBuffer *)state.backend;
	const bool inUse = buffer && buffer->usedSubmit > m_doneSerial;
	bool fresh = false;
	if (!buffer || buffer->size < bits.size() || (state.dirty && inUse && (state.pendingDiscard || state.pendingOverwrite))) {
		if (buffer) {
			m_retired.push_back(buffer);
			m_buffersReplaced++;
			m_bufferBytesCopied += bits.size();
		}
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
		state.pendingOverwrite = false;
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
//
// In the eyes' pass (eyes) alpha is coverage: it is written whatever the
// game's colour mask says, except by shadows, which only darken what is there.
// Where a Direct3D vertex's parts are, for Vulkan: one entry per shader input.
struct GXVkVertexAttribute {
	uint32_t location;
	VkFormat format;
	uint32_t offset;
};
static uint32_t gxvkVertexAttributes(const gxff::FVFLayout &l, GXVkVertexAttribute out[6])
{
	uint32_t count = 0;
	auto add = [&](uint32_t location, VkFormat format, int offset) { out[count++] = {location, format, (uint32_t)offset}; };
	add(gxff::kLocPos, l.xyzrhw ? VK_FORMAT_R32G32B32A32_SFLOAT : VK_FORMAT_R32G32B32_SFLOAT, l.posOffset);
	if (l.hasNormal) add(gxff::kLocNormal, VK_FORMAT_R32G32B32_SFLOAT, l.normalOffset);
	// D3DCOLOR is BGRA in memory; read as RGBA here, the shader swaps (.zyxw).
	if (l.hasDiffuse) add(gxff::kLocColor0, VK_FORMAT_R8G8B8A8_UNORM, l.diffuseOffset);
	if (l.hasSpecular) add(gxff::kLocColor1, VK_FORMAT_R8G8B8A8_UNORM, l.specularOffset);
	static const VkFormat floats[5] = {VK_FORMAT_UNDEFINED, VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT,
	                                   VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT};
	for (int i = 0; i < l.texCount && i < 2; i++) add(gxff::kLocUV0 + i, floats[l.texSize[i]], l.texOffset[i]);
	return count;
}

VkPipeline GXVkPipeline::getPipeline(WebGLDevice *dev, GXVkProgram *program, unsigned primType, unsigned fvf, unsigned stride,
                                     bool eyes, bool eyeShadow)
{
	const bool blend = dev->getRenderState(D3DRS_ALPHABLENDENABLE) != 0;
	DWORD src = blend ? dev->getRenderState(D3DRS_SRCBLEND) : 0;
	DWORD dst = blend ? dev->getRenderState(D3DRS_DESTBLEND) : 0;
	if (blend && !src) src = D3DBLEND_ONE;
	if (blend && !dst) dst = D3DBLEND_ZERO;
	uint32_t mask = dev->getRenderState(D3DRS_COLORWRITEENABLE) & 0xF;
	if (eyes) mask = (mask & 7) | (eyeShadow ? 0 : 8);
	const unsigned topologyClass = gxvkTopologyClass(primType);
	// A pipeline is built for one attachment format: the backbuffer's (0) or
	// a texture target's (1; they are all B8G8R8A8). The eye images have the
	// backbuffer's.
	const VkFormat colorFormat = eyes ? m_eyeColor.format : targetColor().format;
	const unsigned formatSlot = colorFormat == m_backColor.format ? 0 : 1;
	const bool ui = !eyes && uiPass();
	// With the vertex layout in the pipeline, each layout a program is drawn
	// with is a pipeline of its own: its number goes above the program's.
	uint64_t layoutId = 0;
	const bool layoutInPipeline = (m_cautious & kLayoutWhileDrawing) == 0;
	if (layoutInPipeline) {
		const uint64_t layoutKey = ((uint64_t)fvf << 32) | stride;
		const auto known = m_vertexLayoutIds.find(layoutKey);
		if (known != m_vertexLayoutIds.end()) {
			layoutId = known->second;
		} else {
			layoutId = m_vertexLayoutIds.size() + 1;
			m_vertexLayoutIds[layoutKey] = (uint32_t)layoutId;
		}
	}
	const uint64_t key = (layoutId << 48) | ((uint64_t)(program->id & 0xFFFF) << 32) | ((uint64_t)topologyClass << 24) |
	                     ((uint64_t)(eyes ? 1 : 0) << 22) | ((uint64_t)(ui ? 1 : 0) << 21) | ((uint64_t)formatSlot << 20) |
	                     ((uint64_t)mask << 16) | ((uint64_t)(blend ? 1 : 0) << 15) | ((uint64_t)(src & 0x1F) << 8) |
	                     (uint64_t)(dst & 0x1F);
	const auto found = m_pipelines.find(key);
	if (found != m_pipelines.end()) return found->second;

	VkPipelineColorBlendAttachmentState attachment{};
	attachment.blendEnable = blend ? VK_TRUE : VK_FALSE;
	attachment.srcColorBlendFactor = attachment.srcAlphaBlendFactor = gxvkBlendFactor(src);
	attachment.dstColorBlendFactor = attachment.dstAlphaBlendFactor = gxvkBlendFactor(dst);
	attachment.colorBlendOp = attachment.alphaBlendOp = VK_BLEND_OP_ADD;
	attachment.colorWriteMask = mask; // D3DCOLORWRITEENABLE_* and VK_COLOR_COMPONENT_* are the same bits
	if (ui || eyes) {
		// Colour blends as Direct3D asked, on both outputs. Alpha records
		// coverage instead, so the UI layer (and each eye image) comes out
		// premultiplied over its transparent clear (the GLES backend's
		// glBlendFuncSeparate).
		attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
		attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
	}
	const VkFormat colorFormats[2] = {colorFormat, m_xrUILayer.format};
	VkVertexInputBindingDescription binding{};
	binding.stride = stride;
	binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
	GXVkVertexAttribute parts[6];
	const uint32_t partCount = gxvkVertexAttributes(program->desc.layout, parts);
	VkVertexInputAttributeDescription attributes[6]{};
	for (uint32_t i = 0; i < partCount; i++) {
		attributes[i].location = parts[i].location;
		attributes[i].format = parts[i].format;
		attributes[i].offset = parts[i].offset;
	}
	VkPipelineVertexInputStateCreateInfo vertexInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
	vertexInput.vertexBindingDescriptionCount = 1;
	vertexInput.pVertexBindingDescriptions = &binding;
	vertexInput.vertexAttributeDescriptionCount = partCount;
	vertexInput.pVertexAttributeDescriptions = attributes;
	const VkPipeline pipeline = buildPipeline(program->vs, program->fs, topologyClass, attachment, ui ? 2 : 1, colorFormats,
	                                          eyes ? 3 : 0, layoutInPipeline ? &vertexInput : nullptr);
	m_pipelines[key] = pipeline; // null on failure: logged once, draws skipped
	return pipeline;
}

// Everything about a pipeline that does not depend on Direct3D's state. Every
// colour attachment blends the same way.
VkPipeline GXVkPipeline::buildPipeline(VkShaderModule vs, VkShaderModule fs, unsigned topologyClass,
                                       const VkPipelineColorBlendAttachmentState &blend, uint32_t colorCount,
                                       const VkFormat *colorFormats, uint32_t viewMask,
                                       const VkPipelineVertexInputStateCreateInfo *vertexInput)
{
	VkPipelineShaderStageCreateInfo stages[2]{};
	stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
	stages[0].module = vs;
	stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
	stages[1].module = fs;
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

	const VkPipelineColorBlendAttachmentState attachments[2] = {blend, blend};
	VkPipelineColorBlendStateCreateInfo colorBlend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
	colorBlend.attachmentCount = colorCount;
	colorBlend.pAttachments = attachments;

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
	// A vertex layout given here is fixed in the pipeline: the last state in
	// the list (the layout set while drawing) is then left out.
	if (vertexInput) dynamic.dynamicStateCount--;

	VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
	rendering.viewMask = viewMask;
	rendering.colorAttachmentCount = colorCount;
	rendering.pColorAttachmentFormats = colorFormats;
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
	info.pVertexInputState = vertexInput;
	info.layout = m_layout;
	// A pipeline of the eye pass says which foveation attachment that pass may
	// have; with a shading rate, also that the attachment's rate is the one used.
	VkPipelineFragmentShadingRateStateCreateInfoKHR shading{VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR};
	if (viewMask && m_densityMap) info.flags |= VK_PIPELINE_CREATE_RENDERING_FRAGMENT_DENSITY_MAP_ATTACHMENT_BIT_EXT;
	if (viewMask && m_shadingRate) {
		info.flags |= VK_PIPELINE_CREATE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR;
		shading.fragmentSize = {1, 1};
		shading.combinerOps[0] = VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR;
		shading.combinerOps[1] = VK_FRAGMENT_SHADING_RATE_COMBINER_OP_REPLACE_KHR;
		rendering.pNext = &shading;
	}
	VkPipeline pipeline = VK_NULL_HANDLE;
	gxvkOk(vkCreateGraphicsPipelines(m_device, pipelineCache(), 1, &info, nullptr, &pipeline), "vkCreateGraphicsPipelines");
	m_pipelinesMade++;
	return pipeline;
}

// ---------------------------------------------------------------------------
// Draw path: textures
// ---------------------------------------------------------------------------

// How a Direct3D texture format is stored. Direct3D's bytes go to the GPU as
// they are (the GLES backend converts most of them on the CPU first); a view
// swizzle supplies what the format leaves out.
struct GXVkTextureFormat {
	VkFormat format = VK_FORMAT_UNDEFINED; // UNDEFINED: not handled, drawn magenta
	VkComponentMapping swizzle{};          // all-identity unless channels must move
	unsigned bytesPerPixel = 0;            // 0 for block-compressed formats
	unsigned blockBytes = 0;               // bytes per 4x4 block, compressed formats only
};

static GXVkTextureFormat gxvkTextureFormat(D3DFORMAT format)
{
	const VkComponentSwizzle I = VK_COMPONENT_SWIZZLE_IDENTITY, R = VK_COMPONENT_SWIZZLE_R, G = VK_COMPONENT_SWIZZLE_G,
	                         ONE = VK_COMPONENT_SWIZZLE_ONE, ZERO = VK_COMPONENT_SWIZZLE_ZERO;
	switch (format) {
	case D3DFMT_A8R8G8B8: return {VK_FORMAT_B8G8R8A8_UNORM, {I, I, I, I}, 4, 0};
	case D3DFMT_X8R8G8B8: return {VK_FORMAT_B8G8R8A8_UNORM, {I, I, I, ONE}, 4, 0};
	case D3DFMT_R5G6B5: return {VK_FORMAT_R5G6B5_UNORM_PACK16, {I, I, I, I}, 2, 0};
	case D3DFMT_A4R4G4B4: return {VK_FORMAT_A4R4G4B4_UNORM_PACK16, {I, I, I, I}, 2, 0};
	case D3DFMT_A1R5G5B5: return {VK_FORMAT_A1R5G5B5_UNORM_PACK16, {I, I, I, I}, 2, 0};
	case D3DFMT_X1R5G5B5: return {VK_FORMAT_A1R5G5B5_UNORM_PACK16, {I, I, I, ONE}, 2, 0};
	case D3DFMT_L8: return {VK_FORMAT_R8_UNORM, {R, R, R, ONE}, 1, 0};        // (L, L, L, 1)
	case D3DFMT_A8: return {VK_FORMAT_R8_UNORM, {ZERO, ZERO, ZERO, R}, 1, 0}; // (0, 0, 0, A)
	case D3DFMT_A8L8: return {VK_FORMAT_R8G8_UNORM, {R, R, R, G}, 2, 0};      // (L, L, L, A)
	case D3DFMT_DXT1: return {VK_FORMAT_BC1_RGBA_UNORM_BLOCK, {I, I, I, I}, 0, 8};
	case D3DFMT_DXT2:
	case D3DFMT_DXT3: return {VK_FORMAT_BC2_UNORM_BLOCK, {I, I, I, I}, 0, 16};
	case D3DFMT_DXT4:
	case D3DFMT_DXT5: return {VK_FORMAT_BC3_UNORM_BLOCK, {I, I, I, I}, 0, 16};
	default: return {};
	}
}

// Fallback for a format the GPU cannot take as it is: the same pixels as
// B8G8R8A8, with what the swizzle would have supplied written out.
static void gxvkExpandToBGRA8(D3DFORMAT format, const uint8_t *src, size_t pixels, uint8_t *dst)
{
	for (size_t i = 0; i < pixels; i++, dst += 4) {
		uint8_t r = 255, g = 0, b = 255, a = 255;
		uint16_t v = 0;
		switch (format) {
		case D3DFMT_A8R8G8B8:
		case D3DFMT_X8R8G8B8:
			b = src[i * 4];
			g = src[i * 4 + 1];
			r = src[i * 4 + 2];
			a = format == D3DFMT_X8R8G8B8 ? 255 : src[i * 4 + 3];
			break;
		case D3DFMT_R5G6B5:
			memcpy(&v, src + i * 2, 2);
			r = (uint8_t)(((v >> 11) & 31) * 255 / 31);
			g = (uint8_t)(((v >> 5) & 63) * 255 / 63);
			b = (uint8_t)((v & 31) * 255 / 31);
			break;
		case D3DFMT_A4R4G4B4:
			memcpy(&v, src + i * 2, 2);
			a = (uint8_t)(((v >> 12) & 15) * 17);
			r = (uint8_t)(((v >> 8) & 15) * 17);
			g = (uint8_t)(((v >> 4) & 15) * 17);
			b = (uint8_t)((v & 15) * 17);
			break;
		case D3DFMT_A1R5G5B5:
		case D3DFMT_X1R5G5B5:
			memcpy(&v, src + i * 2, 2);
			a = (format == D3DFMT_X1R5G5B5 || (v & 0x8000)) ? 255 : 0;
			r = (uint8_t)(((v >> 10) & 31) * 255 / 31);
			g = (uint8_t)(((v >> 5) & 31) * 255 / 31);
			b = (uint8_t)((v & 31) * 255 / 31);
			break;
		case D3DFMT_L8: r = g = b = src[i]; break;
		case D3DFMT_A8: r = g = b = 0; a = src[i]; break;
		case D3DFMT_A8L8: r = g = b = src[i * 2]; a = src[i * 2 + 1]; break;
		default: break; // magenta
		}
		dst[0] = b;
		dst[1] = g;
		dst[2] = r;
		dst[3] = a;
	}
}

bool GXVkPipeline::formatSupports(VkFormat format, VkFormatFeatureFlags features) const
{
	VkFormatProperties props{};
	vkGetPhysicalDeviceFormatProperties(m_physical, format, &props);
	return (props.optimalTilingFeatures & features) == features;
}

bool GXVkPipeline::beginUpload()
{
	if (m_uploading) return true;
	VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	if (!gxvkOk(vkBeginCommandBuffer(m_uploadCmd, &begin), "vkBeginCommandBuffer(upload)")) return false;
	m_uploading = true;
	return true;
}

uint8_t *GXVkPipeline::stagingAlloc(VkDeviceSize bytes, VkBuffer *buffer, VkDeviceSize *offset)
{
	const VkDeviceSize at = (m_stagingHead + 15) & ~(VkDeviceSize)15; // a multiple of every texel block size
	if (m_staging.empty() || at + bytes > m_staging.back()->size) {
		GXVkBuffer *chunk = new GXVkBuffer();
		if (!createBuffer(*chunk, bytes > kStagingChunk ? bytes : kStagingChunk, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) {
			delete chunk;
			return nullptr;
		}
		m_staging.push_back(chunk);
		m_stagingHead = bytes;
		*buffer = chunk->buffer;
		*offset = 0;
		return chunk->mapped;
	}
	m_stagingHead = at + bytes;
	*buffer = m_staging.back()->buffer;
	*offset = at;
	return m_staging.back()->mapped + at;
}

// Fills the image behind a Direct3D texture from its CPU bytes, creating the
// image if needed. Follows the GLES backend's rules for which levels count:
//  - compressed textures come with their mip chain: every level is uploaded;
//  - an uncompressed texture with more than one level has only level 0
//    filled in by the engine, so the rest of a FULL chain is generated here;
//  - an uncompressed texture with one level has one level.
// A format this backend does not handle comes out magenta rather than failing.
bool GXVkPipeline::uploadTexture(WebGLTexture *texture, GXVkTexture *target)
{
	GXVkTimed timed(m_sampling, m_nsUploads);
	if (texture->m_levels.empty() || !beginUpload()) return false;
	const WebGLSurface *base = texture->m_levels[0];
	const uint32_t width = base->m_width, height = base->m_height;
	if (width == 0 || height == 0) return false;

	GXVkTextureFormat f = gxvkTextureFormat(texture->m_format);
	const bool compressed = f.blockBytes != 0;
	// A render target is level 0 alone: nothing would keep the other levels
	// in step with what is drawn. (setRenderTarget only lets B8G8R8A8 through.)
	const bool asTarget = target->renderTarget;
	bool generate = !compressed && texture->m_levels.size() > 1 && !asTarget;
	bool expand = false;
	auto levelBytes = [&](uint32_t w, uint32_t h) -> size_t {
		if (compressed) return (size_t)((w + 3) / 4) * ((h + 3) / 4) * f.blockBytes;
		return (size_t)w * h * f.bytesPerPixel;
	};

	m_texturesFilled++;
	m_textureBytesFilled += levelBytes(width, height);

	// How many of Direct3D's levels can be uploaded as they are.
	uint32_t stored = 0;
	if (f.format != VK_FORMAT_UNDEFINED) {
		const uint32_t wanted = compressed ? (uint32_t)texture->m_levels.size() : 1;
		while (stored < wanted) {
			const WebGLSurface *level = texture->m_levels[stored];
			if (level->m_bits.size() < levelBytes(level->m_width, level->m_height) || level->m_width == 0) break;
			stored++;
		}
		VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
		if (generate) need |= VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
		if (!formatSupports(f.format, need)) {
			if (compressed) stored = 0; // no software decoder here: neither target lacks BC
			else expand = true;
		}
	}
	const bool magenta = stored == 0;
	if (magenta) {
		static int s_logged = 0;
		if (s_logged++ < 20) {
			gxvkLog("MAGENTA: texture format %d (0x%x) %ux%u cannot be uploaded", (int)texture->m_format,
			        (unsigned)texture->m_format, width, height);
		}
		generate = false;
	}
	const bool rgba8 = magenta || expand;
	const VkFormat format = rgba8 ? VK_FORMAT_B8G8R8A8_UNORM : f.format;
	uint32_t levels = magenta ? 1 : stored;
	if (generate) {
		levels = 1;
		for (uint32_t side = width > height ? width : height; side > 1; side >>= 1) levels++;
	}

	GXVkImage &image = target->image;
	if (image.image && (image.format != format || image.width != width || image.height != height || image.levels != levels)) {
		if (target->usedSubmit > m_doneSerial) {
			// Commands that may still be running sample the old image: it
			// goes when they are done, and this texture starts over.
			GXVkTexture *old = new GXVkTexture(*target);
			m_retiredTextures.push_back(old);
			target->image = GXVkImage{};
			target->targetView = VK_NULL_HANDLE;
		} else {
			destroyTexture(*target);
		}
	}
	if (!image.image) {
		const VkComponentMapping identity{};
		const VkComponentMapping &swizzle = rgba8 ? identity : f.swizzle;
		VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
		if (generate) usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
		if (asTarget) usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT; // drawn into, read back
		bool ok = createImage(image, width, height, format, usage, VK_IMAGE_ASPECT_COLOR_BIT, levels, &swizzle);
		if (ok && asTarget && memcmp(&swizzle, &identity, sizeof(identity)) != 0) {
			// X8R8G8B8 is sampled with alpha forced to one; the pass needs a plain view.
			VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
			view.image = image.image;
			view.viewType = VK_IMAGE_VIEW_TYPE_2D;
			view.format = format;
			view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
			ok = gxvkOk(vkCreateImageView(m_device, &view, nullptr, &target->targetView), "vkCreateImageView(target)");
		}
		if (!ok) {
			destroyTexture(*target);
			return false;
		}
	}

	// Whatever the image held is replaced; nothing recorded ahead of this in
	// the upload buffer reads it (ensureTexture gives a texture a new image
	// if this submission already drew with the old contents).
	auto barrier = [&](uint32_t firstLevel, uint32_t count, VkImageLayout from, VkImageLayout to) {
		VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
		b.oldLayout = from;
		b.newLayout = to;
		b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.image = image.image;
		b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, firstLevel, count, 0, 1};
		VkPipelineStageFlags srcStage = VK_PIPELINE_STAGE_TRANSFER_BIT, dstStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
		if (from == VK_IMAGE_LAYOUT_UNDEFINED) {
			srcStage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
		} else if (from == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
			srcStage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
			b.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
		} else {
			b.srcAccessMask = from == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_TRANSFER_WRITE_BIT;
		}
		if (to == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
			dstStage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
			b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
		} else {
			b.dstAccessMask = to == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_TRANSFER_WRITE_BIT;
		}
		vkCmdPipelineBarrier(m_uploadCmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
	};
	// An image filled before may be sampled by draws handed over earlier and
	// still running: the new texels wait for them. (Its old contents need not
	// be kept, but naming the layout it is in is what makes the barrier wait.)
	barrier(0, levels, image.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ? image.layout : VK_IMAGE_LAYOUT_UNDEFINED,
	        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

	const uint32_t copied = generate || magenta ? 1 : stored;
	for (uint32_t i = 0; i < copied; i++) {
		const WebGLSurface *level = texture->m_levels[i];
		const uint32_t w = level->m_width, h = level->m_height;
		const size_t bytes = rgba8 ? (size_t)w * h * 4 : levelBytes(w, h);
		VkBuffer staging = VK_NULL_HANDLE;
		VkDeviceSize at = 0;
		uint8_t *texels = stagingAlloc(bytes, &staging, &at);
		if (!texels) return false;
		if (magenta) gxvkExpandToBGRA8(D3DFMT_UNKNOWN, nullptr, (size_t)w * h, texels);
		else if (expand) gxvkExpandToBGRA8(texture->m_format, level->m_bits.data(), (size_t)w * h, texels);
		else memcpy(texels, level->m_bits.data(), bytes);
		VkBufferImageCopy region{};
		region.bufferOffset = at;
		region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i, 0, 1};
		region.imageExtent = {w, h, 1};
		vkCmdCopyBufferToImage(m_uploadCmd, staging, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
	}

	if (generate) {
		// Each level is a linear-filtered half of the one above, as
		// glGenerateMipmap produces.
		int32_t w = (int32_t)width, h = (int32_t)height;
		for (uint32_t i = 1; i < levels; i++) {
			const int32_t nw = w > 1 ? w / 2 : 1, nh = h > 1 ? h / 2 : 1;
			barrier(i - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
			VkImageBlit blit{};
			blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i - 1, 0, 1};
			blit.srcOffsets[1] = {w, h, 1};
			blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i, 0, 1};
			blit.dstOffsets[1] = {nw, nh, 1};
			vkCmdBlitImage(m_uploadCmd, image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image.image,
			               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
			w = nw;
			h = nh;
		}
		if (levels > 1) barrier(0, levels - 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		barrier(levels - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	} else {
		barrier(0, levels, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	}
	image.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	return true;
}

// The image behind a Direct3D texture, up to date with its CPU bytes.
void GXVkPipeline::destroyTexture(GXVkTexture &texture)
{
	if (texture.targetView) vkDestroyImageView(m_device, texture.targetView, nullptr);
	texture.targetView = VK_NULL_HANDLE;
	destroyImage(texture.image);
}

// asTarget: the image must be one a pass can draw into (setRenderTarget).
GXVkTexture *GXVkPipeline::ensureTexture(WebGLTexture *texture, bool asTarget)
{
	GLTextureState &state = texture->m_gl;
	settleIfDue();
	GXVkTexture *target = (GXVkTexture *)state.backend;
	bool wasTarget = false, wasCurrent = false;
	// Two reasons to leave the old image to the draws already recorded and
	// take a new one:
	//  - its CPU bytes changed after draws that are not handed over yet used
	//    it (a submission's uploads run ahead of all its draws, so they
	//    cannot go into the same image; draws handed over earlier run before
	//    the upload and are no obstacle);
	//  - it was made for sampling only and is now to be drawn into.
	if (target && ((state.dirty && target->usedSubmission == m_submissionSerial) || (asTarget && !target->renderTarget))) {
		m_texturesReplaced++;
		wasTarget = target->renderTarget;
		wasCurrent = target == m_target;
		if (wasCurrent) endPass();
		m_retiredTextures.push_back(target);
		target = nullptr;
	}
	if (!target) {
		target = new GXVkTexture();
		target->renderTarget = asTarget || wasTarget;
		state.backend = target;
		state.dirty = true;
		if (wasCurrent) m_target = target; // the new bytes replace what was drawn
	}
	if (state.dirty) {
		uploadTexture(texture, target); // logs if it fails; not retried every draw
		state.dirty = false;
	}
	if (!target->image.view) return nullptr;
	target->usedSubmit = m_submitSerial;
	target->usedSubmission = m_submissionSerial;
	return target;
}

// Direct3D sampler state for a stage, with the GLES backend's reading of it:
// no mip filtering unless the texture has levels and a mip filter is set,
// BORDER treated as CLAMP, anisotropic treated as linear.
VkSampler GXVkPipeline::getSampler(WebGLDevice *dev, unsigned stage, bool hasMips)
{
	const DWORD minFilter = dev->getStageState(stage, D3DTSS_MINFILTER);
	const DWORD magFilter = dev->getStageState(stage, D3DTSS_MAGFILTER);
	const DWORD mipFilter = dev->getStageState(stage, D3DTSS_MIPFILTER);
	const DWORD addressU = dev->getStageState(stage, D3DTSS_ADDRESSU);
	const DWORD addressV = dev->getStageState(stage, D3DTSS_ADDRESSV);
	const bool mips = hasMips && mipFilter != D3DTEXF_NONE;
	const uint32_t key = (uint32_t)((minFilter == D3DTEXF_POINT ? 1 : 0) | (magFilter == D3DTEXF_POINT ? 2 : 0) |
	                                (mips ? 4 : 0) | (mips && mipFilter == D3DTEXF_POINT ? 8 : 0) |
	                                ((addressU & 7) << 4) | ((addressV & 7) << 7));
	const auto found = m_samplers.find(key);
	if (found != m_samplers.end()) return found->second;

	auto address = [](DWORD mode) {
		switch (mode) {
		case D3DTADDRESS_MIRROR: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
		case D3DTADDRESS_CLAMP:
		case D3DTADDRESS_BORDER: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
		}
	};
	VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
	info.minFilter = minFilter == D3DTEXF_POINT ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
	info.magFilter = magFilter == D3DTEXF_POINT ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
	info.mipmapMode = mips && mipFilter != D3DTEXF_POINT ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
	info.addressModeU = address(addressU);
	info.addressModeV = address(addressV);
	info.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
	// Without mip filtering only the base level is ever read. 0.25 keeps the
	// choice between the min and mag filters working, as Vulkan specifies.
	info.maxLod = mips ? VK_LOD_CLAMP_NONE : 0.25f;
	VkSampler sampler = VK_NULL_HANDLE;
	gxvkOk(vkCreateSampler(m_device, &info, nullptr, &sampler), "vkCreateSampler");
	m_samplers[key] = sampler;
	return sampler;
}

// ---------------------------------------------------------------------------
// Draw path: per-draw state
// ---------------------------------------------------------------------------

void GXVkPipeline::applyDynamicState(WebGLDevice *dev, unsigned primType, VkCommandBuffer cmd, Bound &bound, bool eyes,
                                     bool eyeShadow)
{
	// Everything below comes from the device's state, the kind of primitive
	// and the image drawn into: all as at the last draw, and so is the state.
	const uint64_t serial = dev->drawStateSerial();
	const unsigned eyesKey = (eyes ? 1u : 0u) | (eyeShadow ? 2u : 0u);
	const void *const into = eyes ? (const void *)&m_eyeColor : (const void *)m_target;
	if (bound.dynamicValid && bound.dynamicDevice == dev && bound.dynamicSerial == serial && bound.dynamicTopology == primType &&
	    bound.dynamicEyes == eyesKey && bound.dynamicTarget == into && !(m_cautious & kNoReuse)) return;
	bound.dynamicDevice = dev;
	bound.dynamicSerial = serial;
	bound.dynamicTopology = primType;
	bound.dynamicEyes = eyesKey;
	bound.dynamicTarget = into;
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
	VkExtent2D target{targetColor().width, targetColor().height};
	if (eyes) {
		// An eye image is filled whole, whatever the game's viewport is. The
		// stencil tags that models leave for the central camera stay out of
		// it: there only shadows use the stencil.
		target = {m_eyeColor.width, m_eyeColor.height};
		s.vpX = s.vpY = 0;
		s.vpW = target.width;
		s.vpH = target.height;
		s.vpMinZ = 0.0f;
		s.vpMaxZ = 1.0f;
		if (!eyeShadow) s.stencilEnable = 0;
	}
	if (bound.dynamicValid && s == bound.dynamic) return;
	bound.dynamic = s;
	bound.dynamicValid = true;
	m_ops.dynamic++;
	record(GXVkRecDynamic{cmd, s, target}, false);
}

void GXVkPipeline::emitDynamicState(VkCommandBuffer cmd, const GXVkDynamicState &s, VkExtent2D target)
{
	// Direct3D's viewport, with the height negated so +Y in clip space is up
	// as Direct3D has it. The image comes out top row first on every target.
	const VkViewport viewport{(float)s.vpX, (float)(s.vpY + s.vpH), (float)s.vpW, -(float)s.vpH, s.vpMinZ, s.vpMaxZ};
	vkCmdSetViewport(cmd, 0, 1, &viewport);
	const VkRect2D scissor{{0, 0}, target}; // Direct3D 8 has no scissor
	vkCmdSetScissor(cmd, 0, 1, &scissor);

	vkCmdSetCullMode(cmd, s.cullMode == D3DCULL_CW ? VK_CULL_MODE_BACK_BIT :
	                        s.cullMode == D3DCULL_CCW ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_NONE);
	vkCmdSetPrimitiveTopology(cmd, gxvkTopology(s.topology));

	vkCmdSetDepthTestEnable(cmd, s.zEnable ? VK_TRUE : VK_FALSE);
	vkCmdSetDepthWriteEnable(cmd, s.zWrite ? VK_TRUE : VK_FALSE);
	vkCmdSetDepthCompareOp(cmd, gxvkCompareOp(s.zFunc ? s.zFunc : D3DCMP_LESSEQUAL));
	// Direct3D 8 ZBIAS 0..16 pulls towards the viewer (same numbers as the
	// GLES backend's glPolygonOffset(-1, -2 * zbias)).
	vkCmdSetDepthBiasEnable(cmd, s.zBias ? VK_TRUE : VK_FALSE);
	vkCmdSetDepthBias(cmd, -(float)s.zBias * 2.0f, 0.0f, -1.0f);

	// Reference and masks pass through as Direct3D gave them (low 8 bits of
	// the reference; a mask of 0 is a real value meaning "compare no bits").
	vkCmdSetStencilTestEnable(cmd, s.stencilEnable ? VK_TRUE : VK_FALSE);
	vkCmdSetStencilOp(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, gxvkStencilOp(s.stencilFail), gxvkStencilOp(s.stencilPass),
	                  gxvkStencilOp(s.stencilZFail), gxvkCompareOp(s.stencilFunc));
	vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, s.stencilMask);
	vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, s.stencilWriteMask);
	vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, s.stencilRef & 0xFFu);
}

void GXVkPipeline::updateBlocks(WebGLDevice *dev, const gxff::ProgramDesc &desc)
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

	if (!m_blocks.sceneValid || memcmp(&m_scene, &m_blocks.scene, sizeof(m_scene)) != 0) {
		m_ops.scenes++;
		m_blocks.sceneAt = (uint32_t)ringAlloc(sizeof(m_scene), m_uniformAlign);
		memcpy(m_ring.mapped + m_blocks.sceneAt, &m_scene, sizeof(m_scene));
		m_blocks.scene = m_scene;
		m_blocks.sceneValid = true;
	}
	if (!m_blocks.objectValid || memcmp(&m_object, &m_blocks.object, sizeof(m_object)) != 0) {
		m_ops.objects++;
		m_blocks.objectAt = (uint32_t)ringAlloc(sizeof(m_object), m_uniformAlign);
		memcpy(m_ring.mapped + m_blocks.objectAt, &m_object, sizeof(m_object));
		m_blocks.object = m_object;
		m_blocks.objectValid = true;
	}
}

// Points a command buffer at the blocks as they now stand in the streaming
// buffer. The stereo block's place only means something in the eyes' pass;
// elsewhere no shader reads it.
void GXVkPipeline::bindBlocks(VkCommandBuffer cmd, Bound &bound)
{
	const uint32_t stereoAt = m_blocks.stereoValid ? m_blocks.stereoAt : 0;
	if (bound.blocksBound && bound.sceneAt == m_blocks.sceneAt && bound.objectAt == m_blocks.objectAt &&
	    bound.stereoAt == stereoAt && bound.handAt == m_blocks.handAt) return;
	m_ops.blocks++;
	record(GXVkRecBlocks{cmd, {m_blocks.sceneAt, m_blocks.objectAt, stereoAt, m_blocks.handAt}}, false);
	bound.blocksBound = true;
	bound.sceneAt = m_blocks.sceneAt;
	bound.objectAt = m_blocks.objectAt;
	bound.stereoAt = stereoAt;
	bound.handAt = m_blocks.handAt;
}

void GXVkPipeline::applyVertexInput(const gxff::FVFLayout &l, unsigned fvf, unsigned stride, VkCommandBuffer cmd, Bound &bound)
{
	if (!(m_cautious & kLayoutWhileDrawing)) return; // the pipeline has it (getPipeline)
	const uint64_t key = ((uint64_t)fvf << 32) | stride;
	if (bound.vertexInput == key) return;
	bound.vertexInput = key;

	GXVkVertexAttribute parts[6];
	GXVkRecVertexInput input{};
	input.cmd = cmd;
	input.stride = stride;
	input.count = gxvkVertexAttributes(l, parts);
	for (uint32_t i = 0; i < input.count; i++) input.parts[i] = {parts[i].location, parts[i].format, parts[i].offset};
	record(input, false);
}

void GXVkPipeline::drawCommon(WebGLDevice *dev, unsigned primType, unsigned primCount, unsigned fvf, unsigned stride,
                              VkBuffer vertexBuffer, VkDeviceSize vertexOffset, VkBuffer indexBuffer,
                              VkDeviceSize indexOffset, unsigned indexFormat, unsigned first, int baseVertex)
{
	GXVkLaps laps(m_detail, m_nsLaps);
	const int category = s_gxDrawCategory;
	if (m_skipPass && category == GX_DRAWCAT_TERRAIN && dev->getRenderState(D3DRS_ALPHABLENDENABLE)) {
		const unsigned src = dev->getRenderState(D3DRS_SRCBLEND);
		const int pass = src == D3DBLEND_DESTCOLOR ? 1 : src == D3DBLEND_ZERO ? 2 : dev->getRenderState(D3DRS_ZWRITEENABLE) ? 4 : 0;
		if (m_skipPass & pass) return;
	}
	if (m_detail) m_detailDraws++;
	m_ops.draws++;
	if (m_last.valid && m_last.device == dev && m_last.stateSerial == dev->drawStateSerial() &&
	    m_last.generation == m_submitSerial &&
	    m_last.submission == m_submissionSerial &&
	    m_last.fvf == fvf && m_last.strideAsked == stride && m_last.primType == primType && m_last.category == category &&
	    m_last.target == m_target && m_last.xrUI == m_xrUI && m_last.stereoActive == m_xrStereoActive &&
	    m_last.shroudFold == m_shroudFold && m_last.shroudTexture == m_shroudTexture && !(m_cautious & kNoReuse)) {
		// The textures too must be as they were: not written to since (that
		// needs an upload, or another image) and still the same images.
		bool same = true;
		for (int s = 0; s < 3; s++) {
			if (!m_last.sources[s]) continue;
			const GLTextureState &state = m_last.sources[s]->m_gl;
			same = same && !state.dirty && state.backend == m_last.textures[s];
		}
		const bool omit = m_xrElision.canOmit(m_last.stereoDraw && !m_xrUI && m_captureEvery <= 0, m_xrStereoCoverage,
		                                      m_xrUILayer.image != VK_NULL_HANDLE, true);
		if (same && (omit || m_last.flatFound)) {
			GXVkDraw call;
			call.primType = primType;
			call.primCount = primCount;
			call.fvf = fvf;
			call.stride = m_last.stride;
			call.vertexBuffer = vertexBuffer;
			call.vertexOffset = vertexOffset;
			call.indexBuffer = indexBuffer;
			call.indexOffset = indexOffset;
			call.indexFormat = indexFormat;
			call.first = first;
			call.baseVertex = baseVertex;
			for (int s = 0; s < 3; s++) {
				call.textures[s] = m_last.textures[s];
				call.samplers[s] = m_last.samplers[s];
			}
			laps.mark(kLapReuse);
			if (omit) {
				m_xrElision.omit();
			} else if (m_last.pipeline != VK_NULL_HANDLE) {
				beginPass();
				if (m_inPass) recordDraw(dev, m_cmd, m_bound, m_last.desc, m_last.pipeline, call, false, false);
			}
			if (m_last.stereoDraw && m_last.eyePipeline != VK_NULL_HANDLE && beginEyePass()) {
				if (!(m_cautious & kNoEyeDraws))
					recordDraw(dev, m_eyeCmd, m_eyeBound, m_last.eyeDesc, m_last.eyePipeline, call, true, m_last.shadow);
				m_xrStereoDraws++;
			}
			laps.mark(kLapCommands);
			m_ops.reused++;
			m_draws++;
			m_drawTotal++;
			return;
		}
	}
	laps.mark(kLapReuse);
	m_last.valid = false;
	m_last.flatFound = false;
	m_last.pipeline = m_last.eyePipeline = VK_NULL_HANDLE;
	const unsigned strideAsked = stride;
	// As they stand now: should the generation turn over or anything be
	// handed to the GPU while this draw is being worked out, what is kept
	// below is not offered to the next one. Within one generation and one
	// hand-over the uniform blocks stay where they are, and the textures stay
	// marked as used by commands still to run (usedSubmit, usedSubmission).
	const uint32_t generation = m_submitSerial, submission = m_submissionSerial;

	gxff::ProgramDesc desc;
	const bool fold = m_shroudFold && m_shroudTexture && !(category == GX_DRAWCAT_TERRAIN && gxvkMultiplies(dev));
	if (!gxff::describeProgram(dev, fvf, fold, &desc, uiPass())) {
		static bool s_warned = false;
		if (!s_warned) gxvkLog("unsupported FVF 0x%x", fvf);
		s_warned = true;
		return;
	}
	if (stride == 0) stride = (unsigned)desc.layout.stride;
	GXVkDraw call;
	call.primType = primType;
	call.primCount = primCount;
	call.fvf = fvf;
	call.stride = stride;
	call.vertexBuffer = vertexBuffer;
	call.vertexOffset = vertexOffset;
	call.indexBuffer = indexBuffer;
	call.indexOffset = indexOffset;
	call.indexFormat = indexFormat;
	call.first = first;
	call.baseVertex = baseVertex;
	GXVkTexture **textures = call.textures;
	VkSampler *samplers = call.samplers;
	WebGLTexture *sources[3] = {nullptr, nullptr, nullptr};
	bool whole = true; // may the next draw take this one over
	laps.mark(kLapDescribe);
	if (desc.shroud) {
		// Its own sampler, so a stage's filter settings never change the shroud.
		if (!m_shroudSampler) {
			VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
			info.minFilter = info.magFilter = VK_FILTER_LINEAR;
			info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
			info.addressModeU = info.addressModeV = info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
			info.maxLod = 0.25f; // base level only
			gxvkOk(vkCreateSampler(m_device, &info, nullptr, &m_shroudSampler), "vkCreateSampler(shroud)");
		}
		textures[gxff::kBindShroud] = ensureTexture(m_shroudTexture);
		samplers[gxff::kBindShroud] = m_shroudSampler;
		sources[gxff::kBindShroud] = m_shroudTexture;
		if (!textures[gxff::kBindShroud] || !m_shroudSampler || textures[gxff::kBindShroud] == m_target) {
			// No usable shroud image: the draw goes ahead unshrouded, and is
			// not offered to the next one, which must look for the image again.
			textures[gxff::kBindShroud] = nullptr;
			sources[gxff::kBindShroud] = nullptr;
			whole = false;
			gxff::describeProgram(dev, fvf, false, &desc, uiPass());
		}
	}
	for (int s = 0; s < 2; s++) {
		if (!desc.stageReadsTexture[s]) continue;
		WebGLTexture *texture = dev->getTexture2D(s);
		textures[s] = ensureTexture(texture);
		sources[s] = texture;
		samplers[s] = textures[s] ? getSampler(dev, s, texture->m_levels.size() > 1) : VK_NULL_HANDLE;
		if (!samplers[s]) return; // already logged where it failed
		if (textures[s] == m_target) {
			// Reading the image being drawn into has no defined result on any
			// backend, and here it is an error: the draw is dropped.
			static bool s_warned = false;
			if (!s_warned) gxvkLog("draw samples its own render target: skipped");
			s_warned = true;
			return;
		}
	}
	laps.mark(kLapTextures);
	// Is this a draw of the world that the eyes must see too? The same test as
	// the GLES backend's: everything the engine draws in 3D with the depth
	// buffer on, plus the whole stencil shadow sequence; never the 2D
	// interface, and never a draw that writes no colour for any other reason.
	const bool shadow = category == GX_DRAWCAT_SHADOWS;
	const bool effect = category == GX_DRAWCAT_SORTED || category == GX_DRAWCAT_OTHER;
	const DWORD colorWrite = dev->getRenderState(D3DRS_COLORWRITEENABLE);
	const bool blend = dev->getRenderState(D3DRS_ALPHABLENDENABLE) != 0;
	bool stereoDraw = false, shadowFill = false;
	if (m_xrStereoActive && !m_target) {
		const bool eligible = shadow || effect || category == GX_DRAWCAT_MODELS || category == GX_DRAWCAT_TERRAIN ||
		                      category == GX_DRAWCAT_SKIN;
		const bool stencil = dev->getRenderState(D3DRS_STENCILENABLE) != 0;
		const bool colorPass = gxXrWorldColorPass(colorWrite, stencil, dev->getRenderState(D3DRS_STENCILFUNC) == D3DCMP_ALWAYS);
		const bool perspective = fabsf(((const float *)&dev->getTransform(D3DTS_PROJECTION))[15]) < .001f;
		const bool worldDraw = !desc.layout.xyzrhw && perspective && dev->getRenderState(D3DRS_ZENABLE);
		shadowFill = shadow && desc.layout.xyzrhw && stencil;
		stereoDraw = eligible && (worldDraw || shadowFill) && (colorPass || shadow);
	}

	updateBlocks(dev, desc);
	laps.mark(kLapBlocks);

	// When the host shows the eyes' world and not the flat one, the flat one
	// need not be drawn at all (the caller asks for that in beginXRFrame). Only
	// once the eye images are proven, and never into a frame that is captured.
	const bool omit = m_xrElision.canOmit(stereoDraw && !m_xrUI && m_captureEvery <= 0, m_xrStereoCoverage,
	                                      m_xrUILayer.image != VK_NULL_HANDLE, true);
	if (omit) {
		m_xrElision.omit();
	} else {
		GXVkProgram *program = getProgram(desc);
		const VkPipeline pipeline = program->vs ? getPipeline(dev, program, primType, call.fvf, call.stride) : VK_NULL_HANDLE;
		m_last.pipeline = pipeline;
		m_last.flatFound = true;
		laps.mark(kLapLookup);
		if (pipeline != VK_NULL_HANDLE) {
			beginPass();
			if (m_inPass) recordDraw(dev, m_cmd, m_bound, desc, pipeline, call, false, false);
		}
		laps.mark(kLapCommands);
	}

	if (stereoDraw) {
		gxff::ProgramDesc eyeDesc = desc;
		// A draw that adds nothing to the colour (shadow volumes) is placed
		// like the world but not cut off at the board's edges.
		const bool colorless = !(colorWrite & 7) || (blend && dev->getRenderState(D3DRS_SRCBLEND) == D3DBLEND_ZERO &&
		                                              dev->getRenderState(D3DRS_DESTBLEND) == D3DBLEND_ONE);
		eyeDesc.uiLayer = false;
		eyeDesc.stereo = shadowFill ? 2 : shadow && colorless ? 3 : 1;
		// When asked for, on the tabletop (a positive aspect; the observer's
		// round horizon is no plane) the board's edges clip the triangles.
		eyeDesc.stereoClip = eyeDesc.stereo == 1 && m_clipPlanes && m_stereo.aspect > 0 && !eyeDesc.layout.xyzrhw &&
		                     (m_cautious & kBoardClipPlanes) != 0;
		eyeDesc.stereoOpaque = !shadow && !blend;
		// Particles arrive already in view space, with the view matrix left at
		// identity: the head-centred camera takes them back to the world.
		const float *view = (const float *)&dev->getTransform(D3DTS_VIEW);
		bool identity = true;
		for (int i = 0; i < 16; i++) identity = identity && fabsf(view[i] - (i % 5 == 0 ? 1.0f : 0.0f)) < .00001f;
		eyeDesc.stereoViewSpace = effect && identity && eyeDesc.stereo != 2;
		gxff::keyProgram(&eyeDesc);

		GXVkProgram *program = getProgram(eyeDesc);
		const VkPipeline pipeline =
			program->vs ? getPipeline(dev, program, primType, call.fvf, call.stride, true, shadow) : VK_NULL_HANDLE;
		m_last.eyeDesc = eyeDesc;
		m_last.eyePipeline = pipeline;
		laps.mark(kLapLookup);
		if (pipeline != VK_NULL_HANDLE && beginEyePass()) {
			if (!(m_cautious & kNoEyeDraws)) recordDraw(dev, m_eyeCmd, m_eyeBound, eyeDesc, pipeline, call, true, shadow);
			m_xrStereoDraws++;
		}
		laps.mark(kLapCommands);
	}
	m_draws++;
	m_drawTotal++;

	// For the draw after this one, if nothing but its place and its buffers
	// differs. Only when every texture the shader reads was found: a draw
	// that came out without one is worked out again each time.
	for (int s = 0; s < 3; s++) whole = whole && (!sources[s] || textures[s]);
	if (whole) {
		m_last.device = dev;
		m_last.stateSerial = dev->drawStateSerial();
		m_last.generation = generation;
		m_last.submission = submission;
		m_last.fvf = fvf;
		m_last.strideAsked = strideAsked;
		m_last.stride = stride;
		m_last.primType = primType;
		m_last.category = category;
		m_last.target = m_target;
		m_last.shroudTexture = m_shroudTexture;
		m_last.xrUI = m_xrUI;
		m_last.stereoActive = m_xrStereoActive;
		m_last.shroudFold = m_shroudFold;
		m_last.desc = desc;
		for (int s = 0; s < 3; s++) {
			m_last.sources[s] = sources[s];
			m_last.textures[s] = textures[s];
			m_last.samplers[s] = samplers[s];
		}
		m_last.stereoDraw = stereoDraw;
		m_last.shadow = shadow;
		m_last.valid = true;
	}
}

void GXVkPipeline::recordDraw(WebGLDevice *dev, VkCommandBuffer cmd, Bound &bound, const gxff::ProgramDesc &desc,
                              VkPipeline pipeline, const GXVkDraw &d, bool eyes, bool eyeShadow)
{
	if (m_cautious & kCautiousNothingCarried) bound = Bound(); // every bind and state below is issued again
	m_ops.recorded++;
	if (bound.pipeline != pipeline) {
		m_ops.pipelines++;
		record(GXVkRecBindPipeline{cmd, pipeline}, false);
		bound.pipeline = pipeline;
	}
	applyDynamicState(dev, d.primType, cmd, bound, eyes, eyeShadow);
	bindBlocks(cmd, bound);
	applyVertexInput(desc.layout, d.fvf, d.stride, cmd, bound);
	for (int s = 0; s < 3; s++) {
		if (!d.textures[s]) continue;
		const VkImageView view = d.textures[s]->image.view;
		if (bound.textureView[s] == view && bound.textureSampler[s] == d.samplers[s]) continue;
		m_ops.textures++;
		record(GXVkRecTexture{cmd, m_layout, 1, (uint32_t)(gxff::kBindTex0 + s), d.samplers[s], view}, false);
		bound.textureView[s] = view;
		bound.textureSampler[s] = d.samplers[s];
	}

	// The world matrix changes on nearly every draw: a push constant.
	if (!desc.layout.xyzrhw) {
		m_ops.worlds++;
		recordConstants(cmd, m_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 64, &dev->getTransform(D3DTS_WORLD));
	}
	if (desc.shroud) {
		m_ops.shrouds++;
		recordConstants(cmd, m_layout, VK_SHADER_STAGE_VERTEX_BIT, offsetof(gxff::DrawBlock, shroudST), sizeof(m_shroudST),
		                m_shroudST);
	}

	if (bound.vertexBuffer != d.vertexBuffer || bound.vertexOffset != d.vertexOffset) {
		m_ops.vertexBuffers++;
		record(GXVkRecVertexBuffer{cmd, d.vertexBuffer, d.vertexOffset}, false);
		bound.vertexBuffer = d.vertexBuffer;
		bound.vertexOffset = d.vertexOffset;
	}
	const uint32_t count = gxff::primVertexCount(d.primType, d.primCount);
	if (d.indexFormat != 0) {
		const VkIndexType type = d.indexFormat == D3DFMT_INDEX32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
		if (bound.indexBuffer != d.indexBuffer || bound.indexOffset != d.indexOffset || bound.indexType != type) {
			m_ops.indexBuffers++;
			record(GXVkRecIndexBuffer{cmd, d.indexBuffer, d.indexOffset, type}, false);
			bound.indexBuffer = d.indexBuffer;
			bound.indexOffset = d.indexOffset;
			bound.indexType = type;
		}
		record(GXVkRecDrawIndexed{cmd, count, d.first, d.baseVertex});
	} else {
		record(GXVkRecDraw{cmd, count, d.first});
	}
}

// ---------------------------------------------------------------------------
// Draw path: Direct3D entry points
// ---------------------------------------------------------------------------

void GXVkPipeline::drawIndexed(WebGLDevice *dev, unsigned primType, unsigned /*minIndex*/, unsigned /*numVertices*/,
                               unsigned startIndex, unsigned primCount)
{
	if (!m_ready) return;
	GXVkTimed timed(m_sampling, m_nsDraws);
	GXVkTimed detailed(m_detail, m_nsDetail);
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
	GXVkTimed timed(m_sampling, m_nsDraws);
	GXVkTimed detailed(m_detail, m_nsDetail);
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
	GXVkTimed timed(m_sampling, m_nsDraws);
	GXVkTimed detailed(m_detail, m_nsDetail);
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
	GXVkTimed timed(m_sampling, m_nsDraws);
	GXVkTimed detailed(m_detail, m_nsDetail);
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
	width = (int)m_backColor.width;
	height = (int)m_backColor.height;
	return readImage(m_backColor, rgba); // the backbuffer is R8G8B8A8: already the bytes wanted
}

void GXVkPipeline::writeCapture()
{
	// The frame as the game composed it, then whatever else it produced for
	// the headset; the eyes as the host finishes them follow (hostEndEye).
	std::vector<uint8_t> rgba;
	int width = 0, height = 0;
	if (readBackbuffer(rgba, width, height)) writePPM("gxvk_capture", rgba, width, height);
	if (readXRImage(GXImage::Stereo, 0, rgba, width, height)) writePPM("gxvk_capture_world0", rgba, width, height);
	if (readXRImage(GXImage::Stereo, 1, rgba, width, height)) writePPM("gxvk_capture_world1", rgba, width, height);
	if (m_xrSplitReady && readXRImage(GXImage::UI, 0, rgba, width, height)) writePPM("gxvk_capture_ui", rgba, width, height);
	m_hostCaptureDue = 2;
}

// GeneralsX @feature Vulkan 04/12/2026 The benchmark's picture check: what
// each eye of the world target holds, as the OpenGL ES backend writes it
// (colour times coverage, so the room's place comes out black). The images
// here are top row first already. Waits for the GPU; never part of a
// measured frame.
bool GXVkPipeline::dumpXRStereo(const char *prefix)
{
	if (!prefix || !m_ready || m_eyeColor.image == VK_NULL_HANDLE) return false;
	bool ok = true;
	std::vector<uint8_t> rgba, row;
	for (int eye = 0; eye < 2; eye++) {
		int width = 0, height = 0;
		const std::string path = std::string(prefix) + (eye ? "1.ppm" : "0.ppm");
		FILE *file = readXRImage(GXImage::Stereo, eye, rgba, width, height) && width > 0 && height > 0 &&
		             rgba.size() >= (size_t)width * height * 4 ? fopen(path.c_str(), "wb") : nullptr;
		if (!file) {
			gxvkLog("bench dump: eye %d could not be read or %s not written", eye, path.c_str());
			ok = false;
			continue;
		}
		fprintf(file, "P6\n%d %d\n255\n", width, height);
		row.resize((size_t)width * 3);
		for (int y = 0; y < height; y++) {
			const uint8_t *from = rgba.data() + (size_t)y * width * 4;
			for (int x = 0; x < width; x++) memcpy(&row[(size_t)x * 3], from + (size_t)x * 4, 3);
			ok = fwrite(row.data(), 1, row.size(), file) == row.size() && ok;
		}
		ok = fclose(file) == 0 && ok;
	}
	return ok;
}

void GXVkPipeline::writePPM(const char *name, const std::vector<uint8_t> &rgba, int width, int height)
{
	if (width <= 0 || height <= 0 || rgba.size() < (size_t)width * height * 4) return;
	// The app's own folder, never the game data's.
	std::string folder = ".";
#if defined(__ANDROID__)
	// The activity's getExternalFilesDir, which the XR boot leaves here
	// (XrGameBoot.cpp). SDL's own lookup cannot be used: it calls into
	// SDLActivity, and an XR session has none. Before the boot there is
	// nowhere to write, and the working directory is the game data's.
	const char *own = getenv("GXVK_CAPTURE_DIR");
	if (!own || !*own) return;
	folder = own;
#endif
	// Written under another name first: whoever fetches it never sees half a file.
	const std::string path = folder + "/" + name + ".ppm", partial = path + ".part";
	FILE *file = fopen(partial.c_str(), "wb");
	if (!file) {
		static bool s_warned = false;
		if (!s_warned) gxvkLog("capture: cannot write %s", partial.c_str());
		s_warned = true;
		return;
	}
	fprintf(file, "P6\n%d %d\n255\n", width, height);
	std::vector<uint8_t> row((size_t)width * 3);
	for (int y = 0; y < height; y++) {
		const uint8_t *from = rgba.data() + (size_t)y * width * 4;
		for (int x = 0; x < width; x++) memcpy(&row[(size_t)x * 3], from + (size_t)x * 4, 3);
		fwrite(row.data(), 1, row.size(), file);
	}
	fclose(file);
	remove(path.c_str());
	rename(partial.c_str(), path.c_str());
	gxvkLog("capture: frame %u (%dx%d) written to %s", m_frame, width, height, path.c_str());
}

#include "vk_host.cpp"
#include "vk_display.cpp"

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
// which: 0 composed, 1 world before the UI, 2 the UI alone, 3 and 4 the left
// and right eye of the stereo world pass.
extern "C" bool gxvk_ReadXRImage(int which, unsigned char *rgba, int capacityBytes, int *width, int *height)
{
	std::vector<uint8_t> pixels;
	int w = 0, h = 0;
	const GXImage image = which == 1 ? GXImage::World : which == 2 ? GXImage::UI : which >= 3 ? GXImage::Stereo : GXImage::Composed;
	if (!GXVkPipeline::get()->readXRImage(image, which == 4 ? 1 : 0, pixels, w, h)) return false;
	if (width) *width = w;
	if (height) *height = h;
	if (!rgba || capacityBytes < (int)pixels.size()) return false;
	memcpy(rgba, pixels.data(), pixels.size());
	return true;
}
extern "C" int gxvk_ValidationErrors() { return g_gxvkValidationErrors; }
extern "C" unsigned gxvk_NotYetCalls() { return GXVkPipeline::get()->notYetCalls(); }
// How often the backend has blocked until the GPU was done.
extern "C" unsigned gxvk_GpuWaits() { return GXVkPipeline::get()->gpuWaits(); }
extern "C" unsigned gxvk_MemoryAllocations() { return GXVkPipeline::get()->memoryAllocations(); }
// For the rig: the pipeline cache written now (bytes), forgotten so that the
// file is read as a new run would, and how much of the file was taken.
extern "C" unsigned gxvk_PipelineCacheSave() { return (unsigned)GXVkPipeline::get()->savePipelineCache(); }
extern "C" void gxvk_PipelineCacheForget() { GXVkPipeline::get()->forgetPipelineCache(); }
extern "C" unsigned gxvk_PipelineCacheRead()
{
	GXVkPipeline::get()->pipelineCache();
	return (unsigned)GXVkPipeline::get()->pipelineCacheRead();
}
extern "C" unsigned gxvk_PipelinesMade() { return GXVkPipeline::get()->pipelinesMade(); }
// For the rig: how many shaders this run compiled and how many it took from
// the cache; and forgetting what is in memory, so the file is read again.
extern "C" void gxvk_ShaderCacheCounts(unsigned *compiled, unsigned *reused)
{
	if (compiled) *compiled = g_gxvkShaders.compiled;
	if (reused) *reused = g_gxvkShaders.reused;
}
extern "C" void gxvk_ShaderCacheForget()
{
	g_gxvkShaders.known.clear();
	g_gxvkShaders.loaded = false;
}
