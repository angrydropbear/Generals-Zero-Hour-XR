// GeneralsX @feature Vulkan 06/12/2026 Display mode (debug.gxvk.present): the
// world picture is drawn for where an eye was when the game's frame began,
// and shown, a refresh or three later, from where the eye is by then. For
// what lies in one plane (the board) the two views are tied exactly by one
// 3x3 matrix: a pixel of the fresh view, run through it and divided, is the
// place in the picture as drawn where the same point of the plane is.
//
// Plain arithmetic, no OpenXR and no Vulkan: the host (XrHello.cpp) and the
// desktop rig (scripts/qa/vk-rig-test.cpp) use the very same functions.
// Matrices `clip` are column-major 4x4, room (or world) to OpenGL clip space.
#pragma once
#include <cmath>

// A plane as an eye sees it: where its origin and its two directions land in
// clip space, rows x, y and w (depth plays no part). h is 3x3 by rows.
inline void xrReaimPlane(const float *clip,const float *origin,const float *u,const float *v,double h[9]) {
	static const int rows[3]={0,1,3};
	for(int r=0;r<3;++r) {
		const int k=rows[r];
		const double x=clip[k],y=clip[4+k],z=clip[8+k],w=clip[12+k];
		h[r*3+0]=x*u[0]+y*u[1]+z*u[2];
		h[r*3+1]=x*v[0]+y*v[1]+z*v[2];
		h[r*3+2]=x*origin[0]+y*origin[1]+z*origin[2]+w;
	}
}
// The same for what is far away in every direction (the observer's horizon):
// only the eye's turn matters, not where it stands.
inline void xrReaimFar(const float *clip,double h[9]) {
	static const int rows[3]={0,1,3};
	for(int r=0;r<3;++r) for(int c=0;c<3;++c) h[r*3+c]=clip[c*4+rows[r]];
}

// then = out x now, by rows: `old` times the inverse of `fresh`, scaled so
// that its largest element is 1 or -1. The scale is positive, so the sign of
// then's third element says what it says unscaled: positive where the point
// seen is in front of both eyes (or behind both: the plane beyond its horizon,
// where a picture of what lies in the plane is empty), not positive where the
// eye the picture was drawn for had it behind it. False if there is no matrix:
// the fresh eye is edge-on to the plane.
inline bool xrReaimMatrix(const double old[9],const double fresh[9],float out[9]) {
	const double *m=fresh;
	const double c00=m[4]*m[8]-m[5]*m[7],c01=m[5]*m[6]-m[3]*m[8],c02=m[3]*m[7]-m[4]*m[6];
	const double det=m[0]*c00+m[1]*c01+m[2]*c02;
	double size=1;
	for(int r=0;r<3;++r) size*=sqrt(m[r*3]*m[r*3]+m[r*3+1]*m[r*3+1]+m[r*3+2]*m[r*3+2]);
	if(!std::isfinite(det) || !(fabs(det)>1e-9*size)) return false;
	const double inverse[9]={
		c00/det,(m[2]*m[7]-m[1]*m[8])/det,(m[1]*m[5]-m[2]*m[4])/det,
		c01/det,(m[0]*m[8]-m[2]*m[6])/det,(m[2]*m[3]-m[0]*m[5])/det,
		c02/det,(m[1]*m[6]-m[0]*m[7])/det,(m[0]*m[4]-m[1]*m[3])/det};
	double product[9];
	for(int r=0;r<3;++r) for(int c=0;c<3;++c)
		product[r*3+c]=old[r*3]*inverse[c]+old[r*3+1]*inverse[3+c]+old[r*3+2]*inverse[6+c];
	double largest=0;
	for(int i=0;i<9;++i) {
		if(!std::isfinite(product[i])) return false;
		if(fabs(product[i])>largest) largest=fabs(product[i]);
	}
	if(!(largest>0)) return false;
	for(int i=0;i<9;++i) out[i]=float(product[i]/largest);
	return true;
}
