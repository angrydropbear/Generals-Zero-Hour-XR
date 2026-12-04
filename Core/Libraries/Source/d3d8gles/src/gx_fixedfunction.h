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
** gx_fixedfunction.h - Direct3D 8 fixed-function state turned into a shader.
**
** GeneralsX @feature Vulkan 03/12/2026 The part of a backend that does not
** talk to a graphics API: reading the vertex format and texture-stage state
** off the device, describing the program that state needs (gxff::ProgramDesc)
** and writing its GLSL. Included into the d3d8gles.cpp translation unit after
** WebGLDevice is defined.
**
** This mirrors, rule for rule, what gles_pipeline.cpp does in parseFVF,
** getStageKey, collapseStageWithoutTexture, computeProgramKey and getProgram.
** The GLES backend still carries its own copy; until it is moved onto this
** file, a fix to one must be made in the other. The long explanations of WHY
** each rule exists (the MULTIPLYADD operand order, the stage collapse, the
** stencil masks) live in gles_pipeline.cpp and are not repeated here.
**
** The GLSL written here is the Vulkan dialect (#version 450):
**  - clip space leaves the vertex shader exactly as Direct3D defines it (Y up,
**    Z 0..w). The backend flips Y with a negative-height viewport, so there is
**    no uYFlip and no Z remap;
**  - uniforms live in two blocks and one push constant instead of loose
**    uniforms (see kSceneBlock, kObjectBlock);
**  - a sampler is declared only when a stage reads its texture, because
**    Vulkan requires every declared sampler to be bound.
*/

#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>

#include "XRStereoShader.h" // the board-edge test, shared with the GLES backend

namespace gxff {

// ---------------------------------------------------------------------------
// Vertex format
// ---------------------------------------------------------------------------

struct FVFLayout {
	bool xyzrhw = false;
	bool hasNormal = false;
	bool hasPSize = false;
	bool hasDiffuse = false;
	bool hasSpecular = false;
	int texCount = 0;
	int texSize[8] = {2, 2, 2, 2, 2, 2, 2, 2}; // floats per set
	int posOffset = 0;
	int normalOffset = -1;
	int diffuseOffset = -1;
	int specularOffset = -1;
	int texOffset[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
	int stride = 0;
};

inline bool parseFVF(unsigned fvf, FVFLayout *out)
{
	FVFLayout l;
	const unsigned pos = fvf & D3DFVF_POSITION_MASK;
	int off = 0;
	if (pos == D3DFVF_XYZ) {
		off = 12;
	} else if (pos == D3DFVF_XYZRHW) {
		l.xyzrhw = true;
		off = 16;
	} else {
		return false; // XYZB1-5 blend weights: unused by the engine's fixed-function paths
	}
	if (fvf & D3DFVF_NORMAL) {
		l.hasNormal = true;
		l.normalOffset = off;
		off += 12;
	}
	if (fvf & D3DFVF_PSIZE) {
		l.hasPSize = true;
		off += 4;
	}
	if (fvf & D3DFVF_DIFFUSE) {
		l.hasDiffuse = true;
		l.diffuseOffset = off;
		off += 4;
	}
	if (fvf & D3DFVF_SPECULAR) {
		l.hasSpecular = true;
		l.specularOffset = off;
		off += 4;
	}
	l.texCount = (fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
	if (l.texCount > 8) l.texCount = 8;
	for (int i = 0; i < l.texCount; i++) {
		const unsigned fmt = (fvf >> (16 + i * 2)) & 0x3;
		const int size = fmt == 0 ? 2 : fmt == 1 ? 3 : fmt == 2 ? 4 : 1;
		l.texSize[i] = size;
		l.texOffset[i] = off;
		off += size * 4;
	}
	l.stride = off;
	*out = l;
	return true;
}

inline unsigned primVertexCount(unsigned primType, unsigned primCount)
{
	switch (primType) {
	case D3DPT_POINTLIST: return primCount;
	case D3DPT_LINELIST: return primCount * 2;
	case D3DPT_LINESTRIP: return primCount + 1;
	case D3DPT_TRIANGLESTRIP:
	case D3DPT_TRIANGLEFAN: return primCount + 2;
	case D3DPT_TRIANGLELIST:
	default: return primCount * 3;
	}
}

inline float dwordToFloat(DWORD v)
{
	float f;
	memcpy(&f, &v, sizeof(f));
	return f;
}

inline void argbToFloats(uint32_t argb, float out[4])
{
	out[0] = ((argb >> 16) & 0xFF) / 255.0f;
	out[1] = ((argb >> 8) & 0xFF) / 255.0f;
	out[2] = (argb & 0xFF) / 255.0f;
	out[3] = ((argb >> 24) & 0xFF) / 255.0f;
}

// ---------------------------------------------------------------------------
// Texture stages
// ---------------------------------------------------------------------------

struct StageKey {
	unsigned colorOp, colorArg0, colorArg1, colorArg2;
	unsigned alphaOp, alphaArg0, alphaArg1, alphaArg2;
	unsigned tci;
	unsigned texgen; // 0 = vertex uv set, 1 = camera-space position, 2 = reflection vector, 3 = camera-space normal
	bool xform;
};

inline void getStageKey(WebGLDevice *dev, int stage, StageKey *k)
{
	// Full argument values: the low nibble selects the source, 0x10 and 0x20
	// are the COMPLEMENT and ALPHAREPLICATE modifiers.
	k->colorOp = dev->getStageState(stage, D3DTSS_COLOROP);
	k->colorArg1 = dev->getStageState(stage, D3DTSS_COLORARG1) & 0x3F;
	k->colorArg2 = dev->getStageState(stage, D3DTSS_COLORARG2) & 0x3F;
	k->alphaOp = dev->getStageState(stage, D3DTSS_ALPHAOP);
	k->alphaArg1 = dev->getStageState(stage, D3DTSS_ALPHAARG1) & 0x3F;
	k->alphaArg2 = dev->getStageState(stage, D3DTSS_ALPHAARG2) & 0x3F;
	// Direct3D's default for ARG0 is CURRENT, not what a never-set 0 decodes to.
	const DWORD rawColorArg0 = dev->getStageState(stage, D3DTSS_COLORARG0);
	const DWORD rawAlphaArg0 = dev->getStageState(stage, D3DTSS_ALPHAARG0);
	k->colorArg0 = rawColorArg0 ? (unsigned)(rawColorArg0 & 0x3F) : (unsigned)D3DTA_CURRENT;
	k->alphaArg0 = rawAlphaArg0 ? (unsigned)(rawAlphaArg0 & 0x3F) : (unsigned)D3DTA_CURRENT;
	const DWORD tciRaw = dev->getStageState(stage, D3DTSS_TEXCOORDINDEX);
	k->texgen = 0;
	switch (tciRaw & 0xFFFF0000u) {
	case 0: break;
	case D3DTSS_TCI_CAMERASPACEPOSITION: k->texgen = 1; break;
	case D3DTSS_TCI_CAMERASPACEREFLECTIONVECTOR: k->texgen = 2; break;
	case D3DTSS_TCI_CAMERASPACENORMAL: k->texgen = 3; break;
	default: {
		static bool s_warned = false;
		if (!s_warned) {
			s_warned = true;
			fprintf(stderr, "[gxff] WARN: texgen TEXCOORDINDEX flags 0x%x not implemented (stage %d)\n",
				(unsigned)tciRaw, stage);
		}
		break;
	}
	}
	k->tci = tciRaw & 0x1;
	const DWORD ttf = dev->getStageState(stage, D3DTSS_TEXTURETRANSFORMFLAGS);
	k->xform = (ttf & 0xFF) != 0; // COUNT1..4: apply the stage matrix
	// Direct3D defaults when never set: stage 0 MODULATE texture*diffuse, stage 1 DISABLE.
	if (k->colorOp == 0) k->colorOp = (stage == 0) ? D3DTOP_MODULATE : D3DTOP_DISABLE;
	if (k->alphaOp == 0) k->alphaOp = (stage == 0) ? D3DTOP_SELECTARG1 : D3DTOP_DISABLE;
	if (dev->getStageState(stage, D3DTSS_COLORARG1) == 0) k->colorArg1 = 2; // TEXTURE
	if (dev->getStageState(stage, D3DTSS_COLORARG2) == 0) k->colorArg2 = 0;
	if (dev->getStageState(stage, D3DTSS_ALPHAARG1) == 0) k->alphaArg1 = 2;
}

inline bool stageChannelReadsTexture(unsigned op, unsigned arg0, unsigned arg1, unsigned arg2)
{
	if (op == D3DTOP_DISABLE) return false;
	if (op == D3DTOP_BLENDTEXTUREALPHA) return true; // takes the texture's alpha implicitly
	auto isTex = [](unsigned a) { return (a & 0xF) == (unsigned)D3DTA_TEXTURE; };
	if (isTex(arg1) || isTex(arg2)) return true;
	if ((op == D3DTOP_MULTIPLYADD || op == D3DTOP_LERP) && isTex(arg0)) return true;
	return false;
}

// Whether the expression combinerOp() writes for this channel samples the
// texture. Stricter than stageChannelReadsTexture, which (like the GLES
// backend's collapse rule it mirrors) also counts an argument the op ignores:
// SELECTARG2 never looks at ARG1.
inline bool channelReadsSource(unsigned op, unsigned arg0, unsigned arg1, unsigned arg2, unsigned source)
{
	auto is = [source](unsigned a) { return (a & 0xF) == source; };
	switch (op) {
	case D3DTOP_DISABLE: return false;
	case D3DTOP_SELECTARG1: return is(arg1);
	case D3DTOP_SELECTARG2: return is(arg2);
	case D3DTOP_MULTIPLYADD:
	case D3DTOP_LERP: return is(arg0) || is(arg1) || is(arg2);
	default: return is(arg1) || is(arg2);
	}
}
inline bool channelSamplesTexture(unsigned op, unsigned arg0, unsigned arg1, unsigned arg2)
{
	return op == D3DTOP_BLENDTEXTUREALPHA || channelReadsSource(op, arg0, arg1, arg2, D3DTA_TEXTURE);
}

// A stage with no texture bound still runs; only the channels that read the
// missing texture collapse.
inline void collapseStageWithoutTexture(StageKey *k, int stage)
{
	if (stageChannelReadsTexture(k->colorOp, k->colorArg0, k->colorArg1, k->colorArg2)) {
		if (stage == 0) {
			k->colorOp = D3DTOP_SELECTARG2;
			k->colorArg2 = 0; // DIFFUSE
		} else {
			k->colorOp = D3DTOP_DISABLE;
		}
	}
	if (stageChannelReadsTexture(k->alphaOp, k->alphaArg0, k->alphaArg1, k->alphaArg2)) {
		if (stage == 0) {
			k->alphaOp = D3DTOP_SELECTARG2;
			k->alphaArg2 = 0;
		} else {
			k->alphaOp = D3DTOP_DISABLE;
		}
	}
}

// ---------------------------------------------------------------------------
// Program description
// ---------------------------------------------------------------------------

// Everything the generated shader pair depends on, and nothing else. Two draws
// with equal keys use the same shaders.
struct ProgramDesc {
	FVFLayout layout;
	int texIn = 0;             // vertex texcoord sets the shader takes in (0..2)
	bool lighting = false;
	bool diffFromVertex = false, ambFromVertex = false, emisFromVertex = false;
	bool fog = false;
	bool shroud = false;       // shroud folded into this draw
	bool uiLayer = false;      // a second colour output: the UI alone (XR split)
	// The same draw again for the two eyes of the stereo world pass (0: not
	// that). 1: world geometry, placed by each eye's matrix and cut off at the
	// edges of the board. 2: drawn exactly as on screen (the shadow fill).
	// 3: placed by each eye's matrix, not cut off (shadow volumes: cutting one
	// face would unbalance the stencil count).
	int stereo = 0;
	// stereo 1 on the tabletop: the board's edges cut the triangles themselves
	// (clip planes written by the vertex shader), where otherwise every pixel
	// beyond an edge is rasterised, shaded and then thrown away. The picture
	// is the same; the GPU is spared what lies off the board, and a shader
	// without `discard` lets it reject hidden pixels before shading them.
	bool stereoClip = false;
	bool stereoOpaque = false;    // alpha is coverage: an opaque draw writes 1
	bool stereoViewSpace = false; // positions arrive in view space (particles): back to the world first
	bool alphaTest = false;
	unsigned alphaFunc = D3DCMP_ALWAYS;
	StageKey stage[2];
	int stagesUsed = 0;
	bool stageReadsTexture[2] = {false, false}; // the sampler exists and must be bound
	bool readsSpecular = false;                  // some stage takes D3DTA_SPECULAR
	uint64_t key = 0;
};

inline void keyProgram(ProgramDesc *desc);

inline bool describeProgram(WebGLDevice *dev, unsigned fvf, bool shroudFold, ProgramDesc *out, bool uiLayer = false)
{
	ProgramDesc d;
	if (!parseFVF(fvf, &d.layout)) return false;
	const FVFLayout &l = d.layout;
	d.texIn = l.texCount > 2 ? 2 : l.texCount;
	d.lighting = dev->getRenderState(D3DRS_LIGHTING) != 0 && l.hasNormal && !l.xyzrhw;
	// Material colour sources (D3DMCS_COLOR1 == 1 means "from the vertex").
	const bool cv = d.lighting && dev->getRenderState(D3DRS_COLORVERTEX) != 0 && l.hasDiffuse;
	d.diffFromVertex = cv && dev->getRenderState(D3DRS_DIFFUSEMATERIALSOURCE) == 1;
	d.ambFromVertex = cv && dev->getRenderState(D3DRS_AMBIENTMATERIALSOURCE) == 1;
	d.emisFromVertex = cv && dev->getRenderState(D3DRS_EMISSIVEMATERIALSOURCE) == 1;
	d.fog = dev->getRenderState(D3DRS_FOGENABLE) != 0 && !l.xyzrhw;
	d.shroud = shroudFold && !l.xyzrhw;
	d.uiLayer = uiLayer;
	d.alphaTest = dev->getRenderState(D3DRS_ALPHATESTENABLE) != 0;
	const unsigned func = dev->getRenderState(D3DRS_ALPHAFUNC);
	d.alphaFunc = d.alphaTest ? (func ? func : (unsigned)D3DCMP_ALWAYS) : (unsigned)D3DCMP_ALWAYS;

	for (int s = 0; s < 2; s++) {
		StageKey &sk = d.stage[s];
		getStageKey(dev, s, &sk);
		if (!dev->getTexture2D(s)) collapseStageWithoutTexture(&sk, s);
		if (sk.colorOp != D3DTOP_DISABLE) d.stagesUsed = s + 1;
	}
	for (int s = 0; s < d.stagesUsed; s++) {
		const StageKey &sk = d.stage[s];
		d.stageReadsTexture[s] = dev->getTexture2D(s) != nullptr &&
			(channelSamplesTexture(sk.colorOp, sk.colorArg0, sk.colorArg1, sk.colorArg2) ||
			 channelSamplesTexture(sk.alphaOp, sk.alphaArg0, sk.alphaArg1, sk.alphaArg2));
		d.readsSpecular = d.readsSpecular ||
			channelReadsSource(sk.colorOp, sk.colorArg0, sk.colorArg1, sk.colorArg2, D3DTA_SPECULAR) ||
			channelReadsSource(sk.alphaOp, sk.alphaArg0, sk.alphaArg1, sk.alphaArg2, D3DTA_SPECULAR);
	}

	keyProgram(&d);
	*out = d;
	return true;
}

// Sets desc->key from every field the shader text depends on (FNV-1a). Call
// it again after changing any of them.
inline void keyProgram(ProgramDesc *desc)
{
	ProgramDesc &d = *desc;
	const FVFLayout &l = d.layout;
	uint64_t key = 0xcbf29ce484222325ull;
	auto put = [&](uint64_t v) {
		key ^= v + 0x9E37;
		key *= 0x100000001b3ull;
	};
	put(l.xyzrhw);
	put(l.hasNormal);
	put(l.hasDiffuse);
	put(l.hasSpecular);
	put((uint64_t)d.texIn);
	put(d.lighting);
	put(d.diffFromVertex);
	put(d.ambFromVertex);
	put(d.emisFromVertex);
	put(d.fog);
	put(d.shroud);
	put(d.uiLayer);
	put((uint64_t)d.stereo);
	put(d.stereoClip);
	put(d.stereoOpaque);
	put(d.stereoViewSpace);
	put(d.alphaTest);
	put(d.alphaFunc);
	put((uint64_t)d.stagesUsed);
	for (int s = 0; s < 2; s++) {
		const StageKey &sk = d.stage[s];
		put(sk.colorOp);
		put(sk.colorArg0);
		put(sk.colorArg1);
		put(sk.colorArg2);
		put(sk.alphaOp);
		put(sk.alphaArg0);
		put(sk.alphaArg1);
		put(sk.alphaArg2);
		put(sk.tci);
		put(sk.texgen);
		put(sk.xform);
	}
	d.key = key;
}

// ---------------------------------------------------------------------------
// Uniform blocks (the Vulkan dialect's interface; CPU mirrors below)
// ---------------------------------------------------------------------------

// Changes every draw: a push constant, visible to the vertex stage.
static const char *const kDrawBlock =
	"layout(push_constant) uniform DrawBlock {\n"
	"  mat4 uWorld;\n"
	"  vec4 uShroudST;\n" // scale xy, offset zw (read only when the shroud is folded in)
	"};\n";
struct DrawBlock {
	float world[16];
	float shroudST[4];
};

// Changes a few times per frame: camera, viewport, fog.
static const char *const kSceneBlock =
	"layout(std140, set=0, binding=0) uniform SceneBlock {\n"
	"  mat4 uView;\n"
	"  mat4 uProj;\n"
	"  vec4 uViewportPos;\n" // x, y, w, h
	"  vec4 uFogColor;\n"
	"  vec2 uFogParams;\n"   // start, end
	"};\n";

// Changes per material or per object: texture matrices, material, lights.
static const char *const kObjectBlock =
	"layout(std140, set=0, binding=1) uniform ObjectBlock {\n"
	"  mat4 uTexMat0;\n"
	"  mat4 uTexMat1;\n"
	"  vec4 uTFactor;\n"
	"  vec4 uMatDiffuse;\n"
	"  vec4 uMatAmbient;\n"
	"  vec4 uMatEmissive;\n"
	"  vec4 uGlobalAmbient;\n"
	"  vec3 uLightDir[4];\n"
	"  vec3 uLightPos[4];\n"
	"  vec4 uLightDiffuse[4];\n"
	"  vec4 uLightAmbient[4];\n"
	"  vec4 uLightAtten[4];\n" // range, a0, a1, a2
	"  ivec4 uLightType;\n"    // 1 = point, 0 = directional
	"  int uNumLights;\n"
	"  float uAlphaRef;\n"
	"};\n";

// Set once per stereo world pass: where each eye is, and where the board is.
// The eye matrices are the XR host's, in OpenGL's clip space (depth -w..w).
static const char *const kStereoBlock =
	"layout(std140, set=0, binding=2) uniform StereoBlock {\n"
	"  mat4 uXrEyes[2];\n"
	"  mat4 uXrBoard;\n"   // world to board-local: x, y across the board (its width is 1), z up
	"  mat4 uXrCamera;\n"  // the head-centred camera, for draws that arrive in view space
	"  float uXrAspect;\n" // board depth over width; negative: the observer's horizon radius
	"};\n";
struct StereoBlock {
	float eyes[2][16];
	float board[16];
	float camera[16];
	float aspect;
	float pad[3];
};
static_assert(sizeof(StereoBlock) == 272, "StereoBlock must match its std140 layout");

// std140 mirrors of the two blocks. vec3 arrays have a 16-byte stride.
struct SceneBlock {
	float view[16];
	float proj[16];
	float viewportPos[4];
	float fogColor[4];
	float fogParams[2];
	float pad[2];
};
struct ObjectBlock {
	float texMat0[16];
	float texMat1[16];
	float tFactor[4];
	float matDiffuse[4];
	float matAmbient[4];
	float matEmissive[4];
	float globalAmbient[4];
	float lightDir[4][4];
	float lightPos[4][4];
	float lightDiffuse[4][4];
	float lightAmbient[4][4];
	float lightAtten[4][4];
	int32_t lightType[4];
	int32_t numLights;
	float alphaRef;
	float pad[2];
};
static_assert(sizeof(SceneBlock) == 176, "SceneBlock must match its std140 layout");
static_assert(sizeof(ObjectBlock) == 560, "ObjectBlock must match its std140 layout");
static_assert(offsetof(ObjectBlock, lightDir) == 208 && offsetof(ObjectBlock, lightType) == 528,
	"ObjectBlock must match its std140 layout");

// Vertex attribute and varying locations.
enum { kLocPos = 0, kLocNormal = 1, kLocColor0 = 2, kLocColor1 = 3, kLocUV0 = 4 };
// Sampler bindings in set 1.
enum { kBindTex0 = 0, kBindTex1 = 1, kBindShroud = 2 };

// ---------------------------------------------------------------------------
// Combiner
// ---------------------------------------------------------------------------

// Selector (arg & 0xF): 0 DIFFUSE, 1 CURRENT, 2 TEXTURE, 3 TFACTOR, 4 SPECULAR.
inline std::string combinerArg(unsigned arg, const char *texExpr)
{
	const char *base;
	switch (arg & 0xF) {
	case 0: base = "vCol"; break;
	case 1: base = "cur"; break;
	case 2: base = texExpr; break;
	case 3: base = "uTFactor"; break;
	case 4: base = "vSpec"; break;
	default: base = "vCol"; break;
	}
	std::string e = base;
	if (arg & 0x20) e = "vec4(" + e + ".a)";       // ALPHAREPLICATE first
	if (arg & 0x10) e = "(vec4(1.0) - " + e + ")"; // then COMPLEMENT
	return e;
}

inline std::string combinerOp(unsigned op, const std::string &a0, const std::string &a1,
                              const std::string &a2, const char *texAlphaExpr)
{
	const char *A0 = a0.c_str(), *A1 = a1.c_str(), *A2 = a2.c_str();
	char buf[768];
	switch (op) {
	case D3DTOP_SELECTARG1: return a1;
	case D3DTOP_SELECTARG2: return a2;
	case D3DTOP_MODULATE: snprintf(buf, sizeof(buf), "(%s * %s)", A1, A2); break;
	case D3DTOP_MODULATE2X: snprintf(buf, sizeof(buf), "min((%s * %s) * 2.0, vec4(1.0))", A1, A2); break;
	case D3DTOP_MODULATE4X: snprintf(buf, sizeof(buf), "min((%s * %s) * 4.0, vec4(1.0))", A1, A2); break;
	case D3DTOP_ADD: snprintf(buf, sizeof(buf), "min(%s + %s, vec4(1.0))", A1, A2); break;
	case D3DTOP_ADDSIGNED: snprintf(buf, sizeof(buf), "clamp(%s + %s - 0.5, 0.0, 1.0)", A1, A2); break;
	case D3DTOP_ADDSIGNED2X: snprintf(buf, sizeof(buf), "clamp((%s + %s - 0.5) * 2.0, 0.0, 1.0)", A1, A2); break;
	case D3DTOP_SUBTRACT: snprintf(buf, sizeof(buf), "max(%s - %s, vec4(0.0))", A1, A2); break;
	case D3DTOP_ADDSMOOTH: snprintf(buf, sizeof(buf), "(%s + %s - %s * %s)", A1, A2, A1, A2); break;
	case D3DTOP_BLENDTEXTUREALPHA: snprintf(buf, sizeof(buf), "mix(%s, %s, %s)", A2, A1, texAlphaExpr); break;
	case D3DTOP_BLENDDIFFUSEALPHA: snprintf(buf, sizeof(buf), "mix(%s, %s, vCol.a)", A2, A1); break;
	case D3DTOP_BLENDCURRENTALPHA: snprintf(buf, sizeof(buf), "mix(%s, %s, cur.a)", A2, A1); break;
	case D3DTOP_BLENDFACTORALPHA: snprintf(buf, sizeof(buf), "mix(%s, %s, uTFactor.a)", A2, A1); break;
	case D3DTOP_DOTPRODUCT3:
		snprintf(buf, sizeof(buf), "vec4(vec3(clamp(dot(%s.rgb - 0.5, %s.rgb - 0.5) * 4.0, 0.0, 1.0)), 1.0)", A1, A2);
		break;
	// Direct3D: result = Arg0 + Arg1 * Arg2 (ARG0 is the addend), saturated.
	case D3DTOP_MULTIPLYADD:
		snprintf(buf, sizeof(buf), "clamp(%s + %s * %s, vec4(0.0), vec4(1.0))", A0, A1, A2);
		break;
	// Direct3D: result = Arg1 * Arg0 + Arg2 * (1 - Arg0).
	case D3DTOP_LERP: snprintf(buf, sizeof(buf), "mix(%s, %s, %s)", A2, A1, A0); break;
	default:
		// DISABLE reaches here for a disabled stage 0 below an enabled stage 1:
		// a known, harmless shape. Anything else is a gap worth hearing about.
		if (op != D3DTOP_DISABLE) {
			static unsigned s_warned = 0;
			if (op < 32 && !(s_warned & (1u << op))) {
				s_warned |= 1u << op;
				fprintf(stderr, "[gxff] WARN: texture stage op %u not implemented, approximating as MODULATE\n", op);
			}
		}
		snprintf(buf, sizeof(buf), "(%s * %s)", A1, A2);
		break;
	}
	return buf;
}

// ---------------------------------------------------------------------------
// Shader text
// ---------------------------------------------------------------------------

inline void generateShaders(const ProgramDesc &d, std::string *vertex, std::string *fragment)
{
	const FVFLayout &l = d.layout;
	const StageKey *st = d.stage;
	char b[640];

	// Varyings, shared by both stages with the direction swapped in. Only what
	// the fragment shader reads is passed (the GLES backend passes all five).
	auto varyings = [&](const char *dir) {
		std::string v;
		auto add = [&](bool wanted, int location, const char *type, const char *name) {
			if (!wanted) return;
			snprintf(b, sizeof(b), "layout(location=%d) %s %s %s;\n", location, dir, type, name);
			v += b;
		};
		add(true, 0, "vec4", "vCol");
		add(d.readsSpecular, 1, "vec4", "vSpec");
		add(d.stageReadsTexture[0], 2, "vec2", "vUV0");
		add(d.stageReadsTexture[1], 3, "vec2", "vUV1");
		add(d.fog, 4, "float", "vFogDepth");
		add(d.shroud, 5, "highp vec2", "vShroudUV");
		add(d.stereo == 1 && !d.stereoClip, 6, "highp vec3", "vXrBoard");
		return v;
	};

	// ---------------- vertex shader ----------------
	std::string vs;
	const bool eyes = (d.stereo == 1 || d.stereo == 3) && !l.xyzrhw;
	vs += "#version 450\n";
	if (eyes) vs += "#extension GL_EXT_multiview : require\n";
	vs += "precision highp float;\n";
	vs += l.xyzrhw ? "layout(location=0) in vec4 aPos;\n" : "layout(location=0) in vec3 aPos;\n";
	if (l.hasNormal) vs += "layout(location=1) in vec3 aNormal;\n";
	if (l.hasDiffuse) vs += "layout(location=2) in vec4 aColor0;\n";
	if (l.hasSpecular) vs += "layout(location=3) in vec4 aColor1;\n";
	for (int i = 0; i < d.texIn; i++) {
		snprintf(b, sizeof(b), "layout(location=%d) in vec4 aUV%d;\n", kLocUV0 + i, i);
		vs += b;
	}
	vs += kDrawBlock;
	vs += kSceneBlock;
	vs += kObjectBlock;
	if (eyes) vs += kStereoBlock;
	vs += varyings("out");
	vs += "void main() {\n";
	if (l.xyzrhw) {
		// Pre-transformed screen coordinates. The half-pixel term matches the
		// GLES backend exactly.
		vs += "  vec4 vpos = vec4(0.0);\n";
		vs += "  float nx = ((aPos.x - uViewportPos.x - 0.5) / uViewportPos.z) * 2.0 - 1.0;\n";
		vs += "  float ny = 1.0 - ((aPos.y - uViewportPos.y - 0.5) / uViewportPos.w) * 2.0;\n";
		vs += "  gl_Position = vec4(nx, ny, aPos.z, 1.0);\n";
	} else {
		vs += "  vec4 wpos = uWorld * vec4(aPos, 1.0);\n";
		vs += "  vec4 vpos = uView * wpos;\n";
		vs += "  gl_Position = uProj * vpos;\n";
		if (d.fog) vs += "  vFogDepth = -vpos.z;\n";
		if (d.shroud) vs += "  vShroudUV = (wpos.xy + uShroudST.zw) * uShroudST.xy;\n";
		if (eyes) {
			// Fog, shroud and lighting stay the central camera's, as above:
			// only where the vertex lands differs per eye.
			vs += d.stereoViewSpace ? "  vec4 xp = uXrCamera * wpos;\n" : "  vec4 xp = wpos;\n";
			vs += "  gl_Position = uXrEyes[gl_ViewIndex] * xp;\n";
			vs += "  gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5;\n"; // OpenGL's depth range to Vulkan's
			if (d.stereo == 1 && d.stereoClip) {
				// The six faces of the board's box, as in GX_XR_STEREO_FRAGMENT_BODY:
				// a distance below zero is beyond that face.
				vs += "  vec3 xb = (uXrBoard * xp).xyz;\n";
				vs += "  gl_ClipDistance[0] = 0.5 - xb.x;\n  gl_ClipDistance[1] = 0.5 + xb.x;\n";
				vs += "  gl_ClipDistance[2] = uXrAspect * 0.5 - xb.y;\n  gl_ClipDistance[3] = uXrAspect * 0.5 + xb.y;\n";
				vs += "  gl_ClipDistance[4] = xb.z + 0.15;\n";
				vs += "  gl_ClipDistance[5] = " GX_XR_BOARD_CEILING_GLSL("uXrBoard") " - xb.z;\n";
			} else if (d.stereo == 1) vs += "  vXrBoard = (uXrBoard * xp).xyz;\n";
		}
	}
	// Diffuse colour: lighting / vertex colour (stored BGRA) / white.
	if (d.lighting) {
		vs += "  vec3 wnrm = normalize(mat3(uWorld) * aNormal);\n";
		vs += d.diffFromVertex ? "  vec4 matDiff = aColor0.zyxw;\n" : "  vec4 matDiff = uMatDiffuse;\n";
		vs += d.ambFromVertex ? "  vec3 matAmb = aColor0.zyx;\n" : "  vec3 matAmb = uMatAmbient.rgb;\n";
		vs += d.emisFromVertex ? "  vec3 matEmis = aColor0.zyx;\n" : "  vec3 matEmis = uMatEmissive.rgb;\n";
		vs += "  vec3 accum = matEmis + uGlobalAmbient.rgb * matAmb;\n";
		vs += "  for (int i = 0; i < uNumLights; i++) {\n";
		vs += "    vec3 L; float atten = 1.0;\n";
		vs += "    if (uLightType[i] == 1) {\n"; // point
		vs += "      vec3 d = uLightPos[i] - wpos.xyz; float dist = length(d);\n";
		vs += "      if (dist > uLightAtten[i].x) { continue; }\n";
		vs += "      L = d / max(dist, 0.0001);\n";
		vs += "      atten = 1.0 / (uLightAtten[i].y + uLightAtten[i].z * dist + uLightAtten[i].w * dist * dist);\n";
		vs += "    } else { L = -uLightDir[i]; }\n";
		vs += "    float ndl = max(dot(wnrm, L), 0.0);\n";
		vs += "    accum += uLightAmbient[i].rgb * matAmb * atten;\n";
		vs += "    accum += uLightDiffuse[i].rgb * matDiff.rgb * ndl * atten;\n";
		vs += "  }\n";
		vs += "  vCol = vec4(clamp(accum, 0.0, 1.0), matDiff.a);\n";
	} else if (l.hasDiffuse) {
		vs += "  vCol = aColor0.zyxw;\n";
	} else {
		vs += "  vCol = vec4(1.0);\n";
	}
	if (d.readsSpecular) vs += l.hasSpecular ? "  vSpec = aColor1.zyxw;\n" : "  vSpec = vec4(0.0);\n";

	// Per-stage texture coordinates: a vertex set or a generated one, then the
	// stage matrix if asked for.
	for (int s = 0; s < 2; s++) {
		if (!d.stageReadsTexture[s]) continue;
		const int tci = (int)st[s].tci < d.texIn ? (int)st[s].tci : 0;
		if (st[s].texgen == 1 && !l.xyzrhw) {
			snprintf(b, sizeof(b), "  vUV%d = (uTexMat%d * vec4(vpos.xyz, 1.0)).xy;\n", s, s);
		} else if (st[s].texgen == 2 && !l.xyzrhw && l.hasNormal) {
			snprintf(b, sizeof(b),
				"  vUV%d = (uTexMat%d * vec4(reflect(normalize(vpos.xyz), "
				"normalize(mat3(uView) * mat3(uWorld) * aNormal)), 1.0)).xy;\n", s, s);
		} else if (st[s].texgen == 3 && !l.xyzrhw && l.hasNormal) {
			snprintf(b, sizeof(b),
				"  vUV%d = (uTexMat%d * vec4(normalize(mat3(uView) * mat3(uWorld) * aNormal), 1.0)).xy;\n", s, s);
		} else if (d.texIn == 0) {
			snprintf(b, sizeof(b), "  vUV%d = vec2(0.0);\n", s);
		} else if (st[s].xform) {
			snprintf(b, sizeof(b), "  vUV%d = (uTexMat%d * vec4(aUV%d.xy, 0.0, 1.0)).xy;\n", s, s, tci);
		} else {
			snprintf(b, sizeof(b), "  vUV%d = aUV%d.xy;\n", s, tci);
		}
		vs += b;
	}
	vs += "}\n";

	// ---------------- fragment shader ----------------
	std::string fs;
	fs += "#version 450\nprecision mediump float;\n";
	fs += kSceneBlock;
	fs += kObjectBlock;
	for (int s = 0; s < d.stagesUsed; s++) {
		if (!d.stageReadsTexture[s]) continue;
		snprintf(b, sizeof(b), "layout(set=1, binding=%d) uniform sampler2D uTex%d;\n", kBindTex0 + s, s);
		fs += b;
	}
	if (d.shroud) {
		snprintf(b, sizeof(b), "layout(set=1, binding=%d) uniform sampler2D uShroudTex;\n", kBindShroud);
		fs += b;
	}
	const bool edgesPerPixel = d.stereo == 1 && !d.stereoClip;
	if (edgesPerPixel) fs += kStereoBlock;
	fs += varyings("in");
	fs += "layout(location=0) out vec4 fragColor;\n";
	if (d.uiLayer) fs += "layout(location=1) out vec4 xrUI;\n";
	// The board's edges, in the very words the GLES backend uses.
	if (edgesPerPixel) fs += "const int uXrActive = 1;\n";
	fs += "void main() {\n";
	if (edgesPerPixel) fs += GX_XR_STEREO_FRAGMENT_BODY;
	fs += "  vec4 cur = vCol;\n";
	for (int s = 0; s < d.stagesUsed; s++) {
		char texv[32], texa[32];
		snprintf(texv, sizeof(texv), "tex%d", s);
		snprintf(texa, sizeof(texa), "tex%d.a", s);
		if (d.stageReadsTexture[s]) {
			snprintf(b, sizeof(b), "  vec4 tex%d = texture(uTex%d, vUV%d);\n", s, s, s);
			fs += b;
		}
		const std::string c0 = combinerArg(st[s].colorArg0, texv);
		const std::string c1 = combinerArg(st[s].colorArg1, texv);
		const std::string c2 = combinerArg(st[s].colorArg2, texv);
		const std::string a0 = combinerArg(st[s].alphaArg0, texv);
		const std::string a1 = combinerArg(st[s].alphaArg1, texv);
		const std::string a2 = combinerArg(st[s].alphaArg2, texv);
		const std::string colorExpr = combinerOp(st[s].colorOp, c0, c1, c2, texa);
		const std::string alphaExpr =
			st[s].alphaOp == D3DTOP_DISABLE ? "cur" : combinerOp(st[s].alphaOp, a0, a1, a2, texa);
		fs += "  cur = vec4((" + colorExpr + ").rgb, (" + alphaExpr + ").a);\n";
	}
	if (d.alphaTest) {
		const char *discardIf = nullptr;
		switch (d.alphaFunc) {
		case D3DCMP_NEVER: discardIf = "true"; break;
		case D3DCMP_LESS: discardIf = "cur.a >= uAlphaRef"; break;
		case D3DCMP_EQUAL: discardIf = "cur.a != uAlphaRef"; break;
		case D3DCMP_LESSEQUAL: discardIf = "cur.a > uAlphaRef"; break;
		case D3DCMP_GREATER: discardIf = "cur.a <= uAlphaRef"; break;
		case D3DCMP_NOTEQUAL: discardIf = "cur.a == uAlphaRef"; break;
		case D3DCMP_GREATEREQUAL: discardIf = "cur.a < uAlphaRef"; break;
		default: break; // ALWAYS
		}
		if (discardIf) fs += std::string("  if (") + discardIf + ") discard;\n";
	}
	if (d.fog) {
		fs += "  float f = clamp((uFogParams.y - vFogDepth) / max(uFogParams.y - uFogParams.x, 0.0001), 0.0, 1.0);\n";
		fs += "  cur.rgb = mix(uFogColor.rgb, cur.rgb, f);\n";
	}
	// The original second pass multiplied the finished pixel by the shroud texel.
	if (d.shroud) fs += "  cur.rgb *= texture(uShroudTex, vShroudUV).rgb;\n";
	// In an eye image alpha says "the game drew here", whatever the material's alpha.
	if (d.stereo && d.stereoOpaque) fs += "  cur.a = 1.0;\n";
	fs += "  fragColor = cur;\n";
	if (d.uiLayer) fs += "  xrUI = cur;\n"; // the same pixel, on a transparent background
	fs += "}\n";

	*vertex = vs;
	*fragment = fs;
}

} // namespace gxff
