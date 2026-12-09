// GeneralsX @feature Vulkan 03/12/2026 Desktop test rig for the native Vulkan
// backend (Core/Libraries/Source/d3d8gles/src/vk_pipeline.cpp).
//
// Drives the backend the way the game does, through the Direct3D 8 interface
// of the d3d8gles layer, on a desktop GPU with the Vulkan validation layer on.
// Each case renders a frame, reads it back, checks pixels and saves a PNG for
// review. Built and run by vk-rig-test.sh; no headset and no Android toolchain
// needed. Exit code 0 only if every check passed with no validation errors.
//
// Every frame the cases draw is also written to a frame file
// (gx_frame_record.cpp) and at the end drawn again from it: the pictures must
// come out the same. With `--replay <file.gxf>...` after the output directory
// it draws frame files instead of the cases, such as frames recorded by the
// game on the headset, and saves the pictures.

#include <d3d8.h>
#include <atomic>
#include <chrono>
#include <thread>

#include <direct.h>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "d3d8gles.h"
#include "gxvk_host.h"
#include "XrVkHost.h" // the XR host's real Vulkan shaders and quad state
#include "XrReaim.h" // and its arithmetic for moving the world picture
#include "gx_vk_memory.h" // the bookkeeping of one block of device memory

#define VK_NO_PROTOTYPES // only the types: every call goes through a function fetched at run time
#include <vulkan/vulkan.h>

extern "C" bool gxvk_ReadBackbuffer(unsigned char *rgba, int capacityBytes, int *width, int *height);
extern "C" bool gxvk_ReadXRImage(int which, unsigned char *rgba, int capacityBytes, int *width, int *height);
extern "C" int gxvk_ValidationErrors();
extern "C" unsigned gxvk_NotYetCalls();
extern "C" unsigned gxvk_GpuWaits();
extern "C" unsigned gxvk_MemoryAllocations();
extern "C" void gxvk_ShaderCacheCounts(unsigned *compiled, unsigned *reused);
extern "C" void gxvk_ShaderCacheForget();
extern "C" unsigned gxvk_PipelineCacheSave();
extern "C" void gxvk_PipelineCacheForget();
extern "C" unsigned gxvk_PipelineCacheRead();
extern "C" unsigned gxvk_PipelinesMade();

static int g_checks = 0, g_failures = 0;

static void check(bool ok, const char *fmt, ...)
{
	g_checks++;
	if (ok) return;
	g_failures++;
	va_list args;
	va_start(args, fmt);
	fputs("FAIL: ", stderr);
	vfprintf(stderr, fmt, args);
	fputc('\n', stderr);
	va_end(args);
}

// ---- A dependency-free PNG writer (stored, uncompressed deflate) -----------

static uint32_t crc32Of(const uint8_t *data, size_t size, uint32_t crc = 0)
{
	static uint32_t table[256];
	if (!table[1]) {
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t c = i;
			for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
			table[i] = c;
		}
	}
	crc = ~crc;
	for (size_t i = 0; i < size; i++) crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
	return ~crc;
}

static void put32(std::vector<uint8_t> &out, uint32_t v)
{
	out.push_back((uint8_t)(v >> 24));
	out.push_back((uint8_t)(v >> 16));
	out.push_back((uint8_t)(v >> 8));
	out.push_back((uint8_t)v);
}

static void pngChunk(std::vector<uint8_t> &png, const char *type, const std::vector<uint8_t> &body)
{
	put32(png, (uint32_t)body.size());
	const size_t start = png.size();
	png.insert(png.end(), type, type + 4);
	png.insert(png.end(), body.begin(), body.end());
	put32(png, crc32Of(png.data() + start, png.size() - start));
}

static bool writePng(const std::string &path, const std::vector<uint8_t> &rgba, int width, int height)
{
	std::vector<uint8_t> raw; // each row: filter byte 0, then RGBA
	raw.reserve((size_t)height * ((size_t)width * 4 + 1));
	for (int y = 0; y < height; y++) {
		raw.push_back(0);
		raw.insert(raw.end(), rgba.begin() + (size_t)y * width * 4, rgba.begin() + (size_t)(y + 1) * width * 4);
	}
	std::vector<uint8_t> zlib = {0x78, 0x01};
	uint32_t a = 1, b = 0;
	for (uint8_t byte : raw) {
		a = (a + byte) % 65521u;
		b = (b + a) % 65521u;
	}
	for (size_t at = 0; at < raw.size();) {
		const size_t n = raw.size() - at < 65535 ? raw.size() - at : 65535;
		zlib.push_back(at + n == raw.size() ? 1 : 0);
		zlib.push_back((uint8_t)n);
		zlib.push_back((uint8_t)(n >> 8));
		zlib.push_back((uint8_t)~n);
		zlib.push_back((uint8_t)(~n >> 8));
		zlib.insert(zlib.end(), raw.begin() + at, raw.begin() + at + n);
		at += n;
	}
	put32(zlib, (b << 16) | a);

	std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
	std::vector<uint8_t> header;
	put32(header, (uint32_t)width);
	put32(header, (uint32_t)height);
	header.insert(header.end(), {8, 6, 0, 0, 0}); // 8-bit RGBA
	pngChunk(png, "IHDR", header);
	pngChunk(png, "IDAT", zlib);
	pngChunk(png, "IEND", {});

	FILE *file = fopen(path.c_str(), "wb");
	if (!file) return false;
	const bool ok = fwrite(png.data(), 1, png.size(), file) == png.size();
	fclose(file);
	return ok;
}

// ---- Frame capture ---------------------------------------------------------

struct Frame {
	int width = 0, height = 0;
	std::vector<uint8_t> rgba;

	uint32_t at(int x, int y) const // 0xRRGGBBAA
	{
		const uint8_t *p = &rgba[((size_t)y * width + x) * 4];
		return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
	}
};

static std::string g_outDir = ".";
static int kMaxFramePixels = 1024 * 1024; // more when frame files from the headset are drawn

// The pictures of the frames being recorded, to hold against the same frames
// drawn again from their files. `which`: -1 the backbuffer, else an XR image.
struct Shot {
	int frame, which;
	std::string name;
	Frame image;
};
static std::vector<Shot> g_shots;
static bool g_recording = false;
static void keepShot(int which, const char *name, const Frame &frame)
{
	if (g_recording) g_shots.push_back({d3d8gles_FramesRecorded() - 1, which, name, frame});
}

static Frame capture(const char *name)
{
	Frame frame;
	int w = 0, h = 0;
	gxvk_ReadBackbuffer(nullptr, 0, &w, &h); // size query
	frame.rgba.resize((size_t)w * h * 4);
	const bool ok = w > 0 && h > 0 && gxvk_ReadBackbuffer(frame.rgba.data(), (int)frame.rgba.size(), &w, &h);
	check(ok, "%s: backbuffer readback", name);
	if (!ok) {
		frame.rgba.assign(4, 0);
		frame.width = frame.height = 1;
		return frame;
	}
	frame.width = w;
	frame.height = h;
	const std::string path = g_outDir + "/" + name + ".png";
	check(writePng(path, frame.rgba, w, h), "%s: write %s", name, path.c_str());
	keepShot(-1, name, frame);
	return frame;
}

// One of the images the XR host is given: 0 composed, 1 world, 2 UI alone,
// 3 and 4 the left and right eye of the stereo world pass.
static Frame captureXR(int which, const char *name)
{
	Frame frame;
	int w = 0, h = 0;
	frame.rgba.resize((size_t)kMaxFramePixels * 4);
	const bool ok = gxvk_ReadXRImage(which, frame.rgba.data(), (int)frame.rgba.size(), &w, &h) && w > 0 && h > 0;
	check(ok, "%s: XR image %d readback", name, which);
	if (!ok) {
		frame.rgba.assign(4, 0);
		frame.width = frame.height = 1;
		return frame;
	}
	frame.rgba.resize((size_t)w * h * 4);
	frame.width = w;
	frame.height = h;
	const std::string path = g_outDir + "/" + name + ".png";
	check(writePng(path, frame.rgba, w, h), "%s: write %s", name, path.c_str());
	keepShot(which, name, frame);
	return frame;
}

// The same two readbacks with nothing checked and nothing saved.
static bool readImage(int which, Frame &frame)
{
	int w = 0, h = 0;
	bool ok;
	if (which < 0) {
		gxvk_ReadBackbuffer(nullptr, 0, &w, &h);
		frame.rgba.resize((size_t)(w > 0 ? w : 0) * (h > 0 ? h : 0) * 4);
		ok = w > 0 && h > 0 && gxvk_ReadBackbuffer(frame.rgba.data(), (int)frame.rgba.size(), &w, &h);
	} else {
		frame.rgba.resize((size_t)kMaxFramePixels * 4);
		ok = gxvk_ReadXRImage(which, frame.rgba.data(), (int)frame.rgba.size(), &w, &h) && w > 0 && h > 0;
	}
	if (!ok) return false;
	frame.rgba.resize((size_t)w * h * 4);
	frame.width = w;
	frame.height = h;
	return true;
}

static void expectPixel(const Frame &frame, const char *name, int x, int y, uint32_t rgba)
{
	if (x >= frame.width || y >= frame.height) {
		check(false, "%s: (%d,%d) is outside the %dx%d frame", name, x, y, frame.width, frame.height);
		return;
	}
	const uint32_t got = frame.at(x, y);
	check(got == rgba, "%s: pixel (%d,%d) is %08X, expected %08X", name, x, y, got, rgba);
}

// For values that come out of arithmetic on the GPU: each channel within `slack`.
static void expectPixelNear(const Frame &frame, const char *name, int x, int y, uint32_t rgba, int slack = 2)
{
	if (x >= frame.width || y >= frame.height) {
		check(false, "%s: (%d,%d) is outside the %dx%d frame", name, x, y, frame.width, frame.height);
		return;
	}
	const uint32_t got = frame.at(x, y);
	bool ok = true;
	for (int shift = 0; shift < 32; shift += 8) {
		const int a = (int)((got >> shift) & 0xFF), b = (int)((rgba >> shift) & 0xFF);
		ok = ok && (a > b ? a - b : b - a) <= slack;
	}
	check(ok, "%s: pixel (%d,%d) is %08X, expected %08X +-%d", name, x, y, got, rgba, slack);
}

// An image given to gxvk_HostBeginEye, as stored.
static Frame captureEye(void *image, const char *name)
{
	Frame frame;
	int w = 0, h = 0;
	frame.rgba.resize((size_t)kMaxFramePixels * 4);
	const bool ok = gxvk_ReadEyeImage(image, frame.rgba.data(), (int)frame.rgba.size(), &w, &h) && w > 0 && h > 0;
	check(ok, "%s: eye image readback", name);
	if (!ok) {
		frame.rgba.assign(4, 0);
		frame.width = frame.height = 1;
		return frame;
	}
	frame.rgba.resize((size_t)w * h * 4);
	frame.width = w;
	frame.height = h;
	const std::string path = g_outDir + "/" + name + ".png";
	check(writePng(path, frame.rgba, w, h), "%s: write %s", name, path.c_str());
	return frame;
}

// ---- The device, made the way an OpenXR runtime makes it --------------------

// Stand-ins for xrCreateVulkanInstanceKHR and friends: the backend hands over
// its create-info and gets the handle back.
struct DeviceHooks {
	PFN_vkGetInstanceProcAddr get = nullptr;
	VkInstance instance = VK_NULL_HANDLE;
	int instances = 0, choices = 0, devices = 0;
};
static int hookCreateInstance(void *user, void *getInstanceProcAddr, const void *createInfo, void **instance)
{
	DeviceHooks *hooks = (DeviceHooks *)user;
	hooks->instances++;
	hooks->get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(getInstanceProcAddr);
	const auto create = (PFN_vkCreateInstance)hooks->get(VK_NULL_HANDLE, "vkCreateInstance");
	const VkResult result = create((const VkInstanceCreateInfo *)createInfo, nullptr, &hooks->instance);
	*instance = hooks->instance;
	return (int)result;
}
static int hookPhysicalDevice(void *user, void *instance, void **physicalDevice)
{
	DeviceHooks *hooks = (DeviceHooks *)user;
	hooks->choices++;
	const auto enumerate = (PFN_vkEnumeratePhysicalDevices)hooks->get((VkInstance)instance, "vkEnumeratePhysicalDevices");
	const auto properties =
		(PFN_vkGetPhysicalDeviceProperties)hooks->get((VkInstance)instance, "vkGetPhysicalDeviceProperties");
	uint32_t count = 0;
	enumerate((VkInstance)instance, &count, nullptr);
	std::vector<VkPhysicalDevice> all(count);
	enumerate((VkInstance)instance, &count, all.data());
	if (!count) return (int)VK_ERROR_INITIALIZATION_FAILED;
	VkPhysicalDevice chosen = all[0];
	for (VkPhysicalDevice each : all) {
		VkPhysicalDeviceProperties props{};
		properties(each, &props);
		if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) chosen = each;
	}
	*physicalDevice = chosen;
	return (int)VK_SUCCESS;
}
static int hookCreateDevice(void *user, void *, void *physicalDevice, const void *createInfo, void **device)
{
	DeviceHooks *hooks = (DeviceHooks *)user;
	hooks->devices++;
	const auto create = (PFN_vkCreateDevice)hooks->get(hooks->instance, "vkCreateDevice");
	return (int)create((VkPhysicalDevice)physicalDevice, (const VkDeviceCreateInfo *)createInfo, nullptr, (VkDevice *)device);
}

// ---- Cases -----------------------------------------------------------------

static const int kWidth = 640, kHeight = 360;

static void setViewport(IDirect3DDevice8 *dev, int x, int y, int w, int h)
{
	D3DVIEWPORT8 vp{};
	vp.X = (DWORD)x;
	vp.Y = (DWORD)y;
	vp.Width = (DWORD)w;
	vp.Height = (DWORD)h;
	vp.MinZ = 0.0f;
	vp.MaxZ = 1.0f;
	dev->SetViewport(&vp);
}

// Clear follows Direct3D rules: only the viewport, the backbuffer comes out
// opaque whatever alpha was passed, and a frame that is not cleared keeps the
// previous frame's pixels.
static void caseClear(IDirect3DDevice8 *dev)
{
	setViewport(dev, 0, 0, kWidth, kHeight);
	dev->BeginScene();
	dev->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0x00336699, 1.0f, 0);
	setViewport(dev, 100, 50, 200, 100);
	dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0x80CC2200, 1.0f, 0);
	dev->Clear(0, nullptr, D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0xFFFFFFFF, 0.5f, 7); // must not touch colour
	setViewport(dev, 0, 0, kWidth, kHeight);
	dev->EndScene();
	dev->Present(nullptr, nullptr, nullptr, nullptr);

	Frame frame = capture("clear-1");
	check(frame.width == kWidth && frame.height == kHeight, "clear-1: frame is %dx%d", frame.width, frame.height);
	expectPixel(frame, "clear-1", 0, 0, 0x336699FF);
	expectPixel(frame, "clear-1", kWidth - 1, kHeight - 1, 0x336699FF);
	expectPixel(frame, "clear-1", 99, 49, 0x336699FF);   // just outside, top left
	expectPixel(frame, "clear-1", 100, 50, 0xCC2200FF);  // first pixel inside: origin is the top left
	expectPixel(frame, "clear-1", 299, 149, 0xCC2200FF); // last pixel inside
	expectPixel(frame, "clear-1", 300, 150, 0x336699FF); // just outside, bottom right
	expectPixel(frame, "clear-1", 200, 250, 0x336699FF); // the mirrored position, were Y flipped

	// Second frame: no full clear, one small region only.
	setViewport(dev, 400, 200, 100, 100);
	dev->BeginScene();
	dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFF00AA44, 1.0f, 0);
	setViewport(dev, 0, 0, kWidth, kHeight);
	dev->EndScene();
	dev->Present(nullptr, nullptr, nullptr, nullptr);

	frame = capture("clear-2");
	expectPixel(frame, "clear-2", 450, 250, 0x00AA44FF);
	expectPixel(frame, "clear-2", 150, 100, 0xCC2200FF); // kept from the frame before
	expectPixel(frame, "clear-2", 0, 0, 0x336699FF);
}

static void beginFrame(IDirect3DDevice8 *dev, D3DCOLOR color)
{
	setViewport(dev, 0, 0, kWidth, kHeight);
	dev->BeginScene();
	dev->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, color, 1.0f, 0);
}

static Frame endFrame(IDirect3DDevice8 *dev, const char *name)
{
	dev->EndScene();
	dev->Present(nullptr, nullptr, nullptr, nullptr);
	return capture(name);
}

struct ScreenVertex {
	float x, y, z, rhw;
	D3DCOLOR color;
};
static const DWORD kScreenFVF = D3DFVF_XYZRHW | D3DFVF_DIFFUSE;

// Pre-transformed, vertex-coloured geometry from user pointers: the 2D path.
// Covers where a screen coordinate lands, winding and culling, the BGRA
// vertex colour, and blending.
static void caseScreenSpace(IDirect3DDevice8 *dev)
{
	beginFrame(dev, 0xFF202020);
	dev->SetVertexShader(kScreenFVF);
	dev->SetRenderState(D3DRS_ZENABLE, FALSE);
	dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	dev->SetTexture(0, nullptr);

	// Clockwise on screen: visible under Direct3D's default D3DCULL_CCW.
	const ScreenVertex clockwise[3] = {
		{100, 60, 0.5f, 1, 0xFFFF8000}, {300, 60, 0.5f, 1, 0xFFFF8000}, {100, 260, 0.5f, 1, 0xFFFF8000}};
	dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, clockwise, sizeof(ScreenVertex));
	// Counter-clockwise: culled by default, drawn once culling is off.
	const ScreenVertex counter[3] = {
		{400, 60, 0.5f, 1, 0xFF00FF00}, {400, 160, 0.5f, 1, 0xFF00FF00}, {500, 60, 0.5f, 1, 0xFF00FF00}};
	dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, counter, sizeof(ScreenVertex));
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
	ScreenVertex moved[3] = {counter[0], counter[1], counter[2]};
	for (ScreenVertex &v : moved) v.y += 150;
	dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, moved, sizeof(ScreenVertex));

	// Half-transparent white over the triangle and the background, as a strip
	// with 16-bit indices.
	dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
	dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
	dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
	const ScreenVertex quad[4] = {
		{120, 300, 0.5f, 1, 0x80FFFFFF}, {120, 200, 0.5f, 1, 0x80FFFFFF},
		{260, 300, 0.5f, 1, 0x80FFFFFF}, {260, 200, 0.5f, 1, 0x80FFFFFF}};
	const WORD strip[4] = {0, 1, 2, 3};
	dev->DrawIndexedPrimitiveUP(D3DPT_TRIANGLESTRIP, 0, 4, 2, strip, D3DFMT_INDEX16, quad, sizeof(ScreenVertex));
	dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_CCW);
	dev->SetRenderState(D3DRS_ZENABLE, TRUE);

	const Frame frame = endFrame(dev, "screen-space");
	expectPixel(frame, "screen-space", 150, 100, 0xFF8000FF);  // inside the clockwise triangle
	expectPixel(frame, "screen-space", 290, 250, 0x202020FF);  // beyond its long edge
	// Where a screen coordinate lands is the GLES backend's convention, which
	// the game's 2D code is tuned to: x maps to x - 0.5 in framebuffer space,
	// so the corner at (100,60) is the centre of pixel (99,59) and that pixel
	// is the triangle's first.
	expectPixel(frame, "screen-space", 99, 59, 0xFF8000FF);
	expectPixel(frame, "screen-space", 98, 59, 0x202020FF);
	expectPixel(frame, "screen-space", 99, 58, 0x202020FF);
	expectPixel(frame, "screen-space", 420, 80, 0x202020FF);   // counter-clockwise: culled
	expectPixel(frame, "screen-space", 420, 230, 0x00FF00FF);  // same triangle with culling off
	// Alpha blends with the same factors as colour (as glBlendFunc does):
	// 0.5 * 0.5 + 0.5 * 1.0 = 0.75.
	expectPixelNear(frame, "screen-space", 240, 280, 0x909090BF);  // 50% white over the 0x20 background
	expectPixelNear(frame, "screen-space", 130, 210, 0xFFC080BF);  // 50% white over the orange triangle
}

struct LitVertex {
	float x, y, z;
	float nx, ny, nz;
};
static const DWORD kLitFVF = D3DFVF_XYZ | D3DFVF_NORMAL;

static D3DMATRIX identity()
{
	D3DMATRIX m{};
	m._11 = m._22 = m._33 = m._44 = 1.0f;
	return m;
}

// World, view and projection from vertex and index buffers, per-vertex
// lighting, and the depth test: the 3D path.
static void caseLitDepth(IDirect3DDevice8 *dev)
{
	// A unit quad facing the camera, clockwise on screen.
	IDirect3DVertexBuffer8 *vb = nullptr;
	IDirect3DIndexBuffer8 *ib = nullptr;
	check(SUCCEEDED(dev->CreateVertexBuffer(4 * sizeof(LitVertex), D3DUSAGE_WRITEONLY, kLitFVF, D3DPOOL_MANAGED, &vb)) && vb,
	      "lit-depth: CreateVertexBuffer");
	check(SUCCEEDED(dev->CreateIndexBuffer(6 * sizeof(WORD), D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_MANAGED, &ib)) && ib,
	      "lit-depth: CreateIndexBuffer");
	if (!vb || !ib) return;
	const LitVertex corners[4] = {{-1, 1, 0, 0, 0, -1}, {0, 1, 0, 0, 0, -1}, {0, 0, 0, 0, 0, -1}, {-1, 0, 0, 0, 0, -1}};
	const WORD indices[6] = {0, 1, 2, 0, 2, 3};
	BYTE *bytes = nullptr;
	vb->Lock(0, 0, &bytes, 0);
	memcpy(bytes, corners, sizeof(corners));
	vb->Unlock();
	ib->Lock(0, 0, &bytes, 0);
	memcpy(bytes, indices, sizeof(indices));
	ib->Unlock();

	beginFrame(dev, 0xFF000000);
	// Camera at the origin looking down +Z; an orthographic view 4 units wide
	// and high, 0..10 deep.
	D3DMATRIX view = identity(), proj = identity(), world = identity();
	proj._11 = 2.0f / 4.0f;
	proj._22 = 2.0f / 4.0f;
	proj._33 = 1.0f / 10.0f;
	dev->SetTransform(D3DTS_VIEW, &view);
	dev->SetTransform(D3DTS_PROJECTION, &proj);

	D3DLIGHT8 light{};
	light.Type = D3DLIGHT_DIRECTIONAL;
	light.Diffuse.r = light.Diffuse.g = light.Diffuse.b = light.Diffuse.a = 1.0f;
	light.Direction.z = 1.0f; // shining away from the camera, straight onto the quad
	dev->SetLight(0, &light);
	dev->LightEnable(0, TRUE);
	dev->SetRenderState(D3DRS_LIGHTING, TRUE);
	dev->SetRenderState(D3DRS_AMBIENT, 0);
	dev->SetTexture(0, nullptr);
	dev->SetVertexShader(kLitFVF);
	dev->SetStreamSource(0, vb, sizeof(LitVertex));
	dev->SetIndices(ib, 0);

	D3DMATERIAL8 material{};
	material.Diffuse.r = 0.5f;
	material.Diffuse.g = 1.0f;
	material.Diffuse.b = 0.25f;
	material.Diffuse.a = 1.0f;
	dev->SetMaterial(&material);
	world._41 = 0.5f; // x -0.5..0.5, y 0..1: above the centre of the screen
	world._43 = 5.0f;
	dev->SetTransform(D3DTS_WORLD, &world);
	dev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 4, 0, 2);

	// A second quad, farther away and shifted right, drawn afterwards: the
	// depth test must keep the first one where they overlap.
	material.Diffuse.r = 1.0f;
	material.Diffuse.g = 0.0f;
	material.Diffuse.b = 0.0f;
	dev->SetMaterial(&material);
	world._41 = 1.0f; // x 0..1
	world._43 = 7.0f;
	dev->SetTransform(D3DTS_WORLD, &world);
	dev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 4, 0, 2);

	dev->SetRenderState(D3DRS_LIGHTING, FALSE);
	dev->LightEnable(0, FALSE);
	dev->SetStreamSource(0, nullptr, 0);
	dev->SetIndices(nullptr, 0);
	const Frame frame = endFrame(dev, "lit-depth");
	vb->Release();
	ib->Release();

	// x -0.5..0.5 is columns 240..400, y 0..1 is rows 90..180 (+Y is up).
	expectPixelNear(frame, "lit-depth", 300, 135, 0x80FF40FF, 1); // first quad, fully lit
	expectPixelNear(frame, "lit-depth", 380, 135, 0x80FF40FF, 1); // overlap: nearer quad wins
	expectPixelNear(frame, "lit-depth", 440, 135, 0xFF0000FF, 1); // second quad alone
	expectPixel(frame, "lit-depth", 300, 225, 0x000000FF);        // below the centre: nothing
	expectPixel(frame, "lit-depth", 200, 135, 0x000000FF);
}

// Linear fog, the stencil buffer, and a draw with colour writes off.
static void caseFogStencil(IDirect3DDevice8 *dev)
{
	IDirect3DVertexBuffer8 *vb = nullptr;
	check(SUCCEEDED(dev->CreateVertexBuffer(4 * sizeof(LitVertex), D3DUSAGE_WRITEONLY, kLitFVF, D3DPOOL_MANAGED, &vb)) && vb,
	      "fog-stencil: CreateVertexBuffer");
	if (!vb) return;
	// A unit quad as a strip (x -1..0, y 0..1), the same one caseLitDepth indexes.
	const LitVertex strip[4] = {{-1, 1, 0, 0, 0, -1}, {0, 1, 0, 0, 0, -1}, {-1, 0, 0, 0, 0, -1}, {0, 0, 0, 0, 0, -1}};
	BYTE *bytes = nullptr;
	vb->Lock(0, 0, &bytes, 0);
	memcpy(bytes, strip, sizeof(strip));
	vb->Unlock();

	beginFrame(dev, 0xFF000000);
	// The engine's cameras look down -Z in view space, and fog distance is
	// measured that way: here z = -10..0 is in view.
	D3DMATRIX view = identity(), proj = identity(), world = identity();
	proj._11 = 2.0f / 4.0f;
	proj._22 = 2.0f / 4.0f;
	proj._33 = -1.0f / 10.0f;
	dev->SetTransform(D3DTS_VIEW, &view);
	dev->SetTransform(D3DTS_PROJECTION, &proj);
	dev->SetRenderState(D3DRS_LIGHTING, FALSE); // no vertex colour either: white
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
	dev->SetTexture(0, nullptr);
	dev->SetVertexShader(kLitFVF);
	dev->SetStreamSource(0, vb, sizeof(LitVertex));

	// White quad half way into red fog (start 0, end 10, distance 5).
	const float fogStart = 0.0f, fogEnd = 10.0f;
	DWORD startBits, endBits;
	memcpy(&startBits, &fogStart, 4);
	memcpy(&endBits, &fogEnd, 4);
	dev->SetRenderState(D3DRS_FOGENABLE, TRUE);
	dev->SetRenderState(D3DRS_FOGCOLOR, 0xFFFF0000);
	dev->SetRenderState(D3DRS_FOGSTART, startBits);
	dev->SetRenderState(D3DRS_FOGEND, endBits);
	world._41 = -0.5f; // x -1.5..-0.5: columns 80..240, rows 90..180
	world._43 = -5.0f;
	dev->SetTransform(D3DTS_WORLD, &world);
	dev->DrawPrimitive(D3DPT_TRIANGLESTRIP, 0, 2);
	dev->SetRenderState(D3DRS_FOGENABLE, FALSE);

	// Mark a quad in the stencil buffer without touching colour or depth...
	dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0);
	dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
	dev->SetRenderState(D3DRS_STENCILENABLE, TRUE);
	dev->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_ALWAYS);
	dev->SetRenderState(D3DRS_STENCILREF, 0x80808001); // only the low 8 bits count
	dev->SetRenderState(D3DRS_STENCILMASK, 0xFF);
	dev->SetRenderState(D3DRS_STENCILWRITEMASK, 0xFF);
	dev->SetRenderState(D3DRS_STENCILPASS, D3DSTENCILOP_REPLACE);
	world._41 = 1.5f; // x 0.5..1.5: columns 400..560
	dev->SetTransform(D3DTS_WORLD, &world);
	dev->DrawPrimitive(D3DPT_TRIANGLESTRIP, 0, 2);
	// ...then draw a bigger quad only where the mark is.
	dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
	dev->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_EQUAL);
	dev->SetRenderState(D3DRS_STENCILPASS, D3DSTENCILOP_KEEP);
	D3DMATRIX big = identity();
	big._11 = big._22 = 4.0f; // x -2..2 after the shift below: the whole width
	big._41 = 2.0f;
	big._42 = -2.0f;
	big._43 = -5.0f;
	dev->SetTransform(D3DTS_WORLD, &big);
	dev->DrawPrimitive(D3DPT_TRIANGLESTRIP, 0, 2);

	dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
	dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_CCW);
	dev->SetStreamSource(0, nullptr, 0);
	const Frame frame = endFrame(dev, "fog-stencil");
	vb->Release();

	expectPixelNear(frame, "fog-stencil", 160, 135, 0xFF8080FF, 1); // white, half fogged towards red
	expectPixel(frame, "fog-stencil", 480, 135, 0xFFFFFFFF);        // inside the stencil mark
	expectPixel(frame, "fog-stencil", 480, 60, 0x000000FF);         // covered by the big quad, not marked
	expectPixel(frame, "fog-stencil", 320, 135, 0x000000FF);
}

struct TexturedVertex {
	float x, y, z, rhw;
	D3DCOLOR color;
	float u, v;
};
static const DWORD kTexturedFVF = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;

// A texture with level 0 filled from `bytes` (rows packed, no padding).
static IDirect3DTexture8 *makeTexture(IDirect3DDevice8 *dev, unsigned width, unsigned height, unsigned levels,
                                      D3DFORMAT format, const void *bytes, size_t size)
{
	IDirect3DTexture8 *texture = nullptr;
	if (FAILED(dev->CreateTexture(width, height, levels, 0, format, D3DPOOL_MANAGED, &texture)) || !texture) {
		check(false, "CreateTexture %ux%u format %d", width, height, (int)format);
		return nullptr;
	}
	D3DLOCKED_RECT locked{};
	if (FAILED(texture->LockRect(0, &locked, nullptr, 0)) || !locked.pBits) {
		check(false, "LockRect %ux%u format %d", width, height, (int)format);
		return texture;
	}
	memcpy(locked.pBits, bytes, size);
	texture->UnlockRect(0);
	return texture;
}

// The whole of the bound texture on a screen rectangle.
static void texturedQuad(IDirect3DDevice8 *dev, float x0, float y0, float x1, float y1, D3DCOLOR color = 0xFFFFFFFF)
{
	const TexturedVertex quad[4] = {
		{x0, y0, 0.5f, 1, color, 0, 0}, {x1, y0, 0.5f, 1, color, 1, 0},
		{x0, y1, 0.5f, 1, color, 0, 1}, {x1, y1, 0.5f, 1, color, 1, 1}};
	dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(TexturedVertex));
}

// Texture formats as Direct3D lays them out in memory, which way up a texture
// is, the stage combiner, alpha test, generated mipmaps, and a texture changed
// between two draws of one frame.
static void caseTextures(IDirect3DDevice8 *dev)
{
	// 2x2: red, green / blue, white-with-alpha-0x40. D3DCOLOR is BGRA in memory.
	const uint32_t four[4] = {0xFFFF0000, 0xFF00FF00, 0xFF0000FF, 0x40FFFFFF};
	IDirect3DTexture8 *argb = makeTexture(dev, 2, 2, 1, D3DFMT_A8R8G8B8, four, sizeof(four));
	IDirect3DTexture8 *xrgb = makeTexture(dev, 2, 2, 1, D3DFMT_X8R8G8B8, four, sizeof(four));
	// One BC1 block of solid red: both endpoints 0xF800, every index 0.
	const uint8_t bc1[8] = {0x00, 0xF8, 0x00, 0xF8, 0, 0, 0, 0};
	IDirect3DTexture8 *dxt1 = makeTexture(dev, 4, 4, 1, D3DFMT_DXT1, bc1, sizeof(bc1));
	const uint16_t green565 = 0x07E0, red4444 = 0x8F00, blue1555 = 0x801F, clear1555 = 0x001F;
	IDirect3DTexture8 *rgb565 = makeTexture(dev, 1, 1, 1, D3DFMT_R5G6B5, &green565, 2);
	IDirect3DTexture8 *argb4444 = makeTexture(dev, 1, 1, 1, D3DFMT_A4R4G4B4, &red4444, 2);
	IDirect3DTexture8 *argb1555 = makeTexture(dev, 1, 1, 1, D3DFMT_A1R5G5B5, &blue1555, 2);
	IDirect3DTexture8 *xrgb1555 = makeTexture(dev, 1, 1, 1, D3DFMT_X1R5G5B5, &clear1555, 2);
	const uint8_t grey = 0x80, lumAlpha[2] = {0xC0, 0x20};
	IDirect3DTexture8 *l8 = makeTexture(dev, 1, 1, 1, D3DFMT_L8, &grey, 1);
	IDirect3DTexture8 *a8 = makeTexture(dev, 1, 1, 1, D3DFMT_A8, &grey, 1);
	IDirect3DTexture8 *a8l8 = makeTexture(dev, 1, 1, 1, D3DFMT_A8L8, lumAlpha, 2);
	// 8x8 one-pixel checkerboard with a mip chain to generate.
	uint32_t checker[64];
	for (int i = 0; i < 64; i++) checker[i] = ((i + i / 8) & 1) ? 0xFFFFFFFF : 0xFF000000;
	IDirect3DTexture8 *mipped = makeTexture(dev, 8, 8, 4, D3DFMT_A8R8G8B8, checker, sizeof(checker));
	const uint32_t solidRed = 0xFFFF0000, solidGreen = 0xFF00FF00;
	IDirect3DTexture8 *changing = makeTexture(dev, 1, 1, 1, D3DFMT_A8R8G8B8, &solidRed, 4);

	beginFrame(dev, 0xFF101010);
	dev->SetVertexShader(kTexturedFVF);
	dev->SetRenderState(D3DRS_ZENABLE, FALSE);
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
	// Texture colour and alpha, untouched by the vertex colour.
	dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
	dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
	dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
	dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
	dev->SetTextureStageState(0, D3DTSS_MINFILTER, D3DTEXF_POINT);
	dev->SetTextureStageState(0, D3DTSS_MAGFILTER, D3DTEXF_POINT);
	dev->SetTextureStageState(0, D3DTSS_MIPFILTER, D3DTEXF_NONE);

	dev->SetTexture(0, argb);
	texturedQuad(dev, 20, 20, 120, 120);
	dev->SetTexture(0, xrgb);
	texturedQuad(dev, 140, 20, 240, 120);
	// Alpha test: the quarter with alpha 0x40 is rejected.
	dev->SetTexture(0, argb);
	dev->SetRenderState(D3DRS_ALPHATESTENABLE, TRUE);
	dev->SetRenderState(D3DRS_ALPHAREF, 0x80);
	dev->SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATEREQUAL);
	texturedQuad(dev, 260, 20, 360, 120);
	dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);

	IDirect3DTexture8 *row[] = {dxt1, rgb565, argb4444, argb1555, xrgb1555, l8, a8, a8l8};
	for (int i = 0; i < 8; i++) {
		dev->SetTexture(0, row[i]);
		texturedQuad(dev, 20.0f + 60.0f * i, 140, 60.0f + 60.0f * i, 180);
	}

	// Modulated by the vertex colour (Direct3D's default stage 0).
	dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
	dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
	dev->SetTexture(0, dxt1);
	texturedQuad(dev, 20, 200, 60, 240, 0xFF808080);
	// A second stage with no texture still runs: times the texture factor.
	dev->SetRenderState(D3DRS_TEXTUREFACTOR, 0xFF4080FF);
	dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_MODULATE);
	dev->SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_CURRENT);
	dev->SetTextureStageState(1, D3DTSS_COLORARG2, D3DTA_TFACTOR);
	dev->SetTexture(0, l8);
	texturedQuad(dev, 80, 200, 120, 240);
	dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
	dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);

	// Minified 4:1 with mip filtering: the generated levels are an even grey.
	dev->SetTextureStageState(0, D3DTSS_MINFILTER, D3DTEXF_LINEAR);
	dev->SetTextureStageState(0, D3DTSS_MIPFILTER, D3DTEXF_POINT);
	dev->SetTexture(0, mipped);
	texturedQuad(dev, 140, 200, 142, 202);
	// Not minified, point sampled: the checkerboard itself, top-left texel black.
	dev->SetTextureStageState(0, D3DTSS_MINFILTER, D3DTEXF_POINT);
	dev->SetTextureStageState(0, D3DTSS_MIPFILTER, D3DTEXF_NONE);
	texturedQuad(dev, 160, 200, 240, 280);

	// One texture, changed between two draws of the same frame.
	dev->SetTexture(0, changing);
	texturedQuad(dev, 260, 200, 300, 240);
	if (changing) {
		D3DLOCKED_RECT locked{};
		if (SUCCEEDED(changing->LockRect(0, &locked, nullptr, 0)) && locked.pBits) {
			memcpy(locked.pBits, &solidGreen, 4);
			changing->UnlockRect(0);
		}
	}
	texturedQuad(dev, 320, 200, 360, 240);

	dev->SetTexture(0, nullptr);
	dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_CCW);
	dev->SetRenderState(D3DRS_ZENABLE, TRUE);
	const Frame frame = endFrame(dev, "textures");
	IDirect3DTexture8 *all[] = {argb, xrgb, dxt1, rgb565, argb4444, argb1555, xrgb1555, l8, a8, a8l8, mipped, changing};
	for (IDirect3DTexture8 *texture : all) {
		if (texture) texture->Release();
	}

	const char *n = "textures";
	expectPixel(frame, n, 40, 40, 0xFF0000FF);   // v = 0 is the top row, u = 0 the left column
	expectPixel(frame, n, 100, 40, 0x00FF00FF);
	expectPixel(frame, n, 40, 100, 0x0000FFFF);
	expectPixel(frame, n, 100, 100, 0xFFFFFF40); // alpha comes from the texture
	expectPixel(frame, n, 220, 100, 0xFFFFFFFF); // X8R8G8B8: alpha reads as 1
	expectPixel(frame, n, 280, 40, 0xFF0000FF);  // alpha test keeps the opaque texels
	expectPixel(frame, n, 340, 100, 0x101010FF); // and drops the 0x40 one
	expectPixel(frame, n, 40, 160, 0xFF0000FF);          // DXT1
	expectPixel(frame, n, 100, 160, 0x00FF00FF);         // R5G6B5
	expectPixelNear(frame, n, 160, 160, 0xFF000088, 1);  // A4R4G4B4
	expectPixel(frame, n, 220, 160, 0x0000FFFF);         // A1R5G5B5, alpha bit set
	expectPixel(frame, n, 280, 160, 0x0000FFFF);         // X1R5G5B5, alpha bit clear but ignored
	expectPixel(frame, n, 340, 160, 0x808080FF);         // L8
	expectPixel(frame, n, 400, 160, 0x00000080);         // A8
	expectPixel(frame, n, 460, 160, 0xC0C0C020);         // A8L8
	expectPixelNear(frame, n, 40, 220, 0x800000FF, 1);   // red texture x grey vertex colour
	expectPixelNear(frame, n, 100, 220, 0x204080FF, 1);  // grey texture x texture factor
	expectPixelNear(frame, n, 140, 200, 0x808080FF, 2);  // generated mip level
	expectPixel(frame, n, 162, 202, 0x000000FF);         // checkerboard, texel (0,0)
	expectPixel(frame, n, 172, 202, 0xFFFFFFFF);         // texel (1,0)
	expectPixel(frame, n, 162, 212, 0xFFFFFFFF);         // texel (0,1)
	expectPixel(frame, n, 280, 220, 0xFF0000FF);         // drawn before the texture changed
	expectPixel(frame, n, 340, 220, 0x00FF00FF);         // drawn after
}

// One pixel of a 32-bit surface as Direct3D's own 0xAARRGGBB value.
static void expectSurfacePixel(const D3DLOCKED_RECT &locked, const char *name, int x, int y, uint32_t argb)
{
	uint32_t got = 0;
	memcpy(&got, (const uint8_t *)locked.pBits + (size_t)y * locked.Pitch + (size_t)x * 4, 4);
	check(got == argb, "%s: surface pixel (%d,%d) is %08X, expected %08X", name, x, y, got, argb);
}

// Drawing into a texture: which way up it comes out, its own depth buffer,
// the clear keeping the alpha it was given, contents kept between two visits
// in one frame, an X8R8G8B8 target, and the copy back to CPU bytes that
// CopyRects relies on (how the game moves projected shadows into a texture).
static void caseRenderTargets(IDirect3DDevice8 *dev)
{
	const char *n = "render-target";
	IDirect3DTexture8 *target = nullptr, *targetX = nullptr;
	dev->CreateTexture(64, 64, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &target);
	dev->CreateTexture(64, 64, 1, D3DUSAGE_RENDERTARGET, D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT, &targetX);
	IDirect3DSurface8 *back = nullptr, *depth = nullptr, *surface = nullptr, *surfaceX = nullptr;
	dev->GetRenderTarget(&back);
	dev->GetDepthStencilSurface(&depth);
	if (target) target->GetSurfaceLevel(0, &surface);
	if (targetX) targetX->GetSurfaceLevel(0, &surfaceX);
	check(target && targetX && back && surface && surfaceX, "%s: textures and surfaces", n);
	if (!(target && targetX && back && surface && surfaceX)) return;

	auto quad = [&](float x0, float y0, float x1, float y1, float z, D3DCOLOR color) {
		const ScreenVertex v[4] = {{x0, y0, z, 1, color}, {x1, y0, z, 1, color}, {x0, y1, z, 1, color}, {x1, y1, z, 1, color}};
		dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(ScreenVertex));
	};
	auto untextured = [&]() {
		dev->SetTexture(0, nullptr);
		dev->SetVertexShader(kScreenFVF);
		dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
		dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
		dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
		dev->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
	};
	auto textured = [&](IDirect3DTexture8 *texture) {
		dev->SetTexture(0, texture);
		dev->SetVertexShader(kTexturedFVF);
		dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
		dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
		dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
		dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
	};

	beginFrame(dev, 0xFF101010);
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
	dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	dev->SetTextureStageState(0, D3DTSS_MINFILTER, D3DTEXF_POINT);
	dev->SetTextureStageState(0, D3DTSS_MAGFILTER, D3DTEXF_POINT);
	dev->SetTextureStageState(0, D3DTSS_MIPFILTER, D3DTEXF_NONE);

	// First visit: clear with a real alpha, then red in the top left, green
	// behind it (hidden where they overlap), blue in the top right.
	dev->SetRenderTarget(surface, depth);
	setViewport(dev, 0, 0, 64, 64);
	dev->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0x40204060, 1.0f, 0);
	untextured();
	dev->SetRenderState(D3DRS_ZENABLE, TRUE);
	dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
	dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
	quad(0, 0, 32, 32, 0.3f, 0xFFFF0000);
	quad(16, 16, 48, 48, 0.6f, 0xFF00FF00);
	dev->SetRenderState(D3DRS_ZENABLE, FALSE);
	quad(48, 0, 64, 16, 0.5f, 0xFF0000FF);

	// On the backbuffer at twice the size.
	dev->SetRenderTarget(back, depth);
	setViewport(dev, 0, 0, kWidth, kHeight);
	textured(target);
	texturedQuad(dev, 20, 20, 148, 148);

	// Second visit in the same frame: what was drawn is still there.
	dev->SetRenderTarget(surface, depth);
	setViewport(dev, 0, 0, 64, 64);
	untextured();
	quad(0, 48, 16, 64, 0.5f, 0xFFFFFFFF);
	dev->SetRenderTarget(back, depth);
	setViewport(dev, 0, 0, kWidth, kHeight);
	textured(target);
	texturedQuad(dev, 180, 20, 308, 148);

	// X8R8G8B8 target cleared with alpha 0: sampled, its alpha reads as 1.
	dev->SetRenderTarget(surfaceX, depth);
	setViewport(dev, 0, 0, 64, 64);
	dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0x00FF8000, 1.0f, 0);
	dev->SetRenderTarget(back, depth);
	setViewport(dev, 0, 0, kWidth, kHeight);
	textured(targetX);
	dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
	dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
	dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
	texturedQuad(dev, 340, 20, 468, 148);
	dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);

	dev->SetTexture(0, nullptr);
	dev->SetVertexShader(kScreenFVF);
	dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
	dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
	dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
	dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_CCW);
	dev->SetRenderState(D3DRS_ZENABLE, TRUE);
	const Frame frame = endFrame(dev, n);

	expectPixel(frame, n, 36, 36, 0xFF0000FF);   // target (8,8): red, at the top left
	expectPixel(frame, n, 60, 60, 0xFF0000FF);   // target (20,20): red is in front of green
	expectPixel(frame, n, 100, 100, 0x00FF00FF); // target (40,40): green
	expectPixel(frame, n, 132, 36, 0x0000FFFF);  // target (56,8): blue, at the top right
	expectPixel(frame, n, 140, 140, 0x20406040); // target (60,60): the clear colour with its alpha
	expectPixel(frame, n, 36, 132, 0x20406040);  // target (8,56): not yet white when this was drawn
	expectPixel(frame, n, 196, 132, 0xFFFFFFFF); // second copy: white from the second visit
	expectPixel(frame, n, 196, 36, 0xFF0000FF);  // and the first visit's red still there
	expectPixel(frame, n, 400, 80, 0xFF8000FF);  // X8R8G8B8: opaque although cleared with alpha 0

	// The copy back to CPU bytes, in Direct3D's layout and row order.
	IDirect3DSurface8 *copy = nullptr;
	dev->CreateImageSurface(64, 64, D3DFMT_A8R8G8B8, &copy);
	D3DLOCKED_RECT locked{};
	const bool copied = copy && SUCCEEDED(dev->CopyRects(surface, nullptr, 0, copy, nullptr)) &&
	                    SUCCEEDED(copy->LockRect(&locked, nullptr, 0)) && locked.pBits;
	check(copied, "%s: CopyRects from the render target", n);
	if (copied) {
		expectSurfacePixel(locked, n, 8, 8, 0xFFFF0000);
		expectSurfacePixel(locked, n, 40, 40, 0xFF00FF00);
		expectSurfacePixel(locked, n, 56, 8, 0xFF0000FF);
		expectSurfacePixel(locked, n, 8, 56, 0xFFFFFFFF);
		expectSurfacePixel(locked, n, 60, 60, 0x40204060);
		copy->UnlockRect();
	}

	// A frame after the textures are gone still draws to the backbuffer.
	IUnknown *all[] = {copy, surface, surfaceX, target, targetX, back, depth};
	for (IUnknown *object : all) {
		if (object) object->Release();
	}
	beginFrame(dev, 0xFF303030);
	const Frame after = endFrame(dev, "render-target-after");
	expectPixel(after, "render-target-after", 100, 100, 0x303030FF);
}

// The shroud folded into a world draw: the texture is looked up by world
// position, multiplies the colour and leaves alpha alone, and a draw that is
// not marked for folding is untouched.
static void caseShroud(IDirect3DDevice8 *dev)
{
	const char *n = "shroud";
	check(d3d8gles_ShroudFoldAvailable() != 0, "%s: fold available", n);
	// 2x2, D3DCOLOR texels: v = 0 row is half grey, white; v = 1 row is black, quarter grey.
	const uint32_t texels[4] = {0xFF808080, 0xFFFFFFFF, 0xFF000000, 0xFF404040};
	IDirect3DTexture8 *shroud = makeTexture(dev, 2, 2, 1, D3DFMT_A8R8G8B8, texels, sizeof(texels));

	struct WorldVertex {
		float x, y, z;
		D3DCOLOR color;
	};
	const D3DCOLOR tint = 0x8040C0FF; // alpha 0x80
	const WorldVertex quad[4] = {{-1, 1, 0, tint}, {1, 1, 0, tint}, {-1, 0, 0, tint}, {1, 0, 0, tint}};

	beginFrame(dev, 0xFF000000);
	D3DMATRIX view = identity(), proj = identity(), world = identity();
	proj._11 = 2.0f / 4.0f; // orthographic, 4 units wide and high, 0..10 deep
	proj._22 = 2.0f / 4.0f;
	proj._33 = 1.0f / 10.0f;
	world._43 = 5.0f;
	dev->SetTransform(D3DTS_VIEW, &view);
	dev->SetTransform(D3DTS_PROJECTION, &proj);
	dev->SetTransform(D3DTS_WORLD, &world);
	dev->SetRenderState(D3DRS_LIGHTING, FALSE);
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
	dev->SetTexture(0, nullptr);
	dev->SetVertexShader(D3DFVF_XYZ | D3DFVF_DIFFUSE);
	dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
	dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
	dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
	dev->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);

	// World x -1..1 to u 0..1, world y 0..1 to v 0..1.
	const float worldToUV[4] = {0.5f, 1.0f, 1.0f, 0.0f};
	d3d8gles_SetShroudTexture(shroud, worldToUV);
	d3d8gles_SetShroudFold(1);
	dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(WorldVertex));
	d3d8gles_SetShroudFold(0);
	world._42 = -1.5f; // the same quad lower down, not folded
	dev->SetTransform(D3DTS_WORLD, &world);
	dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(WorldVertex));

	dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
	dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
	dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_CCW);
	const Frame frame = endFrame(dev, n);
	d3d8gles_SetShroudTexture(nullptr, nullptr);
	if (shroud) shroud->Release();

	// x -1..1 is columns 160..480; y 0..1 is rows 180..90 (+Y is up).
	expectPixelNear(frame, n, 240, 157, 0x20608080, 1); // u .25, v .25: half grey
	expectPixelNear(frame, n, 400, 157, 0x40C0FF80, 1); // u .75, v .25: white, colour unchanged
	expectPixelNear(frame, n, 240, 112, 0x00000080, 1); // u .25, v .75: black, alpha still the vertex's
	expectPixelNear(frame, n, 400, 112, 0x10304080, 1); // u .75, v .75: quarter grey
	expectPixelNear(frame, n, 240, 270, 0x40C0FF80, 1); // not folded

	// The terrain's way (debug.gxvk.terrainfold): everything it draws is
	// marked for folding, what blends over the picture too, and a draw that
	// multiplies the picture takes no fold, the picture having the shroud in
	// it already. One quad three times: opaque, blended at half over it, then
	// the picture multiplied by half grey. The pixels are those of the
	// original's order, the shroud multiplied over the finished picture last.
	shroud = makeTexture(dev, 2, 2, 1, D3DFMT_A8R8G8B8, texels, sizeof(texels));
	beginFrame(dev, 0xFF000000);
	world._42 = 0.0f;
	dev->SetTransform(D3DTS_VIEW, &view);
	dev->SetTransform(D3DTS_PROJECTION, &proj);
	dev->SetTransform(D3DTS_WORLD, &world);
	dev->SetRenderState(D3DRS_LIGHTING, FALSE);
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
	dev->SetTexture(0, nullptr);
	dev->SetVertexShader(D3DFVF_XYZ | D3DFVF_DIFFUSE);
	dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
	dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
	dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
	dev->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
	const auto tinted = [&](D3DCOLOR color) {
		const WorldVertex v[4] = {{-1, 1, 0, color}, {1, 1, 0, color}, {-1, 0, 0, color}, {1, 0, 0, color}};
		dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(WorldVertex));
	};
	d3d8gles_SetShroudTexture(shroud, worldToUV);
	const int categoryBefore = d3d8gles_SetDrawCategory(D3D8GLES_DRAWCAT_TERRAIN);
	d3d8gles_SetShroudFold(1);
	check(d3d8gles_ShroudFoldActive() != 0, "%s: the draws are marked", "shroud-terrain");
	tinted(0xFF40C0FF);
	dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
	dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
	dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
	tinted(0x80FF0000);
	dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_DESTCOLOR);
	dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ZERO);
	tinted(0xFF808080);
	dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ZERO);
	dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_SRCCOLOR);
	tinted(0xFFFFFFFF); // times white: nothing, unless the shroud were folded into it
	d3d8gles_SetShroudFold(0);
	d3d8gles_SetDrawCategory(categoryBefore);
	check(d3d8gles_ShroudFoldActive() == 0, "%s: the mark is taken back", "shroud-terrain");
	dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
	dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ZERO);
	dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
	dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
	dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_CCW);
	const Frame folded = endFrame(dev, "shroud-terrain");
	d3d8gles_SetShroudTexture(nullptr, nullptr);
	if (shroud) shroud->Release();
	// Unshrouded the picture is (40C0FF under half of FF0000) times a half:
	// 503040, with an alpha of three quarters. The shroud's texel times that:
	expectPixelNear(folded, "shroud-terrain", 400, 157, 0x503040BF, 2); // white
	expectPixelNear(folded, "shroud-terrain", 240, 157, 0x281820BF, 2); // half grey
	expectPixelNear(folded, "shroud-terrain", 400, 112, 0x140C10BF, 2); // quarter grey
	expectPixelNear(folded, "shroud-terrain", 240, 112, 0x000000BF, 2); // black
}

// The XR frame split: the world as it was before the UI, the UI alone on a
// transparent background (premultiplied where it blends), and the composed
// frame unchanged by any of it.
static void caseXRSplit(IDirect3DDevice8 *dev)
{
	const char *n = "xr-split";
	auto quad = [&](float x0, float y0, float x1, float y1, D3DCOLOR color) {
		const ScreenVertex v[4] = {{x0, y0, 0.5f, 1, color}, {x1, y0, 0.5f, 1, color}, {x0, y1, 0.5f, 1, color}, {x1, y1, 0.5f, 1, color}};
		dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(ScreenVertex));
	};

	d3d8gles_BeginXRFrame(true, false);
	beginFrame(dev, 0xFF102040);
	dev->SetTexture(0, nullptr);
	dev->SetVertexShader(kScreenFVF);
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
	dev->SetRenderState(D3DRS_ZENABLE, FALSE);
	dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
	dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
	dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
	dev->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
	quad(100, 100, 300, 200, 0xFF00FF00); // the world: green

	check(d3d8gles_BeginXRUI(false), "%s: BeginXRUI", n);
	check(!d3d8gles_BeginXRUI(false), "%s: a second BeginXRUI in one frame is refused", n);
	quad(350, 100, 450, 200, 0xFFFF0000); // opaque UI: red
	dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
	dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
	dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
	quad(200, 150, 260, 250, 0x80FFFFFF); // half-transparent UI: white, over the green and the background
	dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	const Frame composed = endFrame(dev, n);
	check(d3d8gles_XRSplitReady(), "%s: split ready after Present", n);
	const Frame world = captureXR(1, "xr-split-world");
	const Frame ui = captureXR(2, "xr-split-ui");

	expectPixel(composed, n, 150, 120, 0x00FF00FF);
	expectPixel(composed, n, 400, 150, 0xFF0000FF);
	expectPixelNear(composed, n, 230, 170, 0x80FF80FF, 1); // white over green
	expectPixelNear(composed, n, 230, 230, 0x88909FFF, 1); // white over the background
	expectPixel(world, "xr-split-world", 150, 120, 0x00FF00FF);
	expectPixel(world, "xr-split-world", 400, 150, 0x102040FF); // no UI in the world
	expectPixel(world, "xr-split-world", 230, 170, 0x00FF00FF);
	expectPixel(ui, "xr-split-ui", 150, 120, 0x00000000);       // no world in the UI
	expectPixel(ui, "xr-split-ui", 400, 150, 0xFF0000FF);
	expectPixelNear(ui, "xr-split-ui", 230, 170, 0x80808080, 1); // premultiplied, alpha is coverage
	expectPixelNear(ui, "xr-split-ui", 230, 230, 0x80808080, 1);

	// The next frame asks for the composed image alone again.
	d3d8gles_BeginXRFrame(false, false);
	check(!d3d8gles_XRSplitReady(), "%s: split withdrawn", n);
	beginFrame(dev, 0xFF303030);
	quad(100, 100, 300, 200, 0xFF00FF00);
	dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
	dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_CCW);
	dev->SetRenderState(D3DRS_ZENABLE, TRUE);
	const Frame after = endFrame(dev, "xr-split-after");
	expectPixel(after, "xr-split-after", 150, 120, 0x00FF00FF);
	expectPixel(after, "xr-split-after", 400, 150, 0x303030FF);
}

// ---- The XR host's own drawing ---------------------------------------------

static const int kHostEye = 256;
static const int kFormatSRGB = 43; // VK_FORMAT_R8G8B8A8_SRGB, what the host asks an OpenXR runtime for
static void *g_hostEye = nullptr;  // stands in for a swapchain image

// Column-major, as the host's matrices are: scale then move, in OpenGL clip space.
static void placeMatrix(float *m, float sx, float sy, float tx, float ty)
{
	memset(m, 0, 16 * sizeof(float));
	m[0] = sx;
	m[5] = sy;
	m[10] = m[15] = 1.0f;
	m[12] = tx;
	m[13] = ty;
}

static void hostSetup()
{
	check(g_xrVk.buildPrograms(), "host: every program compiles");
	// The host's quad (buildQuadResources): one unit wide, as tall as the game frame's shape.
	const float halfW = 0.5f, halfH = halfW * (float)kHeight / (float)kWidth;
	const float quad[] = {
		-halfW, -halfH, 0.0f, 0.0f, 0.0f, halfW, -halfH, 0.0f, 1.0f, 0.0f, halfW,  halfH, 0.0f, 1.0f, 1.0f,
		-halfW, -halfH, 0.0f, 0.0f, 0.0f, halfW, halfH,  0.0f, 1.0f, 1.0f, -halfW, halfH, 0.0f, 0.0f, 1.0f,
	};
	g_xrVk.quadMesh = gxvk_HostMesh(0, quad, sizeof(quad), nullptr, 0);
	const float triangle[] = {-0.5f, -0.4f, 0.0f, 0.5f, -0.4f, 0.0f, 0.0f, 0.5f, 0.0f};
	g_xrVk.triangleMesh = gxvk_HostMesh(0, triangle, sizeof(triangle), nullptr, 0);
	check(g_xrVk.quadMesh && g_xrVk.triangleMesh, "host: meshes");
	g_hostEye = gxvk_TestEyeImage(kFormatSRGB, kHostEye, kHostEye);
	check(g_hostEye != nullptr, "host: an image to draw an eye into");
}

// A game frame for the host to show: red top left, green bottom right.
static void hostGameFrame(IDirect3DDevice8 *dev, const char *name)
{
	// A game frame to show: red top left, green bottom right.
	beginFrame(dev, 0xFF204080);
	dev->SetVertexShader(kScreenFVF);
	dev->SetRenderState(D3DRS_ZENABLE, FALSE);
	dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
	dev->SetTexture(0, nullptr);
	const ScreenVertex red[4] = {{0, 0, 0.5f, 1, 0xFFFF0000}, {320, 0, 0.5f, 1, 0xFFFF0000}, {0, 180, 0.5f, 1, 0xFFFF0000}, {320, 180, 0.5f, 1, 0xFFFF0000}};
	const ScreenVertex green[4] = {{320, 180, 0.5f, 1, 0xFF00FF00}, {640, 180, 0.5f, 1, 0xFF00FF00}, {320, 360, 0.5f, 1, 0xFF00FF00}, {640, 360, 0.5f, 1, 0xFF00FF00}};
	dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, red, sizeof(ScreenVertex));
	dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, green, sizeof(ScreenVertex));
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_CCW);
	dev->SetRenderState(D3DRS_ZENABLE, TRUE);
	endFrame(dev, name);
}

// The draws of one eye: the game frame, an outline, a panel, the veil, the
// triangle, the diorama's program and hands. Inside an eye pass, or with
// g_xrVk.keep set (display mode), when they are kept instead of made.
static void hostEyeScene(unsigned panel)
{
	const float aspect = (float)kHeight / (float)kWidth;
	XrVkHost &vk = g_xrVk;
	auto uniforms = [&](int layer, float px, float py, float pz, float pw) {
		vk.q.i[0] = layer;
		vk.q.i[1] = -1;
		const float pointer[4] = {px, py, pz, pw}, whole[4] = {0, 0, 1, 1};
		memcpy(vk.q.a, pointer, sizeof(pointer));
		memcpy(vk.q.b, whole, sizeof(whole));
	};

	// The game frame on the middle half of the eye (columns and rows 64..192),
	// with the pointer at three quarters across and up.
	placeMatrix(vk.q.mvp, 1.0f, 1.0f / aspect, 0, 0);
	uniforms(0, 0.75f, 0.75f, 1, 0);
	vk.texture = d3d8gles_GetGameTexture();
	vk.blend = GXVK_HOST_BLEND_OFF;
	vk.depth = true;
	vk.drawQuad();

	// A draw whose texture is missing is left out, not drawn with whatever is bound.
	placeMatrix(vk.q.mvp, 0.4f, 0.2f / (0.5f * aspect), 0.7f, 0.7f);
	uniforms(0, 0, 0, 0, 0);
	vk.texture = 0;
	vk.drawQuad();
	// The editing outline in the same place: texture-free, a fifth of the quad on each side.
	uniforms(7, 0.2f, 0.2f, 0, 0);
	vk.depth = false;
	vk.drawQuad();

	// A painted panel, top left: columns and rows 12.8..64.
	placeMatrix(vk.q.mvp, 0.4f, 0.2f / (0.5f * aspect), -0.7f, 0.7f);
	uniforms(6, 0, 0, 0, 0);
	vk.texture = panel;
	vk.blend = GXVK_HOST_BLEND_OVER;
	vk.drawQuad();

	// The fade veil at half strength, bottom right.
	placeMatrix(vk.q.mvp, 0.4f, 0.2f / (0.5f * aspect), 0.7f, -0.7f);
	uniforms(10, 0.5f, 0, 0, 0);
	vk.drawQuad();
	vk.blend = GXVK_HOST_BLEND_OFF;
	vk.depth = true;

	// The fallback triangle below the game frame, the diorama's program above it.
	float mvp[16];
	placeMatrix(mvp, 0.2f, 0.2f, 0, -0.75f);
	vk.drawMesh(vk.triangle, vk.triangleMesh, 3, mvp);
	{
		// Position, normal (straight at the light), colour.
		const float lit[] = {-0.5f, -0.4f, 0, -0.5f, -0.7f, 1, 0.25f, 0.5f, 0.75f, 0.5f, -0.4f, 0, -0.5f, -0.7f, 1, 0.25f, 0.5f, 0.75f,
		                     0.0f,  0.5f,  0, -0.5f, -0.7f, 1, 0.25f, 0.5f, 0.75f};
		XrVkConstants constants{};
		placeMatrix(constants.mvp, 0.2f, 0.2f, 0, 0.75f);
		GXVkHostDraw draw{};
		draw.program = vk.diorama;
		draw.vertices = lit;
		draw.vertexBytes = sizeof(lit);
		draw.count = 3;
		draw.constants = &constants;
		draw.constantBytes = sizeof(constants);
		draw.depthTest = GXVK_HOST_DEPTH_LEQUAL;
		draw.depthWrite = draw.colorWrite = 1;
		vk.emit(draw);
	}

	// Hands, as XrHandRender.h draws them. Each vertex: position, then the
	// capsule it belongs to (here: always well inside one).
	auto billboard = [](float *out, float x0, float y0, float x1, float y1, float z) {
		const float corners[6][2] = {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y0}, {x1, y1}, {x0, y1}};
		for (int i = 0; i < 6; i++) {
			const float vertex[7] = {corners[i][0], corners[i][1], z, 0.5f, 0.0f, 1.0f, 0.1f};
			memcpy(out + i * 7, vertex, sizeof(vertex));
		}
	};
	auto hand = [&](const float *vertices, int count, int first, int drawn, const float *color, const float *params, int blend,
	                int depthTest, bool depthWrite, bool colorWrite) {
		XrVkConstants constants{};
		placeMatrix(constants.mvp, 1, 1, 0, 0);
		memcpy(constants.a, color, 4 * sizeof(float));
		memcpy(constants.b, params, 4 * sizeof(float));
		GXVkHostDraw draw{};
		draw.program = vk.hand;
		draw.vertices = vertices;
		draw.vertexBytes = count * 7 * (int)sizeof(float);
		draw.first = first;
		draw.count = drawn;
		draw.constants = &constants;
		draw.constantBytes = sizeof(constants);
		draw.blend = blend;
		draw.depthTest = depthTest;
		draw.depthWrite = depthWrite;
		draw.colorWrite = colorWrite;
		vk.emit(draw);
	};
	// Ghost: two bones that overlap, the second one behind. Depth first, then
	// colour only where a bone is the nearest, so the overlap is tinted once.
	float ghost[12 * 7];
	billboard(ghost, -0.9f, -0.9f, -0.5f, -0.5f, 0.0f);
	billboard(ghost + 6 * 7, -0.8f, -0.8f, -0.4f, -0.4f, 0.5f);
	const float none[4] = {0, 0, 0, 0}, tint[4] = {0.10f, 0.26f, 0.34f, 0.42f}, ghostParams[4] = {0.0005f, 0.0012f, 0.5f, 1.0f};
	vk.clearDepth();
	hand(ghost, 12, 0, 12, none, ghostParams, GXVK_HOST_BLEND_OFF, GXVK_HOST_DEPTH_LESS, true, false);
	hand(ghost, 12, 0, 6, tint, ghostParams, GXVK_HOST_BLEND_OVER, GXVK_HOST_DEPTH_EQUAL, false, true);
	hand(ghost, 12, 6, 6, tint, ghostParams, GXVK_HOST_BLEND_OVER, GXVK_HOST_DEPTH_EQUAL, false, true);
	// Cutout: a hole through whatever is there, here the game frame's green.
	float cutout[6 * 7];
	billboard(cutout, 0.3f, -0.45f, 0.45f, -0.3f, 0.0f);
	const float black[4] = {0, 0, 0, 1}, cutParams[4] = {0.009f, 0.021f, 0.002f, 0.0f};
	hand(cutout, 6, 0, 6, black, cutParams, GXVK_HOST_BLEND_CUT, GXVK_HOST_DEPTH_OFF, false, true);
}

// Everything the host draws around the game image, into one eye.
static void caseHost(IDirect3DDevice8 *dev)
{
	const char *n = "host-eye";

	hostGameFrame(dev, "host-game");
	check(d3d8gles_GetGameTexture() == GXVK_HOST_IMAGE_COMPOSED, "%s: the game frame has a name the host can draw", n);

	// A panel texture of the host's own: row 0 white, the rest blue.
	uint8_t texels[4 * 4 * 4];
	for (int i = 0; i < 16; i++) {
		const bool first = i < 4;
		texels[i * 4 + 0] = texels[i * 4 + 1] = first ? 255 : 0;
		texels[i * 4 + 2] = texels[i * 4 + 3] = 255;
	}
	const unsigned panel = gxvk_HostTexture(0, 4, 4, texels, 1);
	check(panel != 0, "%s: a host texture", n);
	check(gxvk_HostTexture(panel, 4, 4, texels, 1) == panel, "%s: refilling a host texture keeps its name", n);

	const float transparent[4] = {0, 0, 0, 0};
	check(gxvk_HostBeginEye(g_hostEye, kFormatSRGB, kHostEye, kHostEye, transparent), "%s: BeginEye", n);
	hostEyeScene(panel);
	check(gxvk_HostEndEye(), "an eye pass is submitted");

	const Frame eye = captureEye(g_hostEye, n);
	check(eye.width == kHostEye && eye.height == kHostEye, "%s: %dx%d", n, kHostEye, kHostEye);
	// The game frame, upright: colours come back as they went in (display
	// values to linear in the shader, encoded again by the sRGB image).
	expectPixelNear(eye, n, 96, 96, 0xFF0000FF);    // red, top left
	expectPixelNear(eye, n, 144, 144, 0x00FF00FF);  // green, bottom right
	expectPixelNear(eye, n, 176, 80, 0x204080FF);   // the clear colour, top right
	expectPixelNear(eye, n, 96, 160, 0x204080FF);   // and bottom left
	expectPixelNear(eye, n, 160, 96, 0x050505FF);   // the pointer's dark disc, three quarters across and up
	expectPixel(eye, n, 20, 128, 0x00000000);       // beside the game frame: nothing, transparent
	// The outline: orange near its edge, nothing in the middle (and no trace of the draw without a texture).
	expectPixelNear(eye, n, 195, 38, 0xFFA61FFF);
	expectPixel(eye, n, 217, 38, 0x00000000);
	// The panel: its row 0 is its bottom edge.
	expectPixelNear(eye, n, 38, 61, 0xFFFFFFFF);
	expectPixelNear(eye, n, 38, 30, 0x0000FFFF);
	expectPixelNear(eye, n, 217, 217, 0x00000080);  // the veil over nothing: half covered
	expectPixelNear(eye, n, 128, 226, 0xBCAACBFF, 6); // the triangle's middle: (0.5, 0.4, 0.6) linear
	expectPixelNear(eye, n, 128, 35, 0x89BCE1FF);   // the lit colour (0.25, 0.5, 0.75) linear, fully lit
	expectPixelNear(eye, n, 44, 211, 0x598C9E6B);   // ghost hand where the bones overlap: tinted once
	expectPixelNear(eye, n, 70, 185, 0x5D92B6FF);   // the far bone alone, over the game frame's clear colour
	expectPixel(eye, n, 176, 176, 0x00000000);      // the cutout: a hole in the game frame

	gxvk_HostDeleteTexture(panel);
}

// What the host's quad shader makes of a pixel of a premultiplied game image.
static uint32_t shownFromWorld(uint32_t rgba)
{
	const float alpha = (float)(rgba & 0xFF) / 255.0f;
	if (alpha < 0.001f) return 0;
	uint32_t out = rgba & 0xFF;
	for (int shift = 24; shift >= 8; shift -= 8) {
		float c = (float)((rgba >> shift) & 0xFF) / 255.0f / alpha;
		c = c < 0 ? 0 : c > 1 ? 1 : c;
		const float linear = (c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f)) * alpha;
		const float stored = linear <= 0.0031308f ? linear * 12.92f : 1.055f * powf(linear, 1.0f / 2.4f) - 0.055f;
		out |= (uint32_t)(stored * 255.0f + 0.5f) << shift;
	}
	return out;
}

// The stereo world image as the host shows it: one full-eye quad per eye,
// straight from the two-layer image. Called while a stereo frame is current.
static void hostStereoCheck(const Frame &left, const Frame &right)
{
	const float aspect = (float)kHeight / (float)kWidth, transparent[4] = {0, 0, 0, 0};
	check(d3d8gles_XRStereoTexture(0) == GXVK_HOST_IMAGE_STEREO && d3d8gles_XRStereoTexture(1) == GXVK_HOST_IMAGE_STEREO,
	      "host-stereo: the eye images have a name the host can draw");
	XrVkHost &vk = g_xrVk;
	for (int eye = 0; eye < 2; eye++) {
		const char *n = eye ? "host-stereo-right" : "host-stereo-left";
		check(gxvk_HostBeginEye(g_hostEye, kFormatSRGB, kHostEye, kHostEye, transparent), "%s: BeginEye", n);
		placeMatrix(vk.q.mvp, 2.0f, 2.0f / aspect, 0, 0);
		vk.q.i[0] = 3;
		vk.q.i[1] = eye;
		const float nothing[4] = {0, 0, 0, 0}, whole[4] = {0, 0, 1, 1};
		memcpy(vk.q.a, nothing, sizeof(nothing));
		memcpy(vk.q.b, whole, sizeof(whole));
		vk.texture = d3d8gles_XRStereoTexture(eye);
		vk.blend = GXVK_HOST_BLEND_OVER;
		vk.depth = false;
		vk.drawQuad();
		check(gxvk_HostEndEye(), "an eye pass is submitted");
		const Frame shown = captureEye(g_hostEye, n);
		const Frame &world = eye ? right : left;
		// The world image pixel for pixel: colour divided by coverage, made
		// linear, multiplied by coverage again, and encoded by the sRGB image.
		const int points[][2] = {{120, 128}, {160, 128}, {160, 105}, {160, 95}, {80, 128}, {70, 128},
		                         {30, 128},  {128, 10},  {201, 105}, {201, 99}, {212, 128}};
		for (const auto &p : points) expectPixelNear(shown, n, p[0], p[1], shownFromWorld(world.at(p[0], p[1])));
	}
	g_xrVk.q.i[1] = -1;
}

struct WorldVertex {
	float x, y, z;
	D3DCOLOR color;
};
static const DWORD kWorldFVF = D3DFVF_XYZ | D3DFVF_DIFFUSE;

// The stereo world pass: every draw of the world is recorded a second time
// for the two eyes, placed by each eye's own matrix. Covers what is and is not
// repeated, the board's edges, the eyes' own depth buffer, alpha as coverage,
// particles that arrive in view space, the stencil shadow sequence, and
// leaving the world out of the flat frame once the eyes are known to work.
static void caseXRStereo(IDirect3DDevice8 *dev)
{
	const char *n = "xr-stereo";
	const int kEye = 256;
	// A rectangle in the plane z, clockwise as the camera sees it.
	auto quad = [&](float x0, float y0, float x1, float y1, float z, D3DCOLOR color) {
		const WorldVertex v[4] = {{x0, y1, z, color}, {x1, y1, z, color}, {x0, y0, z, color}, {x1, y0, z, color}};
		dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(WorldVertex));
	};
	auto screenQuad = [&](float x0, float y0, float x1, float y1, D3DCOLOR color) {
		const ScreenVertex v[4] = {{x0, y0, 0.5f, 1, color}, {x1, y0, 0.5f, 1, color}, {x0, y1, 0.5f, 1, color}, {x1, y1, 0.5f, 1, color}};
		dev->SetVertexShader(kScreenFVF);
		dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(ScreenVertex));
		dev->SetVertexShader(kWorldFVF);
	};

	// The game's own camera: 200 units back from the origin, looking along +Z.
	D3DMATRIX world = identity(), view = identity(), proj{};
	view._43 = 200.0f;
	proj._11 = 2.0f;
	proj._22 = 2.0f;
	proj._33 = 1000.0f / 999.0f;
	proj._34 = 1.0f;
	proj._43 = -1000.0f / 999.0f;
	// The eyes, as the XR host gives them: OpenGL clip space, column-major.
	// 100 world units fill half the image; the left eye sees the world shifted
	// right, the right eye shifted left; smaller z is nearer.
	float left[16] = {}, right[16] = {}, board[16] = {}, camera[16] = {};
	left[0] = left[5] = left[10] = 0.01f;
	left[15] = 1.0f;
	memcpy(right, left, sizeof(left));
	left[12] = 0.2f;
	right[12] = -0.2f;
	// The board: 100 units wide (x -50..50), half as deep (y -25..25).
	board[0] = board[5] = board[10] = 0.01f;
	board[15] = 1.0f;
	// Takes view space back to the world: the inverse of `view`.
	camera[0] = camera[5] = camera[10] = camera[15] = 1.0f;
	camera[14] = -200.0f;

	auto setup = [&]() {
		dev->SetTransform(D3DTS_WORLD, &world);
		dev->SetTransform(D3DTS_VIEW, &view);
		dev->SetTransform(D3DTS_PROJECTION, &proj);
		dev->SetTexture(0, nullptr);
		dev->SetVertexShader(kWorldFVF);
		dev->SetRenderState(D3DRS_LIGHTING, FALSE);
		dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_CCW);
		dev->SetRenderState(D3DRS_ZENABLE, TRUE);
		dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
		dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
		dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
		dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
		dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
		dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
		dev->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
	};

	// ---- Frame 1: everything, in both the flat frame and the eyes ----------
	d3d8gles_BeginXRFrame(true, false);
	beginFrame(dev, 0xFF102040);
	setup();
	check(d3d8gles_BeginXRStereo(kEye, kEye, left, right, board, 0.5f, camera, false, true), "%s: BeginXRStereo", n);

	d3d8gles_SetDrawCategory(D3D8GLES_DRAWCAT_MODELS);
	quad(-10, -10, 30, 10, -10, 0x80FF0000);  // red, nearer, drawn first; its alpha is not coverage
	quad(-80, -20, 80, 20, 0, 0xFF00FF00);    // green, wider than the board
	// Half-transparent white over the green's top edge and the board's far edge.
	dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
	dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
	dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
	quad(35, 15, 45, 30, -5, 0x80FFFFFF);
	dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);

	// A particle: already in view space, the view matrix left at identity.
	d3d8gles_SetDrawCategory(D3D8GLES_DRAWCAT_SORTED);
	const D3DMATRIX none = identity();
	dev->SetTransform(D3DTS_VIEW, &none);
	quad(-45, -5, -35, 5, 195, 0xFF0000FF); // blue; in the world that is z = -5
	dev->SetTransform(D3DTS_VIEW, &view);

	// The interface is not part of the world.
	d3d8gles_SetDrawCategory(D3D8GLES_DRAWCAT_2D);
	dev->SetRenderState(D3DRS_ZENABLE, FALSE);
	screenQuad(0, 0, 640, 40, 0xFFFF00FF);
	dev->SetRenderState(D3DRS_ZENABLE, TRUE);

	// A stencil shadow: a volume that writes no colour and reaches past the
	// board's edge, then a fill over the whole screen that halves the colour
	// wherever the volume was counted.
	d3d8gles_SetDrawCategory(D3D8GLES_DRAWCAT_SHADOWS);
	dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0);
	dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
	dev->SetRenderState(D3DRS_STENCILENABLE, TRUE);
	dev->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_ALWAYS);
	dev->SetRenderState(D3DRS_STENCILREF, 0);
	dev->SetRenderState(D3DRS_STENCILMASK, 0xFF);
	dev->SetRenderState(D3DRS_STENCILWRITEMASK, 0xFF);
	dev->SetRenderState(D3DRS_STENCILFAIL, D3DSTENCILOP_KEEP);
	dev->SetRenderState(D3DRS_STENCILZFAIL, D3DSTENCILOP_KEEP);
	dev->SetRenderState(D3DRS_STENCILPASS, D3DSTENCILOP_INCR);
	quad(40, -5, 70, 5, -5, 0xFFFFFFFF);
	dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
	dev->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_NOTEQUAL);
	dev->SetRenderState(D3DRS_STENCILPASS, D3DSTENCILOP_KEEP);
	dev->SetRenderState(D3DRS_ZENABLE, FALSE);
	dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
	dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ZERO);
	dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_SRCCOLOR);
	screenQuad(0, 0, 640, 360, 0x80808080);
	dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
	dev->SetRenderState(D3DRS_ZENABLE, TRUE);
	dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
	d3d8gles_SetDrawCategory(D3D8GLES_DRAWCAT_OTHER);

	d3d8gles_EndXRStereo();

	// The backend's own draws into the eyes, as the XR host adds them once the
	// world is in. Decorations: feedback (alpha 1) is cut off at the board's
	// edge, the frame (alpha 0) is not, and both are hidden by nearer world.
	auto decoration = [](std::vector<float> &out, float x0, float y0, float x1, float y1, float z, float r, float g, float b, float a) {
		const float corners[6][2] = {{x0, y1}, {x1, y1}, {x0, y0}, {x1, y1}, {x1, y0}, {x0, y0}};
		for (const float *c : corners) out.insert(out.end(), {c[0], c[1], z, r, g, b, a});
	};
	std::vector<float> decor;
	decoration(decor, -60, -24, -40, -21, -1, 1, 1, 0, 1); // yellow feedback across the board's left edge
	decoration(decor, -70, -24, -62, -21, -1, 0, 1, 1, 0); // cyan frame, outside the board
	decoration(decor, 0, 12, 10, 18, 10, 1, 0, 1, 0);      // magenta, behind the green
	d3d8gles_DrawXRDecorations(decor.data(), (int)(decor.size() / 7));
	// The hand shadow: a patch on the green, under one capsule of the hand
	// (board-local units: a hundredth of the world's).
	const float patch[6][3] = {{-30, -12, 0}, {-20, -12, 0}, {-30, -18, 0}, {-20, -12, 0}, {-20, -18, 0}, {-30, -18, 0}};
	const float capA[4] = {-0.25f, -0.15f, 0.0f, 0.2f}, capB[4] = {-0.25f, -0.15f, 0.0f, 0.2f};
	d3d8gles_DrawXRHandShadow(&patch[0][0], 6, capA, capB, 1, 1.0f, 1.0f);

	check(d3d8gles_BeginXRUI(true), "%s: BeginXRUI", n);
	const Frame flat = endFrame(dev, n);
	check(d3d8gles_XRStereoMultiview(), "%s: both eyes in one image", n);
	check(d3d8gles_XROrdinarySkipped() == 0, "%s: nothing left out of the flat frame", n);
	const Frame l = captureXR(3, "xr-stereo-left");
	const Frame r = captureXR(4, "xr-stereo-right");
	check(l.width == kEye && l.height == kEye && r.width == kEye && r.height == kEye, "%s: eye images %dx%d", n, kEye, kEye);
	hostStereoCheck(l, r);

	// The flat frame, through the game's camera: x by 2/(z+200), 320 pixels a unit.
	expectPixel(flat, n, 100, 180, 0x00FF00FF);
	expectPixel(flat, n, 320, 180, 0xFF000080); // red in front; its own alpha, as Direct3D writes it
	expectPixel(flat, n, 190, 180, 0x0000FFFF); // the particle
	expectPixel(flat, n, 320, 20, 0xFF00FFFF);  // the interface
	expectPixel(flat, n, 320, 100, 0x102040FF);
	expectPixel(flat, n, 500, 180, 0x00800080); // green in the shadow (columns 451..549); Direct3D halves alpha too

	// Left eye: column = 128 * (1.2 + x / 100), row = 128 * (1 - y / 100).
	const char *ln = "xr-stereo-left";
	expectPixel(l, ln, 120, 128, 0x00FF00FF); // green, alpha is coverage
	expectPixel(l, ln, 160, 128, 0xFF0000FF); // red in front: the eyes have their own depth; opaque is full coverage
	expectPixel(l, ln, 160, 105, 0x00FF00FF);
	expectPixel(l, ln, 160, 95, 0x00000000);  // above the green: nothing, transparent
	expectPixel(l, ln, 80, 128, 0x00000000);  // the green beyond the board's left edge (column 89.6) is cut off
	expectPixel(l, ln, 102, 128, 0x0000FFFF); // the particle, back in the world
	expectPixelNear(l, ln, 201, 105, 0x80FF80FF, 1); // white over green
	expectPixelNear(l, ln, 201, 99, 0x80808080, 1);  // white over nothing: premultiplied, half covered
	expectPixel(l, ln, 201, 92, 0x00000000);          // white beyond the board's far edge (row 96)
	expectPixel(l, ln, 128, 10, 0x00000000);          // no interface in the eyes
	expectPixel(l, ln, 212, 128, 0x008000FF);         // shadow on the green (the volume is columns 204.8..243.2)
	expectPixel(l, ln, 190, 128, 0xFF0000FF);         // no shadow outside the volume
	expectPixel(l, ln, 230, 128, 0x00000000);         // shadow on nothing stays nothing: shadows never add coverage
	expectPixel(l, ln, 97, 157, 0xFFFF00FF);          // feedback on the board
	expectPixel(l, ln, 84, 157, 0x00000000);          // feedback beyond the board's edge (column 89.6)
	expectPixel(l, ln, 70, 157, 0x00FFFFFF);          // the frame is not cut off
	expectPixelNear(l, ln, 121, 147, 0x005700FF, 2);  // the hand's shadow: green times 0.34, coverage untouched
	expectPixel(l, ln, 135, 147, 0x00FF00FF);         // and none beside the patch
	// Right eye: column = 128 * (0.8 + x / 100).
	const char *rn = "xr-stereo-right";
	expectPixel(r, rn, 70, 128, 0x00FF00FF);
	expectPixel(r, rn, 120, 128, 0xFF0000FF);
	expectPixel(r, rn, 51, 128, 0x0000FFFF);
	expectPixel(r, rn, 161, 128, 0x008000FF); // shadow: columns 153.6..192, green ends at 166.4
	expectPixel(r, rn, 180, 128, 0x00000000);
	expectPixel(r, rn, 30, 128, 0x00000000);
	expectPixelNear(r, rn, 70, 147, 0x005700FF, 2);
	expectPixel(r, rn, 46, 157, 0xFFFF00FF);

	// ---- Frame 2: the eyes are proven, so the flat world may be left out ----
	d3d8gles_BeginXRFrame(true, true);
	beginFrame(dev, 0xFF102040);
	setup();
	check(d3d8gles_BeginXRStereo(kEye, kEye, left, right, board, 0.5f, camera, false, true), "%s: BeginXRStereo again", n);
	d3d8gles_SetDrawCategory(D3D8GLES_DRAWCAT_MODELS);
	quad(-80, -20, 80, 20, 0, 0xFF00FF00);
	d3d8gles_SetDrawCategory(D3D8GLES_DRAWCAT_OTHER);
	d3d8gles_EndXRStereo();
	check(d3d8gles_BeginXRUI(true), "%s: BeginXRUI again", n);
	d3d8gles_SetDrawCategory(D3D8GLES_DRAWCAT_2D);
	dev->SetRenderState(D3DRS_ZENABLE, FALSE);
	screenQuad(0, 0, 640, 40, 0xFFFF00FF);
	dev->SetRenderState(D3DRS_ZENABLE, TRUE);
	d3d8gles_SetDrawCategory(D3D8GLES_DRAWCAT_OTHER);
	const Frame without = endFrame(dev, "xr-stereo-elided");
	check(d3d8gles_XROrdinarySkipped() == 1, "%s: one world draw left out of the flat frame (%u)", n, d3d8gles_XROrdinarySkipped());
	check(d3d8gles_XRSplitReady(), "%s: split ready", n);
	expectPixel(without, "xr-stereo-elided", 100, 180, 0x102040FF); // no green in the flat frame
	expectPixel(without, "xr-stereo-elided", 320, 20, 0xFF00FFFF);  // the interface is still there
	int w = 0, h = 0;
	check(!gxvk_ReadXRImage(0, nullptr, 0, &w, &h) && w == 0, "%s: an incomplete flat frame is not offered to the host", n);
	const Frame l2 = captureXR(3, "xr-stereo-left-2");
	expectPixel(l2, "xr-stereo-left-2", 120, 128, 0x00FF00FF);
	expectPixel(l2, "xr-stereo-left-2", 160, 128, 0x00FF00FF); // last frame's red is gone: the eyes start empty
	expectPixel(l2, "xr-stereo-left-2", 160, 95, 0x00000000);
	const Frame ui = captureXR(2, "xr-stereo-ui");
	expectPixel(ui, "xr-stereo-ui", 320, 20, 0xFF00FFFF);
	expectPixel(ui, "xr-stereo-ui", 100, 180, 0x00000000);

	// ---- Frame 3: back to one flat frame ------------------------------------
	d3d8gles_BeginXRFrame(false, false);
	beginFrame(dev, 0xFF303030);
	setup();
	d3d8gles_SetDrawCategory(D3D8GLES_DRAWCAT_MODELS);
	quad(-80, -20, 80, 20, 0, 0xFF00FF00);
	d3d8gles_SetDrawCategory(D3D8GLES_DRAWCAT_OTHER);
	dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
	dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
	const Frame after = endFrame(dev, "xr-stereo-after");
	expectPixel(after, "xr-stereo-after", 100, 180, 0x00FF00FF);
	check(d3d8gles_XROrdinarySkipped() == 0, "%s: nothing left out once the eyes are off", n);
	check(gxvk_ReadXRImage(0, nullptr, 0, &w, &h) == false && w == kWidth, "%s: the flat frame is offered again", n);
}

// Device memory: a match has more textures and buffers than a driver allows
// separate allocations, so they share large blocks.
static void caseMemory()
{
	const char *n = "memory";

	// The bookkeeping of one block, against a plain list of what is held.
	{
		const uint64_t blockSize = 1u << 20;
		GXVkFreeSpace space(blockSize);
		struct Piece {
			uint64_t at, size;
		};
		std::vector<Piece> held;
		uint64_t heldBytes = 0;
		uint32_t seed = 12345;
		const auto next = [&]() {
			seed = seed * 1664525u + 1013904223u;
			return seed >> 8;
		};
		bool sound = true;
		int refused = 0;
		for (int step = 0; step < 20000 && sound; step++) {
			if (held.empty() || next() % 3) {
				const uint64_t size = 1 + next() % 5000, alignment = 1ull << (next() % 9);
				uint64_t at = 0;
				if (!space.take(size, alignment, at)) {
					refused++;
					continue;
				}
				sound = at % alignment == 0 && at + size <= blockSize;
				for (const Piece &piece : held) {
					if (at < piece.at + piece.size && piece.at < at + size) sound = false;
				}
				held.push_back({at, size});
				heldBytes += size;
			} else {
				const size_t which = next() % held.size();
				space.give(held[which].at, held[which].size);
				heldBytes -= held[which].size;
				held[which] = held.back();
				held.pop_back();
			}
			sound = sound && space.freeBytes() == blockSize - heldBytes;
		}
		check(sound, "%s: pieces of a block never overlap, are aligned, and the free total is right", n);
		check(refused > 0, "%s: the block filled up during the test (%d requests refused)", n, refused);
		for (const Piece &piece : held) space.give(piece.at, piece.size);
		check(space.empty() && space.runs() == 1, "%s: everything given back joins into one free run", n);
		uint64_t at = 1;
		check(space.take(blockSize, 1, at) && at == 0 && !space.take(1, 1, at), "%s: a block can be taken whole, and then is full", n);
	}

	// Thousands of textures and meshes take a handful of allocations...
	const unsigned before = gxvk_MemoryAllocations();
	const int kCount = 5000;
	uint8_t texels[8 * 8 * 4];
	std::vector<unsigned> textures, meshes;
	const float triangle[] = {-0.5f, -0.4f, 0.0f, 0.5f, -0.4f, 0.0f, 0.0f, 0.5f, 0.0f};
	bool made = true;
	for (int i = 0; i < kCount; i++) {
		// Each its own colour, so one read back wrongly would show.
		for (int t = 0; t < 64; t++) {
			texels[t * 4 + 0] = (uint8_t)(i & 255);
			texels[t * 4 + 1] = (uint8_t)(i >> 8);
			texels[t * 4 + 2] = 77;
			texels[t * 4 + 3] = 255;
		}
		textures.push_back(gxvk_HostTexture(0, 8, 8, texels, i & 1));
		meshes.push_back(gxvk_HostMesh(0, triangle, sizeof(triangle), nullptr, 0));
		made = made && textures.back() && meshes.back();
	}
	check(made, "%s: %d textures and %d meshes made", n, kCount, kCount);
	const unsigned during = gxvk_MemoryAllocations();
	check(during >= before && during - before <= 8, "%s: they took %u more allocations of device memory", n, during - before);

	// ...and each still holds its own contents: one from the middle, shown.
	const int probe = 2749;
	const float black[4] = {0, 0, 0, 1};
	check(gxvk_HostBeginEye(g_hostEye, kFormatSRGB, kHostEye, kHostEye, black), "%s: BeginEye", n);
	XrVkHost &vk = g_xrVk;
	const float identity[16] = {2, 0, 0, 0, 0, 2, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, none[4] = {0, 0, 0, 0}, whole[4] = {0, 0, 1, 1};
	memcpy(vk.q.mvp, identity, sizeof(identity));
	memcpy(vk.q.a, none, sizeof(none));
	memcpy(vk.q.b, whole, sizeof(whole));
	vk.q.i[0] = 6; // a panel: the texture as it is
	vk.q.i[1] = -1;
	vk.texture = textures[probe];
	vk.blend = GXVK_HOST_BLEND_OFF;
	vk.depth = false;
	vk.drawQuad();
	check(gxvk_HostEndEye(), "an eye pass is submitted");
	const Frame shown = captureEye(g_hostEye, n);
	expectPixelNear(shown, n, kHostEye / 2, kHostEye / 2, 0xFFu | (77u << 8) | ((uint32_t)(probe >> 8) << 16) | ((uint32_t)(probe & 255) << 24), 3);

	// Given up, their memory goes back: at most one spare block of each kind stays.
	for (int i = 0; i < kCount; i++) {
		gxvk_HostDeleteTexture(textures[i]);
		gxvk_HostDeleteMesh(meshes[i]);
	}
	check(gxvk_HostBeginEye(g_hostEye, kFormatSRGB, kHostEye, kHostEye, black), "%s: BeginEye after the deletes", n);
	check(gxvk_HostEndEye(), "an eye pass is submitted");
	const unsigned after = gxvk_MemoryAllocations();
	check(after <= before + 2, "%s: %u allocations before, %u with them, %u after they were deleted", n, before, during, after);
}

// Compiled shaders are kept in a file and found there again.
static void caseShaderCache()
{
	const char *n = "shader-cache";
	const std::string path = std::string(g_outDir) + "/gxvk-shaders.bin";
	const auto fileSize = [&]() {
		long size = -1;
		if (FILE *file = fopen(path.c_str(), "rb")) {
			fseek(file, 0, SEEK_END);
			size = ftell(file);
			fclose(file);
		}
		return size;
	};
	unsigned compiled = 0, reused = 0, compiledNow = 0, reusedNow = 0;
	gxvk_ShaderCacheCounts(&compiled, &reused);
	const long size = fileSize();
	check(compiled > 20 && size > 0, "%s: %u shaders compiled so far and kept in a file of %ld bytes", n, compiled, size);

	// The host's programs again, with nothing in memory: all of them come from the file.
	gxvk_ShaderCacheForget();
	XrVkHost again;
	check(again.buildPrograms(), "%s: the host's programs build from the file", n);
	gxvk_ShaderCacheCounts(&compiledNow, &reusedNow);
	check(compiledNow == compiled && reusedNow >= reused + 6, "%s: nothing compiled twice (%u then %u; %u taken from the file)", n,
	      compiled, compiledNow, reusedNow - reused);
	check(fileSize() == size, "%s: the file did not grow", n);

	// A run killed while adding a record leaves half of one: it is dropped, the rest still serves.
	if (FILE *file = fopen(path.c_str(), "ab")) {
		const uint32_t half[5] = {0x53584747, 9999, 1, 2, 3};
		fwrite(half, sizeof(half), 1, file);
		fclose(file);
	}
	gxvk_ShaderCacheForget();
	XrVkHost third;
	check(third.buildPrograms(), "%s: the host's programs build from a file with a damaged end", n);
	gxvk_ShaderCacheCounts(&compiledNow, nullptr);
	check(compiledNow == compiled && fileSize() == size, "%s: the damaged end was dropped and nothing compiled again", n);
}

// The driver's compiled pipelines are written to a file, and a new run hands
// the file back to the driver.
static void casePipelineCache(IDirect3DDevice8 *dev)
{
	const char *n = "pipeline-cache";
	const std::string path = g_outDir + "/gxvk-pipelines.bin";
	const auto fileSize = [&]() {
		long size = -1;
		if (FILE *file = fopen(path.c_str(), "rb")) {
			fseek(file, 0, SEEK_END);
			size = ftell(file);
			fclose(file);
		}
		return size;
	};
	const unsigned made = gxvk_PipelinesMade();
	const unsigned written = gxvk_PipelineCacheSave();
	check(made > 20 && written > 32 && fileSize() == (long)written, "%s: %u pipelines made so far, %u bytes of them in a file of %ld",
	      n, made, written, fileSize());

	// As a new run finds it: nothing in memory, the file handed to the driver.
	gxvk_PipelineCacheForget();
	const unsigned read = gxvk_PipelineCacheRead();
	check(read == written, "%s: a new cache takes the file (%u of %u bytes)", n, read, written);
	// A frame drawn with it, and what it then holds written out again.
	beginFrame(dev, 0xFF102030);
	const ScreenVertex quad[4] = {{100, 100, 0.5f, 1, 0xFF00FF00}, {200, 100, 0.5f, 1, 0xFF00FF00},
	                              {100, 200, 0.5f, 1, 0xFF00FF00}, {200, 200, 0.5f, 1, 0xFF00FF00}};
	dev->SetTexture(0, nullptr);
	dev->SetVertexShader(kScreenFVF);
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
	dev->SetRenderState(D3DRS_ZENABLE, FALSE);
	dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
	dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
	dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(ScreenVertex));
	const Frame frame = endFrame(dev, "pipeline-cache");
	dev->SetRenderState(D3DRS_ZENABLE, TRUE);
	expectPixel(frame, n, 150, 150, 0x00FF00FF);
	const unsigned again = gxvk_PipelineCacheSave();
	check(again > 32 && fileSize() == (long)again, "%s: written again from the new cache (%u bytes)", n, again);

	// A file that is not the driver's own is ignored, not trusted.
	if (FILE *file = fopen(path.c_str(), "wb")) {
		const char junk[64] = "not a pipeline cache";
		fwrite(junk, 1, sizeof(junk), file);
		fclose(file);
	}
	gxvk_PipelineCacheForget();
	gxvk_PipelineCacheRead();
	beginFrame(dev, 0xFF102030);
	dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(ScreenVertex));
	const Frame after = endFrame(dev, "pipeline-cache-junk");
	expectPixel(after, n, 150, 150, 0x00FF00FF);
	remove(path.c_str());
}

// What a frame file has to get right that the cases above do not happen to
// draw: a render target drawn in an earlier frame and only sampled in this
// one (its picture is on the GPU alone), and a draw that uses a small part of
// large buffers, with 32-bit indices and a base vertex.
static void caseFramePaths(IDirect3DDevice8 *dev)
{
	const char *n = "frame-paths";
	const int kVertices = 4096, kIndices = 6000, kFirstVertex = 3000, kFirstIndex = 5000, kBase = 2990;
	IDirect3DTexture8 *target = nullptr;
	IDirect3DSurface8 *back = nullptr, *depth = nullptr, *surface = nullptr;
	IDirect3DVertexBuffer8 *vb = nullptr;
	IDirect3DIndexBuffer8 *ib = nullptr;
	dev->CreateTexture(32, 32, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &target);
	dev->GetRenderTarget(&back);
	dev->GetDepthStencilSurface(&depth);
	if (target) target->GetSurfaceLevel(0, &surface);
	dev->CreateVertexBuffer(kVertices * sizeof(ScreenVertex), D3DUSAGE_WRITEONLY, kScreenFVF, D3DPOOL_MANAGED, &vb);
	dev->CreateIndexBuffer(kIndices * sizeof(DWORD), D3DUSAGE_WRITEONLY, D3DFMT_INDEX32, D3DPOOL_MANAGED, &ib);
	check(target && back && surface && vb && ib, "%s: texture, surfaces and buffers", n);
	if (!(target && back && surface && vb && ib)) return;

	// One quad far into buffers that are otherwise zeroes.
	const ScreenVertex corners[4] = {{400, 200, 0.5f, 1, 0xFFFFCC00}, {500, 200, 0.5f, 1, 0xFFFFCC00},
	                                 {400, 300, 0.5f, 1, 0xFFFFCC00}, {500, 300, 0.5f, 1, 0xFFFFCC00}};
	const DWORD indices[6] = {10, 11, 12, 12, 11, 13}; // from the base vertex
	BYTE *bytes = nullptr;
	vb->Lock(0, 0, &bytes, 0);
	memset(bytes, 0, kVertices * sizeof(ScreenVertex));
	memcpy(bytes + kFirstVertex * sizeof(ScreenVertex), corners, sizeof(corners));
	vb->Unlock();
	ib->Lock(0, 0, &bytes, 0);
	memset(bytes, 0, kIndices * sizeof(DWORD));
	memcpy(bytes + kFirstIndex * sizeof(DWORD), indices, sizeof(indices));
	ib->Unlock();

	auto untextured = [&]() {
		dev->SetTexture(0, nullptr);
		dev->SetVertexShader(kScreenFVF);
		dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
		dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
		dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
		dev->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
	};

	// First frame: the target gets its picture, magenta on the left and green on the right.
	beginFrame(dev, 0xFF202020);
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
	dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	dev->SetRenderState(D3DRS_ZENABLE, FALSE);
	dev->SetRenderState(D3DRS_LIGHTING, FALSE);
	dev->SetTextureStageState(0, D3DTSS_MINFILTER, D3DTEXF_POINT);
	dev->SetTextureStageState(0, D3DTSS_MAGFILTER, D3DTEXF_POINT);
	dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
	dev->SetRenderTarget(surface, depth);
	setViewport(dev, 0, 0, 32, 32);
	dev->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFF00FF00, 1.0f, 0);
	untextured();
	const ScreenVertex half[4] = {{0, 0, 0.5f, 1, 0xFFFF00FF}, {16, 0, 0.5f, 1, 0xFFFF00FF},
	                              {0, 32, 0.5f, 1, 0xFFFF00FF}, {16, 32, 0.5f, 1, 0xFFFF00FF}};
	dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, half, sizeof(ScreenVertex));
	dev->SetRenderTarget(back, depth);
	setViewport(dev, 0, 0, kWidth, kHeight);
	endFrame(dev, "frame-paths-1");

	// Second frame: the target is only looked at, and the quad comes out of the buffers.
	beginFrame(dev, 0xFF202020);
	dev->SetTexture(0, target);
	dev->SetVertexShader(kTexturedFVF);
	dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
	dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
	dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
	dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
	texturedQuad(dev, 40, 40, 240, 240);
	untextured();
	dev->SetStreamSource(0, vb, sizeof(ScreenVertex));
	dev->SetIndices(ib, kBase);
	dev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 10, 4, kFirstIndex, 2);
	dev->SetStreamSource(0, nullptr, 0);
	dev->SetIndices(nullptr, 0);
	const Frame frame = endFrame(dev, "frame-paths-2");
	expectPixel(frame, n, 90, 140, 0xFF00FFFF);  // the target's left half
	expectPixel(frame, n, 190, 140, 0x00FF00FF); // and its right half
	expectPixel(frame, n, 450, 250, 0xFFCC00FF); // the quad from the buffers
	expectPixel(frame, n, 350, 250, 0x202020FF); // nothing else drawn from them
	expectPixel(frame, n, 10, 10, 0x202020FF);

	dev->SetRenderState(D3DRS_ZENABLE, TRUE);
	surface->Release();
	back->Release();
	if (depth) depth->Release();
	target->Release();
	vb->Release();
	ib->Release();
}

// Frames handed to the GPU one after another with nothing read back in
// between, as the game runs: the backend does not wait for a frame where it
// is presented, nor for an eye where the host ends it, but once, when the
// next frame starts. Each frame leaves one column of the picture: from a
// buffer rewritten in place, from a buffer discarded and refilled, from user
// pointers and from a texture refilled, and the host draws the frame into an
// eye twice after each. Every column must still be its own frame's at the end.
// Each frame has a pile of see-through quads over the whole picture ahead of
// the draws from buffers, which keeps the GPU busy for longer than the next
// frame takes to be recorded: without the wait, the next frame's bytes would
// be the ones drawn. The first draw of each frame comes from user pointers,
// and each frame puts more through the streaming buffer than the one before:
// were the wait taken after that first draw had its place in the buffer, the
// frame's later draws would be written over it.
static void caseFramesInFlight(IDirect3DDevice8 *dev)
{
	const char *n = "frames-in-flight";
	const int kFrames = 12;
	const float aspect = (float)kHeight / (float)kWidth;
	IDirect3DVertexBuffer8 *rewritten = nullptr, *discarded = nullptr;
	dev->CreateVertexBuffer(4 * sizeof(ScreenVertex), D3DUSAGE_WRITEONLY, kScreenFVF, D3DPOOL_MANAGED, &rewritten);
	dev->CreateVertexBuffer(4 * sizeof(ScreenVertex), D3DUSAGE_WRITEONLY | D3DUSAGE_DYNAMIC, kScreenFVF, D3DPOOL_DEFAULT, &discarded);
	const uint32_t black = 0xFF000000;
	IDirect3DTexture8 *texture = makeTexture(dev, 1, 1, 1, D3DFMT_A8R8G8B8, &black, 4);
	const int kBallastQuads = 1500, kBallastDraws = 64;
	IDirect3DVertexBuffer8 *ballast = nullptr;
	dev->CreateVertexBuffer(kBallastQuads * 6 * sizeof(ScreenVertex), D3DUSAGE_WRITEONLY, kScreenFVF, D3DPOOL_MANAGED, &ballast);
	check(rewritten && discarded && texture && ballast, "%s: buffers and a texture", n);
	if (!(rewritten && discarded && texture && ballast)) return;
	{
		const float w = (float)kWidth, h = (float)kHeight;
		const D3DCOLOR clear = 0x00FFFFFF;
		const ScreenVertex quad[6] = {{0, 0, 0.5f, 1, clear}, {w, 0, 0.5f, 1, clear}, {0, h, 0.5f, 1, clear},
		                              {0, h, 0.5f, 1, clear}, {w, 0, 0.5f, 1, clear}, {w, h, 0.5f, 1, clear}};
		BYTE *bytes = nullptr;
		ballast->Lock(0, 0, &bytes, 0);
		for (int i = 0; i < kBallastQuads; i++) memcpy(bytes + (size_t)i * sizeof(quad), quad, sizeof(quad));
		ballast->Unlock();
	}

	// A colour only this frame and row have.
	auto shade = [](int frame, int row) -> D3DCOLOR {
		return 0xFF000000 | ((uint32_t)(40 + frame * 16) << 16) | ((uint32_t)(60 + row * 60) << 8) | (uint32_t)(250 - frame * 16);
	};
	auto left = [](int frame) { return 20.0f + (float)frame * 50.0f; };
	auto top = [](int row) { return 20.0f + (float)row * 80.0f; };
	auto column = [&](ScreenVertex *out, int frame, int row) {
		const float x0 = left(frame), y0 = top(row);
		const D3DCOLOR color = shade(frame, row);
		const ScreenVertex quad[4] = {{x0, y0, 0.5f, 1, color}, {x0 + 40, y0, 0.5f, 1, color},
		                              {x0, y0 + 60, 0.5f, 1, color}, {x0 + 40, y0 + 60, 0.5f, 1, color}};
		memcpy(out, quad, sizeof(quad));
	};
	auto hostEyes = [&]() {
		const float transparent[4] = {0, 0, 0, 0}, nothing[4] = {0, 0, 0, 0}, whole[4] = {0, 0, 1, 1};
		XrVkHost &vk = g_xrVk;
		bool ok = true;
		for (int eye = 0; eye < 2; eye++) {
			ok = gxvk_HostBeginEye(g_hostEye, kFormatSRGB, kHostEye, kHostEye, transparent) && ok;
			placeMatrix(vk.q.mvp, 1.0f, 1.0f / aspect, 0, 0);
			vk.q.i[0] = 0;
			vk.q.i[1] = -1;
			memcpy(vk.q.a, nothing, sizeof(nothing));
			memcpy(vk.q.b, whole, sizeof(whole));
			vk.texture = d3d8gles_GetGameTexture();
			vk.blend = GXVK_HOST_BLEND_OFF;
			vk.depth = true;
			vk.drawQuad();
			ok = gxvk_HostEndEye() && ok;
		}
		return ok;
	};

	bool eyes = true;
	const unsigned waitsBefore = gxvk_GpuWaits();
	for (int frame = 0; frame < kFrames; frame++) {
		if (frame == 0) {
			beginFrame(dev, 0xFF101010);
		} else {
			setViewport(dev, 0, 0, kWidth, kHeight);
			dev->BeginScene(); // no clear: the columns of the frames before stay
		}
		dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
		dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
		dev->SetRenderState(D3DRS_ZENABLE, FALSE);
		dev->SetRenderState(D3DRS_LIGHTING, FALSE);
		dev->SetTextureStageState(0, D3DTSS_MINFILTER, D3DTEXF_POINT);
		dev->SetTextureStageState(0, D3DTSS_MAGFILTER, D3DTEXF_POINT);
		dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
		dev->SetTexture(0, nullptr);
		dev->SetVertexShader(kScreenFVF);
		dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
		dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
		dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
		dev->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);

		ScreenVertex user[4];
		column(user, frame, 2);
		dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, user, sizeof(ScreenVertex));

		dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
		dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
		dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
		dev->SetStreamSource(0, ballast, sizeof(ScreenVertex));
		for (int i = 0; i < kBallastDraws; i++) dev->DrawPrimitive(D3DPT_TRIANGLELIST, 0, kBallastQuads * 2);
		dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);

		BYTE *bytes = nullptr;
		rewritten->Lock(0, 0, &bytes, 0);
		column((ScreenVertex *)bytes, frame, 0);
		rewritten->Unlock();
		dev->SetStreamSource(0, rewritten, sizeof(ScreenVertex));
		dev->DrawPrimitive(D3DPT_TRIANGLESTRIP, 0, 2);

		discarded->Lock(0, 0, &bytes, D3DLOCK_DISCARD);
		column((ScreenVertex *)bytes, frame, 1);
		discarded->Unlock();
		dev->SetStreamSource(0, discarded, sizeof(ScreenVertex));
		dev->DrawPrimitive(D3DPT_TRIANGLESTRIP, 0, 2);
		dev->SetStreamSource(0, nullptr, 0);

		// More from user pointers each frame, in the background's colour.
		for (int i = 0; i <= frame * 4; i++) {
			const D3DCOLOR ground = 0xFF101010;
			const ScreenVertex speck[4] = {{0, 350, 0.5f, 1, ground}, {10, 350, 0.5f, 1, ground},
			                               {0, 358, 0.5f, 1, ground}, {10, 358, 0.5f, 1, ground}};
			dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, speck, sizeof(ScreenVertex));
		}

		D3DLOCKED_RECT locked{};
		if (SUCCEEDED(texture->LockRect(0, &locked, nullptr, 0)) && locked.pBits) {
			const uint32_t texel = shade(frame, 3);
			memcpy(locked.pBits, &texel, 4);
			texture->UnlockRect(0);
		}
		dev->SetTexture(0, texture);
		dev->SetVertexShader(kTexturedFVF);
		dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
		dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
		dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
		dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
		texturedQuad(dev, left(frame), top(3), left(frame) + 40, top(3) + 60);
		dev->SetTexture(0, nullptr);

		dev->EndScene();
		dev->Present(nullptr, nullptr, nullptr, nullptr);
		eyes = hostEyes() && eyes;
	}
	check(eyes, "%s: the host drew both eyes after each of %d frames", n, kFrames);
	// One wait a frame, taken when the next one starts: the first frame may
	// take one for what came before it, the last one's is still to come.
	const unsigned waits = gxvk_GpuWaits() - waitsBefore;
	check(waits <= (unsigned)kFrames, "%s: %u waits for the GPU in %d frames with two eyes each", n, waits, kFrames);

	// Where the game frame's pixel lands in the eye: the frame fills the middle half.
	auto expectEye = [&](const Frame &eye, const char *name) {
		for (int frame = 0; frame < kFrames; frame += kFrames - 1) {
			for (int row = 0; row < 4; row++) {
				const int x = 64 + (int)((left(frame) + 20) * 128.0f / kWidth), y = 64 + (int)((top(row) + 30) * 128.0f / kHeight);
				expectPixelNear(eye, name, x, y, ((uint32_t)shade(frame, row) << 8) | 0xFF, 3);
			}
		}
		expectPixel(eye, name, 20, 128, 0x00000000); // beside the game frame: nothing
	};
	const Frame eye = captureEye(g_hostEye, "frames-in-flight-eye");
	expectEye(eye, "frames-in-flight-eye");

	const Frame frame = capture(n);
	for (int f = 0; f < kFrames; f++) {
		for (int row = 0; row < 4; row++)
			expectPixel(frame, n, (int)left(f) + 20, (int)top(row) + 30, ((uint32_t)shade(f, row) << 8) | 0xFF);
		expectPixel(frame, n, (int)left(f) + 45, (int)top(1) + 30, 0x101010FF); // between the columns
	}

	// The host alone, frame after frame, as on a loading screen: nothing of
	// the game's takes the wait, so the host takes it itself.
	bool alone = true;
	for (int i = 0; i < 6; i++) alone = hostEyes() && alone;
	check(alone, "%s: six more frames of the host alone", n);
	expectEye(captureEye(g_hostEye, "frames-in-flight-host-alone"), "frames-in-flight-host-alone");

	dev->SetRenderState(D3DRS_ZENABLE, TRUE);
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_CCW);
	rewritten->Release();
	discarded->Release();
	ballast->Release();
	texture->Release();
}

// A vertex buffer drawn from, rewritten under a lock that promises nothing
// (neither DISCARD nor NOOVERWRITE), and drawn from again in the same frame:
// each draw must get the bytes that were in the buffer when it was made.
// Commands run long after they are recorded, so the backend has to give the
// buffer fresh storage for the second write.
static void caseOverwriteAfterDraw(IDirect3DDevice8 *dev)
{
	const char *n = "overwrite-after-draw";
	IDirect3DVertexBuffer8 *vb = nullptr;
	dev->CreateVertexBuffer(4 * sizeof(ScreenVertex), D3DUSAGE_WRITEONLY, kScreenFVF, D3DPOOL_MANAGED, &vb);
	check(vb != nullptr, "%s: a buffer", n);
	if (!vb) return;

	beginFrame(dev, 0xFF101010);
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
	dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	dev->SetRenderState(D3DRS_ZENABLE, FALSE);
	dev->SetRenderState(D3DRS_LIGHTING, FALSE);
	dev->SetTexture(0, nullptr);
	dev->SetVertexShader(kScreenFVF);
	dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
	dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
	dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
	dev->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
	dev->SetStreamSource(0, vb, sizeof(ScreenVertex));
	const D3DCOLOR colors[3] = {0xFFE04040, 0xFF40E040, 0xFF4040E0};
	for (int i = 0; i < 3; i++) {
		const float x0 = 100.0f + (float)i * 150.0f;
		const ScreenVertex quad[4] = {{x0, 100, 0.5f, 1, colors[i]}, {x0 + 100, 100, 0.5f, 1, colors[i]},
		                              {x0, 250, 0.5f, 1, colors[i]}, {x0 + 100, 250, 0.5f, 1, colors[i]}};
		BYTE *bytes = nullptr;
		vb->Lock(0, 0, &bytes, 0);
		memcpy(bytes, quad, sizeof(quad));
		vb->Unlock();
		dev->DrawPrimitive(D3DPT_TRIANGLESTRIP, 0, 2);
	}
	// The same with an index buffer: two quads' vertices stay put, and the
	// indices are rewritten between the draws.
	IDirect3DVertexBuffer8 *two = nullptr;
	IDirect3DIndexBuffer8 *ib = nullptr;
	dev->CreateVertexBuffer(8 * sizeof(ScreenVertex), D3DUSAGE_WRITEONLY, kScreenFVF, D3DPOOL_MANAGED, &two);
	dev->CreateIndexBuffer(6 * sizeof(WORD), D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_MANAGED, &ib);
	check(two && ib, "%s: buffers for the indexed draws", n);
	if (two && ib) {
		const D3DCOLOR a = 0xFFE0E040, b = 0xFF40E0E0;
		const ScreenVertex quads[8] = {
			{100, 280, 0.5f, 1, a}, {200, 280, 0.5f, 1, a}, {100, 340, 0.5f, 1, a}, {200, 340, 0.5f, 1, a},
			{400, 280, 0.5f, 1, b}, {500, 280, 0.5f, 1, b}, {400, 340, 0.5f, 1, b}, {500, 340, 0.5f, 1, b}};
		BYTE *bytes = nullptr;
		two->Lock(0, 0, &bytes, 0);
		memcpy(bytes, quads, sizeof(quads));
		two->Unlock();
		dev->SetStreamSource(0, two, sizeof(ScreenVertex));
		dev->SetIndices(ib, 0);
		for (int i = 0; i < 2; i++) {
			const WORD first = (WORD)(i * 4);
			const WORD indices[6] = {first, (WORD)(first + 1), (WORD)(first + 2), (WORD)(first + 2), (WORD)(first + 1), (WORD)(first + 3)};
			ib->Lock(0, 0, &bytes, 0);
			memcpy(bytes, indices, sizeof(indices));
			ib->Unlock();
			dev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 8, 0, 2);
		}
		dev->SetIndices(nullptr, 0);
	}
	dev->SetStreamSource(0, nullptr, 0);
	dev->SetRenderState(D3DRS_ZENABLE, TRUE);
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_CCW);
	const Frame frame = endFrame(dev, n);
	expectPixel(frame, n, 150, 175, 0xE04040FF); // the first draw kept its own quad
	expectPixel(frame, n, 300, 175, 0x40E040FF); // and the second
	expectPixel(frame, n, 450, 175, 0x4040E0FF);
	expectPixel(frame, n, 225, 175, 0x101010FF); // between them
	expectPixel(frame, n, 150, 310, 0xE0E040FF); // the first indexed draw kept its own indices
	expectPixel(frame, n, 450, 310, 0x40E0E0FF);
	vb->Release();
	if (two) two->Release();
	if (ib) ib->Release();
}

// A draw that follows another with nothing changed but its vertices and its
// world matrix takes over what the backend worked out for the one before.
// Each pair of draws here differs in exactly one other thing, with no other
// call between them: the second must come out by its own state, not by the
// first's. (Every one of these was seen to fail with its safeguard taken out
// of the backend: E:\WSL\hosttest\vk\mutate-reuse.sh.)
static void caseReuse(IDirect3DDevice8 *dev)
{
	const char *n = "reuse";
	const uint32_t solidGreen = 0xFF00FF00;
	IDirect3DTexture8 *green = makeTexture(dev, 1, 1, 1, D3DFMT_A8R8G8B8, &solidGreen, 4);
	IDirect3DTexture8 *target = nullptr;
	dev->CreateTexture(64, 64, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &target);
	IDirect3DSurface8 *back = nullptr, *depth = nullptr, *surface = nullptr;
	dev->GetRenderTarget(&back);
	dev->GetDepthStencilSurface(&depth);
	if (target) target->GetSurfaceLevel(0, &surface);
	IDirect3DVertexBuffer8 *tight = nullptr, *padded = nullptr;
	struct PaddedVertex {
		ScreenVertex v;
		DWORD unused;
	};
	dev->CreateVertexBuffer(4 * sizeof(ScreenVertex), D3DUSAGE_WRITEONLY, kScreenFVF, D3DPOOL_MANAGED, &tight);
	dev->CreateVertexBuffer(4 * sizeof(PaddedVertex), D3DUSAGE_WRITEONLY, kScreenFVF, D3DPOOL_MANAGED, &padded);
	check(green && target && back && surface && tight && padded, "%s: textures and buffers", n);
	if (!(green && target && back && surface && tight && padded)) return;
	{
		const D3DCOLOR yellow = 0xFFFFFF00, cyan = 0xFF00FFFF;
		const ScreenVertex a[4] = {{320, 20, 0.5f, 1, yellow}, {360, 20, 0.5f, 1, yellow}, {320, 60, 0.5f, 1, yellow}, {360, 60, 0.5f, 1, yellow}};
		const PaddedVertex b[4] = {{{380, 20, 0.5f, 1, cyan}, 0}, {{420, 20, 0.5f, 1, cyan}, 0}, {{380, 60, 0.5f, 1, cyan}, 0}, {{420, 60, 0.5f, 1, cyan}, 0}};
		BYTE *bytes = nullptr;
		tight->Lock(0, 0, &bytes, 0);
		memcpy(bytes, a, sizeof(a));
		tight->Unlock();
		padded->Lock(0, 0, &bytes, 0);
		memcpy(bytes, b, sizeof(b));
		padded->Unlock();
	}
	auto screenQuad = [&](float x0, float y0, float x1, float y1, D3DCOLOR color) {
		const ScreenVertex v[4] = {{x0, y0, 0.5f, 1, color}, {x1, y0, 0.5f, 1, color}, {x0, y1, 0.5f, 1, color}, {x1, y1, 0.5f, 1, color}};
		dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(ScreenVertex));
	};
	auto untextured = [&](DWORD fvf) {
		dev->SetTexture(0, nullptr);
		dev->SetVertexShader(fvf);
		dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
		dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
		dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
		dev->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
	};

	beginFrame(dev, 0xFF101010);
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
	dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	dev->SetRenderState(D3DRS_ZENABLE, FALSE);
	dev->SetRenderState(D3DRS_LIGHTING, FALSE);

	// A texture stage's operation: the texture, then the vertex colour.
	dev->SetTexture(0, green);
	dev->SetVertexShader(kTexturedFVF);
	dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
	dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
	dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
	dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
	dev->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
	texturedQuad(dev, 20, 20, 60, 60, 0xFFFF0000);
	dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
	texturedQuad(dev, 80, 20, 120, 60, 0xFFFF0000);

	// The kind of primitive: a list of triangles, a strip, then lines.
	untextured(kScreenFVF);
	{
		const D3DCOLOR blue = 0xFF0000FF, white = 0xFFFFFFFF;
		const ScreenVertex list[6] = {{140, 20, 0.5f, 1, blue}, {180, 20, 0.5f, 1, blue}, {140, 60, 0.5f, 1, blue},
		                              {140, 60, 0.5f, 1, blue}, {180, 20, 0.5f, 1, blue}, {180, 60, 0.5f, 1, blue}};
		dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, list, sizeof(ScreenVertex));
		screenQuad(200, 20, 240, 60, blue);
		const ScreenVertex lines[4] = {{260, 36, 0.5f, 1, white}, {300, 36, 0.5f, 1, white},
		                               {260, 44, 0.5f, 1, white}, {300, 44, 0.5f, 1, white}};
		dev->DrawPrimitiveUP(D3DPT_LINELIST, 2, lines, sizeof(ScreenVertex));
	}

	// The stream's stride: the same kind of vertex, packed and with padding.
	dev->SetStreamSource(0, tight, sizeof(ScreenVertex));
	dev->DrawPrimitive(D3DPT_TRIANGLESTRIP, 0, 2);
	dev->SetStreamSource(0, padded, sizeof(PaddedVertex));
	dev->DrawPrimitive(D3DPT_TRIANGLESTRIP, 0, 2);
	dev->SetStreamSource(0, nullptr, 0);

	// The image drawn into: the backbuffer, then a texture.
	screenQuad(580, 300, 620, 340, 0xFFFF8000);
	dev->SetRenderTarget(surface, depth);
	screenQuad(-1, -1, 65, 65, 0xFFFF8000);
	dev->SetRenderTarget(back, depth);
	dev->SetTexture(0, target);
	dev->SetVertexShader(kTexturedFVF);
	dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
	dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
	texturedQuad(dev, 500, 300, 540, 340);

	// The view matrix and the viewport. An orthographic view 4 units wide and
	// high: a unit is 160 pixels across and 90 down, the centre is (320, 180).
	untextured(kWorldFVF);
	D3DMATRIX view = identity(), proj = identity(), world = identity();
	proj._11 = 2.0f / 4.0f;
	proj._22 = 2.0f / 4.0f;
	proj._33 = 1.0f / 10.0f;
	world._43 = 5.0f;
	dev->SetTransform(D3DTS_PROJECTION, &proj);
	dev->SetTransform(D3DTS_VIEW, &view);
	dev->SetTransform(D3DTS_WORLD, &world);
	auto worldQuad = [&](D3DCOLOR color) { // pixels 20..60 across, 80..120 down, before anything moves it
		const float x0 = (20 - 320) / 160.0f, x1 = (60 - 320) / 160.0f, y0 = (180 - 80) / 90.0f, y1 = (180 - 120) / 90.0f;
		const WorldVertex v[4] = {{x0, y0, 0, color}, {x1, y0, 0, color}, {x0, y1, 0, color}, {x1, y1, 0, color}};
		dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(WorldVertex));
	};
	worldQuad(0xFFFFFFFF);
	view._41 = 60 / 160.0f; // 60 pixels to the right
	dev->SetTransform(D3DTS_VIEW, &view);
	worldQuad(0xFFFFFFFF);
	view._41 = 0.0f;
	dev->SetTransform(D3DTS_VIEW, &view);
	world._41 = 120 / 160.0f;
	dev->SetTransform(D3DTS_WORLD, &world);
	worldQuad(0xFFFF00FF);
	setViewport(dev, 320, 0, 320, 360); // the right half: everything half as wide
	worldQuad(0xFFFF00FF);
	setViewport(dev, 0, 0, kWidth, kHeight);

	// A light's colour, and the light switched off.
	dev->SetVertexShader(kLitFVF);
	dev->SetRenderState(D3DRS_LIGHTING, TRUE);
	dev->SetRenderState(D3DRS_AMBIENT, 0);
	D3DMATERIAL8 material{};
	material.Diffuse.r = material.Diffuse.g = material.Diffuse.b = material.Diffuse.a = 1.0f;
	dev->SetMaterial(&material);
	D3DLIGHT8 light{};
	light.Type = D3DLIGHT_DIRECTIONAL;
	light.Diffuse.r = light.Diffuse.a = 1.0f;
	light.Direction.z = 1.0f;
	dev->SetLight(0, &light);
	dev->LightEnable(0, TRUE);
	auto litQuad = [&](float right) { // pixels 20..60 across plus `right`, 140..180 down
		const float x0 = (20 - 320) / 160.0f, x1 = (60 - 320) / 160.0f, y0 = (180 - 140) / 90.0f, y1 = 0.0f;
		const LitVertex v[4] = {{x0, y0, 0, 0, 0, -1}, {x1, y0, 0, 0, 0, -1}, {x0, y1, 0, 0, 0, -1}, {x1, y1, 0, 0, 0, -1}};
		world._41 = right / 160.0f;
		dev->SetTransform(D3DTS_WORLD, &world);
		dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(LitVertex));
	};
	litQuad(0);
	light.Diffuse.r = 0.0f;
	light.Diffuse.g = 1.0f;
	dev->SetLight(0, &light);
	litQuad(60);
	dev->LightEnable(0, FALSE);
	litQuad(120);
	dev->SetRenderState(D3DRS_LIGHTING, FALSE);
	world._41 = 0.0f;
	dev->SetTransform(D3DTS_WORLD, &world);
	untextured(kScreenFVF);
	dev->SetRenderState(D3DRS_ZENABLE, TRUE);
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_CCW);

	const Frame frame = endFrame(dev, n);
	expectPixel(frame, n, 40, 40, 0x00FF00FF);  // the texture
	expectPixel(frame, n, 100, 40, 0xFF0000FF); // the vertex colour
	expectPixel(frame, n, 172, 52, 0x0000FFFF); // the list's second triangle
	expectPixel(frame, n, 232, 52, 0x0000FFFF); // the strip's second triangle
	expectPixel(frame, n, 220, 30, 0x0000FFFF);
	check(frame.at(280, 35) == 0xFFFFFFFF || frame.at(280, 36) == 0xFFFFFFFF, "%s: the first line (%08X, %08X)", n,
	      frame.at(280, 35), frame.at(280, 36));
	check(frame.at(280, 43) == 0xFFFFFFFF || frame.at(280, 44) == 0xFFFFFFFF, "%s: the second line (%08X, %08X)", n,
	      frame.at(280, 43), frame.at(280, 44));
	expectPixel(frame, n, 280, 40, 0x101010FF); // lines, not a filled triangle
	expectPixel(frame, n, 340, 40, 0xFFFF00FF); // the packed vertices
	expectPixel(frame, n, 400, 40, 0x00FFFFFF); // the padded ones
	expectPixel(frame, n, 600, 320, 0xFF8000FF); // on the backbuffer
	expectPixel(frame, n, 520, 320, 0xFF8000FF); // and what went into the texture
	expectPixel(frame, n, 40, 100, 0xFFFFFFFF);
	expectPixel(frame, n, 100, 100, 0xFFFFFFFF); // moved by the view matrix
	expectPixel(frame, n, 160, 100, 0xFF00FFFF);
	expectPixel(frame, n, 400, 100, 0xFF00FFFF); // squeezed into the right half by the viewport
	expectPixel(frame, n, 380, 100, 0x101010FF);
	expectPixelNear(frame, n, 40, 160, 0xFF0000FF);  // the red light
	expectPixelNear(frame, n, 100, 160, 0x00FF00FF); // the light turned green
	expectPixelNear(frame, n, 160, 160, 0x000000FF); // no light

	// Frames back to back with nothing set between them: each begins from its
	// own state all the same, because the uniform blocks of the frame before
	// last lie where this frame's streamed vertices go. The second draw of a
	// frame streams enough to cover them. (All strips: a draw of another kind
	// of primitive would be worked out afresh and write the blocks anew.)
	static ScreenVertex filler[3 * 2048];
	for (ScreenVertex &v : filler) v = ScreenVertex{-10, -10, 0.5f, 1, 0xFF000000};
	Frame last;
	for (int f = 0; f < 5; f++) {
		beginFrame(dev, 0xFF101010);
		screenQuad(20.0f + 60.0f * (float)f, 200, 60.0f + 60.0f * (float)f, 240, 0xFF40C080);
		dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 3 * 2048 - 2, filler, sizeof(ScreenVertex));
		screenQuad(20.0f + 60.0f * (float)f, 260, 60.0f + 60.0f * (float)f, 300, 0xFF40C080);
		if (f == 4) {
			last = endFrame(dev, "reuse-frames");
		} else {
			dev->EndScene();
			dev->Present(nullptr, nullptr, nullptr, nullptr);
		}
	}
	expectPixel(last, "reuse-frames", 280, 220, 0x40C080FF);
	expectPixel(last, "reuse-frames", 280, 280, 0x40C080FF);
	expectPixel(last, "reuse-frames", 220, 220, 0x101010FF);

	// In the eyes' pass: which draws are the world's goes by the category the
	// engine names, and a shadow's stencil state is its own.
	{
		const char *sn = "reuse-stereo";
		const int kEye = 256;
		D3DMATRIX eyeWorld = identity(), eyeView = identity(), eyeProj{};
		eyeView._43 = 200.0f;
		eyeProj._11 = 2.0f;
		eyeProj._22 = 2.0f;
		eyeProj._33 = 1000.0f / 999.0f;
		eyeProj._34 = 1.0f;
		eyeProj._43 = -1000.0f / 999.0f;
		float left[16] = {}, right[16] = {}, board[16] = {}, camera[16] = {};
		left[0] = left[5] = left[10] = 0.01f;
		left[15] = 1.0f;
		memcpy(right, left, sizeof(left));
		left[12] = 0.2f;
		right[12] = -0.2f;
		board[0] = board[5] = board[10] = 0.01f;
		board[15] = 1.0f;
		camera[0] = camera[5] = camera[10] = camera[15] = 1.0f;
		camera[14] = -200.0f;
		auto quad = [&](float x0, float y0, float x1, float y1, D3DCOLOR color) {
			const WorldVertex v[4] = {{x0, y1, 0, color}, {x1, y1, 0, color}, {x0, y0, 0, color}, {x1, y0, 0, color}};
			dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(WorldVertex));
		};

		d3d8gles_BeginXRFrame(true, false);
		beginFrame(dev, 0xFF102040);
		untextured(kWorldFVF);
		dev->SetTransform(D3DTS_WORLD, &eyeWorld);
		dev->SetTransform(D3DTS_VIEW, &eyeView);
		dev->SetTransform(D3DTS_PROJECTION, &eyeProj);
		dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
		dev->SetRenderState(D3DRS_ZENABLE, TRUE);
		dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
		dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
		check(d3d8gles_BeginXRStereo(kEye, kEye, left, right, board, 0.5f, camera, false, true), "%s: BeginXRStereo", sn);

		// Part of the world, then the same call as part of the interface.
		d3d8gles_SetDrawCategory(D3D8GLES_DRAWCAT_MODELS);
		quad(-40, -10, -20, 10, 0xFF00FF00);
		d3d8gles_SetDrawCategory(D3D8GLES_DRAWCAT_2D);
		quad(-10, -10, 10, 10, 0xFF00FF00);

		// A model that tags the stencil (ignored in the eyes), then the same
		// call as a shadow volume (counted there), then the shadow's fill.
		dev->SetRenderState(D3DRS_STENCILENABLE, TRUE);
		dev->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_ALWAYS);
		dev->SetRenderState(D3DRS_STENCILREF, 0);
		dev->SetRenderState(D3DRS_STENCILMASK, 0xFF);
		dev->SetRenderState(D3DRS_STENCILWRITEMASK, 0xFF);
		dev->SetRenderState(D3DRS_STENCILFAIL, D3DSTENCILOP_KEEP);
		dev->SetRenderState(D3DRS_STENCILZFAIL, D3DSTENCILOP_KEEP);
		dev->SetRenderState(D3DRS_STENCILPASS, D3DSTENCILOP_INCR);
		d3d8gles_SetDrawCategory(D3D8GLES_DRAWCAT_MODELS);
		quad(20, -20, 40, -5, 0xFFC0C0C0);
		d3d8gles_SetDrawCategory(D3D8GLES_DRAWCAT_SHADOWS);
		quad(20, 5, 40, 20, 0xFFC0C0C0);
		dev->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_NOTEQUAL);
		dev->SetRenderState(D3DRS_STENCILPASS, D3DSTENCILOP_KEEP);
		dev->SetRenderState(D3DRS_ZENABLE, FALSE);
		dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
		dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ZERO);
		dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_SRCCOLOR);
		dev->SetVertexShader(kScreenFVF);
		screenQuad(0, 0, 640, 360, 0x80808080);
		dev->SetVertexShader(kWorldFVF);
		dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
		dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
		dev->SetRenderState(D3DRS_ZENABLE, TRUE);

		// The world's last draw, then the same call once the eyes are closed.
		d3d8gles_SetDrawCategory(D3D8GLES_DRAWCAT_MODELS);
		quad(-40, 15, -20, 22, 0xFF00FF00);
		d3d8gles_EndXRStereo();
		quad(-10, 15, 10, 22, 0xFF00FF00);
		d3d8gles_SetDrawCategory(D3D8GLES_DRAWCAT_OTHER);

		check(d3d8gles_BeginXRUI(true), "%s: BeginXRUI", sn);
		endFrame(dev, sn);
		// Left eye: a world unit is 1.28 pixels, x = 0 is at 153.6, y = 0 at 128, up is up.
		const Frame eye = captureXR(3, "reuse-stereo-left");
		expectPixel(eye, "reuse-stereo-left", 115, 128, 0x00FF00FF); // the world's
		expectPixel(eye, "reuse-stereo-left", 153, 128, 0x00000000); // not the interface's
		expectPixel(eye, "reuse-stereo-left", 192, 144, 0xC0C0C0FF); // the model: no shadow on it
		// The shadow volume's place: its own colour (a shadow's draws leave the
		// eyes' alpha alone), darkened by the fill where the stencil counted it.
		expectPixelNear(eye, "reuse-stereo-left", 192, 112, 0x60606000, 2);
		expectPixel(eye, "reuse-stereo-left", 115, 104, 0x00FF00FF); // before the eyes closed
		expectPixel(eye, "reuse-stereo-left", 153, 104, 0x00000000); // after

		d3d8gles_BeginXRFrame(false, false);
		beginFrame(dev, 0xFF101010);
		untextured(kScreenFVF);
		dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
		dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_CCW);
		endFrame(dev, "reuse-after");
	}

	surface->Release();
	back->Release();
	if (depth) depth->Release();
	target->Release();
	green->Release();
	tight->Release();
	padded->Release();
}

// The frames the cases drew, drawn again from their files: every picture kept
// from the first time must come out the same, pixel for pixel.
static void caseReplay(IDirect3DDevice8 *dev, const std::string &prefix, int frames, const char *n)
{
	int draws = 0, compared = 0, different = 0, unread = 0;
	for (int i = 0; i < frames; i++) {
		const std::string path = prefix + std::to_string(i) + ".gxf";
		const int drawn = d3d8gles_ReplayFrame(dev, path.c_str());
		if (drawn < 0) {
			unread++;
			continue;
		}
		draws += drawn;
		for (const Shot &shot : g_shots) {
			if (shot.frame != i) continue;
			compared++;
			Frame now;
			size_t pixels = 0;
			const bool read = readImage(shot.which, now) && now.width == shot.image.width && now.height == shot.image.height;
			if (read) {
				for (size_t p = 0; p < now.rgba.size(); p += 4) {
					if (memcmp(&now.rgba[p], &shot.image.rgba[p], 4) != 0) pixels++;
				}
			}
			if (read && !pixels) continue;
			different++;
			if (different > 8) continue; // enough said
			if (read) writePng(g_outDir + "/" + shot.name + "-" + n + ".png", now.rgba, now.width, now.height);
			check(false, "%s: frame %d, %s: %s", n, i, shot.name.c_str(),
			      read ? (std::to_string(pixels) + " pixels differ (saved beside the first)").c_str() : "no such picture this time");
		}
	}
	check(unread == 0, "%s: all %d frame files read back (%d could not be)", n, frames, unread);
	check(compared >= 20 && different == 0, "%s: %d frames drawn again from their files, %d draws: %d of %d pictures identical", n,
	      frames, draws, compared - different, compared);
}

// Frame files drawn instead of the cases: what the game drew on the headset,
// through this backend. The pictures go beside the others, named after the file.
static int replayFiles(IDirect3DDevice8 *dev, int count, char **paths)
{
	static const char *const kNames[] = {"backbuffer", "composed", "world", "ui", "left", "right"};
	int failed = 0;
	for (int i = 0; i < count; i++) {
		std::string stem = paths[i];
		const size_t slash = stem.find_last_of("/\\");
		if (slash != std::string::npos) stem = stem.substr(slash + 1);
		const size_t dot = stem.rfind('.');
		if (dot != std::string::npos) stem.resize(dot);
		// Three times, as three frames in a row: what the backend decides from
		// the frame before (leaving the world out of the flat frame once the
		// stereo pass has proved itself) is then as in the middle of a run.
		// GXVK_RIG_REPLAY_PASSES asks for more, for timing the backend with a
		// real frame (its statistics lines come every 600 frames).
		int draws = -1, passes = 3;
		if (const char *asked = getenv("GXVK_RIG_REPLAY_PASSES")) passes = atoi(asked) > 3 ? atoi(asked) : 3;
		for (int pass = 0; pass < passes; pass++) draws = d3d8gles_ReplayFrame(dev, paths[i]);
		if (draws < 0) {
			printf("%s: not a whole frame file\n", paths[i]);
			failed++;
			continue;
		}
		std::string saved;
		for (int which = -1; which <= 4; which++) {
			Frame frame;
			if (!readImage(which, frame)) continue;
			const std::string path = g_outDir + "/" + stem + "-" + kNames[which + 1] + ".png";
			if (writePng(path, frame.rgba, frame.width, frame.height)) {
				saved += std::string(saved.empty() ? "" : ", ") + kNames[which + 1] + " " + std::to_string(frame.width) + "x" +
				         std::to_string(frame.height);
			}
		}
		printf("%s: %d draws; saved %s\n", paths[i], draws, saved.empty() ? "nothing" : saved.c_str());
	}
	printf("vk-rig-test: %d frame files drawn, %d could not be; %d Vulkan validation errors; %u calls into parts not implemented\n",
	       count - failed, failed, gxvk_ValidationErrors(), gxvk_NotYetCalls());
	return failed || gxvk_ValidationErrors() ? 1 : 0;
}

// ---- Display mode (GXVK_PRESENT=1) -----------------------------------------
//
// The eyes drawn by a second thread from what the game's thread published, as
// the XR host does with debug.gxvk.present set (gxvk_host.h, part 3).

static void *g_displayEye = nullptr; // what the display thread draws into
static std::atomic<int> g_displayReleased{0};
static void displayRelease(void *payload)
{
	delete (XrVkList *)payload;
	g_displayReleased++;
}

static Frame captureDisplayEye(const char *name)
{
	Frame frame;
	int w = 0, h = 0;
	frame.rgba.resize((size_t)kMaxFramePixels * 4);
	const bool ok = gxvk_DisplayReadEye(g_displayEye, frame.rgba.data(), (int)frame.rgba.size(), &w, &h) && w > 0 && h > 0;
	check(ok, "%s: readback of the eye the display thread drew", name);
	if (!ok) {
		frame.rgba.assign(4, 0);
		frame.width = frame.height = 1;
		return frame;
	}
	frame.rgba.resize((size_t)w * h * 4);
	frame.width = w;
	frame.height = h;
	const std::string path = g_outDir + "/" + name + ".png";
	check(writePng(path, frame.rgba, w, h), "%s: write %s", name, path.c_str());
	return frame;
}

// One frame of the display thread's: the newest publication, its draws made
// as they were kept; the world picture re-aimed if a matrix is given. after:
// gxvk_DisplayAfterFrame as well (else the caller calls it).
static bool displayFrame(unsigned *serial, const float *reaim, bool after = true)
{
	const XrVkList *list = (const XrVkList *)gxvk_DisplayAcquire(serial);
	if (!list) return false;
	const float transparent[4] = {0, 0, 0, 0};
	if (!gxvk_DisplayBegin()) return false;
	const bool eye = gxvk_DisplayBeginEye(g_displayEye, kFormatSRGB, kHostEye, kHostEye, transparent);
	for (const XrVkKept &kept : list->items) {
		if (reaim && kept.kind == XR_VK_KEPT_STEREO) {
			XrVkReaimConstants constants;
			constants.set(kept.constants, reaim);
			list->play(kept, &constants, sizeof(constants), g_xrVk.reaim);
		} else {
			list->play(kept, &kept.constants, sizeof(kept.constants));
		}
	}
	gxvk_DisplayEndEye();
	const bool handed = gxvk_DisplaySubmit();
	if (after) gxvk_DisplayAfterFrame(); // (the rig has no runtime whose frame would end in between)
	return handed && eye;
}

// The world picture of one eye over the whole eye, as the host shows it.
static void hostStereoQuad(int eye)
{
	const float aspect = (float)kHeight / (float)kWidth;
	XrVkHost &vk = g_xrVk;
	placeMatrix(vk.q.mvp, 2.0f, 2.0f / aspect, 0, 0);
	vk.q.i[0] = 3;
	vk.q.i[1] = eye;
	const float nothing[4] = {0, 0, 0, 0}, whole[4] = {0, 0, 1, 1};
	memcpy(vk.q.a, nothing, sizeof(nothing));
	memcpy(vk.q.b, whole, sizeof(whole));
	vk.texture = d3d8gles_XRStereoTexture(eye);
	vk.blend = GXVK_HOST_BLEND_OVER;
	vk.depth = false;
	vk.drawQuad();
	vk.q.i[1] = -1;
}

// World to OpenGL clip space, column-major, for an eye at e that looks at t,
// its head tilted by `roll`.
static void eyeMatrix(float *out, float ex, float ey, float ez, float tx, float ty, float tz, float roll)
{
	float f[3] = {tx - ex, ty - ey, tz - ez};
	const float length = sqrtf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
	for (float &c : f) c /= length;
	const float up[3] = {sinf(roll), cosf(roll), 0.0f};
	float s[3] = {f[1] * up[2] - f[2] * up[1], f[2] * up[0] - f[0] * up[2], f[0] * up[1] - f[1] * up[0]};
	const float sl = sqrtf(s[0] * s[0] + s[1] * s[1] + s[2] * s[2]);
	for (float &c : s) c /= sl;
	const float u[3] = {s[1] * f[2] - s[2] * f[1], s[2] * f[0] - s[0] * f[2], s[0] * f[1] - s[1] * f[0]};
	const float view[16] = {s[0], u[0], -f[0], 0, s[1], u[1], -f[1], 0, s[2], u[2], -f[2], 0,
	                        -(s[0] * ex + s[1] * ey + s[2] * ez), -(u[0] * ex + u[1] * ey + u[2] * ez), f[0] * ex + f[1] * ey + f[2] * ez, 1};
	// Wide enough for the whole board from 150 units away, with room to spare.
	const float tangent = 0.45f, n = 10.0f, distant = 1000.0f;
	float proj[16] = {};
	proj[0] = proj[5] = 1.0f / tangent;
	proj[10] = -(distant + n) / (distant - n);
	proj[11] = -1.0f;
	proj[14] = -2.0f * distant * n / (distant - n);
	for (int c = 0; c < 4; c++) {
		for (int r = 0; r < 4; r++)
			out[c * 4 + r] = proj[r] * view[c * 4] + proj[4 + r] * view[c * 4 + 1] + proj[8 + r] * view[c * 4 + 2] + proj[12 + r] * view[c * 4 + 3];
	}
}

// A stereo frame of a flat board: a chequer of 8 by 4 fields in the plane
// z = 0 that fills the board, its colours moved on by `turn`.
static void displayBoardFrame(IDirect3DDevice8 *dev, const float *left, const float *right, int turn)
{
	D3DMATRIX world = identity(), view = identity(), proj{};
	view._43 = 200.0f;
	proj._11 = 2.0f;
	proj._22 = 2.0f;
	proj._33 = 1000.0f / 999.0f;
	proj._34 = 1.0f;
	proj._43 = -1000.0f / 999.0f;
	float board[16] = {}, camera[16] = {};
	board[0] = board[5] = board[10] = 0.01f;
	board[15] = 1.0f;
	camera[0] = camera[5] = camera[10] = camera[15] = 1.0f;
	camera[14] = -200.0f;

	d3d8gles_BeginXRFrame(true, false);
	beginFrame(dev, 0xFF102040);
	dev->SetTransform(D3DTS_WORLD, &world);
	dev->SetTransform(D3DTS_VIEW, &view);
	dev->SetTransform(D3DTS_PROJECTION, &proj);
	dev->SetTexture(0, nullptr);
	dev->SetVertexShader(kWorldFVF);
	dev->SetRenderState(D3DRS_LIGHTING, FALSE);
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
	dev->SetRenderState(D3DRS_ZENABLE, TRUE);
	dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
	dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
	dev->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
	dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
	dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
	dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
	dev->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
	check(d3d8gles_BeginXRStereo(kHostEye, kHostEye, left, right, board, 0.5f, camera, false, true), "display: BeginXRStereo");
	d3d8gles_SetDrawCategory(D3D8GLES_DRAWCAT_MODELS);
	static const D3DCOLOR colours[8] = {0xFFE03020, 0xFF20C040, 0xFF3050E0, 0xFFE0C020, 0xFFC030C0, 0xFF20C0C0, 0xFFF0F0F0, 0xFF404040};
	for (int row = 0; row < 4; row++) {
		for (int col = 0; col < 8; col++) {
			const D3DCOLOR color = colours[(col + row * 3 + turn) % 8];
			const float x0 = -50.0f + (float)col * 12.5f, y0 = -25.0f + (float)row * 12.5f, x1 = x0 + 12.5f, y1 = y0 + 12.5f;
			const WorldVertex v[4] = {{x0, y1, 0, color}, {x1, y1, 0, color}, {x0, y0, 0, color}, {x1, y0, 0, color}};
			dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(WorldVertex));
		}
	}
	d3d8gles_SetDrawCategory(D3D8GLES_DRAWCAT_OTHER);
	d3d8gles_EndXRStereo();
	d3d8gles_BeginXRUI(true);
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_CCW);
	dev->EndScene();
	dev->Present(nullptr, nullptr, nullptr, nullptr);
}

// How far `got` is from `want` wherever `want` is plain: at every pixel whose
// surroundings, two pixels each way, are one colour in `want`. (At an edge
// between two colours a picture that was moved differs by its resampling.)
// Returns the worst difference of a channel there; count gets how many such
// pixels there are, over how many of them differ by more than `limit`.
static int plainError(const Frame &want, const Frame &got, int limit, int &count, int &over)
{
	int worst = 0;
	count = over = 0;
	if (want.width != got.width || want.height != got.height) return 255;
	for (int y = 2; y < want.height - 2; y++) {
		for (int x = 2; x < want.width - 2; x++) {
			const uint32_t here = want.at(x, y);
			bool plain = true;
			for (int dy = -2; dy <= 2 && plain; dy++) {
				for (int dx = -2; dx <= 2 && plain; dx++) plain = want.at(x + dx, y + dy) == here;
			}
			if (!plain) continue;
			count++;
			const uint32_t there = got.at(x, y);
			int most = 0;
			for (int shift = 0; shift < 32; shift += 8) {
				const int a = (int)((here >> shift) & 0xFF), b = (int)((there >> shift) & 0xFF);
				most = (a > b ? a - b : b - a) > most ? (a > b ? a - b : b - a) : most;
			}
			if (most > limit) over++;
			if (most > worst) worst = most;
		}
	}
	return worst;
}

// The trace of display mode (debug.gxvk.trace; GXVK_TRACE here). Unset: no
// trace, nothing recorded, nothing written. Set to 1: after the frames of
// caseDisplay it holds their events, and is written out as text.
static void caseTrace()
{
	const char *n = "trace";
	const char *asked = getenv("GXVK_TRACE");
	const std::string path = g_outDir + "/gxvk_trace.csv";
	remove(path.c_str());
	if (!asked || !*asked) {
		check(gxvk_TraceOn() == 0, "%s: off unless asked for", n);
		gxvk_Trace(GXVK_TRACE_BENCH, 2, 0, 0);
		check(gxvk_TraceDump(path.c_str()) == 0, "%s: off, a dump writes no records", n);
		FILE *file = fopen(path.c_str(), "rb");
		check(file == nullptr, "%s: off, a dump writes no file", n);
		if (file) fclose(file);
		return;
	}
	if (atoi(asked) != 1) return;
	check(gxvk_TraceOn() == 1, "%s: on with GXVK_TRACE=1", n);
	gxvk_Trace(GXVK_TRACE_BENCH, 2, 0, 0);
	const int records = gxvk_TraceDump(path.c_str());
	check(records > 0, "%s: the dump wrote %d records to %s", n, records, path.c_str());
	FILE *file = fopen(path.c_str(), "rb");
	check(file != nullptr, "%s: %s is there", n, path.c_str());
	if (!file) return;
	char line[256];
	int lines = 0, eyes = 0, presents = 0, publications = 0, bench = 0, backwards = 0, bad = 0, warm = 0;
	bool header = false, kinds = false;
	long long last = 0;
	while (fgets(line, sizeof(line), file)) {
		lines++;
		if (lines == 1) {
			header = strcmp(line, "# gxvk trace v1\n") == 0;
			continue;
		}
		if (lines == 2) {
			kinds = strncmp(line, "# 1=WAKE ", 9) == 0;
			continue;
		}
		long long ns = 0, a = 0, b = 0, c = 0;
		unsigned kind = 0, thread = 0;
		if (sscanf(line, "%lld,%u,%u,%lld,%lld,%lld", &ns, &kind, &thread, &a, &b, &c) != 6) {
			bad++;
			continue;
		}
		if (ns < last) backwards++;
		last = ns;
		eyes += kind == GXVK_TRACE_EYES_SENT && thread == 1;
		presents += kind == GXVK_TRACE_PRESENT_IN && thread == 0;
		publications += kind == GXVK_TRACE_PUBLISH && thread == 0;
		bench += kind == GXVK_TRACE_BENCH;
		warm += kind == GXVK_TRACE_WARM && thread == 1;
	}
	fclose(file);
	check(header && kinds, "%s: the file begins with its two lines of header", n);
	check(bad == 0 && lines - 2 == records, "%s: %d lines of six numbers, as many as records (%d, %d not read)", n, lines - 2, records, bad);
	check(eyes > 0 && presents > 0 && publications > 0, "%s: eyes on the queue %d, Presents handed over %d, publications %d", n, eyes,
	      presents, publications);
	check(bench == 2, "%s: the window opened and closed (%d)", n, bench);
	check(backwards == 0, "%s: the time column never goes back (%d times it did)", n, backwards);
	unsigned counts[10];
	gxvk_TestWarm(counts, 0);
	check(counts[6] ? warm > 0 : warm == 0, "%s: warm work on the queue %d times (debug.gxvk.warm %u)", n, warm, counts[6]);
}

static void caseDisplay(IDirect3DDevice8 *dev)
{
	const char *n = "display";
	const float transparent[4] = {0, 0, 0, 0};
	g_displayEye = gxvk_TestEyeImage(kFormatSRGB, kHostEye, kHostEye);
	check(g_displayEye != nullptr && g_xrVk.reaim != 0, "%s: an image for the display thread's eye, and the re-aim program", n);
	gxvk_Trace(GXVK_TRACE_BENCH, 1, 0, 0); // with GXVK_TRACE=1: what follows is the trace's window, as the bench's is
	int published = 0;
	const auto publish = [&](XrVkList *list) {
		gxvk_Publish(list, displayRelease);
		published++;
	};
	// The choice between the two orders of the queue (debug.gxvk.gateone 4).
	{
		unsigned s[3] = {0, 2, 1000}; // counts of keeping up, how many end rule 3, counts since it ended
		check(gxvk_TestOrderChoice(0, 72, 45, 30, s) == 1 && s[1] == 2, "%s: a game behind the refresh and in the eyes' way: its frames go right behind the eyes", n);
		check(gxvk_TestOrderChoice(0, 72, 71, 30, s) == 0, "%s: a game that keeps up stays after the frame's end", n);
		check(gxvk_TestOrderChoice(0, 72, 45, 5, s) == 0, "%s: a game that is slow but not in the eyes' way stays after the frame's end", n);
		s[2] = 1000;
		check(gxvk_TestOrderChoice(0, 72, 61, 6, s) == 1 && gxvk_TestOrderChoice(0, 72, 62, 6, s) == 0,
		      "%s: the limit is 85 pictures for 100 refreshes", n);
		check(gxvk_TestOrderChoice(0, 0, 0, 0, s) == 0 && gxvk_TestOrderChoice(1, 0, 0, 0, s) == 1, "%s: a count of nothing changes nothing", n);
		s[0] = 0, s[1] = 2, s[2] = 1000;
		check(gxvk_TestOrderChoice(1, 72, 71, 0, s) == 1 && s[0] == 1, "%s: one count of keeping up does not end it", n);
		check(gxvk_TestOrderChoice(1, 72, 60, 0, s) == 1 && s[0] == 0, "%s: a slow count between starts the two again", n);
		check(gxvk_TestOrderChoice(1, 72, 68, 43, s) == 1 && s[0] == 0,
		      "%s: a game that keeps up with its commands before most of the eyes has not kept up", n);
		check(gxvk_TestOrderChoice(1, 72, 67, 17, s) == 1 && gxvk_TestOrderChoice(1, 72, 67, 17, s) == 0 && s[0] == 0 && s[2] == 0,
		      "%s: two counts of keeping up running end it", n);
		// A game at the limit: behind again a few counts after rule 3 ended.
		// Each time rule 3 is held for twice as many counts, 64 at most.
		unsigned held[7] = {};
		for (int round = 0; round < 7; round++) {
			gxvk_TestOrderChoice(0, 72, 70, 30, s);
			check(gxvk_TestOrderChoice(0, 72, 45, 30, s) == 1, "%s: round %d, behind again", n, round);
			held[round] = s[1];
			unsigned counts = 0;
			while (gxvk_TestOrderChoice(1, 72, 70, 0, s) == 1 && counts < 1000) counts++;
			check(counts + 1 == held[round], "%s: round %d, rule 3 held for %u counts of keeping up (%u)", n, round, held[round], counts + 1);
		}
		check(held[0] == 4 && held[1] == 8 && held[2] == 16 && held[3] == 32 && held[4] == 64 && held[6] == 64,
		      "%s: a game at the limit holds rule 3 for 4, 8, 16, 32, 64, 64 counts (%u %u %u %u %u %u %u)", n, held[0], held[1], held[2],
		      held[3], held[4], held[5], held[6]);
		// Between 31 and 120 counts of quiet the hold stays; after more it is two again.
		for (int i = 0; i < 40; i++) gxvk_TestOrderChoice(0, 72, 71, 0, s);
		check(gxvk_TestOrderChoice(0, 72, 45, 30, s) == 1 && s[1] == 64, "%s: behind again after 40 quiet counts: held as long as before", n);
		s[0] = 0, s[2] = 0;
		for (int i = 0; i < 130; i++) gxvk_TestOrderChoice(0, 72, 71, 0, s);
		check(s[1] == 2, "%s: after 130 quiet counts the hold is two again (%u)", n, s[1]);
		check(gxvk_TestOrderChoice(0, 72, 45, 30, s) == 1 && s[1] == 2, "%s: behind again after 130 quiet counts: held for two", n);
	}
	// The window after the eyes under rule 3 (debug.gxvk.gatewide 2): wide only
	// while the game's thread waits for the GPU.
	{
		check(gxvk_TestWindowChoice(0, 0) == 0, "%s: a count that took no time: the window is not the wide one", n);
		check(gxvk_TestWindowChoice(1000000, 500000) == 1, "%s: a game waiting for the GPU half the time: the wide window", n);
		check(gxvk_TestWindowChoice(1000000, 18000) == 0, "%s: a game held up by its CPU (2%% of the time waiting, the heavy match): not the wide window", n);
		check(gxvk_TestWindowChoice(1000000, 0) == 0, "%s: a game that never waits: not the wide window", n);
		check(gxvk_TestWindowChoice(1000000, 200000) == 1 && gxvk_TestWindowChoice(1000000, 199999) == 0, "%s: the limit is a fifth of the time", n);
		// Times far beyond any count: nothing overflows on the way.
		check(gxvk_TestWindowChoice(9000000000000000LL, 2000000000000000LL) == 1 && gxvk_TestWindowChoice(9000000000000000LL, 1799999999999999LL) == 0,
		      "%s: times whose five-fold is beyond the largest number: still a fifth of the time and more", n);
		check(gxvk_TestWindowChoice(INT64_MAX, INT64_MAX) == 1 && gxvk_TestWindowChoice(INT64_MAX, 0) == 0 && gxvk_TestWindowChoice(INT64_MIN, INT64_MAX) == 0,
		      "%s: the largest times there are", n);
	}
	// The game's thread's waits for the GPU as each count takes them: a wait
	// still running when a count ends is split there.
	{
		long long taken[4] = {};
		const long long within[] = {0, 100000, 1, 150000, 0, 300000, 1, 310000, 2, 1000000, 2, 2000000};
		check(gxvk_TestWaitClock(within, 6, taken) == 2 && taken[0] == 60000 && taken[1] == 0,
		      "%s: waits that ended within a count are its own (%lld us, then %lld)", n, taken[0], taken[1]);
		// A wait of 250 ms that began 220 ms before a count's end.
		const long long across[] = {0, 780000, 2, 1000000, 1, 1030000, 2, 2000000};
		check(gxvk_TestWaitClock(across, 4, taken) == 2 && taken[0] == 220000 && taken[1] == 30000,
		      "%s: a wait across a count's end: 220 ms to the count before, 30 ms to the one after (%lld, %lld)", n, taken[0], taken[1]);
		const long long through[] = {0, 500000, 2, 1000000, 2, 2000000, 1, 2100000, 2, 3000000};
		check(gxvk_TestWaitClock(through, 5, taken) == 3 && taken[0] == 500000 && taken[1] == 1000000 && taken[2] == 100000,
		      "%s: a wait through a whole count is all of that count's time (%lld, %lld, %lld)", n, taken[0], taken[1], taken[2]);
		const long long later[] = {0, 1000100, 2, 1000000, 1, 1000300, 2, 2000000};
		check(gxvk_TestWaitClock(later, 4, taken) == 2 && taken[0] == 0 && taken[1] == 200,
		      "%s: a wait begun after the count's end is the next count's (%lld, %lld)", n, taken[0], taken[1]);
	}
	// One frame on a thread of its own, which then rests.
	const auto show = [&](const float *reaim, unsigned *serial) {
		bool shown = false;
		std::thread([&] {
			shown = displayFrame(serial, reaim);
			gxvk_DisplayRest();
		}).join();
		return shown;
	};

	// ---- Everything the host draws, by the game's thread and by the display thread
	hostGameFrame(dev, "display-game");
	uint8_t texels[4 * 4 * 4];
	for (int i = 0; i < 16; i++) {
		const bool first = i < 4;
		texels[i * 4 + 0] = texels[i * 4 + 1] = first ? 255 : 0;
		texels[i * 4 + 2] = texels[i * 4 + 3] = 255;
	}
	unsigned panel = gxvk_HostTexture(0, 4, 4, texels, 1);
	check(panel != 0, "%s: a host texture", n);
	check(gxvk_HostBeginEye(g_hostEye, kFormatSRGB, kHostEye, kHostEye, transparent), "%s: BeginEye", n);
	hostEyeScene(panel);
	check(gxvk_HostEndEye(), "%s: the game's thread's eye is submitted", n);
	const Frame byGame = captureEye(g_hostEye, "display-eye-game-thread");

	XrVkList *list = new XrVkList();
	g_xrVk.keep = list;
	hostEyeScene(panel);
	g_xrVk.keep = nullptr;
	check(list->items.size() == 12, "%s: the eye's draws were kept (%d)", n, (int)list->items.size());
	publish(list);
	// What a publication names stays as it was, whatever the game's thread does
	// to it afterwards: the panel is painted over, then deleted.
	for (int i = 0; i < 16; i++) texels[i * 4 + 0] = 255, texels[i * 4 + 1] = texels[i * 4 + 2] = 0;
	check(gxvk_HostTexture(panel, 4, 4, texels, 1) == panel, "%s: a published texture is filled again under its name", n);
	gxvk_HostDeleteTexture(panel);
	unsigned serial = 0;
	check(show(nullptr, &serial) && serial == 1, "%s: the display thread drew the first publication (%u)", n, serial);
	const Frame byDisplay = captureDisplayEye("display-eye");
	check(byDisplay.rgba == byGame.rgba, "%s: the eye the display thread drew is byte for byte the one the game's thread drew", n);

	// ---- The world picture: handed over, shown as it is, and re-aimed ---------
	// The left eye is drawn from one place and the right eye from another, a
	// head's movement away: so the right eye's picture is what the left eye's,
	// re-aimed to the second place, ought to be.
	float eyeA[16], eyeB[16];
	eyeMatrix(eyeA, 0, -10, -150, 0, 0, 0, 0.0f);
	eyeMatrix(eyeB, 9, -5, -145, 3, 2, 0, 0.04f);
	displayBoardFrame(dev, eyeA, eyeB, 0);
	check(d3d8gles_XRStereoTexture(0) == GXVK_HOST_IMAGE_STEREO, "%s: the eye images have a name after they changed hands", n);
	Frame from[2];
	for (int eye = 0; eye < 2; eye++) {
		check(gxvk_HostBeginEye(g_hostEye, kFormatSRGB, kHostEye, kHostEye, transparent), "%s: BeginEye", n);
		hostStereoQuad(eye);
		check(gxvk_HostEndEye(), "%s: the game's thread's eye is submitted", n);
		from[eye] = captureEye(g_hostEye, eye ? "display-board-direct" : "display-board-game-thread");
	}
	const auto keepWorld = [&]() {
		XrVkList *world = new XrVkList();
		g_xrVk.keep = world;
		hostStereoQuad(0);
		g_xrVk.keep = nullptr;
		publish(world);
	};
	keepWorld();
	check(show(nullptr, &serial) && serial == 2, "%s: the display thread drew the world picture (%u)", n, serial);
	const Frame unmoved = captureDisplayEye("display-board");
	check(unmoved.rgba == from[0].rgba, "%s: the world picture the display thread shows is byte for byte the game's thread's", n);

	const float origin[3] = {0, 0, 0}, alongX[3] = {1, 0, 0}, alongY[3] = {0, 1, 0};
	double planeA[9], planeB[9];
	float rows[9] = {};
	xrReaimPlane(eyeA, origin, alongX, alongY, planeA);
	xrReaimPlane(eyeB, origin, alongX, alongY, planeB);
	check(xrReaimMatrix(planeA, planeB, rows), "reaim: a matrix from the second place to the first");
	keepWorld();
	check(show(rows, &serial) && serial == 3, "%s: the display thread drew the world picture re-aimed (%u)", n, serial);
	const Frame reaimed = captureDisplayEye("display-board-reaimed");
	int count = 0, over = 0, countUnmoved = 0, overUnmoved = 0;
	const int kLimit = 3;
	const int worst = plainError(from[1], reaimed, kLimit, count, over);
	plainError(from[1], unmoved, kLimit, countUnmoved, overUnmoved);
	printf("reaim: worst error %d of 255 over %d pixels away from edges, limit %d (%d over it); not re-aimed %d of %d are over it\n", worst,
	       count, kLimit, over, overUnmoved, countUnmoved);
	check(count > kHostEye * kHostEye / 2 && worst <= kLimit,
	      "reaim: the picture drawn from one place and re-aimed is the picture drawn from the other (worst %d of 255 over %d pixels, limit %d)",
	      worst, count, kLimit);
	check(overUnmoved > countUnmoved / 50, "reaim: the two places are far enough apart to tell (%d of %d pixels differ unmoved)", overUnmoved,
	      countUnmoved);
	float same[9] = {};
	check(xrReaimMatrix(planeA, planeA, same) && fabsf(same[0] - 1) < 1e-5f && fabsf(same[4] - 1) < 1e-5f && fabsf(same[8] - 1) < 1e-5f &&
	          fabsf(same[1]) + fabsf(same[2]) + fabsf(same[3]) + fabsf(same[5]) + fabsf(same[6]) + fabsf(same[7]) < 1e-5f,
	      "reaim: from a place to itself nothing moves");
	{
		// The board low in the view and the middle of the view looking past its
		// plane (looking up from a table): the matrix still puts every point of
		// the board where the first eye had it, in front.
		float eyeC[16], eyeD[16], lifted[9] = {};
		eyeMatrix(eyeC, 0, -150, -90, 0, 0, 0, 1.5708f);
		eyeMatrix(eyeD, 6, -150, -92, 6, 0, -95, 1.5708f);
		double planeC[9], planeD[9];
		xrReaimPlane(eyeC, origin, alongX, alongY, planeC);
		xrReaimPlane(eyeD, origin, alongX, alongY, planeD);
		bool found = xrReaimMatrix(planeC, planeD, lifted), front = true;
		double miss = 0;
		const auto seen = [](const float *clip, double x, double y, double out[3]) {
			out[0] = clip[0] * x + clip[4] * y + clip[12];
			out[1] = clip[1] * x + clip[5] * y + clip[13];
			out[2] = clip[3] * x + clip[7] * y + clip[15];
		};
		for (int ix = -1; ix <= 1; ix++) {
			for (int iy = -1; iy <= 1; iy++) {
				double c[3], d[3];
				seen(eyeC, ix * 50.0, iy * 25.0, c);
				seen(eyeD, ix * 50.0, iy * 25.0, d);
				const double x = d[0] / d[2], y = d[1] / d[2];
				const double then[3] = {lifted[0] * x + lifted[1] * y + lifted[2], lifted[3] * x + lifted[4] * y + lifted[5],
				                        lifted[6] * x + lifted[7] * y + lifted[8]};
				front = front && c[2] > 0 && d[2] > 0 && then[2] > 0;
				miss = std::max(miss, std::max(fabs(then[0] / then[2] - c[0] / c[2]), fabs(then[1] / then[2] - c[1] / c[2])));
			}
		}
		check(found && front && miss < 1e-4, "reaim: with the middle of the view off the board's plane the board is still found (worst miss %.6f of the view)", miss);
		// What is far away, after a turn right round: a matrix, and it says of
		// the middle of the view that the first eye had it behind it.
		float back[16], turned[9] = {};
		eyeMatrix(back, 0, -10, -150, 0, -20, -300, 0.0f);
		double farA[9], farBack[9];
		xrReaimFar(eyeA, farA);
		xrReaimFar(back, farBack);
		check(xrReaimMatrix(farA, farBack, turned) && turned[8] < 0, "reaim: turned right round, the old picture is behind (%f)", turned[8]);
	}

	// ---- Both threads at once -------------------------------------------------
	// The display thread draws at a headset's pace while the game's thread
	// draws and publishes frames at its own; the validation layer watches what
	// each touches. In the end the eye shows the last frame published.
	std::atomic<bool> stop{false};
	std::atomic<int> frames{0}, changes{0};
	unsigned lastShown = 0;
	std::thread display([&] {
		unsigned last = 0;
		while (!stop.load()) {
			unsigned now = 0;
			if (displayFrame(&now, nullptr)) {
				frames++;
				if (now != last) changes++;
				last = now;
			}
			std::this_thread::sleep_for(std::chrono::microseconds(13889));
		}
		// Twice more: the first hands over what the game's thread left waiting
		// for it, after which the second can take the newest publication.
		for (int i = 0; i < 2; i++) {
			displayFrame(&lastShown, nullptr);
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		gxvk_DisplayRest();
	});
	const int kFrames = 24;
	for (int i = 0; i < kFrames; i++) {
		displayBoardFrame(dev, eyeA, eyeB, i + 1);
		keepWorld();
		std::this_thread::sleep_for(std::chrono::milliseconds(i % 3 == 0 ? 2 : 9));
	}
	stop.store(true);
	display.join();
	check(lastShown == (unsigned)published, "%s: the last picture shown is the last one published (%u of %d)", n, lastShown, published);
	check(frames.load() >= 8 && changes.load() >= 4, "%s: the display thread drew %d frames from %d different publications while %d were made", n,
	      frames.load(), changes.load(), kFrames);
	const Frame last = captureDisplayEye("display-live");
	check(gxvk_HostBeginEye(g_hostEye, kFormatSRGB, kHostEye, kHostEye, transparent), "%s: BeginEye", n);
	hostStereoQuad(0);
	check(gxvk_HostEndEye(), "%s: the game's thread's eye is submitted", n);
	const Frame lastByGame = captureEye(g_hostEye, "display-live-game-thread");
	check(last.rgba == lastByGame.rgba, "%s: after %d frames with both threads at work the eye shows the last frame, byte for byte", n, kFrames);
	check(g_displayReleased.load() >= published - 2, "%s: publications the display thread is done with come back (%d of %d)", n,
	      g_displayReleased.load(), published);

	// ---- Warm work (debug.gxvk.warm; GXVK_WARM here) ---------------------------
	// Frames of eyes while the game hands over nothing: after warmafter of them
	// warm work goes behind the eyes, warmmost times in a row at most, and none
	// from the game's next Present on until warmafter frames of eyes again.
	// Unset, none ever, and nothing of it is made.
	{
		const char *w = "warm";
		const auto setting = [](const char *name, int unset, int low, int high) {
			const char *value = getenv(name);
			return std::min(high, std::max(low, value && *value ? atoi(value) : unset));
		};
		const int target = setting("GXVK_WARM", 0, 0, 12000), after = setting("GXVK_WARMAFTER", 2, 1, 72),
		          most = setting("GXVK_WARMMOST", 72, 1, 7200);
		unsigned counts[10];
		gxvk_TestWarm(counts, 0);
		check(counts[6] == (unsigned)target, "%s: the setting is %u (GXVK_WARM asks for %d)", w, counts[6], target);
		const unsigned before = counts[0]; // (frames of eyes with the game slower than them above may have had some)
		// A frame of the game's that goes straight onto the queue (the display
		// thread has not drawn for longer than it waits for), and its picture.
		const auto present = [&](int turn) {
			std::this_thread::sleep_for(std::chrono::milliseconds(40));
			displayBoardFrame(dev, eyeA, eyeB, turn);
			keepWorld();
		};
		// So many frames of eyes on a thread of their own, each waited for with
		// its warm work: whether each handed warm work over.
		const auto frames = [&](int count) {
			std::vector<int> warmed;
			std::thread([&] {
				unsigned before[9], now[9];
				gxvk_TestWarm(before, 1);
				for (int i = 0; i < count; i++) {
					unsigned shown = 0;
					displayFrame(&shown, nullptr);
					gxvk_TestWarm(now, 1);
					warmed.push_back((int)(now[0] - before[0]));
					before[0] = now[0];
				}
				gxvk_DisplayRest();
			}).join();
			return warmed;
		};
		const auto none = [](const std::vector<int> &warmed, int from, int to) {
			int sum = 0;
			for (int i = from; i < to && i < (int)warmed.size(); i++) sum += warmed[(size_t)i];
			return sum == 0;
		};
		const auto every = [](const std::vector<int> &warmed, int from, int to) {
			bool all = to <= (int)warmed.size();
			for (int i = from; i < to && all; i++) all = warmed[(size_t)i] == 1;
			return all;
		};
		const int first = std::min(10, most);
		present(100);
		const std::vector<int> one = frames(after - 1 + first);
		if (!target) {
			const std::vector<int> two = frames(after + 5);
			gxvk_TestWarm(counts, 0);
			check(none(one, 0, (int)one.size()) && none(two, 0, (int)two.size()) && counts[0] == 0 && before == 0,
			      "%s: off, no warm work behind %d frames of eyes with the game handing over nothing (%u)", w, (int)(one.size() + two.size()),
			      counts[0]);
			check(counts[7] == 0 && counts[5] == 0, "%s: off, nothing of it was made", w);
		} else {
			check(none(one, 0, after - 1), "%s: none in the first %d frames of eyes after the game's Present", w, after - 1);
			check(every(one, after - 1, after - 1 + first), "%s: then with every frame of eyes (%d)", w, first);
			present(101);
			const int count = after - 1 + most + 5;
			const std::vector<int> two = frames(count);
			gxvk_TestWarm(counts, 0);
			check(!two.empty() && two[0] == 0, "%s: none with the first frame of eyes after the game's next Present", w);
			check(none(two, 0, after - 1), "%s: none in the first %d frames of eyes after it", w, after - 1);
			check(every(two, after - 1, after - 1 + most), "%s: then %d in a row: the count began again at the Present", w, most);
			check(none(two, after - 1 + most, count) && counts[4] == (unsigned)most, "%s: and no more after %d in a row (%u)", w, most, counts[4]);
			check(counts[3] == (unsigned)count, "%s: %u frames of eyes counted since the game's last Present (%d)", w, counts[3], count);
			check(counts[5] == 0, "%s: never without a free slot when each was waited for (%u)", w, counts[5]);
			check(counts[0] - before == (unsigned)(first + most), "%s: %u handed over here (%d)", w, counts[0] - before, first + most);
			printf("warm: %u handed over, %u us measured on the GPU in all (mean %u us, target %d), the last with %u blits, the next with %u\n",
			       counts[0], counts[1], counts[0] ? counts[1] / counts[0] : 0, target, counts[2], counts[8]);
		}

		// A Present the game hands over in the window after eyes that had warm
		// work behind them, with the GPU otherwise free: it waits for the next
		// eyes, and those have no warm work behind them. Whether the warm work
		// is still on the GPU then is a race on a desktop GPU; the rig says it
		// is (gxvk_TestWarmBusy), which only counts with warm work on. Off, a
		// Present in the same place is taken as it always was: straight on,
		// but with a window of 0 (GXVK_GATE=0), which parks every Present. The
		// warm work plays a part only under rules 2 to 4 (GXVK_GATEONE) and
		// with a window.
		const int gateOne = setting("GXVK_GATEONE", 4, -1000000, 1000000), window = setting("GXVK_GATE", 4000, -1000000, 1000000);
		const bool waits = target && gateOne >= 2 && window > 0, straight = !waits && window != 0;
		present(102);
		frames(after); // warm work from the last of these on, with it on
		unsigned gate[17], gateBefore[17], warmBefore[10];
		bool caught = false;
		int attempts = 0;
		for (; attempts < 8 && !caught; attempts++) {
			keepWorld(); // something to draw from after the rest
			std::this_thread::sleep_for(std::chrono::milliseconds(15));
			gxvk_TestWarm(warmBefore, 0);
			gxvk_DisplayGateStats(gateBefore);
			gxvk_TestWarmBusy(1);
			std::atomic<bool> handed{false};
			std::thread eyes([&] {
				unsigned shown = 0;
				displayFrame(&shown, nullptr, false);
				handed = true;
				gxvk_DisplayAfterFrame(); // the window after the eyes: the Present comes in it
			});
			while (!handed.load()) std::this_thread::yield();
			displayBoardFrame(dev, eyeA, eyeB, 103 + attempts);
			eyes.join();
			gxvk_TestWarm(counts, 0);
			gxvk_DisplayGateStats(gate);
			gxvk_TestWarmBusy(0);
			const bool waited = counts[9] == warmBefore[9] + 1, direct = gate[1] == gateBefore[1] + 1;
			const unsigned eyesBefore = counts[3], warmSent = counts[0];
			std::this_thread::sleep_for(std::chrono::milliseconds(15));
			// The next frame of eyes, and rest.
			std::thread([&] {
				unsigned shown = 0;
				displayFrame(&shown, nullptr);
				gxvk_TestWarm(counts, 1);
				gxvk_DisplayRest();
			}).join();
			if (waits) {
				if (!waited) continue; // it came outside the window, or before the eyes' frame ended: again
				caught = true;
				check(gate[0] == gateBefore[0] + 1 && gate[1] == gateBefore[1] && eyesBefore != 0,
				      "%s: a Present handed over while warm work is on the GPU is parked (held %u, straight on %u, %u frames of eyes since the last Present)",
				      w, gate[0] - gateBefore[0], gate[1] - gateBefore[1], eyesBefore);
				check(gate[16] == gateBefore[16] + 1, "%s: the report counts it (%u)", w, gate[16] - gateBefore[16]);
				check(counts[3] == 0, "%s: it went onto the queue with the next frame of eyes (%u frames of eyes since)", w, counts[3]);
				check(counts[0] == warmSent, "%s: and no warm work went behind those eyes (%u)", w, counts[0] - warmSent);
			} else if (straight) {
				if (!direct) continue;
				caught = true;
				check(!waited && (target || (counts[9] == 0 && gate[16] == 0)), "%s: no Present waited for warm work (%u in all)", w, counts[9]);
			} else {
				caught = true;
				check(gate[0] == gateBefore[0] + 1 && !waited, "%s: with a window of 0 the Present is parked as ever, not for warm work (held %u)", w,
				      gate[0] - gateBefore[0]);
			}
		}
		check(caught, waits ? "%s: a Present was caught waiting for warm work (%d tries)" : "%s: a Present in the window after the eyes went straight on (%d tries)",
		      w, attempts);
		printf("warm: the Present %s after %d tries\n", caught ? "was seen" : "was NOT seen", attempts);

		// How the blits follow what was measured (gxvkWarmStep): an eighth at
		// most a step between half and twice the time asked for, double below,
		// half above, 1 to 512.
		check(gxvk_TestWarmStep(100, 8000, 3000) == 200 && gxvk_TestWarmStep(100, 8000, 3999) == 200 && gxvk_TestWarmStep(100, 8000, 0) == 200,
		      "%s: under half the time: twice as many", w);
		check(gxvk_TestWarmStep(100, 8000, 4000) == 113 && gxvk_TestWarmStep(100, 8000, 7000) == 113 && gxvk_TestWarmStep(100, 8000, 7800) == 103,
		      "%s: from half the time: an eighth more at most (%d %d %d)", w, gxvk_TestWarmStep(100, 8000, 4000), gxvk_TestWarmStep(100, 8000, 7000),
		      gxvk_TestWarmStep(100, 8000, 7800));
		check(gxvk_TestWarmStep(100, 8000, 8000) == 100 && gxvk_TestWarmStep(100, 8000, 9000) == 89 && gxvk_TestWarmStep(100, 8000, 16000) == 88,
		      "%s: up to twice the time: an eighth fewer at most (%d %d)", w, gxvk_TestWarmStep(100, 8000, 9000), gxvk_TestWarmStep(100, 8000, 16000));
		check(gxvk_TestWarmStep(100, 8000, 16001) == 50 && gxvk_TestWarmStep(100, 8000, 90000) == 50, "%s: over twice the time: half as many", w);
		check(gxvk_TestWarmStep(400, 8000, 1000) == 512 && gxvk_TestWarmStep(1, 8000, 50000) == 1, "%s: never more than 512 or fewer than 1", w);
		{
			// The measurements of build 44 one after the other: the blits stay
			// near where they began (they went 126, 189, 148, 181, 185).
			const long long took[5] = {8765, 5338, 10209, 6559, 7822};
			int blits = 126, low = blits, high = blits;
			for (const long long micros : took) {
				blits = gxvk_TestWarmStep(blits, 8000, micros);
				low = std::min(low, blits);
				high = std::max(high, blits);
			}
			check(low >= 110 && high <= 142, "%s: noisy measurements move the blits little (%d to %d, from 126)", w, low, high);
		}
	}
	caseTrace();
	d3d8gles_BeginXRFrame(false, false);
}

int main(int argc, char **argv)
{
	if (argc > 1) g_outDir = argv[1];
	// Compiled shaders go beside the images, starting from none.
	_putenv_s("GXVK_CACHE_DIR", g_outDir.c_str());
	remove((std::string(g_outDir) + "/gxvk-shaders.bin").c_str());
	remove((std::string(g_outDir) + "/gxvk-pipelines.bin").c_str());
	// The frame recorder is installed, and writes when asked to.
	_putenv_s("GXVK_RECORD", "0");
	const bool replay = argc > 3 && strcmp(argv[2], "--replay") == 0;
	int width = kWidth, height = kHeight;
	if (replay) {
		if (!d3d8gles_FrameFileInfo(argv[3], &width, &height, nullptr) || width <= 0 || height <= 0) {
			fprintf(stderr, "%s is not a frame file\n", argv[3]);
			return 2;
		}
		kMaxFramePixels = 4096 * 4096;
	}

	// The device first, handed over the way an OpenXR runtime would make it;
	// Direct3D then finds it there.
	DeviceHooks hooked;
	const GXVkDeviceHooks hooks = {&hooked, hookCreateInstance, hookPhysicalDevice, hookCreateDevice};
	GXVkDeviceInfo deviceInfo{};
	check(gxvk_CreateDevice(&hooks, &deviceInfo), "device: made ahead of Direct3D through the host's hooks");
	check(hooked.instances == 1 && hooked.choices == 1 && hooked.devices == 1, "device: each hook called once (%d %d %d)",
	      hooked.instances, hooked.choices, hooked.devices);
	check(deviceInfo.instance == (void *)hooked.instance && deviceInfo.physicalDevice && deviceInfo.device,
	      "device: handles reported back");

	IDirect3D8 *d3d = Direct3DCreate8_GLES(D3D_SDK_VERSION);
	if (!d3d) {
		fprintf(stderr, "Direct3DCreate8_GLES returned null\n");
		return 2;
	}
	D3DPRESENT_PARAMETERS pp{};
	pp.BackBufferWidth = width;
	pp.BackBufferHeight = height;
	pp.BackBufferFormat = D3DFMT_A8R8G8B8;
	pp.BackBufferCount = 1;
	pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
	pp.Windowed = TRUE;
	pp.EnableAutoDepthStencil = TRUE;
	pp.AutoDepthStencilFormat = D3DFMT_D24S8;
	IDirect3DDevice8 *dev = nullptr;
	if (FAILED(d3d->CreateDevice(0, D3DDEVTYPE_HAL, nullptr, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &dev)) || !dev) {
		fprintf(stderr, "CreateDevice failed\n");
		return 2;
	}

	check(hooked.instances == 1 && hooked.devices == 1, "device: Direct3D adopted it instead of making another");
	if (replay) return replayFiles(dev, argc - 3, argv + 3);
	hostSetup();

	const std::string frames = g_outDir + "/frames";
	_mkdir(frames.c_str());
	for (int i = 0; i < 64; i++) { // none left from a run before
		remove((frames + "/drawn-" + std::to_string(i) + ".gxf").c_str());
		remove((frames + "/again-" + std::to_string(i) + ".gxf").c_str());
	}
	check(d3d8gles_RecordFrames((frames + "/drawn-").c_str()), "frames: every frame from here on is written to a file");
	g_recording = true;

	caseClear(dev);
	caseScreenSpace(dev);
	caseLitDepth(dev);
	caseFogStencil(dev);
	caseTextures(dev);
	caseRenderTargets(dev);
	caseShroud(dev);
	caseHost(dev);
	caseMemory();
	caseXRSplit(dev);
	caseXRStereo(dev);
	caseFramePaths(dev);
	caseFramesInFlight(dev);
	caseOverwriteAfterDraw(dev);
	caseReuse(dev);
	caseShaderCache();
	casePipelineCache(dev);

	// All of it once more from the files; and, recorded while that is drawn,
	// a third time from the files of the second.
	g_recording = false;
	const int recorded = d3d8gles_FramesRecorded();
	d3d8gles_RecordFrames((frames + "/again-").c_str());
	caseReplay(dev, frames + "/drawn-", recorded, "replay");
	d3d8gles_RecordFrames(nullptr);
	check(d3d8gles_FramesRecorded() == 2 * recorded, "replay: drawing %d frames from files wrote %d more files", recorded,
	      d3d8gles_FramesRecorded() - recorded);
	caseReplay(dev, frames + "/again-", recorded, "replay-of-replay");

	// A file cut short is refused, and whatever of it was drawn does no harm.
	{
		std::vector<uint8_t> whole;
		if (FILE *file = fopen((frames + "/drawn-5.gxf").c_str(), "rb")) {
			fseek(file, 0, SEEK_END);
			whole.resize((size_t)ftell(file));
			fseek(file, 0, SEEK_SET);
			if (fread(whole.data(), 1, whole.size(), file) != whole.size()) whole.clear();
			fclose(file);
		}
		const std::string cut = frames + "/cut-short.gxf";
		if (FILE *file = fopen(cut.c_str(), "wb")) {
			fwrite(whole.data(), 1, whole.size() * 2 / 3, file);
			fclose(file);
		}
		check(whole.size() > 1000 && d3d8gles_ReplayFrame(dev, cut.c_str()) == -1, "replay: a frame file cut short is refused");
		check(d3d8gles_ReplayFrame(dev, (frames + "/drawn-5.gxf").c_str()) > 0, "replay: and the whole one still draws after it");
		remove(cut.c_str());
	}

	// With GXVK_PRESENT=1: the eyes drawn by a second thread (nothing above used it).
	if (gxvk_DisplayMode()) caseDisplay(dev);

	check(gxvk_ValidationErrors() == 0, "%d Vulkan validation errors", gxvk_ValidationErrors());
	check(gxvk_NotYetCalls() == 0, "%u calls reached parts of the backend that are not implemented", gxvk_NotYetCalls());
	printf("vk-rig-test: %d checks, %d failed\n", g_checks, g_failures);
	return g_failures ? 1 : 0;
}
