// GeneralsX @feature Vulkan 04/12/2026 The XR host's own drawing when the game
// runs on the native Vulkan backend: the same quads, panels and hands as the
// OpenGL ES path in XrHello.cpp, drawn through gxvk_host.h into the images of
// a Vulkan OpenXR session.
//
// The shaders here are the Vulkan versions of the OpenGL ES ones in
// XrHello.cpp, XrDiorama.h and XrHandRender.h, kept line for line; a change
// to one belongs in the other. This header uses nothing of OpenXR or OpenGL,
// so the desktop rig (scripts/qa/vk-rig-test.cpp) compiles and draws with the
// very same text.
#pragma once
#include "gxvk_host.h"
#include "XrColor.h"
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

// The one push-constant block every host program declares. What uA, uB and uI
// mean is up to each program.
struct XrVkConstants {
	float mvp[16];
	float a[4];
	float b[4];
	int32_t i[4];
};

#define XR_VK_CONSTANTS_GLSL \
	"layout(push_constant) uniform Host {\n" \
	"  mat4 uMVP;\n" \
	"  vec4 uA;\n" \
	"  vec4 uB;\n" \
	"  ivec4 uI;\n" \
	"};\n"
// The host's matrices are OpenGL's: depth -w..w becomes Vulkan's 0..w.
#define XR_VK_CLIP_GLSL "  gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5;\n"

// kVertShader / kFragShader: the fallback triangle.
static const char *const kXrVkTriangleVert =
	"#version 450\n"
	XR_VK_CONSTANTS_GLSL
	"layout(location=0) in vec3 aPos;\n"
	"layout(location=0) out vec3 vColor;\n"
	"void main() {\n"
	"  gl_Position = uMVP * vec4(aPos, 1.0);\n"
	"  vColor = vec3(aPos.x + 0.5, aPos.y + 0.5, 0.6);\n"
	XR_VK_CLIP_GLSL
	"}\n";
static const char *const kXrVkTriangleFrag =
	"#version 450\n"
	"layout(location=0) in vec3 vColor;\n"
	"layout(location=0) out vec4 oColor;\n"
	"void main() { oColor = vec4(vColor, 1.0); }\n";

// kQuadVertShader.
static const char *const kXrVkQuadVert =
	"#version 450\n"
	XR_VK_CONSTANTS_GLSL
	"layout(location=0) in vec3 aPos;\n"
	"layout(location=1) in vec2 aUV;\n"
	"layout(location=0) out vec2 vUV;\n"
	"void main() {\n"
	"  gl_Position = uMVP * vec4(aPos, 1.0);\n"
	"  vUV = aUV;\n"
	XR_VK_CLIP_GLSL
	"}\n";

// kQuadFragShader, in three builds chosen by XR_VK_QUAD: a Vulkan draw must
// have every texture its shader names, so the layers that sample nothing
// (outlines, ray, cursor, veil) get a build without one, and the stereo
// array a build of its own.
//   0  no texture: layers 4, 5, 7, 8, 9, 10
//   1  a 2D texture
//   2  the two-layer stereo image, layer uArrayEye
// uI.z != 0: the texture is one of the game's images, whose row 0 is the top
// of the picture; OpenGL's is the bottom, which is what the UVs assume.
static const char *const kXrVkQuadFragBody =
	XR_VK_CONSTANTS_GLSL
	"#define uPointer uA\n" // u, v, visible, pressed
	"#define uUVRect uB\n"
	"#define uLayer uI.x\n"
	"#define uArrayEye uI.y\n"
	"#if XR_VK_QUAD == 1\n"
	"layout(set=0, binding=0) uniform sampler2D uTex;\n"
	"#elif XR_VK_QUAD == 2\n"
	"layout(set=0, binding=0) uniform sampler2DArray uStereoArray;\n"
	"#endif\n"
	"layout(location=0) in vec2 vUV;\n"
	"layout(location=0) out vec4 oColor;\n"
	XR_DISPLAY_TO_LINEAR_GLSL
	"void main() {\n"
	"  if (uLayer == 7 || uLayer == 8 || uLayer == 9) {\n"
	"    vec2 edge=min(vUV,1.0-vUV);\n"
	"    if(edge.x>uPointer.x && edge.y>uPointer.y) discard;\n"
	"    vec3 color=uLayer==8 ? vec3(0.15,0.95,1.0):uLayer==9 ? vec3(1.0,0.2,0.15):vec3(1.0,166.0/255.0,31.0/255.0);\n"
	"    oColor=vec4(xrDisplayToLinear(color),1.0); return;\n"
	"  }\n"
	"  if (uLayer == 4 || uLayer == 5) {\n"
	"    float r=length(vUV-vec2(0.5)); if(uLayer==4 && (r>0.48 || (r<0.32 && r>0.10))) discard;\n"
	"    vec3 rayColor=mix(vec3(0.55),vec3(0.15,0.95,1.0),uPointer.z);\n"
	"    oColor=vec4(xrDisplayToLinear(mix(rayColor,vec3(1.0,0.65,0.12),uPointer.w)),1.0); return;\n"
	"  }\n"
	"  if (uLayer == 10) { oColor=vec4(0.0,0.0,0.0,uPointer.x); return; }\n"
	"#if XR_VK_QUAD == 0\n"
	"  discard;\n"
	"#else\n"
	"#if XR_VK_QUAD == 2\n"
	"  vec2 texSize = vec2(textureSize(uStereoArray,0).xy);\n"
	"#else\n"
	"  vec2 texSize = vec2(textureSize(uTex,0));\n"
	"#endif\n"
	"  vec2 size = texSize*uUVRect.zw;\n"
	"  vec2 uv = uUVRect.xy+vUV*uUVRect.zw;\n"
	"  if(uLayer==3) { vec2 halfTexel=.5/texSize;\n"
	"    uv=clamp(uv,uUVRect.xy+halfTexel,uUVRect.xy+uUVRect.zw-halfTexel); }\n"
	"  if(uI.z!=0) uv.y=1.0-uv.y;\n"
	"#if XR_VK_QUAD == 2\n"
	"  vec4 sampleColor = texture(uStereoArray,vec3(uv,float(uArrayEye)));\n"
	"#else\n"
	"  vec4 sampleColor = texture(uTex, uv, uLayer==6 ? -0.75:0.0);\n"
	"#endif\n"
	"  vec3 color = sampleColor.rgb;\n"
	"  float alpha=1.0;\n"
	"  if (uLayer == 2 || uLayer == 3) {\n"
	"    alpha=sampleColor.a;\n"
	"    if (alpha < 0.001) discard;\n"
	"    color/=alpha;\n"
	"  }\n"
	"  if (uLayer == 6) { alpha=sampleColor.a; if(alpha<0.001) discard; }\n"
	"  if (uLayer == 1) color += vec3(0.025,0.035,0.045)*(1.0-sampleColor.a);\n"
	"  vec2 edge = min(vUV, 1.0-vUV) * size;\n"
	"  if (uLayer < 2 && min(edge.x, edge.y) < 2.0) color = vec3(0.15,0.55,0.60);\n"
	"  if (uPointer.z > 0.5) {\n"
	"    float d = length((vUV-uPointer.xy)*size);\n"
	"    if (d < 9.0) { color = vec3(0.02); alpha=1.0; }\n"
	"    if (d < 7.0 && d > 4.0) color = mix(vec3(0.85,1.0,1.0),vec3(1.0,0.65,0.15),uPointer.w);\n"
	"    if (d < 1.5) color = vec3(1.0);\n"
	"  }\n"
	"  oColor = vec4(xrDisplayToLinear(color)*alpha, alpha);\n"
	"#endif\n"
	"}\n";

// kXrDioramaVert / kXrDioramaFrag (XrDiorama.h).
static const char *const kXrVkDioramaVert =
	"#version 450\n"
	XR_VK_CONSTANTS_GLSL
	"layout(location=0) in vec3 aPos;\n"
	"layout(location=1) in vec3 aNormal;\n"
	"layout(location=2) in vec3 aColor;\n"
	"layout(location=0) out vec3 vColor;\n"
	"void main() {\n"
	"  float diffuse=max(dot(normalize(aNormal),normalize(vec3(-0.5,-0.7,1.0))),0.0);\n"
	"  vColor=aColor*(0.48+0.52*diffuse);\n"
	"  gl_Position=uMVP*vec4(aPos,1.0);\n"
	XR_VK_CLIP_GLSL
	"}\n";

// The hand capsules (XrHandRender.h). uA is uColor, uB is uParams.
static const char *const kXrVkHandVert =
	"#version 450\n"
	XR_VK_CONSTANTS_GLSL
	"layout(location=0) in vec3 aPosition;\n"
	"layout(location=1) in vec4 aShape;\n"
	"layout(location=0) out vec4 vShape;\n"
	"invariant gl_Position;\n" // the ghost's colour pass tests depth EQUAL against its depth pass
	"void main(){\n"
	"  gl_Position=uMVP*vec4(aPosition,1.0);vShape=aShape;\n"
	XR_VK_CLIP_GLSL
	"}\n";
static const char *const kXrVkHandFrag =
	"#version 450\n"
	XR_VK_CONSTANTS_GLSL
	"#define uColor uA\n"
	"#define uParams uB\n"
	"layout(location=0) in vec4 vShape;\n"
	"layout(location=0) out vec4 oColor;\n"
	"void main(){\n"
	" float along=vShape.x-clamp(vShape.x,0.0,vShape.z);\n"
	" float d=length(vec2(along,vShape.y))-vShape.w;\n"
	" float cover=1.0-smoothstep(uParams.x,uParams.y,d);\n"
	" if(cover<=uParams.z)discard;\n"
	" oColor=uColor*mix(cover,1.0,uParams.w);}\n";

// GeneralsX @feature Vulkan 06/12/2026 Display mode (debug.gxvk.present): the
// world picture, drawn for where the eye was, shown from where the eye is
// now. A point of the board that the eye sees at `now` was at `then` in the
// picture as drawn; the two are tied by one 3x3 matrix (XrReaim.h), which
// arrives by rows in uA, uC and (the ninth element, as bits) uI.w. Otherwise the stereo build
// of the quad shader above at its layer 3, line for line.
static const char *const kXrVkReaimFrag =
	"#version 450\n"
	"layout(push_constant) uniform Host {\n"
	"  mat4 uMVP;\n"
	"  vec4 uA;\n"
	"  vec4 uB;\n"
	"  ivec4 uI;\n"
	"  vec4 uC;\n"
	"};\n"
	"#define uUVRect uB\n"
	"layout(set=0, binding=0) uniform sampler2DArray uStereoArray;\n"
	"layout(location=0) in vec2 vUV;\n"
	"layout(location=0) out vec4 oColor;\n"
	XR_DISPLAY_TO_LINEAR_GLSL
	"void main() {\n"
	"  vec2 now=vUV*2.0-1.0;\n"
	"  vec3 then=vec3(uA.x*now.x+uA.y*now.y+uA.z,uA.w*now.x+uC.x*now.y+uC.y,uC.z*now.x+uC.w*now.y+intBitsToFloat(uI.w));\n"
	"  if(then.z<=0.0) discard;\n" // behind the eye the picture was drawn for
	"  vec2 was=then.xy/then.z*0.5+0.5;\n"
	"  if(was.x<0.0 || was.x>1.0 || was.y<0.0 || was.y>1.0) discard;\n" // the picture ends here
	"  vec2 texSize = vec2(textureSize(uStereoArray,0).xy);\n"
	"  vec2 uv = uUVRect.xy+was*uUVRect.zw;\n"
	"  vec2 halfTexel=.5/texSize;\n"
	"  uv=clamp(uv,uUVRect.xy+halfTexel,uUVRect.xy+uUVRect.zw-halfTexel);\n"
	"  if(uI.z!=0) uv.y=1.0-uv.y;\n"
	"  vec4 sampleColor = texture(uStereoArray,vec3(uv,float(uI.y)));\n"
	"  float alpha=sampleColor.a;\n"
	"  if (alpha < 0.001) discard;\n"
	"  oColor = vec4(xrDisplayToLinear(sampleColor.rgb/alpha)*alpha, alpha);\n"
	"}\n";
// The re-aim shader's constants: the quad's, then the rest of the matrix.
struct XrVkReaimConstants {
	XrVkConstants quad;
	float c[4];
	// rows: the matrix by rows (XrReaim.h); its ninth element goes in uI.w, which this shader has no other use for.
	void set(const XrVkConstants &kept,const float *rows) {
		quad=kept;memcpy(quad.a,rows,sizeof(quad.a));memcpy(c,rows+4,sizeof(c));memcpy(&quad.i[3],rows+8,sizeof(float));
	}
};

// GeneralsX @feature Vulkan 06/12/2026 Display mode: the game's thread does
// not make the host's draws, it keeps them, and a display thread makes them
// at every refresh for where the eyes are then (gxvk_host.h, part 3). What
// the display thread does to a kept draw first:
enum {
	XR_VK_KEPT_MODEL=0,    // its matrix places a model in the room: the eye's view and projection go before it
	XR_VK_KEPT_SCREEN,     // nothing: it is placed on the screen (the fade veil)
	XR_VK_KEPT_STEREO,     // the world picture: as kept if the eye is where the picture was drawn from, else re-aimed
	XR_VK_KEPT_RAY,        // the pointer's ribbon, and
	XR_VK_KEPT_CURSOR,     // its end: both are turned to face the eye
	XR_VK_KEPT_HANDS,      // not a draw: the hands, which are built for the eye, go here
	XR_VK_KEPT_CLEAR_DEPTH // not a draw: the depth buffer back to 1
};
struct XrVkKept {
	int kind=XR_VK_KEPT_MODEL;
	GXVkHostDraw draw{}; // without its constants and vertices: those are below and in the list
	XrVkConstants constants{};
	size_t vertexAt=0;
};
struct XrVkList {
	std::vector<XrVkKept> items;
	std::vector<unsigned char> vertices; // of the draws that brought their own
	void add(const GXVkHostDraw &draw,int kind) {
		XrVkKept kept;kept.kind=kind;kept.draw=draw;
		kept.draw.constants=nullptr;kept.draw.constantBytes=0;kept.draw.vertices=nullptr;
		if(draw.constants && draw.constantBytes>0)
			memcpy(&kept.constants,draw.constants,size_t(draw.constantBytes)<sizeof(kept.constants) ? size_t(draw.constantBytes):sizeof(kept.constants));
		if(!draw.mesh && draw.vertices && draw.vertexBytes>0) {
			const auto *bytes=static_cast<const unsigned char *>(draw.vertices);
			kept.vertexAt=vertices.size();vertices.insert(vertices.end(),bytes,bytes+draw.vertexBytes);
		}
		items.push_back(kept);
	}
	void mark(int kind) {XrVkKept kept;kept.kind=kind;items.push_back(kept);}
	// The display thread, inside an eye: a kept draw made with these constants
	// (and, if not 0, this program in place of its own).
	void play(const XrVkKept &kept,const void *constants,int constantBytes,unsigned program=0) const {
		if(kept.kind==XR_VK_KEPT_CLEAR_DEPTH) {gxvk_DisplayClearDepth();return;}
		if(kept.kind==XR_VK_KEPT_HANDS) return;
		GXVkHostDraw draw=kept.draw;
		if(program) draw.program=program;
		draw.constants=constants;draw.constantBytes=constantBytes;
		if(!draw.mesh) draw.vertices=vertices.data()+kept.vertexAt;
		gxvk_DisplayDraw(&draw);
	}
};

struct XrVkHost {
	bool active=false; // this session draws with Vulkan
	unsigned flat=0,quad=0,quadArray=0,triangle=0,diorama=0,hand=0; // programs
	unsigned reaim=0; // display mode only: kXrVkReaimFrag
	// Display mode, the game's thread: not null while an eye's draws are kept
	// in it and not made.
	XrVkList *keep=nullptr;
	void emit(const GXVkHostDraw &draw,int kind=XR_VK_KEPT_MODEL) {
		if(keep) keep->add(draw,kind);else gxvk_HostDraw(&draw);
	}
	void clearDepth() {
		if(keep) keep->mark(XR_VK_KEPT_CLEAR_DEPTH);else gxvk_HostClearDepth();
	}
	unsigned quadMesh=0,triangleMesh=0,dioramaMesh=0;

	// The quad's uniforms and state, set piece by piece like the OpenGL ES
	// ones they stand in for, and used by drawQuad().
	XrVkConstants q{};
	unsigned texture=0;
	int blend=GXVK_HOST_BLEND_OFF;
	bool depth=true; // test (LEQUAL) and write together, as the GL path switches them

	// False if any of them does not compile; the log says which.
	bool buildPrograms() {
		const int positionOnly[]={3},positionUV[]={3,2},threeVectors[]={3,3,3},positionShape[]={3,4};
		const auto quadFrag=[](int kind) {
			return std::string("#version 450\n#define XR_VK_QUAD ")+char('0'+kind)+"\n"+kXrVkQuadFragBody;
		};
		triangle=gxvk_HostProgram(kXrVkTriangleVert,kXrVkTriangleFrag,positionOnly,1);
		flat=gxvk_HostProgram(kXrVkQuadVert,quadFrag(0).c_str(),positionUV,2);
		quad=gxvk_HostProgram(kXrVkQuadVert,quadFrag(1).c_str(),positionUV,2);
		quadArray=gxvk_HostProgram(kXrVkQuadVert,quadFrag(2).c_str(),positionUV,2);
		diorama=gxvk_HostProgram(kXrVkDioramaVert,kXrVkTriangleFrag,threeVectors,3);
		hand=gxvk_HostProgram(kXrVkHandVert,kXrVkHandFrag,positionShape,2);
		q.i[1]=-1;
		if(gxvk_DisplayMode()) {
			reaim=gxvk_HostProgram(kXrVkQuadVert,kXrVkReaimFrag,positionUV,2);
			if(!reaim) return false;
		}
		return triangle && flat && quad && quadArray && diorama && hand;
	}

	static bool gameImage(unsigned name) {return name>=GXVK_HOST_IMAGE_COMPOSED && name<=GXVK_HOST_IMAGE_STEREO;}

	// The unit quad with the current uniforms and state.
	void drawQuad() {
		const int layer=q.i[0];
		const bool textureFree=layer==4 || layer==5 || (layer>=7 && layer<=10);
		q.i[2]=!textureFree && gameImage(texture) ? 1:0;
		GXVkHostDraw draw{};
		draw.program=textureFree ? flat:q.i[1]>=0 ? quadArray:quad;
		draw.mesh=quadMesh;draw.count=6;
		draw.texture=textureFree ? 0:texture;
		draw.constants=&q;draw.constantBytes=int(sizeof(q));
		draw.blend=blend;
		draw.depthTest=depth ? GXVK_HOST_DEPTH_LEQUAL:GXVK_HOST_DEPTH_OFF;
		draw.depthWrite=depth ? 1:0;draw.colorWrite=1;
		emit(draw,layer==3 ? XR_VK_KEPT_STEREO:layer==10 ? XR_VK_KEPT_SCREEN:layer==5 ? XR_VK_KEPT_RAY:
			layer==4 ? XR_VK_KEPT_CURSOR:XR_VK_KEPT_MODEL);
	}

	// A static mesh with one matrix and nothing else: triangle, diorama.
	void drawMesh(unsigned program,unsigned mesh,int count,const float *mvp) {
		XrVkConstants constants{};memcpy(constants.mvp,mvp,sizeof(constants.mvp));
		GXVkHostDraw draw{};
		draw.program=program;draw.mesh=mesh;draw.count=count;
		draw.constants=&constants;draw.constantBytes=int(sizeof(constants));
		draw.depthTest=GXVK_HOST_DEPTH_LEQUAL;draw.depthWrite=1;draw.colorWrite=1;
		emit(draw);
	}
};
static XrVkHost g_xrVk;
