// GeneralsX @feature Hands 03/12/2026 Bare hands as a virtual controller.
// Menus, panels, dialogs and the world trigger state machine keep reading one
// XrControllerState; this header decides who fills it (controllers or hands)
// and turns hand data into that state. Pure and host-testable: no OpenXR or
// engine calls.
//
//   far windows  -> the system aim ray of one hand, index pinch = trigger
//   board touch  -> a ray straight down the board normal through the
//                   fingertip, "touching" = trigger (XrHandGestures.h)
//
// In hand mode the aim always stays valid. Hands drop out of camera view all
// the time (looking up at a window, resting them): that must not cancel an
// armed order the way a lost controller does. With nothing to point with, the
// state carries a harmless hidden ray instead.
#pragma once
#include "XrHandedness.h"
#include "XrHandGestures.h"
#include "XrDiagnostics.h"

// One hand's far pointer (XR_FB_hand_tracking_aim), index 0 = physical left.
struct XrHandRay {
	bool active=false;    // hand is tracked at all
	bool aimValid=false;  // runtime provides an aim pose
	bool pinching=false;  // index pinch
	bool blocked=false;   // system gesture, or a pinch that belongs to the board
	XrPosef aim={{0,0,0,1},{0,0,0}};
	XrVector3f tip={};bool tipValid=false; // index fingertip, for direct typing
	bool usable() const {return active && aimValid && !blocked;}
};
// The board pointer produced by the gesture recognizer, when a finger hovers
// over or touches the board.
struct XrHandTouch {
	bool active=false,select=false;
	XrPosef aim={{0,0,0,1},{0,0,0}};
};
enum class XrInputSource {Controllers,Hands};

struct XrHandControls {
	XrInputSource source=XrInputSource::Controllers;
	long long pendingSince=0;
	int owner=1;          // hand that currently carries the far pointer
	bool ownerHeld=false; // its pinch is down: ownership is locked
	bool settle=false;    // just switched to hands: wait for a release first

	// Who owns input this frame. Switching waits 250 ms so a hand passing
	// through view, or a controller briefly losing tracking, changes nothing.
	// A pressed controller button takes over at once.
	XrInputSource arbitrate(bool enabled,bool handsActive,bool controllerTracked,bool controllerBusy,
		bool exclusiveHands,long long time,bool preferLeft) {
		// exclusiveHands: the runtime only reports bare hands (never poses
		// synthesized from a held controller), so tracked hands mean the
		// controllers were put down even if they still sit in view.
		bool wantHands=false;
		if(enabled && !controllerBusy) {
			if(handsActive) wantHands=exclusiveHands || !controllerTracked;
			else wantHands=source==XrInputSource::Hands && !controllerTracked;
		}
		const auto want=wantHands ? XrInputSource::Hands:XrInputSource::Controllers;
		if(want==source) {pendingSince=0;return source;}
		const bool immediate=!enabled || controllerBusy;
		if(!immediate) {
			if(!pendingSince) pendingSince=time;
			if(time-pendingSince<250000000LL) return source;
		}
		source=want;pendingSince=0;
		owner=preferLeft ? 0:1;ownerHeld=false;settle=source==XrInputSource::Hands;
		return source;
	}

	// Nothing to point with: a hidden ray far below the room that can hit no
	// panel, with every button up. Valid, so armed orders survive it.
	static XrControllerState idle() {
		XrControllerState out;
		out.hand=1;out.aimValid=true;out.rayHidden=true;
		out.aim={{-.70710678f,0,0,.70710678f},{0,-50,0}};
		return out;
	}
	// The controllers went quiet while bare hands are in view: the 250 ms
	// handoff is running. Raw controller state would report a lost aim now and
	// cancel whatever order is armed, so the caller substitutes idle().
	bool handoffPending() const {return source==XrInputSource::Controllers && pendingSince!=0;}

	// hand: 1 = far pointer or idle, 2 = board touch.
	XrControllerState compose(const XrHandRay (&rays)[2],const XrHandTouch &touch,bool menu) {
		XrControllerState out;
		out.hand=1;out.aimValid=true;out.back=menu;out.buttonsHeld=menu;
		const bool anyPinch=(rays[0].active && rays[0].pinching) || (rays[1].active && rays[1].pinching);
		if(settle && !anyPinch && !(touch.active && touch.select) && !menu) settle=false;
		for(int i=0;i<2;++i) {
			out.physicalAim[i]=rays[i].aim;out.physicalAimValid[i]=rays[i].usable();
			out.physicalSelect[i]=rays[i].usable() && rays[i].pinching && !settle;
			out.physicalGrip[i]={rays[i].aim.orientation,rays[i].tip};
			out.physicalGripValid[i]=rays[i].usable() && rays[i].tipValid;
		}
		if(touch.active) {
			out.hand=2;out.aim=touch.aim;out.select=touch.select && !settle;out.rayHidden=true;
			ownerHeld=false;
			return out;
		}
		// Far pointer: a held pinch keeps its hand; otherwise the hand that
		// starts pinching takes over, or the only hand that can point.
		if(ownerHeld && !(rays[owner].usable() && rays[owner].pinching)) ownerHeld=false;
		bool fresh=false;
		if(!ownerHeld) {
			const int other=1-owner;
			const bool ownerPinch=rays[owner].usable() && rays[owner].pinching;
			if(rays[other].usable() && ((rays[other].pinching && !ownerPinch) || !rays[owner].usable())) {
				owner=other;fresh=true;
			}
		}
		const auto &ray=rays[owner];
		if(!ray.usable()) {
			out.aim=idle().aim;out.rayHidden=true;
			ownerHeld=false;
			return out;
		}
		out.aim=ray.aim;
		// The hand that just took over hovers for one frame before its pinch
		// counts, exactly like a controller that must point before it clicks.
		out.select=ray.pinching && !fresh && !settle;
		ownerHeld=out.select;
		return out;
	}
};

// Everything the per-frame hand glue (XrHandInput.h) keeps between frames.
struct XrHandInputState {
	XrHandControls controls;
	XrHandGestures gestures;
	XrHandTuning tuning;
	float snapMetres=.008f;
	bool boardLive=false,wasHands=false;
	// Just handed back to the controllers: their buttons count again only
	// after one frame with all of them released.
	bool controllerSettle=false;
	// Pinch zoom changes the saved map zoom; write it once, when the drag ends.
	bool zoomDirty=false;
	XrTime lastBoardTime=0;
	// Room-space click offset onto a unit beside the fingertip; frozen while
	// that finger is down so press and release hit the same thing.
	XrVector3f snap[2]={};
	// Heights (metres above the board plane) of what is under each fingertip
	// and of the unit its click snaps to; they set where the down-ray starts.
	float top[2]={},snapTop[2]={};
	// Feedback for the board decoration pass.
	bool pointerValid[2]={},touching[2]={};
	XrVector3f pointerRoom[2]={};
	struct Ripple {XrVector3f room={};XrTime start=0;int kind=0;bool live=false;};
	Ripple ripples[4];int nextRipple=0;
	unsigned frames=0;
	// What the recognizer decided, for the on-screen diagnostics.
	XrHandDiag diag;
	void addRipple(XrVector3f room,XrTime time,int kind) {
		ripples[nextRipple]={room,time,kind,true};nextRipple=(nextRipple+1)%4;
	}
};
