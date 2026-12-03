// GeneralsX @feature Hands 03/12/2026 Host-testable hand geometry shared by
// the board shadow, the passthrough cutout and the gesture recognizer. No
// OpenXR calls here: joints arrive already located in room (LOCAL) space.
#pragma once
#include "XrPlacement.h"

// XR_EXT_hand_tracking joint order (XrHandJointEXT), kept as plain ints so
// host tests need no extension headers.
enum XrHandJointIndex {
	kXrJointPalm=0,kXrJointWrist=1,
	kXrJointThumbMetacarpal=2,kXrJointThumbProximal=3,kXrJointThumbDistal=4,kXrJointThumbTip=5,
	kXrJointIndexMetacarpal=6,kXrJointIndexProximal=7,kXrJointIndexIntermediate=8,kXrJointIndexDistal=9,kXrJointIndexTip=10,
	kXrJointMiddleMetacarpal=11,kXrJointMiddleProximal=12,kXrJointMiddleIntermediate=13,kXrJointMiddleDistal=14,kXrJointMiddleTip=15,
	kXrJointRingMetacarpal=16,kXrJointRingProximal=17,kXrJointRingIntermediate=18,kXrJointRingDistal=19,kXrJointRingTip=20,
	kXrJointLittleMetacarpal=21,kXrJointLittleProximal=22,kXrJointLittleIntermediate=23,kXrJointLittleDistal=24,kXrJointLittleTip=25,
	kXrHandJointCount=26
};
constexpr int kXrHandMaxCapsules=24;

struct XrHandJoints {
	// active: the runtime reports this hand at all. tracked: wrist, palm and
	// index tip are optically tracked this frame (not an estimate).
	bool active=false,tracked=false;
	XrVector3f position[kXrHandJointCount]={};
	float radius[kXrHandJointCount]={};
	bool valid[kXrHandJointCount]={};
};
struct XrHandCapsule {XrVector3f a={},b={};float radius=0;};
struct XrHandCapsules {
	int count=0;
	XrHandCapsule capsule[kXrHandMaxCapsules];
};

// Room metres -> board-local units (1.0 = board width, +Z = board normal).
inline XrVector3f xrRoomToBoard(const XrSurface &board,XrVector3f room) {
	const auto inverse=xrPoseInverse(board.pose);
	return xrScale(xrAdd(inverse.position,xrRotate(inverse.orientation,room)),1/board.width);
}
inline XrVector3f xrBoardToRoom(const XrSurface &board,XrVector3f local) {
	return xrAdd(board.pose.position,xrRotate(board.pose.orientation,xrScale(local,board.width)));
}

// Fingers as three bones each; the palm as metacarpal rays, a knuckle bar and
// a wide wrist-to-palm core so the silhouette has no holes between them.
inline XrHandCapsules xrHandCapsules(const XrHandJoints &hand) {
	XrHandCapsules out;
	if(!hand.active) return out;
	const auto fallback=[](int joint) {
		if(joint==kXrJointPalm || joint==kXrJointWrist) return .022f;
		const bool thumb=joint<kXrJointIndexMetacarpal,little=joint>=kXrJointLittleMetacarpal;
		// Steps from the fingertip: 0 tip, 1 distal, 2 intermediate/proximal ...
		const int fromTip=thumb ? kXrJointThumbTip-joint:4-(joint-kXrJointIndexMetacarpal)%5;
		const float base=thumb ? .0115f:little ? .0080f:.0095f;
		return base-(fromTip==0 ? .0030f:fromTip==1 ? .0020f:fromTip==2 ? .0010f:0.0f);
	};
	const auto radius=[&](int joint) {
		const float r=hand.radius[joint];
		return std::isfinite(r) && r>.003f && r<.04f ? r:fallback(joint);
	};
	const auto add=[&](int a,int b,float scale,float minimum) {
		if(out.count>=kXrHandMaxCapsules || !hand.valid[a] || !hand.valid[b]) return;
		const auto pa=hand.position[a],pb=hand.position[b];
		if(!std::isfinite(xrLength(pa)) || !std::isfinite(xrLength(pb)) || xrLength(xrSub(pa,pb))>.25f) return;
		out.capsule[out.count++]={pa,pb,std::max(minimum,(radius(a)+radius(b))*.5f*scale)};
	};
	// Fingers (thumb has no intermediate joint).
	add(kXrJointThumbMetacarpal,kXrJointThumbProximal,1,.009f);
	add(kXrJointThumbProximal,kXrJointThumbDistal,1,.008f);
	add(kXrJointThumbDistal,kXrJointThumbTip,1,.007f);
	for(int base=kXrJointIndexMetacarpal;base<=kXrJointLittleMetacarpal;base+=5) {
		add(base+1,base+2,1,.007f);add(base+2,base+3,1,.006f);add(base+3,base+4,1,.0055f);
	}
	// Palm.
	for(int base=kXrJointIndexMetacarpal;base<=kXrJointLittleMetacarpal;base+=5) add(base,base+1,1.15f,.011f);
	add(kXrJointIndexProximal,kXrJointMiddleProximal,1.1f,.010f);
	add(kXrJointMiddleProximal,kXrJointRingProximal,1.1f,.010f);
	add(kXrJointRingProximal,kXrJointLittleProximal,1.1f,.010f);
	add(kXrJointWrist,kXrJointThumbMetacarpal,1,.012f);
	add(kXrJointWrist,kXrJointPalm,1,.024f);
	return out;
}

// Axis-aligned bounds of a capsule set in board-local units, already padded
// by each capsule's radius. Returns false for an empty set.
inline bool xrHandBoardBounds(const XrSurface &board,const XrHandCapsules &hand,XrVector3f &lo,XrVector3f &hi) {
	if(hand.count<=0 || !(board.width>.01f)) return false;
	lo={1e9f,1e9f,1e9f};hi={-1e9f,-1e9f,-1e9f};
	for(int i=0;i<hand.count;++i) for(const auto &room:{hand.capsule[i].a,hand.capsule[i].b}) {
		const auto p=xrRoomToBoard(board,room);const float r=hand.capsule[i].radius/board.width;
		lo={std::min(lo.x,p.x-r),std::min(lo.y,p.y-r),std::min(lo.z,p.z-r)};
		hi={std::max(hi.x,p.x+r),std::max(hi.y,p.y+r),std::max(hi.z,p.z+r)};
	}
	return std::isfinite(xrLength(lo)) && std::isfinite(xrLength(hi));
}
