// GeneralsX @feature Hands 03/12/2026 Per-frame glue between hand tracking,
// the gesture recognizer and the game, in two steps:
//   updateHandSource  right after the controllers are polled: decides who
//                     owns input and returns the state early consumers (the
//                     virtual keyboard, Back) read;
//   updateHandBoard   once this frame's head pose and workspace are known to
//                     be good: runs the board gestures, applies everything
//                     that is not a plain trigger (attack-move, cancel, map
//                     dragging) and returns the final controller state.
// Included by XrHello.cpp after XrInteraction.h.
#pragma once
#include "XrHandControls.h"
#include "XrHandGestures.h"
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

// Live tuning without a rebuild, e.g.
//   adb shell setprop debug.gxhand.enter_mm 5
// Values are re-read every couple of seconds; unset keys keep their default.
static void xrHandReadTuning(XrHello &x) {
#ifdef __ANDROID__
	const auto prop=[](const char *name,float fallback,float lo,float hi) {
		char value[PROP_VALUE_MAX]={};
		if(__system_property_get(name,value)<=0) return fallback;
		char *end=nullptr;const float parsed=strtof(value,&end);
		return end!=value && std::isfinite(parsed) ? std::clamp(parsed,lo,hi):fallback;
	};
	auto &h=x.handInput;const XrHandTuning d;
	const float mm=.001f;
	h.tuning.touchEnter=prop("debug.gxhand.enter_mm",d.touchEnter/mm,-10,30)*mm;
	h.tuning.touchExit=prop("debug.gxhand.exit_mm",d.touchExit/mm,2,60)*mm;
	h.tuning.touchExitDrag=prop("debug.gxhand.exit_drag_mm",d.touchExitDrag/mm,2,80)*mm;
	h.tuning.hoverEnter=prop("debug.gxhand.hover_mm",d.hoverEnter/mm,20,300)*mm;
	h.tuning.hoverExit=h.tuning.hoverEnter+.03f;
	h.tuning.dragStart=prop("debug.gxhand.drag_mm",d.dragStart/mm,5,80)*mm;
	h.tuning.pinchEnter=prop("debug.gxhand.pinch_mm",d.pinchEnter/mm,5,40)*mm;
	h.tuning.pinchExit=h.tuning.pinchEnter*2;
	h.tuning.pinchNavHeight=prop("debug.gxhand.pan_height_mm",d.pinchNavHeight/mm,30,500)*mm;
	h.tuning.swipeSpeed=prop("debug.gxhand.swipe_speed",d.swipeSpeed,.2f,4);
	h.tuning.swipeTravel=prop("debug.gxhand.swipe_mm",d.swipeTravel/mm,50,600)*mm;
	h.snapMetres=prop("debug.gxhand.snap_mm",8,0,25)*mm;
	x.handVideoLag=XrDuration(prop("debug.gxhand.lag_ms",40,0,150)*1e6f);
#else
	(void)x;
#endif
}

static void xrHandRays(const XrHello &x,XrHandRay (&rays)[2]) {
	for(int i=0;i<2;++i) {
		auto &ray=rays[i];const auto &joints=x.hands.joints[i];
		ray.active=joints.active;ray.aimValid=x.hands.aimValid[i];ray.aim=x.hands.aim[i];
		ray.pinching=x.hands.pinching[i];ray.blocked=x.hands.systemGesture[i];
		ray.tip=joints.position[kXrJointIndexTip];ray.tipValid=joints.valid[kXrJointIndexTip];
	}
}

static XrControllerState updateHandSource(XrHello &x,const XrControllerState &controller,XrTime time) {
	auto &h=x.handInput;
	if((h.frames++%144)==0) xrHandReadTuning(x);
	for(int i=0;i<2;++i) {
		h.pointerValid[i]=h.touching[i]=false;
		h.diag.tracking(i,x.hands.joints[i].active,x.hands.joints[i].tracked);
	}
	const bool enabled=x.layout.handInput!=0 && x.hands.available;
	const bool controllerTracked=controller.physicalAimValid[0] || controller.physicalAimValid[1];
	const bool controllerBusy=controller.select || controller.secondary || controller.buttonsHeld ||
		controller.grip[0] || controller.grip[1] || controller.tilt ||
		fabsf(controller.pan.x)>.25f || fabsf(controller.pan.y)>.25f ||
		fabsf(controller.zoom.x)>.25f || fabsf(controller.zoom.y)>.25f;
	const auto source=h.controls.arbitrate(enabled,x.hands.anyActive(),controllerTracked,controllerBusy,
		x.hands.sourceAvailable,time,x.layout.leftHanded);
	if(source!=XrInputSource::Hands) {
		if(h.wasHands) {
			// A finger still down must not turn into a click on the way out,
			// and neither may the button that took over.
			h.gestures.reset();h.boardLive=false;XrGameBoot_CancelSpatialGesture();
			if(h.zoomDirty) {x.layoutDirty=true;h.zoomDirty=false;}
			h.controllerSettle=true;
			XR_LOG("H3 input source -> controllers");
		}
		h.wasHands=false;
		if(h.controllerSettle) {
			if(!controllerBusy) h.controllerSettle=false;
			else {
				XrControllerState quiet=controller;
				quiet.select=quiet.secondary=quiet.back=quiet.recenter=quiet.upright=false;
				quiet.arrange=quiet.preset=quiet.homeBase=quiet.tilt=quiet.buttonsHeld=false;
				quiet.grip[0]=quiet.grip[1]=quiet.physicalSelect[0]=quiet.physicalSelect[1]=false;
				quiet.pan=quiet.zoom=quiet.leftStick=quiet.rightStick={};
				return quiet;
			}
		}
		// Controllers put down, bare hands in view, handoff still counting:
		// a lost controller aim would cancel the armed order. Hold still.
		if(enabled && x.hands.anyActive() && !controllerTracked && !controllerBusy) return XrHandControls::idle();
		return controller;
	}
	if(!h.wasHands) {
		h.gestures.reset();h.lastBoardTime=0;
		XR_LOG("H3 input source -> hands (aim=%d exclusive=%d)",int(x.hands.aimAvailable),int(x.hands.sourceAvailable));
	}
	h.wasHands=true;
	// What the virtual keyboard and Back need before the board is evaluated.
	XrHandRay rays[2];xrHandRays(x,rays);
	auto early=XrHandControls::idle();
	early.back=early.buttonsHeld=x.hands.menuPressed[0] || x.hands.menuPressed[1];
	for(int i=0;i<2;++i) {
		early.physicalAim[i]=rays[i].aim;early.physicalAimValid[i]=rays[i].usable();
		early.physicalSelect[i]=rays[i].usable() && rays[i].pinching && !h.controls.settle;
		early.physicalGrip[i]={rays[i].aim.orientation,rays[i].tip};
		early.physicalGripValid[i]=rays[i].usable() && rays[i].tipValid;
	}
	return early;
}

static XrControllerState updateHandBoard(XrHello &x,const XrControllerState &early,XrTime time) {
	auto &h=x.handInput;
	if(!h.wasHands) {h.diag.idle("");return early;}
	// Frames were skipped (tracking lost, session paused): whatever was in
	// progress is stale. Drop it without a click.
	if(h.lastBoardTime && time-h.lastBoardTime>150000000) {h.gestures.reset();XrGameBoot_CancelSpatialGesture();}
	h.lastBoardTime=time;

	// The board takes touches only while it is the live, unobstructed game.
	const auto &board=x.surfaces[1];
	const bool boardLive=x.gameBooted && x.interactiveGame && x.stereoWorld && x.splitVisible && x.stereoVisible &&
		!x.arranging && !x.menu.open && !x.scene.placing && !x.diorama && !x.recoveryVisible && !x.roomPoseLost &&
		!x.keyboard.visible && !x.loadingPresentation && x.observer.mode==XrObserverMode::Off &&
		x.state==XR_SESSION_STATE_FOCUSED && std::isfinite(board.width) && board.width>.01f && !XrGameBoot_ExpandedUI();
	const float aspect=boardLive ? surfaceAspect(1):0;
	const float halfWidth=board.width*.5f,halfDepth=board.width*aspect*.5f;
	const auto toRoom=[&](XrVector3f metres) {return xrBoardToRoom(board,xrScale(metres,1/board.width));};
	// Probes just off the edge use the nearest point of the board, so a hand
	// sweeping across the rim keeps a height reference.
	const auto probe=[&](XrVector3f metres,bool units,float snap,XrHandSurface &surface) {
		const XrVector3f inside={std::clamp(metres.x,-halfWidth+.002f,halfWidth-.002f),
			std::clamp(metres.y,-halfDepth+.002f,halfDepth-.002f),metres.z};
		if(xrLateral(inside,metres)>.15f || metres.z>.60f || metres.z<-.15f) return false;
		return XrGameBoot_HandSurface(board,toRoom(inside),units,snap,surface);
	};
	XrHandFrame frames[2];bool lowOverBoard[2]={};
	if(boardLive && aspect>0) for(int i=0;i<2;++i) {
		const auto &joints=x.hands.joints[i];auto &f=frames[i];
		f.active=joints.active;f.tracked=joints.tracked;
		if(!joints.active) continue;
		for(int j=0;j<kXrHandJointCount;++j) {
			f.valid[j]=joints.valid[j];
			f.joint[j]=xrScale(xrRoomToBoard(board,joints.position[j]),board.width);
		}
		const float radius=joints.radius[kXrJointIndexTip];
		if(radius>.003f && radius<.02f) f.indexRadius=radius;
		if(!f.valid[kXrJointIndexTip]) continue;
		const auto tip=f.joint[kXrJointIndexTip];
		const bool idle=!h.gestures.inContact(i);
		XrHandSurface under;
		if(!probe(tip,true,idle ? h.snapMetres:0,under)) continue;
		f.surfaceValid=true;f.surfaceIndex=under.top;f.surfaceMiddle=under.top;f.surfacePinch=under.ground;
		h.top[i]=under.top;
		h.diag.hand[i].surfaceTop=under.top;
		if(idle) h.diag.hand[i].snapped=under.snapped;
		if(idle) {h.snap[i]=under.snapped ? under.snap:XrVector3f{};h.snapTop[i]=under.snapped ? under.snapTop:under.top;}
		XrHandSurface other;
		if(f.valid[kXrJointMiddleTip]) {
			const auto middle=f.joint[kXrJointMiddleTip];
			if(probe(middle,middle.z-under.top<.10f,0,other)) f.surfaceMiddle=other.top;
		}
		if(f.valid[kXrJointThumbTip] && probe(xrScale(xrAdd(f.joint[kXrJointThumbTip],tip),.5f),false,0,other))
			f.surfacePinch=other.ground;
		lowOverBoard[i]=fabsf(tip.x)<=halfWidth && fabsf(tip.y)<=halfDepth && tip.z-under.ground<.20f;
	}
	XrHandGestureOutput out;
	if(boardLive && aspect>0) out=h.gestures.update(frames,halfWidth,halfDepth,double(time)*1e-9,h.tuning);
	else if(h.boardLive) {h.gestures.reset();XrGameBoot_CancelSpatialGesture();}
	h.boardLive=boardLive && aspect>0;
	if(h.boardLive) h.diag.observe(h.gestures,out,frames,double(time)*1e-9);
	else h.diag.idle(!x.gameBooted ? "NO GAME":!x.interactiveGame ? "SHELL":
		!x.stereoWorld || !x.splitVisible || !x.stereoVisible ? "2D VIEW":x.arranging ? "ARRANGE":x.menu.open ? "MENU":
		x.scene.placing ? "PLACING":x.diorama ? "DIORAMA":x.recoveryVisible ? "RECOVER":x.roomPoseLost ? "NO ROOM":
		x.keyboard.visible ? "KEYS":x.loadingPresentation ? "LOADING":x.observer.mode!=XrObserverMode::Off ? "OBSERVE":
		x.state!=XR_SESSION_STATE_FOCUSED ? "UNFOCUS":XrGameBoot_ExpandedUI() ? "BIG UI":"NO BOARD");
	// Hands took over with something already held: let go of it first.
	if(h.controls.settle) {out.tap=out.attackMove=out.cancelSwipe=false;out.navActive=false;}

	if(out.cancelPress) XrGameBoot_CancelSpatialGesture();
	if(out.attackMove) {
		const auto at=toRoom(out.attackPoint);
		const bool issued=XrGameBoot_HandAttackMove(board,at);
		if(issued) h.addRipple(at,time,1);
		XR_LOG("H5 two-finger tap at board (%.3f,%.3f) m -> attack-move %s",out.attackPoint.x,out.attackPoint.y,
			issued ? "issued":"ignored (nothing selected, off the map, or an order is armed)");
	}
	if(out.cancelSwipe) {XrGameBoot_HandCancel();XR_LOG("H5 palm swipe -> cancel / deselect");}
	if(out.navActive) {
		// Zoom has limits the recognizer does not know (the saved map zoom and
		// the renderer's span). Apply what fits, then place the map so the
		// pinched point stays under the pinch at that scale.
		float scale=1;
		if(out.navScale!=1 && XrGameBoot_CanAdjustWorld()) {
			const float wanted=std::clamp(out.navScale,.8f,1.25f);
			const float zoom=std::clamp(x.worldZoom/wanted,.5f,3.0f);
			scale=XrGameBoot_HandZoomRoom(x.worldZoom/zoom);
			if(scale!=1) {x.worldZoom=std::clamp(x.worldZoom/scale,.5f,3.0f);h.zoomDirty=true;}
		}
		const float requested=out.navScale>1e-3f ? out.navScale:1;
		const XrVector3f turned={(out.navMid.x-out.navShift.x)/requested,(out.navMid.y-out.navShift.y)/requested,0};
		const float shiftX=out.navMid.x-turned.x*scale,shiftY=out.navMid.y-turned.y*scale;
		if(XrGameBoot_HandNavigate(shiftX/board.width,shiftY/board.width,out.navYaw,scale) || scale!=1) x.cameraCustom=true;
		if((h.frames%72)==0) XR_LOG("H6 map drag shift=(%.3f,%.3f) m scale=%.3f yaw=%.3f",shiftX,shiftY,scale,out.navYaw);
	} else if(h.zoomDirty) {x.layoutDirty=true;h.zoomDirty=false;} // saved by the next idle frame
	if(out.tap && out.owner>=0) {
		h.addRipple(xrAdd(toRoom(out.pointer),h.snap[out.owner]),time,0);
		XR_LOG("H4 tap hand=%d board=(%.3f,%.3f) m snapped=%d",out.owner,out.pointer.x,out.pointer.y,
			int(xrLength(h.snap[out.owner])>0));
	}
	for(int i=0;i<2 && h.boardLive;++i) {
		h.touching[i]=out.touching[i];
		if(!frames[i].active || !frames[i].valid[kXrJointIndexTip]) continue;
		h.pointerValid[i]=true;
		h.pointerRoom[i]=i==out.owner ? xrAdd(toRoom(out.pointer),h.snap[i]):x.hands.joints[i].position[kXrJointIndexTip];
	}

	XrHandTouch touch;
	if(h.boardLive && out.owner>=0 && out.hover) {
		// Straight down the board normal, from just above the finger and above
		// whatever it is about to press: high enough to meet a roof from the
		// top, low enough that no window hanging over the table is in the way.
		const int owner=out.owner;
		const XrVector3f above={out.pointer.x,out.pointer.y,
			std::max(out.pointer.z,std::max(h.top[owner],h.snapTop[owner]))+.03f};
		touch.active=true;touch.select=out.select;
		touch.aim={board.pose.orientation,xrAdd(toRoom(above),h.snap[owner])};
	}
	XrHandRay rays[2];xrHandRays(x,rays);
	// A hand working low over the board never also fires a far ray.
	for(int i=0;i<2;++i) rays[i].blocked=rays[i].blocked || (h.boardLive && (lowOverBoard[i] || out.navPinch[i] ||
		out.touching[i] || h.gestures.hands[i].hover));
	return h.controls.compose(rays,touch,early.back);
}
