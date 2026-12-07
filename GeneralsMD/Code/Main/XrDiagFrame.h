// GeneralsX @feature Hands 03/12/2026 Per-frame glue for the on-screen
// diagnostics: decides whether the readout shows, keeps it in front of the
// head, and repaints it a few times a second from the live hand and frame
// state. Included by XrHello.cpp after XrHandInput.h.
#pragma once
#include "XrDiagHud.h"
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

// Live control without a rebuild, e.g.
//   adb shell setprop debug.gxdiag.on 1        (0 = force off, unset = menu)
//   adb shell setprop debug.gxdiag.y_cm 20
static void xrDiagReadProps(XrHello &x) {
#ifdef __ANDROID__
	const auto prop=[](const char *name,float fallback,float lo,float hi) {
		char value[PROP_VALUE_MAX]={};
		if(__system_property_get(name,value)<=0) return fallback;
		char *end=nullptr;const float parsed=strtof(value,&end);
		return end!=value && std::isfinite(parsed) ? std::clamp(parsed,lo,hi):fallback;
	};
	auto &d=x.diag;
	d.forced=int(prop("debug.gxdiag.on",-1,-1,1));
	d.right=prop("debug.gxdiag.x_cm",XrDiagHud::kRight*100,-60,60)*.01f;
	d.up=prop("debug.gxdiag.y_cm",XrDiagHud::kUp*100,-60,60)*.01f;
	d.ahead=prop("debug.gxdiag.dist_cm",XrDiagHud::kAhead*100,40,200)*.01f;
	d.width=prop("debug.gxdiag.width_cm",XrDiagHud::kWidth*100,20,120)*.01f;
	// The benchmark reads its numbers from the readout's log line.
	if(x.bench.active()) {d.forced=1;d.logEveryMs=1000;}
#else
	(void)x;
#endif
}

static bool xrDiagEnabled(const XrHello &x) {
	return x.gameBooted && (x.diag.forced>=0 ? x.diag.forced!=0:x.layout.diagnostics!=0);
}

// Once per rendered frame, after the game frame and before the eyes.
static void updateDiagnostics(XrHello &x,const XrView *views,const XrControllerState &controls,XrTime time) {
	auto &d=x.diag;
	if((d.frames++%144)==0) xrDiagReadProps(x);
	const bool enabled=xrDiagEnabled(x);
	d.setMetrics(x.session,enabled);
	d.visible=false;d.hudMs=0;
	if(!enabled) return;
	const double started=xrPerfNow();
	// Head-locked, one pose for both eyes so it sits at a real depth.
	const auto head=xrScale(xrAdd(views[0].pose.position,views[1].pose.position),.5f);
	const auto a=views[0].pose.orientation;auto b=views[1].pose.orientation;
	if(a.x*b.x+a.y*b.y+a.z*b.z+a.w*b.w<0) b={-b.x,-b.y,-b.z,-b.w};
	const auto facing=xrNormalize({a.x+b.x,a.y+b.y,a.z+b.z,a.w+b.w});
	d.surface.pose={facing,xrAdd(head,xrRotate(facing,{d.right,d.up,-d.ahead}))};
	d.surface.width=d.width;
	d.visible=!x.loadingPresentation;
	if(started>=d.nextPaint || !d.allocated) {
		d.nextPaint=started+200;
		d.perf.publish(started);
		d.queryMetrics(x.session);
		d.gpu.sample();
		const auto &h=x.handInput;
		XrDiagInfo info;
		// GeneralsX @feature Vulkan 04/12/2026 The title names the renderer in use:
		// the Vulkan build can be started on OpenGL ES (debug.gxvk.backend=gles).
		info.title=d.variant==XrBuildVariant::Vulkan && !g_xrVk.active ? "ZH XR VK-GL":xrBuildVariantTitle(d.variant);
		info.build=XrGameBoot_BuildNumber();
		xrStereoExtent(x.viewWidth,x.viewHeight,info.eyeWidth,info.eyeHeight,x.layout.resolutionTier);
		info.quality=x.layout.resolutionTier==2 ? "ULTRA+":x.layout.resolutionTier==1 ? "HIGH":"BALANCED";
		info.stereo=!x.stereoVisible ? "FLAT":x.performance.multiviewStereo ? "MULTIVIEW":x.performance.atlasStereo ? "ATLAS":"REFERENCE";
		info.source=!x.hands.available ? 3:!x.layout.handInput ? 2:h.wasHands ? 1:0;
		info.boardLive=h.boardLive;info.select=controls.select;
		if(h.wasHands) {
			if(controls.hand==2) info.touchOwner=h.gestures.owner;
			else if(!controls.rayHidden) info.rayOwner=h.controls.owner;
		}
		for(int i=0;i<2;++i) {
			const auto &joints=x.hands.joints[i];
			info.handActive[i]=joints.active;info.handTracked[i]=joints.tracked;
			info.pinchStrength[i]=x.hands.pinchStrength[i];
			if(joints.active && joints.valid[kXrJointThumbTip] && joints.valid[kXrJointIndexTip])
				info.pinchGap[i]=xrLength(xrSub(joints.position[kXrJointThumbTip],joints.position[kXrJointIndexTip]));
		}
		info.snapMetres=h.snapMetres;info.now=double(time)*1e-9;
		d.canvas.clear();
		xrDiagCompose(d.canvas,info,d.perf,d.runtime,h.gestures,h.diag,h.tuning);
		d.upload();
		if(started>=d.nextLog) {
			// The same numbers for adb logcat -s gx-xr, when nobody can read
			// them off the headset.
			d.nextLog=started+d.logEveryMs;
			const auto &p=d.perf;
			// drop = compositor frames dropped since the previous line / in total;
			// lf = logic frame, tick = logic ticks per second, draws = per frame.
			const float dropTotal=d.runtime.dropped,dropped=xrDiagSince(dropTotal,d.droppedLogged);
			// GeneralsX @feature Vulkan 07/12/2026 The same two numbers in the
			// trace (debug.gxvk.trace, gxvk_host.h), as they stand in this line.
			gxvk_Trace(GXVK_TRACE_DROPS,(long long)dropped,(long long)dropTotal,0);
			XR_LOG("D1 fps=%.1f/%.0f frame=%.1f max=%.1f stale=%u game=%.1f eyes=%.1f hands=%.2f hud=%.2f wait=%.1f gpu=%.1fms/%.0f%% cpu=%.1fms/%.0f%% drop=%.0f/%.0f lf=%u tick=%.1f draws=%.0f | source=%d board=%d(%s) down=%u tap=%u drag=%u atk=%u swipe=%u void=%u cancel=%u lostL=%u lostR=%u last=%s",
				p.fps,p.periodMs>0 ? 1000/p.periodMs:0.0f,p.shown.frame,p.shown.frameMax,p.staleTotal,p.shown.engine,p.shown.eyes,
				p.shown.hands,p.shown.hud,p.shown.wait,d.runtime.appGpuMs,d.runtime.gpuPercent,d.runtime.appCpuMs,d.runtime.cpuPercent,
				dropped,dropTotal,XrGameBoot_LogicFrame(),p.tick,p.draws,info.source,int(h.boardLive),h.diag.block,h.diag.downs,h.diag.taps,h.diag.drags,h.diag.attackMoves,
				h.diag.swipes,h.diag.voids,h.diag.cancels,h.diag.hand[0].lost,h.diag.hand[1].lost,h.diag.last[0] ? h.diag.last:"-");
			d.gpu.log();
		}
	}
	d.hudMs=xrPerfNow()-started;
}
