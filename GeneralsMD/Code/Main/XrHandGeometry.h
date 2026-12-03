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

// GeneralsX @feature Hands 03/12/2026 Camera-facing quads, one per capsule,
// for the passthrough cutout and the ghost hands. Seven floats per vertex:
// room position xyz, then shape {along, across, projected length, radius} in
// metres so the fragment shader can evaluate the exact 2D capsule distance.
// `pad` is the extra margin around the bone radius (inflate + feather).
enum { kXrHandBillboardFloats=7, kXrHandBillboardVertices=6 };
inline int xrHandBillboards(const XrHandCapsules &hand,XrVector3f eye,float pad,float *out) {
	int vertices=0;
	for(int i=0;i<hand.count && i<kXrHandMaxCapsules;++i) {
		const auto &c=hand.capsule[i];
		const auto mid=xrScale(xrAdd(c.a,c.b),.5f);
		auto toEye=xrSub(eye,mid);const float distance=xrLength(toEye);
		if(!(distance>1e-4f) || !std::isfinite(distance) || !(c.radius>0)) continue;
		toEye=xrScale(toEye,1/distance);
		// Bone direction with its depth component removed: what the eye sees.
		const auto bone=xrSub(c.b,c.a);
		auto along=xrSub(bone,xrScale(toEye,xrDot(bone,toEye)));
		float length=xrLength(along);
		if(length>1e-4f) along=xrScale(along,1/length);
		else { // End-on or zero-length bone: any direction across the view will do.
			length=0;along=xrCross(toEye,fabsf(toEye.y)<.9f ? XrVector3f{0,1,0}:XrVector3f{1,0,0});
			along=xrScale(along,1/xrLength(along));
		}
		const auto across=xrCross(toEye,along);
		const float reach=c.radius+std::max(0.0f,pad);
		const auto corner=[&](bool far,float side) {
			const auto base=far ? c.b:c.a;
			const auto p=xrAdd(base,xrAdd(xrScale(along,far ? reach:-reach),xrScale(across,side*reach)));
			float *v=out+(vertices++)*kXrHandBillboardFloats;
			v[0]=p.x;v[1]=p.y;v[2]=p.z;v[3]=far ? length+reach:-reach;v[4]=side*reach;v[5]=length;v[6]=c.radius;
		};
		corner(false,-1);corner(false,1);corner(true,1);
		corner(false,-1);corner(true,1);corner(true,-1);
	}
	return vertices;
}

// Passthrough video shows the real hand a few frames late, while joints are
// predicted for display time. The cutout therefore uses the capsule set from
// `lag` ago so the hole sits on the hand the player actually sees.
struct XrHandTrail {
	enum { kFrames=12 };
	XrHandCapsules sets[kFrames][2];long long time[kFrames]={};int head=0,count=0;
	void push(long long now,const XrHandCapsules &left,const XrHandCapsules &right) {
		head=(head+1)%kFrames;sets[head][0]=left;sets[head][1]=right;time[head]=now;
		if(count<kFrames) ++count;
	}
	// One hand's capsules from the newest entry at least `lagNanos` old (the
	// oldest one if none is). A hand that only just appeared has no history:
	// it shows immediately instead of staying hidden for a few frames.
	const XrHandCapsules &delayed(int hand,long long lagNanos) const {
		static const XrHandCapsules none;
		if(!count || hand<0 || hand>1) return none;
		const long long want=time[head]-std::max(0LL,lagNanos);
		int at=head;
		for(int i=0;i<count;++i) {
			at=(head-i+kFrames)%kFrames;
			if(time[at]<=want) break;
		}
		return sets[at][hand].count>0 ? sets[at][hand]:sets[head][hand];
	}
	void clear() {head=count=0;}
};
