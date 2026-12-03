// GeneralsX @feature Hands 03/12/2026 Host-testable bare-hand gesture
// recognizer for the tabletop. Pure state machine: no OpenXR calls, no engine
// calls. The host converts joints into the board frame (metres; +X right,
// +Y away along the board, +Z up along the board normal), probes the engine
// for the surface height under a few fingertips, and applies the outputs:
//
//   one-finger touch            -> virtual trigger at a down-ray (tap = context
//                                  click, drag past 2 cm = selection box)
//   index+middle touch          -> one-shot attack-move at the touched point
//   pinch near the board + drag -> map pan; two pinches -> zoom and rotate
//   open-palm sideways swipe    -> cancel armed order / clear selection
//
// Tracking loss during a contact cancels it; it never becomes a click.
#pragma once
#include "XrHandGeometry.h"
#include <algorithm>

struct XrHandTuning {
	// Fingertip pad height above the probed surface (metres).
	float touchEnter=.003f,touchInstant=-.004f,touchExit=.012f,touchExitDrag=.025f;
	float padMin=.006f,padMax=.010f;
	float hoverEnter=.10f,hoverExit=.13f;
	float dragStart=.020f;
	float graceSeconds=.09f,lostSeconds=.10f;
	// Pose: how far the index tip must lead (be lower than) the other tips.
	float pointLead=.012f,otherLead=.020f,flatBand=.025f;
	float twoContact=.006f,twoMin=.010f,twoMax=.050f,twoWindow=.12f,twoMaxSeconds=.8f,twoMaxTravel=.025f;
	float pinchEnter=.015f,pinchExit=.030f,pinchNavHeight=.15f,pinchDead=.008f;
	float navMinSeparation=.08f,navScaleEngage=.03f,navTwistEngage=.052f;
	float swipeSpeed=.9f,swipeTravel=.18f,swipeWindow=.35f,swipeStraight=.85f,swipeVertical=.4f,swipeCooldown=.8f;
	float swipeMinHeight=.04f,swipeMaxHeight=.40f,swipeMargin=.10f,openExtension=.85f;
};

// One hand in the board frame.
struct XrHandFrame {
	bool active=false,tracked=false;
	XrVector3f joint[kXrHandJointCount]={};
	bool valid[kXrHandJointCount]={};
	float indexRadius=.008f;
	// Height (board-frame Z, metres) of terrain or unit top under each probe.
	bool surfaceValid=false;
	float surfaceIndex=0,surfaceMiddle=0,surfacePinch=0;
};

enum class XrHandPose {None,Point,TwoFinger,Flat,Pinch};
enum class XrHandContact {Idle,Grace,One,Two,Void,Flush,Release};

struct XrHandGestureOutput {
	// Board pointer: which hand owns it (-1 none), where its down-ray stands
	// (board-frame XY), and whether the virtual trigger is held.
	int owner=-1;
	bool hover=false,select=false;
	XrVector3f pointer={};
	bool touching[2]={};        // per hand: fingertip in contact (dot colour)
	bool pinch[2]={},navPinch[2]={};
	// One-shots.
	bool tap=false;             // a one-finger tap (not a drag) was released at `pointer`
	bool attackMove=false;XrVector3f attackPoint={};
	bool cancelSwipe=false;
	bool cancelPress=false;     // a held press was lost: abort it without a click
	// Map navigation, incremental for this frame. The content transform about
	// the board origin is p' = R(navYaw) * navScale * p + navShift.
	// navMid is where the pinch (or the midpoint of two) is now, so a host
	// that has to limit the zoom can recompute the shift for its own scale.
	bool navActive=false,navEnded=false;
	XrVector3f navShift={},navMid={};
	float navScale=1,navYaw=0;
};

inline float xrFingerExtension(const XrHandFrame &h,int metacarpal) {
	const auto p=h.joint[metacarpal+1],i=h.joint[metacarpal+2],d=h.joint[metacarpal+3],t=h.joint[metacarpal+4];
	const float chain=xrLength(xrSub(i,p))+xrLength(xrSub(d,i))+xrLength(xrSub(t,d));
	return chain>1e-4f ? xrLength(xrSub(t,p))/chain:0.0f;
}
inline float xrLateral(XrVector3f a,XrVector3f b) {return sqrtf((a.x-b.x)*(a.x-b.x)+(a.y-b.y)*(a.y-b.y));}

// Functional pose near the surface: which fingertips are presented to the
// board. Heights are robust where curl estimates are not (curled fingers are
// often hidden behind the hand when pointing down).
inline XrHandPose xrClassifyHand(const XrHandFrame &h,bool pinching,const XrHandTuning &k) {
	if(!h.active || !h.valid[kXrJointIndexTip] || !h.valid[kXrJointMiddleTip] ||
		!h.valid[kXrJointRingTip] || !h.valid[kXrJointLittleTip]) return XrHandPose::None;
	if(pinching) return XrHandPose::Pinch;
	const auto index=h.joint[kXrJointIndexTip],middle=h.joint[kXrJointMiddleTip];
	const float zi=index.z,zm=middle.z,zr=h.joint[kXrJointRingTip].z,zl=h.joint[kXrJointLittleTip].z;
	const float low=std::min(std::min(zi,zm),std::min(zr,zl)),high=std::max(std::max(zi,zm),std::max(zr,zl));
	if(high-low<k.flatBand) return XrHandPose::Flat;
	if(zi<=zm-k.pointLead && zi<=zr-k.otherLead && zi<=zl-k.otherLead) return XrHandPose::Point;
	const float pair=std::min(zi,zm),spread=xrLateral(index,middle);
	if(fabsf(zi-zm)<k.pointLead && pair<=zr-k.otherLead && pair<=zl-k.otherLead &&
		spread>=k.twoMin && spread<=k.twoMax) return XrHandPose::TwoFinger;
	return XrHandPose::None;
}

struct XrHandGestures {
	struct Hand {
		XrHandContact contact=XrHandContact::Idle;
		bool startedByIndex=true,dragging=false,hover=false;
		bool pinch=false,navPinch=false,navMoved=false;
		bool smoothed=false;
		// usable: this frame has joints and a surface under them. primed: the
		// fingertip has been seen clear of the surface since tracking (re)began,
		// so a finger that is already down when hands take over, or when
		// tracking returns, has to lift before it can press.
		bool usable=false,primed=false;
		float dIndex=1,dMiddle=1;
		int below=0;
		double contactStart=0,lostSince=-1;
		XrVector3f down={},pointer={},twoPoint={};
		float travel=0;
		XrVector3f pinchStart={},pinchPoint={};
		XrHandPose pose=XrHandPose::None;
		struct Sample {double t=0;XrVector3f p={};};
		Sample trail[64];int trailCount=0;
		double swipeReady=0;
	};
	Hand hands[2];
	int owner=-1;
	// Two-pinch navigation reference.
	int navCount=0;
	XrVector3f navPrevMid={},navPrevVector={},navStartVector={};
	bool navScaleEngaged=false,navTwistEngaged=false;

	void reset() {*this=XrHandGestures{};}
	bool inContact(int hand) const {return hands[hand].contact!=XrHandContact::Idle;}

	XrHandGestureOutput update(const XrHandFrame frames[2],float halfWidth,float halfDepth,double time,const XrHandTuning &k=XrHandTuning{}) {
		XrHandGestureOutput out;
		const auto inside=[&](XrVector3f p,float margin) {
			return fabsf(p.x)<=halfWidth+margin && fabsf(p.y)<=halfDepth+margin;
		};
		for(int i=0;i<2;++i) updateHand(i,frames[i],inside,time,k,out);
		updateNavigation(frames,k,out);
		// Pointer ownership: a hand in contact keeps it; otherwise the nearer
		// hovering hand, with the previous owner preferred while it still hovers.
		const auto contact=[&](int i) {return hands[i].contact!=XrHandContact::Idle;};
		if(owner>=0 && !contact(owner) && !hands[owner].hover) owner=-1;
		if(owner<0 || !contact(owner)) {
			for(int i=0;i<2;++i) if(contact(i)) {owner=i;break;}
		}
		if(owner<0) {
			for(int i=0;i<2;++i) if(hands[i].hover && (owner<0 || hands[i].dIndex<hands[owner].dIndex)) owner=i;
		}
		out.owner=owner;
		if(owner>=0) {
			const auto &h=hands[owner];
			out.hover=true;out.pointer=h.pointer;
			out.select=h.contact==XrHandContact::One || h.contact==XrHandContact::Flush;
		}
		for(int i=0;i<2;++i) {
			const auto c=hands[i].contact;
			out.touching[i]=c==XrHandContact::Grace || c==XrHandContact::One || c==XrHandContact::Two ||
				c==XrHandContact::Void || c==XrHandContact::Flush;
			out.pinch[i]=hands[i].pinch;out.navPinch[i]=hands[i].navPinch;
		}
		return out;
	}

private:
	template<class Inside> void updateHand(int index,const XrHandFrame &f,const Inside &inside,double time,const XrHandTuning &k,XrHandGestureOutput &out) {
		auto &h=hands[index];
		const bool usable=f.active && f.tracked && f.surfaceValid && f.valid[kXrJointIndexTip] && f.valid[kXrJointMiddleTip];
		// ---- Tracking loss: hold briefly, then cancel without a click. ----
		h.usable=usable;
		if(!usable) {
			h.hover=false;h.smoothed=false;h.below=0;h.trailCount=0;h.primed=false;
			// A pinch must be able to end away from the board too, or the hand
			// would stay "busy with the map" and never point at a window again.
			if(h.pinch) {
				const bool joints=f.active && f.valid[kXrJointThumbTip] && f.valid[kXrJointIndexTip];
				if(!joints || xrLength(xrSub(f.joint[kXrJointThumbTip],f.joint[kXrJointIndexTip]))>k.pinchExit) {
					h.pinch=false;h.navPinch=false;
				}
			}
			if(h.contact!=XrHandContact::Idle) {
				if(h.contact==XrHandContact::Release || h.contact==XrHandContact::Flush) {
					// The press was already delivered; finish its release.
					h.contact=h.contact==XrHandContact::Flush ? XrHandContact::Release:XrHandContact::Idle;return;
				}
				if(h.lostSince<0) h.lostSince=time;
				if(time-h.lostSince>k.lostSeconds) {
					if(h.contact==XrHandContact::One) out.cancelPress=true;
					h.contact=XrHandContact::Idle;h.dragging=false;h.lostSince=-1;
				}
			}
			return;
		}
		h.lostSince=-1;
		const auto tipIndex=f.joint[kXrJointIndexTip],tipMiddle=f.joint[kXrJointMiddleTip];
		const float pad=std::clamp(f.indexRadius,k.padMin,k.padMax);
		const float rawIndex=tipIndex.z-pad-f.surfaceIndex,rawMiddle=tipMiddle.z-pad-f.surfaceMiddle;
		// Smooth height only: lateral position stays unfiltered (and is frozen
		// at touch-down instead), so the pointer never lags the finger.
		if(!h.smoothed) {h.dIndex=rawIndex;h.dMiddle=rawMiddle;h.smoothed=true;}
		else {h.dIndex+=.5f*(rawIndex-h.dIndex);h.dMiddle+=.5f*(rawMiddle-h.dMiddle);}

		// ---- Pinch (thumb + index) with hysteresis. ----
		if(f.valid[kXrJointThumbTip]) {
			const auto thumb=f.joint[kXrJointThumbTip];
			const float gap=xrLength(xrSub(thumb,tipIndex));
			const auto point=xrScale(xrAdd(thumb,tipIndex),.5f);
			if(!h.pinch && gap<k.pinchEnter && h.contact==XrHandContact::Idle) {
				h.pinch=true;h.pinchStart=h.pinchPoint=point;h.navMoved=false;
				h.navPinch=inside(point,0) && point.z-f.surfacePinch<k.pinchNavHeight && point.z-f.surfacePinch>-.05f;
			} else if(h.pinch && gap>k.pinchExit) {h.pinch=false;h.navPinch=false;}
			if(h.pinch) h.pinchPoint=point;
		}
		h.pose=xrClassifyHand(f,h.pinch,k);
		const bool over=inside(tipIndex,0);

		// ---- Hover zone. ----
		h.hover=over && !h.pinch && h.dIndex<(h.hover ? k.hoverExit:k.hoverEnter) && h.dIndex>-.06f;

		// ---- Contact state machine. ----
		const bool poseTouch=h.pose==XrHandPose::Point || h.pose==XrHandPose::TwoFinger;
		switch(h.contact) {
		case XrHandContact::Idle: {
			h.pointer=tipIndex;
			if(rawIndex>=.5f*(k.touchEnter+k.touchExit)) h.primed=true;
			if(!over || !poseTouch || h.pinch || !h.primed) {h.below=0;break;}
			// Entry uses the unsmoothed height with a two-frame debounce, so a
			// quick tap on a real table (the finger stops AT the surface) is not
			// lost to filter lag; the exit uses the smoothed height and a much
			// wider threshold, so jitter cannot chatter.
			const bool indexDown=rawIndex<=k.touchEnter,middleDown=h.pose==XrHandPose::TwoFinger && rawMiddle<=k.touchEnter;
			h.below=(indexDown || middleDown) ? h.below+1:0;
			const bool instant=h.dIndex<=k.touchInstant || (h.pose==XrHandPose::TwoFinger && h.dMiddle<=k.touchInstant);
			if(h.below>=2 || instant) {
				h.contact=XrHandContact::Grace;h.contactStart=time;h.startedByIndex=indexDown || h.dIndex<=h.dMiddle;
				h.down=h.pointer=tipIndex;h.travel=0;h.dragging=false;h.below=0;
			}
			break;
		}
		case XrHandContact::Grace: {
			h.pointer=h.down;
			const float elapsed=float(time-h.contactStart);
			const bool touchIndex=h.dIndex<=k.twoContact,touchMiddle=h.dMiddle<=k.twoContact;
			const float spread=xrLateral(tipIndex,tipMiddle);
			if(touchIndex && touchMiddle && h.pose==XrHandPose::TwoFinger && spread>=k.twoMin && spread<=k.twoMax) {
				h.contact=XrHandContact::Two;h.twoPoint=xrScale(xrAdd(tipIndex,tipMiddle),.5f);h.down=h.twoPoint;break;
			}
			const bool lifted=std::min(h.dIndex,h.dMiddle)>=k.touchExit;
			if(lifted) {
				// A tap shorter than the grace period still clicks: deliver a
				// one-frame press at the touch-down point, then its release.
				h.contact=h.startedByIndex ? XrHandContact::Flush:XrHandContact::Idle;break;
			}
			const float wait=h.pose==XrHandPose::TwoFinger ? k.twoWindow:k.graceSeconds;
			if(elapsed>=wait) h.contact=h.startedByIndex && touchIndexOrNear(h,k) ? XrHandContact::One:XrHandContact::Void;
			break;
		}
		case XrHandContact::One: {
			h.travel=std::max(h.travel,xrLateral(tipIndex,h.down));
			if(!h.dragging && h.travel>=k.dragStart) h.dragging=true;
			h.pointer=h.dragging ? tipIndex:h.down;
			if(h.dIndex>=(h.dragging ? k.touchExitDrag:k.touchExit)) {
				out.tap=!h.dragging;h.contact=XrHandContact::Release;
			}
			break;
		}
		case XrHandContact::Two: {
			h.pointer=h.down;
			h.travel=std::max(h.travel,xrLateral(xrScale(xrAdd(tipIndex,tipMiddle),.5f),h.twoPoint));
			if(std::min(h.dIndex,h.dMiddle)>=k.touchExit) {
				if(time-h.contactStart<=k.twoMaxSeconds && h.travel<k.twoMaxTravel) {out.attackMove=true;out.attackPoint=h.twoPoint;}
				h.contact=XrHandContact::Idle;
			}
			break;
		}
		case XrHandContact::Void:
			h.pointer=h.down;
			if(std::min(h.dIndex,h.dMiddle)>=k.touchExit) h.contact=XrHandContact::Idle;
			break;
		case XrHandContact::Flush:
			h.pointer=h.down;out.tap=true;h.contact=XrHandContact::Release;
			break;
		case XrHandContact::Release:
			// One frame with the trigger up at the same point, so the click
			// lands exactly where the press did.
			h.contact=XrHandContact::Idle;
			break;
		}

		updateSwipe(h,f,inside,time,k,out);
	}
	static bool touchIndexOrNear(const Hand &h,const XrHandTuning &k) {return h.dIndex<k.touchExit;}

	template<class Inside> void updateSwipe(Hand &h,const XrHandFrame &f,const Inside &inside,double time,const XrHandTuning &k,XrHandGestureOutput &out) {
		const auto palm=f.joint[kXrJointPalm];
		bool open=f.valid[kXrJointPalm] && !h.pinch && h.contact==XrHandContact::Idle && inside(palm,k.swipeMargin);
		const float height=palm.z-f.surfaceIndex;
		open=open && height>=k.swipeMinHeight && height<=k.swipeMaxHeight;
		for(int base=kXrJointIndexMetacarpal;open && base<=kXrJointLittleMetacarpal;base+=5) {
			for(int j=1;j<=4;++j) open=open && f.valid[base+j];
			open=open && xrFingerExtension(f,base)>=k.openExtension;
		}
		if(!open) {h.trailCount=0;return;}
		// Drop samples older than the window, then append.
		int first=0;while(first<h.trailCount && time-h.trail[first].t>k.swipeWindow) ++first;
		if(first>0) {for(int i=first;i<h.trailCount;++i) h.trail[i-first]=h.trail[i];h.trailCount-=first;}
		if(h.trailCount==64) {for(int i=1;i<64;++i) h.trail[i-1]=h.trail[i];--h.trailCount;}
		h.trail[h.trailCount++]={time,palm};
		if(time<h.swipeReady || h.trailCount<3) return;
		// Any start sample inside the window may begin the stroke.
		float path=0,zLow=palm.z,zHigh=palm.z;
		for(int i=h.trailCount-2;i>=0;--i) {
			const auto &s=h.trail[i];
			path+=xrLateral(s.p,h.trail[i+1].p);zLow=std::min(zLow,s.p.z);zHigh=std::max(zHigh,s.p.z);
			const float net=xrLateral(palm,s.p),duration=float(time-s.t);
			if(net>=k.swipeTravel && duration>1e-4f && net/duration>=k.swipeSpeed &&
				net>=k.swipeStraight*path && zHigh-zLow<=k.swipeVertical*net) {
				out.cancelSwipe=true;h.swipeReady=time+k.swipeCooldown;h.trailCount=0;return;
			}
		}
	}

	void updateNavigation(const XrHandFrame *,const XrHandTuning &k,XrHandGestureOutput &out) {
		int active[2],count=0;
		// A pinch whose hand has left the probed area keeps its claim on the
		// hand but stops moving the map; coming back rebases, never jumps.
		for(int i=0;i<2;++i) if(hands[i].pinch && hands[i].navPinch && hands[i].usable) active[count++]=i;
		if(count!=navCount) {
			// Rebase on every one/two-hand transition: adding or removing a
			// pinch never jumps the map.
			if(count==0 && navCount>0) out.navEnded=true;
			navCount=count;navScaleEngaged=navTwistEngaged=false;
			if(count==1) {navPrevMid=hands[active[0]].pinchPoint;}
			if(count==2) {
				const auto a=hands[active[0]].pinchPoint,b=hands[active[1]].pinchPoint;
				navPrevMid=xrScale(xrAdd(a,b),.5f);navPrevVector=navStartVector=xrSub(b,a);
			}
			return;
		}
		if(count==0) return;
		if(count==1) {
			auto &h=hands[active[0]];
			if(!h.navMoved) {
				if(xrLateral(h.pinchPoint,h.pinchStart)<k.pinchDead) return;
				h.navMoved=true;navPrevMid=h.pinchPoint;return;
			}
			out.navActive=true;out.navMid=h.pinchPoint;
			out.navShift={h.pinchPoint.x-navPrevMid.x,h.pinchPoint.y-navPrevMid.y,0};
			navPrevMid=h.pinchPoint;return;
		}
		const auto a=hands[active[0]].pinchPoint,b=hands[active[1]].pinchPoint;
		const auto mid=xrScale(xrAdd(a,b),.5f);const XrVector3f vector={b.x-a.x,b.y-a.y,0};
		const float length=sqrtf(vector.x*vector.x+vector.y*vector.y);
		const float previous=sqrtf(navPrevVector.x*navPrevVector.x+navPrevVector.y*navPrevVector.y);
		const float start=sqrtf(navStartVector.x*navStartVector.x+navStartVector.y*navStartVector.y);
		float scale=1,yaw=0;
		if(length>=k.navMinSeparation && previous>=k.navMinSeparation && start>=k.navMinSeparation) {
			const auto angle=[](XrVector3f from,XrVector3f to) {return atan2f(from.x*to.y-from.y*to.x,from.x*to.x+from.y*to.y);};
			if(!navScaleEngaged && fabsf(logf(length/start))>k.navScaleEngage) navScaleEngaged=true;
			else if(navScaleEngaged) scale=length/previous;
			if(!navTwistEngaged && fabsf(angle(navStartVector,vector))>k.navTwistEngage) navTwistEngaged=true;
			else if(navTwistEngaged) yaw=angle(navPrevVector,vector);
		}
		// Keep the map point under the pinch midpoint there: mid = R*s*prev + shift.
		const float co=cosf(yaw),si=sinf(yaw);
		const XrVector3f turned={(co*navPrevMid.x-si*navPrevMid.y)*scale,(si*navPrevMid.x+co*navPrevMid.y)*scale,0};
		out.navActive=true;out.navScale=scale;out.navYaw=yaw;out.navMid=mid;
		out.navShift={mid.x-turned.x,mid.y-turned.y,0};
		navPrevMid=mid;navPrevVector=vector;
	}
};
