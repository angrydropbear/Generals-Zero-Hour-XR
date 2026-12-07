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
** gx_frame_record.cpp - one frame of the game written to a file, and drawn
** again from that file.
**
** GeneralsX @feature Vulkan 04/12/2026 The desktop rig tests the Vulkan backend
** with scenes made up for the purpose. This lets it draw what the game really
** draws: a frame is recorded on the headset, on either backend (the OpenGL ES
** one works there today), copied to the PC, and played through the Vulkan
** backend with validation on. The picture can then be compared with what the
** headset showed.
**
** The recorder sits where the Direct3D layer hands its work to a backend
** (GXPipeline) and passes every call on unchanged. While a frame is being
** recorded it also writes, for every draw and clear, the Direct3D state the
** backend is about to read from the device, the vertices and indices the draw
** uses (only those: buffers the game keeps appending to are never copied
** whole), and each texture the first time it is used or after its contents
** changed. The XR calls (split frame, stereo world pass, decorations, hand
** shadow, shroud) are written with their arguments.
**
** A frame file holds game art: the textures and meshes seen in that frame. It
** is written to the app's own folder and is for the developer's own PC only.
**
** Off unless asked for: `adb shell setprop debug.gxvk.record N` records every
** Nth frame to gxvk_frame.gxf (the latest replaces the one before);
** GXVK_RECORD in the environment elsewhere. Without it the recorder is not
** even installed and GXPipeline::get() returns the backend itself.
**
** Not compiled on its own: d3d8gles.cpp includes it.
*/

#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#if defined(__ANDROID__)
#include <sys/system_properties.h>
#endif

namespace gxframe {

// ---- The file: chunks, each a header and its bytes -------------------------

constexpr uint32_t kVersion = 1;
constexpr uint32_t fourcc(char a, char b, char c, char d)
{
	return (uint32_t)(uint8_t)a | ((uint32_t)(uint8_t)b << 8) | ((uint32_t)(uint8_t)c << 16) | ((uint32_t)(uint8_t)d << 24);
}
constexpr uint32_t kHead = fourcc('G', 'X', 'F', '1'), kTexture = fourcc('T', 'E', 'X', 'T'), kState = fourcc('S', 'T', 'A', 'T'),
                   kDraw = fourcc('D', 'R', 'A', 'W'), kClear = fourcc('C', 'L', 'E', 'R'), kTarget = fourcc('R', 'T', 'G', 'T'),
                   kXRFrame = fourcc('X', 'R', 'F', 'R'), kXRFullWorld = fourcc('X', 'R', 'F', 'W'),
                   kXRUI = fourcc('X', 'R', 'U', 'I'), kXRStereo = fourcc('X', 'R', 'S', 'T'), kXRStereoEnd = fourcc('X', 'R', 'E', 'N'),
                   kXRDecorations = fourcc('X', 'R', 'D', 'E'), kXRHandShadow = fourcc('X', 'R', 'H', 'S'),
                   kShroud = fourcc('S', 'H', 'R', 'T'), kShroudFold = fourcc('S', 'H', 'R', 'F'), kPresent = fourcc('P', 'R', 'E', 'S');

struct Chunk {
	uint32_t tag, reserved;
	uint64_t bytes;
};
struct Head {
	uint32_t version, frame, width, height;
	uint32_t vulkan; // which backend drew it when it was recorded
	uint32_t reserved[3];
};
// Everything a backend reads from the device when it draws or clears.
struct State {
	uint32_t renderStates[256];
	uint32_t stageStates[8][33];
	float world[16], view[16], projection[16], texture[8][16];
	uint32_t viewport[4];
	float viewportZ[2];
	D3DMATERIAL8 material;
	D3DLIGHT8 lights[8];
	uint32_t lightEnabled[8];
	uint32_t fvf, reserved[2];
	uint64_t textures[8]; // 0: none
};
struct Texture {
	uint64_t id;
	uint32_t width, height, format, pool, levels;
	uint32_t fromTarget; // its bytes were read back from a render target
};
struct Draw {
	uint32_t immediate; // drawn from memory (DrawPrimitiveUP), not from buffers
	uint32_t primType, primCount, fvf, stride, vertexCount, indexCount, indexSize;
	// Which part of the engine drew it (d3d8gles_SetDrawCategory): the XR
	// passes choose what to draw by it.
	uint32_t category, reserved;
};
struct Clear {
	uint32_t flags, argb;
	float z;
	uint32_t stencil;
};
struct XRFrame {
	uint32_t split, elide;
};
struct XRUI {
	uint32_t elide, result;
};
struct XRStereo {
	int32_t width, height;
	float aspect;
	uint32_t atlas, multiview, result;
	float left[16], right[16], board[16], camera[16];
};
struct XRDecorations {
	uint32_t count, reserved;
};
struct XRHandShadow {
	uint32_t count, capCount;
	float metre, strength;
};
struct Shroud {
	uint64_t id;
	uint32_t hasMatrix, reserved;
	float st[4];
};
static_assert(sizeof(D3DMATERIAL8) == 68 && sizeof(D3DLIGHT8) == 104 && sizeof(D3DMATRIX) == 64,
              "Direct3D structures are written as they are: both ends must agree on them");
static_assert(sizeof(State) == 3816 && sizeof(Texture) == 32 && sizeof(Draw) == 40 && sizeof(XRStereo) == 280,
              "frame file structures must have no padding");

constexpr int kDecorationFloats = 7; // per vertex (XRDecorationShader.h)

static unsigned vertexCountOf(unsigned primType, unsigned primCount)
{
	switch (primType) {
	case D3DPT_POINTLIST: return primCount;
	case D3DPT_LINELIST: return primCount * 2;
	case D3DPT_LINESTRIP: return primCount + 1;
	case D3DPT_TRIANGLESTRIP:
	case D3DPT_TRIANGLEFAN: return primCount + 2;
	default: return primCount * 3;
	}
}

static uint64_t idOf(const WebGLTexture *texture)
{
	return texture ? (uint64_t)(uintptr_t)&texture->m_gl : 0;
}

static void fillState(WebGLDevice *dev, State &s)
{
	memset(&s, 0, sizeof(s));
	for (unsigned i = 0; i < 256; i++) s.renderStates[i] = dev->getRenderState(i);
	for (unsigned stage = 0; stage < 8; stage++) {
		for (unsigned i = 0; i < 33; i++) s.stageStates[stage][i] = dev->getStageState(stage, i);
		memcpy(s.texture[stage], &dev->getTransform(D3DTS_TEXTURE0 + stage), 64);
	}
	memcpy(s.world, &dev->getTransform(D3DTS_WORLD), 64);
	memcpy(s.view, &dev->getTransform(D3DTS_VIEW), 64);
	memcpy(s.projection, &dev->getTransform(D3DTS_PROJECTION), 64);
	const D3DVIEWPORT8 &vp = dev->getViewport();
	s.viewport[0] = vp.X;
	s.viewport[1] = vp.Y;
	s.viewport[2] = vp.Width;
	s.viewport[3] = vp.Height;
	s.viewportZ[0] = vp.MinZ;
	s.viewportZ[1] = vp.MaxZ;
	s.material = dev->getMaterial();
	for (unsigned i = 0; i < 8; i++) {
		s.lights[i] = dev->getLight(i);
		s.lightEnabled[i] = dev->isLightEnabled(i) ? 1 : 0;
	}
	s.fvf = dev->getFVF();
}

// ---- Recording ---------------------------------------------------------------

class Recorder final : public GXPipeline {
public:
	static Recorder *s_installed;

	Recorder(GXPipeline *real, int every, bool vulkan) : m_real(real), m_every(every), m_vulkan(vulkan) {}

	// Every frame from now on goes to <prefix><n>.gxf, n from 0. Call it
	// between frames. Null stops, and drops the frame in progress.
	void recordTo(const char *prefix)
	{
		if (!prefix) {
			m_prefix.clear();
			abandon();
			return;
		}
		m_prefix = prefix;
		m_sequence = 0;
		abandon(); // a frame under way belongs to the names before
		begin(m_prefix + std::to_string(m_sequence++) + ".gxf");
	}
	int filesWritten() const { return m_filesWritten; }

	// ---- GXPipeline ----
	bool initContext(int width, int height, SDL_Window *window) override
	{
		m_width = width;
		m_height = height;
		return m_real->initContext(width, height, window);
	}
	void resize(int width, int height) override
	{
		m_width = width;
		m_height = height;
		m_real->resize(width, height);
	}
	void clear(WebGLDevice *dev, unsigned flags, uint32_t argb, float z, unsigned stencil) override
	{
		if (m_file) {
			state(dev);
			const Clear c{flags, argb, z, stencil};
			chunk(kClear, &c, sizeof(c));
		}
		m_real->clear(dev, flags, argb, z, stencil);
	}
	void drawIndexed(WebGLDevice *dev, unsigned primType, unsigned minIndex, unsigned numVertices, unsigned startIndex,
	                 unsigned primCount) override
	{
		if (m_file) {
			WebGLVertexBuffer *vb = dev->getStream0();
			WebGLIndexBuffer *ib = dev->getIndices();
			const unsigned stride = dev->getStream0Stride();
			const unsigned indexSize = ib && ib->m_format == D3DFMT_INDEX32 ? 4 : 2;
			const size_t count = vertexCountOf(primType, primCount);
			const size_t first = (size_t)startIndex * indexSize;
			if (vb && ib && stride && count && first + count * indexSize <= ib->m_bits.size()) {
				const uint8_t *indices = ib->m_bits.data() + first;
				// Only the vertices the indices reach, renumbered from 0.
				uint32_t low = ~0u, high = 0;
				for (size_t i = 0; i < count; i++) {
					const uint32_t index = at(indices, i, indexSize);
					if (index < low) low = index;
					if (index > high) high = index;
				}
				const size_t start = ((size_t)dev->getBaseVertexIndex() + low) * stride;
				const size_t bytes = ((size_t)high - low + 1) * stride;
				if (start + bytes <= vb->m_bits.size()) {
					m_scratch.resize(count * indexSize);
					for (size_t i = 0; i < count; i++) {
						const uint32_t index = at(indices, i, indexSize) - low;
						if (indexSize == 4) memcpy(&m_scratch[i * 4], &index, 4);
						else {
							const uint16_t narrow = (uint16_t)index;
							memcpy(&m_scratch[i * 2], &narrow, 2);
						}
					}
					draw(dev, false, primType, primCount, dev->getFVF() ? dev->getFVF() : vb->m_fvf, stride,
					     vb->m_bits.data() + start, high - low + 1, m_scratch.data(), (uint32_t)count, indexSize);
				} else m_skipped++;
			} else m_skipped++;
		}
		m_real->drawIndexed(dev, primType, minIndex, numVertices, startIndex, primCount);
	}
	void draw(WebGLDevice *dev, unsigned primType, unsigned startVertex, unsigned primCount) override
	{
		if (m_file) {
			WebGLVertexBuffer *vb = dev->getStream0();
			const unsigned stride = dev->getStream0Stride();
			const size_t count = vertexCountOf(primType, primCount);
			if (vb && stride && count && ((size_t)startVertex + count) * stride <= vb->m_bits.size())
				draw(dev, false, primType, primCount, dev->getFVF() ? dev->getFVF() : vb->m_fvf, stride,
				     vb->m_bits.data() + (size_t)startVertex * stride, (uint32_t)count, nullptr, 0, 0);
			else m_skipped++;
		}
		m_real->draw(dev, primType, startVertex, primCount);
	}
	void drawUP(WebGLDevice *dev, unsigned primType, unsigned primCount, const void *vertexData, unsigned stride) override
	{
		if (m_file) {
			const size_t count = vertexCountOf(primType, primCount);
			if (vertexData && stride && count)
				draw(dev, true, primType, primCount, dev->getFVF(), stride, vertexData, (uint32_t)count, nullptr, 0, 0);
			else m_skipped++;
		}
		m_real->drawUP(dev, primType, primCount, vertexData, stride);
	}
	void drawIndexedUP(WebGLDevice *dev, unsigned primType, unsigned minVertexIdx, unsigned numVertices, unsigned primCount,
	                   const void *indexData, unsigned indexFormat, const void *vertexData, unsigned stride) override
	{
		if (m_file) {
			const unsigned indexSize = indexFormat == D3DFMT_INDEX32 ? 4 : 2;
			const size_t count = vertexCountOf(primType, primCount);
			if (vertexData && indexData && stride && count) {
				uint32_t high = 0;
				for (size_t i = 0; i < count; i++) {
					const uint32_t index = at(indexData, i, indexSize);
					if (index > high) high = index;
				}
				// No more than the caller said is there (what the backends take, too).
				uint32_t vertices = high + 1;
				if (numVertices && vertices > minVertexIdx + numVertices) vertices = minVertexIdx + numVertices;
				draw(dev, true, primType, primCount, dev->getFVF(), stride, vertexData, vertices, indexData, (uint32_t)count,
				     indexSize);
			} else m_skipped++;
		}
		m_real->drawIndexedUP(dev, primType, minVertexIdx, numVertices, primCount, indexData, indexFormat, vertexData, stride);
	}
	void present() override
	{
		if (m_file) {
			chunk(kPresent, nullptr, 0);
			finish();
		}
		m_real->present();
		m_frame++;
		if (!m_prefix.empty()) begin(m_prefix + std::to_string(m_sequence++) + ".gxf");
		else if (m_every > 0 && m_frame % (unsigned)m_every == 0) {
			// The app's own folder (the XR boot names it), never the game data's.
			const char *folder = getenv("GXVK_CAPTURE_DIR");
#if !defined(__ANDROID__)
			if (!folder || !*folder) folder = ".";
#endif
			if (folder && *folder) begin(std::string(folder) + "/gxvk_frame.gxf");
		}
	}
	void setRenderTarget(WebGLDevice *dev, WebGLTexture *tex) override
	{
		m_target = tex;
		if (m_file) target(tex);
		if (tex) m_everTargets.insert(idOf(tex));
		m_real->setRenderTarget(dev, tex);
	}
	void readbackRenderTarget(WebGLTexture *tex) override { m_real->readbackRenderTarget(tex); }
	void debugSampleRenderTarget(WebGLTexture *tex, const char *tag) override { m_real->debugSampleRenderTarget(tex, tag); }
	void releaseTexture(GLTextureState &state) override
	{
		// Its address may be the next texture's: nothing known about it holds.
		const uint64_t id = (uint64_t)(uintptr_t)&state;
		m_written.erase(id);
		m_drawnInto.erase(id);
		m_everTargets.erase(id);
		if (idOf(m_target) == id) m_target = nullptr;
		if (idOf(m_shroud) == id) m_shroud = nullptr;
		m_real->releaseTexture(state);
	}
	void releaseBuffer(GLBufferState &state) override { m_real->releaseBuffer(state); }

	void beginXRFrame(bool split, bool elideOrdinaryWorld) override
	{
		if (m_file) {
			const XRFrame c{split ? 1u : 0u, elideOrdinaryWorld ? 1u : 0u};
			chunk(kXRFrame, &c, sizeof(c));
		}
		m_real->beginXRFrame(split, elideOrdinaryWorld);
	}
	void requireXRFullWorld() override
	{
		if (m_file) chunk(kXRFullWorld, nullptr, 0);
		m_real->requireXRFullWorld();
	}
	unsigned xrOrdinarySkipped() const override { return m_real->xrOrdinarySkipped(); }
	bool beginXRUI(bool elideWorldCopy) override
	{
		const bool result = m_real->beginXRUI(elideWorldCopy);
		if (m_file) {
			const XRUI c{elideWorldCopy ? 1u : 0u, result ? 1u : 0u};
			chunk(kXRUI, &c, sizeof(c));
		}
		return result;
	}
	bool xrSplitReady() const override { return m_real->xrSplitReady(); }
	GXImageHandle imageHandle(GXImage image, int eye) const override { return m_real->imageHandle(image, eye); }

	void setShroudTexture(WebGLTexture *tex, const float *worldToUV) override
	{
		m_shroud = tex;
		if (worldToUV) {
			memcpy(m_shroudST, worldToUV, sizeof(m_shroudST));
			m_haveShroudST = true;
		}
		if (m_file) shroud(worldToUV != nullptr);
		m_real->setShroudTexture(tex, worldToUV);
	}
	void setShroudFold(bool active) override
	{
		m_shroudFold = active;
		if (m_file) shroudFold();
		m_real->setShroudFold(active);
	}
	bool shroudFoldAvailable() override { return m_real->shroudFoldAvailable(); }
	bool terrainShroudFold() override { return m_real->terrainShroudFold(); }

	void configureXRMultiview(void *(*resolver)(const char *)) override { m_real->configureXRMultiview(resolver); }
	bool beginXRStereo(int width, int height, const float *left, const float *right, const float *board, float aspect,
	                   const float *camera, bool atlas, bool multiview) override
	{
		const bool result = m_real->beginXRStereo(width, height, left, right, board, aspect, camera, atlas, multiview);
		if (m_file && left && right && board && camera) {
			XRStereo c{};
			c.width = width;
			c.height = height;
			c.aspect = aspect;
			c.atlas = atlas ? 1 : 0;
			c.multiview = multiview ? 1 : 0;
			c.result = result ? 1 : 0;
			memcpy(c.left, left, sizeof(c.left));
			memcpy(c.right, right, sizeof(c.right));
			memcpy(c.board, board, sizeof(c.board));
			memcpy(c.camera, camera, sizeof(c.camera));
			chunk(kXRStereo, &c, sizeof(c));
		}
		return result;
	}
	void endXRStereo() override
	{
		if (m_file) chunk(kXRStereoEnd, nullptr, 0);
		m_real->endXRStereo();
	}
	bool xrStereoMultiview() const override { return m_real->xrStereoMultiview(); }
	bool xrStereoAtlas() const override { return m_real->xrStereoAtlas(); }
	bool dumpXRStereo(const char *prefix) override { return m_real->dumpXRStereo(prefix); }
	void setXRPerf(unsigned switches) override { m_real->setXRPerf(switches); }
	unsigned long long drawTotal() const override { return m_real->drawTotal(); }
	// Not written to the file: a frame played back has its foveation, if any,
	// around the middle of each eye image.
	void setXREyeAxes(const float *xy4) override { m_real->setXREyeAxes(xy4); }
	void drawXRDecorations(const float *vertices, int count) override
	{
		if (m_file && vertices && count > 0) {
			const XRDecorations c{(uint32_t)count, 0};
			chunk(kXRDecorations, &c, sizeof(c), vertices, (size_t)count * kDecorationFloats * sizeof(float));
		}
		m_real->drawXRDecorations(vertices, count);
	}
	void drawXRHandShadow(const float *xyz, int count, const float *capA, const float *capB, int capCount, float metre,
	                      float strength) override
	{
		if (m_file && xyz && capA && capB && count > 0 && capCount > 0) {
			const XRHandShadow c{(uint32_t)count, (uint32_t)capCount, metre, strength};
			chunk(kXRHandShadow, &c, sizeof(c), xyz, (size_t)count * 3 * sizeof(float), capA, (size_t)capCount * 4 * sizeof(float),
			      capB, (size_t)capCount * 4 * sizeof(float));
		}
		m_real->drawXRHandShadow(xyz, count, capA, capB, capCount, metre, strength);
	}
	void invalidateCachedGLState() override { m_real->invalidateCachedGLState(); }

private:
	static uint32_t at(const void *indices, size_t i, unsigned indexSize)
	{
		if (indexSize == 4) {
			uint32_t wide;
			memcpy(&wide, (const uint8_t *)indices + i * 4, 4);
			return wide;
		}
		uint16_t narrow;
		memcpy(&narrow, (const uint8_t *)indices + i * 2, 2);
		return narrow;
	}

	// One chunk: its header, then up to four runs of bytes.
	void chunk(uint32_t tag, const void *a, size_t aBytes, const void *b = nullptr, size_t bBytes = 0, const void *c = nullptr,
	           size_t cBytes = 0, const void *d = nullptr, size_t dBytes = 0)
	{
		const Chunk header{tag, 0, (uint64_t)aBytes + bBytes + cBytes + dBytes};
		fwrite(&header, sizeof(header), 1, m_file);
		if (aBytes) fwrite(a, 1, aBytes, m_file);
		if (bBytes) fwrite(b, 1, bBytes, m_file);
		if (cBytes) fwrite(c, 1, cBytes, m_file);
		if (dBytes) fwrite(d, 1, dBytes, m_file);
		m_bytes += sizeof(header) + header.bytes;
	}

	bool begin(const std::string &path)
	{
		m_path = path;
		m_file = fopen((path + ".part").c_str(), "wb");
		if (!m_file) {
			if (!m_warned) fprintf(stderr, "[d3d8gles] frame file: cannot write %s\n", path.c_str());
			m_warned = true;
			return false;
		}
		setvbuf(m_file, nullptr, _IOFBF, 1 << 20);
		m_written.clear();
		m_drawnInto.clear();
		m_haveState = false;
		m_draws = m_skipped = m_textures = 0;
		m_bytes = 0;
		const Head head{kVersion, m_frame, (uint32_t)m_width, (uint32_t)m_height, m_vulkan ? 1u : 0u, {0, 0, 0}};
		chunk(kHead, &head, sizeof(head));
		// What earlier frames left set and this one may not set again.
		if (m_shroud || m_haveShroudST) shroud(m_haveShroudST);
		shroudFold();
		target(m_target);
		return true;
	}
	void finish()
	{
		// The last of it is written by the flush: only then is it known to be whole.
		bool ok = fflush(m_file) == 0 && !ferror(m_file);
		ok = fclose(m_file) == 0 && ok;
		m_file = nullptr;
#if defined(_WIN32)
		if (ok) remove(m_path.c_str()); // rename does not replace a file there
#endif
		if (ok && rename((m_path + ".part").c_str(), m_path.c_str()) == 0) {
			m_filesWritten++;
			fprintf(stderr, "[d3d8gles] frame file: frame %u written to %s: %u draws, %u textures, %u MB%s\n", m_frame, m_path.c_str(),
			        m_draws, m_textures, (unsigned)(m_bytes >> 20), m_skipped ? " (some draws could not be recorded)" : "");
			if (m_skipped) fprintf(stderr, "[d3d8gles] frame file: %u draws left out\n", m_skipped);
		} else {
			remove((m_path + ".part").c_str());
			fprintf(stderr, "[d3d8gles] frame file: writing %s failed\n", m_path.c_str());
		}
	}
	void abandon()
	{
		if (!m_file) return;
		fclose(m_file);
		m_file = nullptr;
		remove((m_path + ".part").c_str());
	}

	// A texture's bytes, the first time this frame uses it and again whenever
	// the game has changed them since the backend last took them (both
	// backends clear `dirty` when they take the bytes, and when the texture
	// becomes a render target).
	void texture(WebGLTexture *tex)
	{
		const uint64_t id = idOf(tex);
		if (m_written.count(id) && !tex->m_gl.dirty) return;
		if (tex->m_levels.empty()) return;
		Texture header{};
		header.id = id;
		header.width = tex->m_levels[0]->m_width;
		header.height = tex->m_levels[0]->m_height;
		header.format = (uint32_t)tex->m_format;
		header.pool = (uint32_t)tex->m_pool;
		header.levels = (uint32_t)tex->m_levels.size();
		// A render target drawn in an earlier frame has its picture on the GPU
		// only. Not if the game has written its bytes since: those are newer,
		// and the backend is about to take them.
		if (m_everTargets.count(id) && !m_drawnInto.count(id) && !tex->m_gl.dirty) {
			m_real->readbackRenderTarget(tex);
			// The OpenGL ES backend leaves another framebuffer bound than its
			// draws expect when the backbuffer is the target in an XR session.
			m_real->invalidateCachedGLState();
			header.fromTarget = 1;
		}
		uint64_t bytes = sizeof(header);
		for (const WebGLSurface *level : tex->m_levels) bytes += 4 + level->m_bits.size();
		const Chunk chunkHeader{kTexture, 0, bytes};
		fwrite(&chunkHeader, sizeof(chunkHeader), 1, m_file);
		fwrite(&header, sizeof(header), 1, m_file);
		for (const WebGLSurface *level : tex->m_levels) {
			const uint32_t size = (uint32_t)level->m_bits.size();
			fwrite(&size, 4, 1, m_file);
			if (size) fwrite(level->m_bits.data(), 1, size, m_file);
		}
		m_bytes += sizeof(chunkHeader) + bytes;
		m_written.insert(id);
		m_textures++;
	}
	// What a target holds from earlier frames is part of what this frame
	// draws on, so it is written like a texture about to be sampled.
	void target(WebGLTexture *tex)
	{
		if (tex) {
			texture(tex);
			m_drawnInto.insert(idOf(tex));
		}
		const uint64_t id = idOf(tex);
		chunk(kTarget, &id, sizeof(id));
	}
	void shroud(bool withMatrix)
	{
		if (m_shroud) texture(m_shroud);
		Shroud c{};
		c.id = idOf(m_shroud);
		c.hasMatrix = withMatrix ? 1 : 0;
		memcpy(c.st, m_shroudST, sizeof(c.st));
		chunk(kShroud, &c, sizeof(c));
	}
	void shroudFold()
	{
		const uint32_t c[2] = {m_shroudFold ? 1u : 0u, 0};
		chunk(kShroudFold, c, sizeof(c));
	}
	// The device's state, if it differs from what was last written.
	void state(WebGLDevice *dev)
	{
		State &s = m_nextState;
		fillState(dev, s);
		// Both backends take the textures of stages 0 and 1 at every draw,
		// whether or not the stage's operation uses them, and no others.
		for (unsigned stage = 0; stage < 2; stage++) {
			if (WebGLTexture *tex = dev->getTexture2D(stage)) {
				texture(tex);
				s.textures[stage] = idOf(tex);
			}
		}
		if (m_shroud && m_shroudFold) texture(m_shroud); // its contents change while it stays set
		if (m_haveState && memcmp(&s, &m_lastState, sizeof(s)) == 0) return;
		chunk(kState, &s, sizeof(s));
		m_lastState = s;
		m_haveState = true;
	}
	void draw(WebGLDevice *dev, bool immediate, unsigned primType, unsigned primCount, unsigned fvf, unsigned stride,
	          const void *vertices, uint32_t vertexCount, const void *indices, uint32_t indexCount, unsigned indexSize)
	{
		state(dev);
		const Draw c{immediate ? 1u : 0u, primType, primCount, fvf, stride, vertexCount, indexCount, indexSize,
		             (uint32_t)s_gxDrawCategory, 0};
		chunk(kDraw, &c, sizeof(c), vertices, (size_t)vertexCount * stride, indices, (size_t)indexCount * indexSize);
		m_draws++;
	}

	GXPipeline *const m_real;
	const int m_every;
	const bool m_vulkan;
	int m_width = 0, m_height = 0;
	unsigned m_frame = 0;
	FILE *m_file = nullptr;
	std::string m_path, m_prefix;
	int m_sequence = 0, m_filesWritten = 0;
	bool m_warned = false;
	unsigned m_draws = 0, m_skipped = 0, m_textures = 0;
	uint64_t m_bytes = 0;
	std::unordered_set<uint64_t> m_written;     // textures in the file being written
	std::unordered_set<uint64_t> m_drawnInto;   // render targets of the frame being written
	std::unordered_set<uint64_t> m_everTargets; // textures that have been a render target at all
	std::vector<uint8_t> m_scratch;
	State m_lastState, m_nextState;
	bool m_haveState = false;
	// What stays set from one frame to the next.
	WebGLTexture *m_target = nullptr, *m_shroud = nullptr;
	float m_shroudST[4] = {0, 0, 0, 0};
	bool m_haveShroudST = false, m_shroudFold = false;
};
Recorder *Recorder::s_installed = nullptr;

// The backend, behind a recorder if recording was asked for when the process started.
static GXPipeline *wrap(GXPipeline *backend, bool vulkan)
{
	char value[96] = {0};
#if defined(__ANDROID__)
	__system_property_get("debug.gxvk.record", value); // PROP_VALUE_MAX is 92
#else
	if (const char *found = getenv("GXVK_RECORD")) snprintf(value, sizeof(value), "%s", found);
#endif
	if (!value[0]) return backend;
	const int every = atoi(value);
	fprintf(stderr, "[d3d8gles] frame file: recorder installed (%s)\n",
	        every > 0 ? "a frame is written every so many frames" : "frames are written when asked for");
	Recorder::s_installed = new Recorder(backend, every > 0 ? every : 0, vulkan);
	return Recorder::s_installed;
}

// ---- Playing -------------------------------------------------------------------

static void applyState(IDirect3DDevice8 *dev, const State &s, const std::unordered_map<uint64_t, WebGLTexture *> &textures)
{
	for (unsigned i = 0; i < 256; i++) dev->SetRenderState((D3DRENDERSTATETYPE)i, s.renderStates[i]);
	for (unsigned stage = 0; stage < 8; stage++) {
		for (unsigned i = 0; i < 33; i++) dev->SetTextureStageState(stage, (D3DTEXTURESTAGESTATETYPE)i, s.stageStates[stage][i]);
		dev->SetTransform((D3DTRANSFORMSTATETYPE)(D3DTS_TEXTURE0 + stage), (const D3DMATRIX *)s.texture[stage]);
		const auto found = textures.find(s.textures[stage]);
		dev->SetTexture(stage, found != textures.end() ? found->second : nullptr);
	}
	dev->SetTransform(D3DTS_WORLD, (const D3DMATRIX *)s.world);
	dev->SetTransform(D3DTS_VIEW, (const D3DMATRIX *)s.view);
	dev->SetTransform(D3DTS_PROJECTION, (const D3DMATRIX *)s.projection);
	D3DVIEWPORT8 vp{};
	vp.X = s.viewport[0];
	vp.Y = s.viewport[1];
	vp.Width = s.viewport[2];
	vp.Height = s.viewport[3];
	vp.MinZ = s.viewportZ[0];
	vp.MaxZ = s.viewportZ[1];
	dev->SetViewport(&vp);
	dev->SetMaterial(&s.material);
	for (unsigned i = 0; i < 8; i++) {
		dev->SetLight(i, &s.lights[i]);
		dev->LightEnable(i, s.lightEnabled[i] ? TRUE : FALSE);
	}
	dev->SetVertexShader(s.fvf);
}

// Draws the frame in `path` on `dev`. Returns how many draws it made, or -1
// if the file could not be read as a frame. The device's own state, textures,
// buffers and render target are as they were afterwards; the shroud is left
// unset (the backends do not say what it was).
static int play(IDirect3DDevice8 *device, const char *path)
{
	FILE *file = fopen(path, "rb");
	if (!file) return -1;
	WebGLDevice *dev = static_cast<WebGLDevice *>(device);
	GXPipeline *pipeline = GXPipeline::get();

	// What the caller had set, to put back.
	State before;
	fillState(dev, before);
	IDirect3DBaseTexture8 *boundBefore[8] = {};
	for (unsigned stage = 0; stage < 8; stage++) dev->GetTexture(stage, &boundBefore[stage]);
	IDirect3DVertexBuffer8 *streamBefore = nullptr;
	UINT strideBefore = 0;
	dev->GetStreamSource(0, &streamBefore, &strideBefore);
	IDirect3DIndexBuffer8 *indicesBefore = nullptr;
	UINT baseBefore = 0;
	dev->GetIndices(&indicesBefore, &baseBefore);
	IDirect3DSurface8 *targetBefore = nullptr;
	dev->GetRenderTarget(&targetBefore);
	const int categoryBefore = s_gxDrawCategory;

	fseek(file, 0, SEEK_END);
	const uint64_t fileBytes = (uint64_t)ftell(file);
	fseek(file, 0, SEEK_SET);
	uint64_t readSoFar = 0;

	std::unordered_map<uint64_t, WebGLTexture *> textures;
	std::vector<uint8_t> bytes;
	int draws = 0;
	bool ok = true, headed = false, presented = false;
	Chunk header;
	while (ok && !presented && fread(&header, sizeof(header), 1, file) == 1) {
		readSoFar += sizeof(header);
		// A chunk is never larger than what is left of the file.
		if (header.bytes > (1ull << 30) || header.bytes > fileBytes - readSoFar) {
			ok = false;
			break;
		}
		readSoFar += header.bytes;
		bytes.resize((size_t)header.bytes);
		if (header.bytes && fread(bytes.data(), 1, bytes.size(), file) != bytes.size()) {
			ok = false;
			break;
		}
		const uint8_t *at = bytes.data();
		const auto holds = [&](size_t size) { return bytes.size() >= size; };
		if (!headed) {
			ok = header.tag == kHead && holds(sizeof(Head)) && ((const Head *)at)->version == kVersion;
			headed = true;
			continue;
		}
		switch (header.tag) {
		case kTexture: {
			if (!holds(sizeof(Texture))) { ok = false; break; }
			Texture t;
			memcpy(&t, at, sizeof(t));
			if (!t.width || !t.height || t.width > 8192 || t.height > 8192 || !t.levels || t.levels > 16) { ok = false; break; }
			WebGLTexture *&slot = textures[t.id];
			// New contents for a texture already made go into the same one, as a
			// lock and unlock would; anything else is a new texture.
			if (slot && (slot->m_levels.size() != t.levels || slot->m_levels[0]->m_width != t.width ||
			             slot->m_levels[0]->m_height != t.height || (uint32_t)slot->m_format != t.format)) {
				slot->Release();
				slot = nullptr;
			}
			if (!slot) {
				IDirect3DTexture8 *made = nullptr;
				dev->CreateTexture(t.width, t.height, t.levels, 0, (D3DFORMAT)t.format, (D3DPOOL)t.pool, &made);
				slot = static_cast<WebGLTexture *>(made);
			}
			size_t offset = sizeof(Texture);
			for (uint32_t level = 0; ok && slot && level < t.levels && level < slot->m_levels.size(); level++) {
				uint32_t size = 0;
				if (!holds(offset + 4)) { ok = false; break; }
				memcpy(&size, at + offset, 4);
				offset += 4;
				if (!holds(offset + size)) { ok = false; break; }
				std::vector<BYTE> &bits = slot->m_levels[level]->m_bits;
				memcpy(bits.data(), at + offset, size < bits.size() ? size : bits.size());
				offset += size;
			}
			if (slot) slot->m_gl.dirty = true;
			break;
		}
		case kState:
			if (!holds(sizeof(State))) { ok = false; break; }
			applyState(dev, *(const State *)at, textures);
			break;
		case kDraw: {
			if (!holds(sizeof(Draw))) { ok = false; break; }
			Draw d;
			memcpy(&d, at, sizeof(d));
			// Counts that cannot be multiplied into nonsense, and all of it inside the chunk.
			if (!d.vertexCount || !d.stride || d.stride > 4096 || d.vertexCount > (1u << 26) || d.indexCount > (1u << 26) ||
			    d.primCount > (1u << 26) || (d.indexCount && d.indexSize != 2 && d.indexSize != 4)) {
				ok = false;
				break;
			}
			const size_t vertexBytes = (size_t)d.vertexCount * d.stride, indexBytes = (size_t)d.indexCount * d.indexSize;
			if (!holds(sizeof(Draw) + vertexBytes + indexBytes)) {
				ok = false;
				break;
			}
			const uint8_t *vertices = at + sizeof(Draw), *indices = vertices + vertexBytes;
			const D3DFORMAT indexFormat = d.indexSize == 4 ? D3DFMT_INDEX32 : D3DFMT_INDEX16;
			// A draw that asks for more than it brought is left out, not drawn from whatever lies beyond.
			const size_t needed = vertexCountOf(d.primType, d.primCount);
			bool sound = needed <= (d.indexCount ? d.indexCount : d.vertexCount);
			for (size_t i = 0; sound && i < d.indexCount; i++) {
				uint32_t index = 0;
				if (d.indexSize == 4) memcpy(&index, indices + i * 4, 4);
				else {
					uint16_t narrow = 0;
					memcpy(&narrow, indices + i * 2, 2);
					index = narrow;
				}
				sound = index < d.vertexCount;
			}
			if (!sound) break;
			d3d8gles_SetDrawCategory((int)d.category);
			dev->SetVertexShader(d.fvf);
			if (d.immediate) {
				if (d.indexCount)
					dev->DrawIndexedPrimitiveUP((D3DPRIMITIVETYPE)d.primType, 0, d.vertexCount, d.primCount, indices, indexFormat,
					                            vertices, d.stride);
				else dev->DrawPrimitiveUP((D3DPRIMITIVETYPE)d.primType, d.primCount, vertices, d.stride);
			} else {
				// Through buffers, as the game drew it.
				IDirect3DVertexBuffer8 *vb = nullptr;
				IDirect3DIndexBuffer8 *ib = nullptr;
				dev->CreateVertexBuffer((UINT)vertexBytes, 0, d.fvf, D3DPOOL_MANAGED, &vb);
				if (vb) memcpy(static_cast<WebGLVertexBuffer *>(vb)->m_bits.data(), vertices, vertexBytes);
				if (d.indexCount) {
					dev->CreateIndexBuffer((UINT)indexBytes, 0, indexFormat, D3DPOOL_MANAGED, &ib);
					if (ib) memcpy(static_cast<WebGLIndexBuffer *>(ib)->m_bits.data(), indices, indexBytes);
				}
				if (vb && (ib || !d.indexCount)) {
					dev->SetStreamSource(0, vb, d.stride);
					if (ib) {
						dev->SetIndices(ib, 0);
						dev->DrawIndexedPrimitive((D3DPRIMITIVETYPE)d.primType, 0, d.vertexCount, 0, d.primCount);
					} else dev->DrawPrimitive((D3DPRIMITIVETYPE)d.primType, 0, d.primCount);
				}
				dev->SetStreamSource(0, nullptr, 0);
				dev->SetIndices(nullptr, 0);
				if (vb) vb->Release();
				if (ib) ib->Release();
			}
			draws++;
			break;
		}
		case kClear: {
			if (!holds(sizeof(Clear))) { ok = false; break; }
			const Clear *c = (const Clear *)at;
			dev->Clear(0, nullptr, c->flags, c->argb, c->z, c->stencil);
			break;
		}
		case kTarget: {
			if (!holds(8)) { ok = false; break; }
			uint64_t id = 0;
			memcpy(&id, at, 8);
			const auto found = textures.find(id);
			IDirect3DSurface8 *surface = nullptr;
			if (id && found != textures.end() && found->second) found->second->GetSurfaceLevel(0, &surface);
			else dev->GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &surface);
			if (surface) {
				dev->SetRenderTarget(surface, nullptr);
				surface->Release();
			}
			break;
		}
		case kXRFrame:
			if (holds(sizeof(XRFrame))) pipeline->beginXRFrame(((const XRFrame *)at)->split != 0, ((const XRFrame *)at)->elide != 0);
			break;
		case kXRFullWorld: pipeline->requireXRFullWorld(); break;
		// A pass the backend refused when the frame was recorded did not take
		// the draws that followed, so it is not begun here either.
		case kXRUI:
			if (holds(sizeof(XRUI)) && ((const XRUI *)at)->result) pipeline->beginXRUI(((const XRUI *)at)->elide != 0);
			break;
		case kXRStereo:
			if (holds(sizeof(XRStereo)) && ((const XRStereo *)at)->result) {
				const XRStereo *c = (const XRStereo *)at;
				pipeline->beginXRStereo(c->width, c->height, c->left, c->right, c->board, c->aspect, c->camera, c->atlas != 0,
				                        c->multiview != 0);
			}
			break;
		case kXRStereoEnd: pipeline->endXRStereo(); break;
		case kXRDecorations:
			if (holds(sizeof(XRDecorations))) {
				const XRDecorations *c = (const XRDecorations *)at;
				if (holds(sizeof(*c) + (size_t)c->count * kDecorationFloats * sizeof(float)))
					pipeline->drawXRDecorations((const float *)(at + sizeof(*c)), (int)c->count);
			}
			break;
		case kXRHandShadow:
			if (holds(sizeof(XRHandShadow))) {
				const XRHandShadow *c = (const XRHandShadow *)at;
				const size_t xyz = (size_t)c->count * 3 * sizeof(float), caps = (size_t)c->capCount * 4 * sizeof(float);
				if (holds(sizeof(*c) + xyz + 2 * caps)) {
					const float *first = (const float *)(at + sizeof(*c));
					pipeline->drawXRHandShadow(first, (int)c->count, (const float *)(at + sizeof(*c) + xyz),
					                           (const float *)(at + sizeof(*c) + xyz + caps), (int)c->capCount, c->metre, c->strength);
				}
			}
			break;
		case kShroud:
			if (holds(sizeof(Shroud))) {
				const Shroud *c = (const Shroud *)at;
				const auto found = textures.find(c->id);
				pipeline->setShroudTexture(found != textures.end() ? found->second : nullptr, c->hasMatrix ? c->st : nullptr);
			}
			break;
		case kShroudFold:
			if (holds(4)) pipeline->setShroudFold(*(const uint32_t *)at != 0);
			break;
		case kPresent:
			dev->Present(nullptr, nullptr, nullptr, nullptr);
			presented = true;
			break;
		default: break; // a kind of chunk this build does not know: skipped
		}
	}
	fclose(file);

	// Nothing of the frame may stay set: its textures are about to go.
	pipeline->setShroudTexture(nullptr, nullptr);
	pipeline->setShroudFold(false);
	if (targetBefore) {
		dev->SetRenderTarget(targetBefore, nullptr);
		targetBefore->Release();
	}
	d3d8gles_SetDrawCategory(categoryBefore);
	applyState(dev, before, {});
	for (unsigned stage = 0; stage < 8; stage++) {
		dev->SetTexture(stage, boundBefore[stage]);
		if (boundBefore[stage]) boundBefore[stage]->Release();
	}
	dev->SetStreamSource(0, streamBefore, strideBefore);
	if (streamBefore) streamBefore->Release();
	dev->SetIndices(indicesBefore, baseBefore);
	if (indicesBefore) indicesBefore->Release();
	for (auto &each : textures) {
		if (each.second) each.second->Release();
	}
	return ok && headed && presented ? draws : -1;
}

} // namespace gxframe

// ---- C entry points (d3d8gles.h) ---------------------------------------------

extern "C" bool d3d8gles_RecordFrames(const char *prefix)
{
	GXPipeline::get(); // the recorder, if any, is installed with the backend
	if (!gxframe::Recorder::s_installed) return false;
	gxframe::Recorder::s_installed->recordTo(prefix);
	return true;
}
extern "C" int d3d8gles_FramesRecorded()
{
	return gxframe::Recorder::s_installed ? gxframe::Recorder::s_installed->filesWritten() : 0;
}
extern "C" bool d3d8gles_FrameFileInfo(const char *path, int *width, int *height, int *vulkan)
{
	FILE *file = path ? fopen(path, "rb") : nullptr;
	if (!file) return false;
	gxframe::Chunk chunk;
	gxframe::Head head;
	const bool ok = fread(&chunk, sizeof(chunk), 1, file) == 1 && chunk.tag == gxframe::kHead && chunk.bytes == sizeof(head) &&
	                fread(&head, sizeof(head), 1, file) == 1 && head.version == gxframe::kVersion;
	fclose(file);
	if (!ok) return false;
	if (width) *width = (int)head.width;
	if (height) *height = (int)head.height;
	if (vulkan) *vulkan = (int)head.vulkan;
	return true;
}
extern "C" int d3d8gles_ReplayFrame(IDirect3DDevice8 *device, const char *path)
{
	return device && path ? gxframe::play(device, path) : -1;
}
