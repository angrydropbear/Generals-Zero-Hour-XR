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
** gx_pipeline.h - the seam between the Direct3D 8 layer and a rendering
** backend.
**
** GeneralsX @feature Vulkan 03/12/2026 d3d8gles.cpp keeps all Direct3D state
** and resource bytes on the CPU and hands them to a backend at draw time.
** This is everything it asks of that backend. WebGLPipeline (GLES 3) is the
** first implementation; the Vulkan backend is the second. Exactly one backend
** exists per process, chosen by GXPipeline::get() on first use.
**
** Signatures match WebGLPipeline's existing public methods on purpose, so the
** GLES backend overrides them without any change to its declarations.
*/

#pragma once

#include <cstddef>
#include <cstdint>

typedef struct SDL_Window SDL_Window;

class WebGLDevice;
class WebGLTexture;

// Backend side of a texture. On GLES: one GL object, recreated when the shadow
// bits change (name and fbo are GL names). `backend` belongs to a backend that
// keeps its own object instead.
struct GLTextureState {
	unsigned int name = 0;
	bool dirty = true;          // shadow bits changed since last upload
	uint32_t samplerKey = ~0u;  // last-applied filter/wrap state
	void *backend = nullptr;
	unsigned int fbo = 0;           // lazily created when used as a render target
};

// Backend side of a VB/IB, including the dirty-range bookkeeping every
// backend needs.
struct GLBufferState {
	unsigned int name = 0;
	void *backend = nullptr;
	bool dirty = true;
	// GeneralsX @perf Android port 09/05/2026 Byte range actually written since
	// the last upload, accumulated across Lock/Unlock pairs (see
	// WebGLVertexBuffer::Lock/Unlock in d3d8gles.cpp). ensureVBUploaded/
	// ensureIBUploaded push only this range instead of respecifying the whole
	// buffer. begin >= end means "nothing recorded" -> fall back to a full
	// upload. `allocated` tracks whether GL storage exists yet, since
	// glBufferSubData needs a sized buffer to write into.
	size_t dirtyBegin = (size_t)-1;
	size_t dirtyEnd = 0;
	bool allocated = false;
	// GeneralsX @perf Android port 09/05/2026 Set when the engine locked with
	// D3DLOCK_DISCARD (dx8vertexbuffer.cpp uses it at ring offset 0, and
	// NOOVERWRITE for the appends after it). Translated as buffer orphaning:
	// glBufferData(..., nullptr) hands back a fresh block, so neither that
	// upload nor the NOOVERWRITE appends that follow in the same ring cycle
	// have to wait on the GPU still reading the old contents.
	bool pendingDiscard = false;
	// Set when a lock since the last upload promised nothing: neither DISCARD
	// nor NOOVERWRITE, so it may have changed bytes that draws already
	// recorded, or still running on the GPU, read. A backend that writes
	// buffers in place while commands wait to run (Vulkan) gives the buffer
	// fresh storage then. Appends under NOOVERWRITE alone leave this clear.
	bool pendingOverwrite = false;

	void markRange(size_t begin, size_t end)
	{
		dirty = true;
		if (end <= begin) return;
		if (begin < dirtyBegin) dirtyBegin = begin;
		if (end > dirtyEnd) dirtyEnd = end;
	}
	void clearRange()
	{
		dirtyBegin = (size_t)-1;
		dirtyEnd = 0;
	}
};

// An image the XR host samples, in the backend's own terms: a GL texture
// name on GLES. 0 means "not available this frame".
typedef uint64_t GXImageHandle;

enum class GXImage {
	Composed, // the whole game frame (world + UI)
	World,    // split mode: world snapshot before the UI was drawn
	UI,       // split mode: the UI alone on a transparent background
	Stereo,   // one eye of the stereo world pass (atlas and array share one image)
};

class GXPipeline {
public:
	static GXPipeline *get(); // created on first use (game thread)
	virtual ~GXPipeline() = default;

	// Context management. Returns false if the backend is unavailable.
	virtual bool initContext(int backbufferWidth, int backbufferHeight, SDL_Window *window) = 0;
	virtual void resize(int backbufferWidth, int backbufferHeight) = 0;

	// Direct3D entry points (called from WebGLDevice with its own state).
	virtual void clear(WebGLDevice *dev, unsigned flags, uint32_t argbColor, float z, unsigned stencil) = 0;
	virtual void drawIndexed(WebGLDevice *dev, unsigned primType, unsigned minIndex,
	                         unsigned numVertices, unsigned startIndex, unsigned primCount) = 0;
	virtual void draw(WebGLDevice *dev, unsigned primType, unsigned startVertex, unsigned primCount) = 0;
	virtual void drawUP(WebGLDevice *dev, unsigned primType, unsigned primCount,
	                    const void *vertexData, unsigned stride) = 0;
	virtual void drawIndexedUP(WebGLDevice *dev, unsigned primType, unsigned minVertexIdx,
	                           unsigned numVertices, unsigned primCount,
	                           const void *indexData, unsigned indexFormat,
	                           const void *vertexData, unsigned stride) = 0;
	virtual void present() = 0;
	// tex==nullptr selects the backbuffer.
	virtual void setRenderTarget(WebGLDevice *dev, WebGLTexture *tex) = 0;
	// Pull a render target's GPU contents back into its CPU bytes.
	virtual void readbackRenderTarget(WebGLTexture *tex) = 0;
	virtual void debugSampleRenderTarget(WebGLTexture *tex, const char *tag) = 0;

	// Resource lifetime: free whatever the backend holds for a texture or
	// buffer that Direct3D is releasing, and forget every cache entry naming it.
	virtual void releaseTexture(GLTextureState &state) = 0;
	virtual void releaseBuffer(GLBufferState &state) = 0;

	// XR frame lifecycle and the images it publishes.
	virtual void beginXRFrame(bool split, bool elideOrdinaryWorld = false) = 0;
	virtual void requireXRFullWorld() = 0;
	virtual unsigned xrOrdinarySkipped() const = 0;
	virtual bool beginXRUI(bool elideWorldCopy = false) = 0;
	virtual bool xrSplitReady() const = 0;
	virtual GXImageHandle imageHandle(GXImage image, int eye = 0) const = 0;

	// Shroud folded into the base draw (XR).
	virtual void setShroudTexture(WebGLTexture *tex, const float *worldToUV) = 0;
	virtual void setShroudFold(bool active) = 0;
	virtual bool shroudFoldAvailable() = 0;
	// Whether the terrain may leave out its shroud pass and mark its other
	// draws to fold instead (setShroudFold; draws that multiply the picture
	// take no fold).
	virtual bool terrainShroudFold() = 0;

	// Stereo world pass and the geometry the host adds to it.
	virtual void configureXRMultiview(void *(*resolver)(const char *)) = 0;
	virtual bool beginXRStereo(int width, int height, const float *left, const float *right,
	                           const float *board, float aspect, const float *camera,
	                           bool atlas, bool multiview = false) = 0;
	virtual void endXRStereo() = 0;
	virtual bool xrStereoMultiview() const = 0;
	virtual bool xrStereoAtlas() const = 0;
	// GeneralsX @feature Vulkan 04/12/2026 What the unattended benchmark
	// (merged from hands) asks of a backend. dumpXRStereo: both eyes of the
	// world target to <prefix>0.ppm and <prefix>1.ppm, top row first; slow,
	// never inside a measured stretch. setXRPerf: the D3D8GLES_XRPERF_*
	// switches, which only mean something to a backend that has those paths.
	// drawTotal: draw calls since start, never reset.
	virtual bool dumpXRStereo(const char *prefix) = 0;
	virtual void setXRPerf(unsigned switches) = 0;
	virtual unsigned long long drawTotal() const = 0;
	// GeneralsX @feature Vulkan 04/12/2026 Where each eye looks straight ahead
	// in its own image, for fixed foveation: x and y for the left eye, then
	// the right, in clip space (-1 to 1, y up; 0 0 is the middle of the
	// image). Given before beginXRStereo. A backend without foveation ignores it.
	virtual void setXREyeAxes(const float *xy4) = 0;
	virtual void drawXRDecorations(const float *vertices, int count) = 0;
	virtual void drawXRHandShadow(const float *xyz, int count, const float *capA, const float *capB,
	                              int capCount, float metre, float strength) = 0;

	// The XR host drew behind the backend's back on a shared context: drop
	// every cached notion of current GPU state. A backend with no shared
	// state has nothing to do.
	virtual void invalidateCachedGLState() = 0;

protected:
	GXPipeline() = default;
};
