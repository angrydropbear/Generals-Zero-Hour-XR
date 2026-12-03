// GeneralsX @feature Hands 03/12/2026 Soft hand silhouette cast straight down
// the board normal onto the live terrain. The draped patch shares the world's
// per-eye depth, so units and hills in front of the ground hide it correctly.
// Capsules arrive in board-local units (1.0 = board width, +Z = board normal).
#pragma once
#include "XRBoardBounds.h"
#define GX_XR_HAND_SHADOW_CAPSULES 24
static constexpr const char *kXrHandShadowVertex=R"GLSL(#version 300 es
layout(location=0) in vec3 p;
uniform mat4 eye,board;
out highp vec3 local;
void main(){gl_Position=eye*vec4(p,1);local=(board*vec4(p,1)).xyz;}
)GLSL";
static constexpr const char *kXrHandShadowFragment=R"GLSL(#version 300 es
precision highp float;
in highp vec3 local;
uniform highp float aspect,metre,strength;
uniform highp mat4 board;
uniform highp vec4 capA[24],capB[24];
uniform int capCount;
out vec4 frag;
void main(){
 if(abs(local.x)>0.5 || abs(local.y)>aspect*0.5 || local.z< -0.15 || local.z>
)GLSL" GX_XR_BOARD_CEILING_GLSL("board") R"GLSL())discard;
 float shade=0.0;
 for(int i=0;i<24;++i){
  if(i>=capCount)break;
  vec2 pa=local.xy-capA[i].xy,ba=capB[i].xy-capA[i].xy;
  float t=clamp(dot(pa,ba)/max(dot(ba,ba),1e-9),0.0,1.0);
  float d=length(pa-ba*t)-capA[i].w;
  // Height of this piece of hand above THIS fragment, in metres: hills
  // catch a tighter, darker shadow than the valley beside them.
  float h=(mix(capA[i].z,capB[i].z,t)-local.z)/metre;
  if(h< -0.015)continue;
  h=max(h,0.0);
  float pen=(0.0025+0.16*min(h,0.35))*metre;
  float dark=mix(0.66,0.14,smoothstep(0.0,0.35,h))*(1.0-smoothstep(0.35,0.50,h));
  shade=max(shade,(1.0-smoothstep(-0.35*pen,pen,d))*dark);
 }
 shade*=strength;
 if(shade<0.004)discard;
 frag=vec4(0.0,0.0,0.0,shade);
}
)GLSL";
