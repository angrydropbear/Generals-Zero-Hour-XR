// GeneralsX @feature Vulkan 03/12/2026 Desktop test rig for the native Vulkan
// backend (Core/Libraries/Source/d3d8gles/src/vk_pipeline.cpp).
//
// Drives the backend the way the game does, through the Direct3D 8 interface
// of the d3d8gles layer, on a desktop GPU with the Vulkan validation layer on.
// Each case renders a frame, reads it back, checks pixels and saves a PNG for
// review. Built and run by vk-rig-test.sh; no headset and no Android toolchain
// needed. Exit code 0 only if every check passed with no validation errors.

#include <d3d8.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "d3d8gles.h"

extern "C" bool gxvk_ReadBackbuffer(unsigned char *rgba, int capacityBytes, int *width, int *height);
extern "C" int gxvk_ValidationErrors();
extern "C" unsigned gxvk_NotYetCalls();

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
	return frame;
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

int main(int argc, char **argv)
{
	if (argc > 1) g_outDir = argv[1];

	IDirect3D8 *d3d = Direct3DCreate8_GLES(D3D_SDK_VERSION);
	if (!d3d) {
		fprintf(stderr, "Direct3DCreate8_GLES returned null\n");
		return 2;
	}
	D3DPRESENT_PARAMETERS pp{};
	pp.BackBufferWidth = kWidth;
	pp.BackBufferHeight = kHeight;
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

	caseClear(dev);

	check(gxvk_ValidationErrors() == 0, "%d Vulkan validation errors", gxvk_ValidationErrors());
	check(gxvk_NotYetCalls() == 0, "%u calls reached parts of the backend that are not implemented", gxvk_NotYetCalls());
	printf("vk-rig-test: %d checks, %d failed\n", g_checks, g_failures);
	return g_failures ? 1 : 0;
}
