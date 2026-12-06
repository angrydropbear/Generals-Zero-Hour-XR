// GeneralsX @feature Hands 03/12/2026 Makes the player's hands visible over
// the opaque battlefield. Two looks share one capsule-billboard shader:
//  - cutout: multiplies colour and alpha towards zero, so the passthrough
//    layer underneath shows the real hand through the board and panels;
//  - ghost: a flat translucent hand for opaque sessions or by preference.
// Included by XrHello.cpp after compileShader() and the xr_gl* entry points.
#pragma once
#include "XrHandGeometry.h"

struct XrHandRenderer {
	GLuint program=0,vao=0,vbo=0;
	GLint uMvp=-1,uColor=-1,uParams=-1;
	bool broken=false;
	// GeneralsX @feature Vulkan 06/12/2026 Display mode: this one belongs to the
	// display thread and draws into its eyes (gxvk_host.h, part 3).
	bool display=false;
	float vertices[2*kXrHandMaxCapsules*kXrHandBillboardVertices*kXrHandBillboardFloats];

	bool ensure() {
		if(program) return true;
		if(broken) return false;
		static const char *vs="#version 300 es\n"
			"uniform mat4 uMVP;in vec3 aPosition;in vec4 aShape;out highp vec4 vShape;\n"
			"void main(){gl_Position=uMVP*vec4(aPosition,1.0);vShape=aShape;}";
		// vShape: x along the bone, y across it, z bone length, w bone radius.
		// uParams: x..y = soft edge range in metres outside the bone radius.
		static const char *fs="#version 300 es\n"
			"precision highp float;uniform vec4 uColor;uniform vec4 uParams;in highp vec4 vShape;out vec4 oColor;\n"
			"void main(){\n"
			" float along=vShape.x-clamp(vShape.x,0.0,vShape.z);\n"
			" float d=length(vec2(along,vShape.y))-vShape.w;\n"
			" float cover=1.0-smoothstep(uParams.x,uParams.y,d);\n"
			" if(cover<=uParams.z)discard;\n"
			" oColor=uColor*mix(cover,1.0,uParams.w);}";
		const GLuint vert=compileShader(GL_VERTEX_SHADER,vs),frag=compileShader(GL_FRAGMENT_SHADER,fs);
		if(!vert || !frag) {broken=true;return false;}
		program=xr_glCreateProgram();xr_glAttachShader(program,vert);xr_glAttachShader(program,frag);
		xr_glLinkProgram(program);xr_glDeleteShader(vert);xr_glDeleteShader(frag);
		GLint linked=0;xr_glGetProgramiv(program,GL_LINK_STATUS,&linked);
		if(!linked) {XR_LOGE("H2 hand shader link failed");xr_glDeleteProgram(program);program=0;broken=true;return false;}
		uMvp=xr_glGetUniformLocation(program,"uMVP");uColor=xr_glGetUniformLocation(program,"uColor");
		uParams=xr_glGetUniformLocation(program,"uParams");
		const GLint aPosition=xr_glGetAttribLocation(program,"aPosition"),aShape=xr_glGetAttribLocation(program,"aShape");
		xr_glGenVertexArrays(1,&vao);xr_glBindVertexArray(vao);
		xr_glGenBuffers(1,&vbo);xr_glBindBuffer(GL_ARRAY_BUFFER,vbo);
		xr_glBufferData(GL_ARRAY_BUFFER,sizeof(vertices),nullptr,GL_DYNAMIC_DRAW);
		const GLsizei stride=kXrHandBillboardFloats*sizeof(float);
		xr_glEnableVertexAttribArray(GLuint(aPosition));
		xr_glVertexAttribPointer(GLuint(aPosition),3,GL_FLOAT,GL_FALSE,stride,nullptr);
		xr_glEnableVertexAttribArray(GLuint(aShape));
		xr_glVertexAttribPointer(GLuint(aShape),4,GL_FLOAT,GL_FALSE,stride,reinterpret_cast<void *>(3*sizeof(float)));
		xr_glBindVertexArray(0);xr_glBindBuffer(GL_ARRAY_BUFFER,0);
		XR_LOG("H2 hand renderer ready");
		return true;
	}

	// Leaves blending off, depth test and writes on (LEQUAL) and no program
	// or vertex array bound; the caller rebinds its own.
	// states (ghost only, optional): per hand 0 idle, 1 hovering over the
	// board, 2 touching it; the diagnostics build tints the hand accordingly.
	void draw(const XrHandCapsules &left,const XrHandCapsules &right,const float *projection,const float *view,
		XrVector3f eye,bool ghost,const int *states=nullptr) {
		if(left.count<=0 && right.count<=0) return;
		if(!g_xrVk.active && !ensure()) return;
		// Cutout: 9 mm of clear margin, then a 12 mm fade, because tracked
		// joints and the camera image never line up exactly. Ghost: the bone
		// surface itself with a hairline edge.
		const float inner=ghost ? .0005f:.009f,outer=ghost ? .0012f:.021f;
		const int leftCount=xrHandBillboards(left,eye,outer,vertices);
		const int count=leftCount+xrHandBillboards(right,eye,outer,vertices+leftCount*kXrHandBillboardFloats);
		if(count<=0) return;
		float mvp[16];matMultiply(mvp,projection,view);
		if(g_xrVk.active) {drawVk(mvp,leftCount,count,ghost,inner,outer,states);return;}
		xr_glUseProgram(program);xr_glUniformMatrix4fv(uMvp,1,GL_FALSE,mvp);
		xr_glBindVertexArray(vao);xr_glBindBuffer(GL_ARRAY_BUFFER,vbo);
		xr_glBufferData(GL_ARRAY_BUFFER,count*kXrHandBillboardFloats*sizeof(float),vertices,GL_DYNAMIC_DRAW);
		xr_glDisable(GL_CULL_FACE);
		if(!ghost) {
			// dst *= 1 - cover for colour and alpha alike (premultiplied
			// target), so overlapping bones simply cut a little more.
			xr_glDisable(GL_DEPTH_TEST);xr_glDepthMask(GL_FALSE);
			xr_glEnable(GL_BLEND);xr_glBlendFunc(GL_ZERO,GL_ONE_MINUS_SRC_ALPHA);
			xr_glUniform4f(uColor,0,0,0,1);xr_glUniform4f(uParams,inner,outer,.002f,0);
			xr_glDrawArrays(GL_TRIANGLES,0,count);
		} else {
			// Overlapping bones must tint once, not stack: resolve the
			// nearest surface in depth first, then colour only that one.
			xr_glEnable(GL_DEPTH_TEST);xr_glDepthMask(GL_TRUE);xr_glClear(GL_DEPTH_BUFFER_BIT);
			xr_glDepthFunc(GL_LESS);xr_glDisable(GL_BLEND);
			xr_glColorMask(GL_FALSE,GL_FALSE,GL_FALSE,GL_FALSE);
			xr_glUniform4f(uColor,0,0,0,0);xr_glUniform4f(uParams,inner,outer,.5f,1);
			xr_glDrawArrays(GL_TRIANGLES,0,count);
			xr_glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);xr_glDepthMask(GL_FALSE);xr_glDepthFunc(GL_EQUAL);
			xr_glEnable(GL_BLEND);xr_glBlendFunc(GL_ONE,GL_ONE_MINUS_SRC_ALPHA);
			// Premultiplied, linear: teal, brighter over the board, amber on it.
			const auto tint=[&](int state) {
				if(state==2) xr_glUniform4f(uColor,.52f,.25f,.04f,.58f);
				else if(state==1) xr_glUniform4f(uColor,.13f,.38f,.48f,.50f);
				else xr_glUniform4f(uColor,.10f,.26f,.34f,.42f);
			};
			if(leftCount>0) {tint(states ? states[0]:0);xr_glDrawArrays(GL_TRIANGLES,0,leftCount);}
			if(count>leftCount) {tint(states ? states[1]:0);xr_glDrawArrays(GL_TRIANGLES,leftCount,count-leftCount);}
		}
		xr_glBindBuffer(GL_ARRAY_BUFFER,0);xr_glBindVertexArray(0);xr_glUseProgram(0);
		xr_glDisable(GL_BLEND);xr_glEnable(GL_DEPTH_TEST);xr_glDepthFunc(GL_LEQUAL);xr_glDepthMask(GL_TRUE);
	}

	// GeneralsX @feature Vulkan 04/12/2026 The same passes in a Vulkan session
	// (gxvk_host.h; the shader is kXrVkHandVert / kXrVkHandFrag in XrVkHost.h).
	void drawVk(const float *mvp,int leftCount,int count,bool ghost,float inner,float outer,const int *states) {
		XrVkConstants constants{};memcpy(constants.mvp,mvp,sizeof(constants.mvp));
		GXVkHostDraw draw{};
		draw.program=g_xrVk.hand;draw.vertices=vertices;
		draw.vertexBytes=int(count*kXrHandBillboardFloats*sizeof(float));
		draw.constants=&constants;draw.constantBytes=int(sizeof(constants));
		// One pass over some of the vertices: uColor, then uParams z and w.
		const auto pass=[&](int first,int n,float r,float g,float b,float a,float discardBelow,float solid) {
			const float color[4]={r,g,b,a},params[4]={inner,outer,discardBelow,solid};
			memcpy(constants.a,color,sizeof(color));memcpy(constants.b,params,sizeof(params));
			draw.first=first;draw.count=n;
			if(display) gxvk_DisplayDraw(&draw);else gxvk_HostDraw(&draw);
		};
		if(!ghost) {
			draw.blend=GXVK_HOST_BLEND_CUT;draw.depthTest=GXVK_HOST_DEPTH_OFF;draw.depthWrite=0;draw.colorWrite=1;
			pass(0,count,0,0,0,1,.002f,0);
			return;
		}
		if(display) gxvk_DisplayClearDepth();else gxvk_HostClearDepth();
		draw.blend=GXVK_HOST_BLEND_OFF;draw.depthTest=GXVK_HOST_DEPTH_LESS;draw.depthWrite=1;draw.colorWrite=0;
		pass(0,count,0,0,0,0,.5f,1);
		draw.blend=GXVK_HOST_BLEND_OVER;draw.depthTest=GXVK_HOST_DEPTH_EQUAL;draw.depthWrite=0;draw.colorWrite=1;
		const auto tint=[&](int state,int first,int n) {
			if(state==2) pass(first,n,.52f,.25f,.04f,.58f,.5f,1);
			else if(state==1) pass(first,n,.13f,.38f,.48f,.50f,.5f,1);
			else pass(first,n,.10f,.26f,.34f,.42f,.5f,1);
		};
		if(leftCount>0) tint(states ? states[0]:0,0,leftCount);
		if(count>leftCount) tint(states ? states[1]:0,leftCount,count-leftCount);
	}

	void shutdown() {
		if(vbo) xr_glDeleteBuffers(1,&vbo);
		if(vao) xr_glDeleteVertexArrays(1,&vao);
		if(program) xr_glDeleteProgram(program);
		vbo=vao=program=0;broken=false;
	}
};
