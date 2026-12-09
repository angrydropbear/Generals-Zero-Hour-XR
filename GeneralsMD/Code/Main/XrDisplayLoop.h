// GeneralsX @feature Vulkan 06/12/2026 Display mode (debug.gxvk.present): the
// display thread's loop and the game's thread's side of it. What the two
// share, and what the mode is for, is in XrDisplayThread.h. Included by
// XrHello.cpp after renderEye().
//
// Who calls what of OpenXR:
//  - the display thread: xrWaitFrame, xrBeginFrame, xrEndFrame, the eye
//    images (acquire, wait, release) and xrLocateViews for the eyes it draws;
//  - the game's thread: everything else, as before (events, the session's
//    begin and end, actions, hands, the views its own frame is made for).
// The four calls that may use the Vulkan queue go between gxvk_QueueLock and
// gxvk_QueueUnlock, as the Vulkan binding of OpenXR asks.
#pragma once
#include "XrReaim.h"
#include <chrono>
#include <fcntl.h>
#include <unistd.h>

static void xrDisplayRelease(void *payload) {delete static_cast<XrDisplayScene *>(payload);}

// The GPU's clock in MHz, -1 if it cannot be read (XrDiagHud.h reads the same
// file). The governor lowers it while the GPU has little to do, and the
// frames after take that much longer: the trace shows it at every wake-up.
static long long xrDisplayClock(XrDisplayThread &d) {
#if defined(__ANDROID__)
	if(d.clockFile==-2) d.clockFile=open("/sys/class/kgsl/kgsl-3d0/gpuclk",O_RDONLY|O_CLOEXEC);
	if(d.clockFile<0) {d.clockFile=-1;return -1;}
	char text[32];
	const ssize_t got=pread(d.clockFile,text,sizeof(text)-1,0);
	if(got<=0) return -1;
	text[got]=0;
	return atoll(text)/1000000;
#else
	(void)d;return -1;
#endif
}
// The queue's lock, with the wait for it counted (D3).
static void xrDisplayLock(XrDisplayThread &d) {const double t=xrPerfNow();gxvk_QueueLock();d.locked+=xrPerfNow()-t;}

// ---- The display thread ------------------------------------------------------

// The world picture's matrix for an eye that is no longer where the picture
// was drawn from. False: there is none worth using, the picture is shown as
// it is.
static bool xrDisplayReaim(const XrDisplayScene &scene,int eye,const XrPosef &pose,const XrFovf &fov,float rows[9]) {
	// The projection the world picture was drawn with (xrWorldEyeClip); near
	// and far play no part in where a point lands.
	float proj[16],view[16],was[16],now[16];
	matPerspectiveFromFov(proj,scene.fov[eye],.05f,100);matViewFromPose(view,scene.pose[eye]);matMultiply(was,proj,view);
	matPerspectiveFromFov(proj,fov,.05f,100);matViewFromPose(view,pose);matMultiply(now,proj,view);
	double planeWas[9],planeNow[9];
	if(scene.observer) {xrReaimFar(was,planeWas);xrReaimFar(now,planeNow);}
	else {
		const auto p=scene.board.pose.position;
		const auto u=xrRotate(scene.board.pose.orientation,{1,0,0}),v=xrRotate(scene.board.pose.orientation,{0,1,0});
		const float origin[3]={p.x,p.y,p.z},alongU[3]={u.x,u.y,u.z},alongV[3]={v.x,v.y,v.z};
		xrReaimPlane(was,origin,alongU,alongV,planeWas);xrReaimPlane(now,origin,alongU,alongV,planeNow);
	}
	return xrReaimMatrix(planeWas,planeNow,rows);
}

// One eye's kept draws, made for where the eye is now. Inside an eye pass.
// Returns whether the world picture was re-aimed.
static bool xrDisplayEye(XrHello &x,const XrDisplayScene &scene,int eye,const XrPosef &pose,const XrFovf &fov) {
	XrDisplayThread &d=x.display;
	// renderEye's own matrices, by the same functions in the same order: with
	// the eye where the game's frame had it, every draw comes out bit for bit
	// as the game's thread would have made it.
	float proj[16],view[16],viewModel[16];
	matPerspectiveFromFov(proj,fov,0.05f,100.0f);
	matViewFromPose(view,pose);
	const bool same=memcmp(&pose,&scene.pose[eye],sizeof(pose))==0 && memcmp(&fov,&scene.fov[eye],sizeof(fov))==0;
	const XrVkList &list=scene.eye[eye];
	bool ray=false,moved=false;
	for(const XrVkKept &kept:list.items) {
		XrVkConstants constants=kept.constants;
		switch(kept.kind) {
		case XR_VK_KEPT_MODEL:
			matMultiply(viewModel,view,kept.constants.mvp);matMultiply(constants.mvp,proj,viewModel);
			break;
		case XR_VK_KEPT_STEREO: {
			float rows[9];
			if(same || !d.reaim || kept.draw.program!=g_xrVk.quadArray) break;
			// Edge-on to the board there is nothing of it to see, and the picture
			// as drawn would stand where the board is not.
			if(!xrDisplayReaim(scene,eye,pose,fov,rows)) continue;
			XrVkReaimConstants aimed;aimed.set(kept.constants,rows);
			list.play(kept,&aimed,int(sizeof(aimed)),g_xrVk.reaim);
			moved=true;
			continue;
		}
		case XR_VK_KEPT_RAY: {
			float model[16];
			ray=xrRayRibbon(model,scene.rayStart,scene.rayEnd,pose.position,scene.aspect);
			if(!ray) continue;
			matMultiply(viewModel,view,model);matMultiply(constants.mvp,proj,viewModel);
			break;
		}
		case XR_VK_KEPT_CURSOR: {
			if(!ray) continue;
			XrSurface cursor;cursor.pose={pose.orientation,scene.rayEnd};cursor.width=.014f;
			float cm[16],cs[16],model[16];surfaceMatrix(cursor,cm);matScale(cs,1,1/scene.aspect,1);
			matMultiply(model,cm,cs);matMultiply(viewModel,view,model);matMultiply(constants.mvp,proj,viewModel);
			break;
		}
		case XR_VK_KEPT_HANDS:
			if(scene.hands) d.hands.draw(scene.hand[0],scene.hand[1],proj,view,pose.position,scene.ghost,scene.handStates);
			continue;
		default: break; // on the screen, or the depth buffer's clear: as kept
		}
		list.play(kept,&constants,int(sizeof(constants)));
	}
	return moved;
}

// Both eyes into the runtime's images. False: no eyes this refresh (the room
// alone is shown); the frame goes on.
static bool xrDisplayEyes(XrHello &x,const XrDisplayScene &scene,const XrFrameState &state,XrCompositionLayerProjectionView *layerViews) {
	XrDisplayThread &d=x.display;
	// Where the eyes are now. The bench's fixed seat is where the game's
	// thread put it; and a headset that cannot say where it is shows the
	// picture from where it was drawn.
	XrView views[2]={{XR_TYPE_VIEW,nullptr},{XR_TYPE_VIEW,nullptr}};
	bool located=false;
	if(!scene.seat) {
		XrViewLocateInfo locate={XR_TYPE_VIEW_LOCATE_INFO,nullptr};
		locate.viewConfigurationType=XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
		locate.displayTime=state.predictedDisplayTime;locate.space=x.localSpace;
		XrViewState viewState={XR_TYPE_VIEW_STATE,nullptr};uint32_t viewCount=0;
		located=XR_SUCCEEDED(xrLocateViews(x.session,&locate,&viewState,2,&viewCount,views)) && viewCount==2 &&
			xrTrackedViews(viewState.viewStateFlags);
	}
	if(!located) for(int eye=0;eye<2;++eye) {views[eye].pose=scene.pose[eye];views[eye].fov=scene.fov[eye];}
	d.lap(3,xrPerfNow());

	uint32_t index[2]={};
	int held=0;
	const auto release=[&]() {
		bool ok=true;
		for(int eye=0;eye<held;++eye) {
			XrSwapchainImageReleaseInfo info={XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO,nullptr};
			xrDisplayLock(d);
			ok=XR_SUCCEEDED(xrReleaseSwapchainImage(x.swapchains[eye].handle,&info)) && ok;
			gxvk_QueueUnlock();
		}
		held=0;
		return ok;
	};
	for(int eye=0;eye<2;++eye) {
		XrSwapchainImageAcquireInfo acquire={XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO,nullptr};
		xrDisplayLock(d);
		XrResult r=xrAcquireSwapchainImage(x.swapchains[eye].handle,&acquire,&index[eye]);
		gxvk_QueueUnlock();
		if(!XR_SUCCEEDED(r)) {XR_LOGE("display: xrAcquireSwapchainImage(eye %d) failed: %d",eye,int(r));release();return false;}
		XrSwapchainImageWaitInfo wait={XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO,nullptr};
		wait.timeout=XR_INFINITE_DURATION;
		r=xrWaitSwapchainImage(x.swapchains[eye].handle,&wait);
		// (An image that could not be waited for cannot be released either.)
		if(!XR_SUCCEEDED(r)) {XR_LOGE("display: xrWaitSwapchainImage(eye %d) failed: %d",eye,int(r));release();return false;}
		held=eye+1;
	}
	d.lap(4,xrPerfNow());
	bool ok=gxvk_DisplayBegin(),moved=false;
	for(int eye=0;eye<2 && ok;++eye) {
		ok=gxvk_DisplayBeginEye(reinterpret_cast<void *>(x.swapchains[eye].vkImages[index[eye]].image),
			int(x.swapchainFormat),int(x.viewWidth),int(x.viewHeight),scene.clear);
		if(!ok) break;
		moved=xrDisplayEye(x,scene,eye,views[eye].pose,views[eye].fov) || moved;
		gxvk_DisplayEndEye();
	}
	// The frame is closed and handed over whatever became of its eyes; behind
	// it goes what the game's thread left waiting for exactly this.
	d.lap(5,xrPerfNow());
	ok=gxvk_DisplaySubmit() && ok;
	d.lap(6,xrPerfNow());
	ok=release() && ok;
	d.lap(7,xrPerfNow());
	if(!ok) {
		static unsigned said=0;
		if(said++<5) XR_LOGE("display: the eyes could not be drawn this refresh");
		return false;
	}
	if(moved) ++d.moved;
	for(int eye=0;eye<2;++eye) {
		layerViews[eye].type=XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
		layerViews[eye].next=nullptr;
		layerViews[eye].pose=views[eye].pose;
		layerViews[eye].fov=views[eye].fov;
		layerViews[eye].subImage.swapchain=x.swapchains[eye].handle;
		layerViews[eye].subImage.imageRect.offset.x=0;
		layerViews[eye].subImage.imageRect.offset.y=0;
		layerViews[eye].subImage.imageRect.extent.width=int32_t(x.viewWidth);
		layerViews[eye].subImage.imageRect.extent.height=int32_t(x.viewHeight);
		layerViews[eye].subImage.imageArrayIndex=0;
	}
	return true;
}

// One of the runtime's frames, begun: drawn from the newest publication and
// ended. False if the runtime refused its end.
static bool xrDisplayFrame(XrHello &x,const XrFrameState &state) {
	XrDisplayThread &d=x.display;
	XrCompositionLayerProjection layer={XR_TYPE_COMPOSITION_LAYER_PROJECTION,nullptr};
	layer.layerFlags=XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
	XrCompositionLayerProjectionView layerViews[2];
	XrCompositionLayerPassthroughFB room={XR_TYPE_COMPOSITION_LAYER_PASSTHROUGH_FB,nullptr};
	room.flags=XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
	room.space=XR_NULL_HANDLE;
	room.layerHandle=x.passthroughLayer;
	const XrCompositionLayerBaseHeader *layers[2]={};
	uint32_t count=0;
	const int session=d.sessionState.load();
	const bool visible=session==XR_SESSION_STATE_VISIBLE || session==XR_SESSION_STATE_FOCUSED;
	unsigned serial=0;bool eyes=true,fresh=false;
	const auto *scene=static_cast<const XrDisplayScene *>(gxvk_DisplayAcquire(&serial));
	d.lap(2,xrPerfNow());
	if(scene) {
		// As the single loop has it: the room is shown even on frames with no eyes.
		if(scene->passthrough) layers[count++]=reinterpret_cast<const XrCompositionLayerBaseHeader *>(&room);
		if(scene->drawn && visible && state.shouldRender && xrDisplayEyes(x,*scene,state,layerViews)) {
			layer.space=x.localSpace;layer.viewCount=2;layer.views=layerViews;
			layers[count++]=reinterpret_cast<const XrCompositionLayerBaseHeader *>(&layer);
			++d.shown;
			fresh=serial!=d.lastSerial;
			if(fresh) ++d.pictures;
			d.lastSerial=serial;
		} else {++d.roomOnly;eyes=false;}
	} else {++d.roomOnly;eyes=false;}
	// No eyes went onto the queue this refresh: what the game's thread left
	// waiting for them goes on now.
	if(!eyes) gxvk_DisplayIdle();
	XrFrameEndInfo end={XR_TYPE_FRAME_END_INFO,nullptr};
	end.displayTime=state.predictedDisplayTime;
	end.environmentBlendMode=XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
	end.layerCount=count;end.layers=layers;
	xrDisplayLock(d);
	const XrResult ended=xrEndFrame(x.session,&end);
	gxvk_QueueUnlock();
	if(d.trace) gxvk_Trace(GXVK_TRACE_END|GXVK_TRACE_DISPLAY,eyes ? 1:0,fresh ? 1:0,0);
	d.lap(8,xrPerfNow());
	if(!XR_SUCCEEDED(ended)) XR_LOGE("display: xrEndFrame failed: %d",int(ended));
	return XR_SUCCEEDED(ended);
}

static void xrDisplayLoop(XrHello &x) {
	XrDisplayThread &d=x.display;
	pthread_setname_np(pthread_self(),"xr-display");
	d.hands.display=true;
	d.trace=gxvk_TraceOn()!=0; // debug.gxvk.trace: set once, when the backend started
	bool named=false;
	bool worked=false; // frames were made since the thread last came to rest
	for(;;) {
		{
			std::unique_lock<std::mutex> hold(d.lock);
			while(d.quit || !d.wanted || d.failed) {
				if(worked) {
					// Everything handed over is waited for and the publication let
					// go of, so that the session can end or the swapchains go.
					hold.unlock();gxvk_DisplayRest();hold.lock();
					worked=false;
					continue;
				}
				// resting is said only here, with no frame begun; xrDisplayStart
				// takes it back before it asks for frames.
				d.resting=true;d.changed.notify_all();
				if(d.quit) return;
				d.changed.wait(hold);
			}
			d.resting=false;worked=true;
		}
#ifdef XR_KHR_android_thread_settings
		if(!named) {
			// The thread that must be on time at every refresh. The game's thread
			// keeps whatever xrPerfScheduling named it.
			PFN_xrSetAndroidApplicationThreadKHR setThread=nullptr;
			xrGetInstanceProcAddr(x.instance,"xrSetAndroidApplicationThreadKHR",reinterpret_cast<PFN_xrVoidFunction *>(&setThread));
			const int result=setThread ? int(setThread(x.session,XR_ANDROID_THREAD_TYPE_RENDERER_MAIN_KHR,uint32_t(gettid()))):-1;
			XR_LOG("display: thread %d runs the headset's frames; named to the runtime as renderer=%d; re-aim %s",int(gettid()),result,
				d.reaim ? "on":"off");
			named=true;
		}
#else
		(void)named;
#endif
		XrFrameWaitInfo waitInfo={XR_TYPE_FRAME_WAIT_INFO,nullptr};
		XrFrameState state={XR_TYPE_FRAME_STATE,nullptr};
		XrResult r=xrWaitFrame(x.session,&waitInfo,&state);
		const double began=xrPerfNow();
		if(XR_SUCCEEDED(r)) {
			if(d.trace) {
				// The wake-up, and whether the eyes of the refresh before were off
				// the GPU by now (gxvk_host.h, the trace).
				gxvk_Trace(GXVK_TRACE_WAKE|GXVK_TRACE_DISPLAY,state.predictedDisplayTime,state.predictedDisplayPeriod,state.shouldRender);
				const long long clock=xrDisplayClock(d);
				if(clock>=0) gxvk_Trace(GXVK_TRACE_CLOCK|GXVK_TRACE_DISPLAY,clock,0,0);
				gxvk_TraceEyesDone(d.traceWaited);
				d.traceWaited=-1;
			}
			XrFrameBeginInfo beginInfo={XR_TYPE_FRAME_BEGIN_INFO,nullptr};
			d.mark=began;d.locked=0;
			xrDisplayLock(d);
			r=xrBeginFrame(x.session,&beginInfo);
			gxvk_QueueUnlock();
			if(d.trace) gxvk_Trace(GXVK_TRACE_BEGUN|GXVK_TRACE_DISPLAY,int(r),0,0);
			d.lap(1,xrPerfNow());
		}
		bool ok=XR_SUCCEEDED(r);
		unsigned shownBefore=d.shown;
		if(ok) {
			{
				// The game's thread begins its next frame with this one's time.
				std::lock_guard<std::mutex> hold(d.lock);
				++d.tick;d.state=state;
			}
			d.changed.notify_all();
			shownBefore=d.shown;
			ok=xrDisplayFrame(x,state);
		} else XR_LOGE("display: the runtime's frame could not begin: %d",int(r));
		if(!ok) {
			std::lock_guard<std::mutex> hold(d.lock);
			d.failed=true;d.changed.notify_all();
			continue;
		}
		// D2, every five seconds: what the headset was given. shown: refreshes
		// with eyes; pictures: how many of those brought a picture of the game's
		// not shown before; moved: with the world picture re-aimed; work: from
		// the runtime's wake-up to the frame's end.
		const double now=xrPerfNow(),took=now-began;
		++d.frames;d.spent+=took;if(took>d.worst) d.worst=took;
		d.stage[0]+=d.locked;if(d.locked>d.stageWorst[0]) d.stageWorst[0]=d.locked;
		if(took>9) ++d.late;
		gxvk_DisplayAfterFrame();
		if(d.wait && d.shown!=shownBefore) {
			// The thread has nothing to do until the runtime's next wake-up: it
			// watches its eyes come off the GPU, up to 12 ms after this one.
			const double left=12.0-(xrPerfNow()-began);
			const int micros=gxvk_DisplayWaitEyes(left>0 ? int(left*1000):0);
			d.traceWaited=micros>=0 ? micros:micros==-1 ? -2:-1; // for the next EYES_DONE
			if(micros==-1) ++d.gpuMissed;
			else if(micros>=0) {
				const double done=xrPerfNow()-began;
				++d.gpuCount;d.gpuSum+=done;if(done>d.gpuWorst) d.gpuWorst=done;
				if(done>5) ++d.gpuOver5;
				if(done>9) ++d.gpuOver9;
			}
		}
		if(d.reportedAt==0) d.reportedAt=now;
		if(now-d.reportedAt>=5000) {
			const double seconds=(now-d.reportedAt)*1e-3;
			XR_LOG("D2 display frames=%.1f/s shown=%.1f/s pictures=%.1f/s moved=%.1f/s room=%u work=%.2fms worst=%.1fms",d.frames/seconds,
				d.shown/seconds,d.pictures/seconds,d.moved/seconds,d.roomOnly,d.spent/d.frames,d.worst);
			// D3: where the frames' time went, mean/worst in ms. D4: what the
			// game's thread put on the queue meanwhile, and (debug.gxvk.dwait)
			// when the eyes came off the GPU, counted from the wake-up.
			const double n=d.frames;const double *s=d.stage,*w=d.stageWorst;
			XR_LOG("D3 display late=%u lock=%.2f/%.1f begin=%.2f/%.1f scene=%.2f/%.1f locate=%.2f/%.1f images=%.2f/%.1f draw=%.2f/%.1f submit=%.2f/%.1f release=%.2f/%.1f end=%.2f/%.1f",
				d.late,s[0]/n,w[0],s[1]/n,w[1],s[2]/n,w[2],s[3]/n,w[3],s[4]/n,w[4],s[5]/n,w[5],s[6]/n,w[6],s[7]/n,w[7],s[8]/n,w[8]);
			unsigned gate[17]={};gxvk_DisplayGateStats(gate);
			XR_LOG("D4 display presents held=%u direct=%u forced=%u other=%u crowded=%u most=%u | eyes off the GPU mean=%.2fms worst=%.1fms over5=%u over9=%u later=%u of %u",
				gate[0]-d.gate[0],gate[1]-d.gate[1],gate[2]-d.gate[2],gate[3]-d.gate[3],gate[4]-d.gate[4],gate[5],
				d.gpuCount ? d.gpuSum/d.gpuCount:0.0,d.gpuWorst,d.gpuOver5,d.gpuOver9,d.gpuMissed,d.gpuCount+d.gpuMissed);
			// D5: the rule of the queue that holds (2: the game's frames follow
			// the eyes after their frame's end; 3: right behind them), eyes that
			// found commands of the game's unfinished before them, and how often
			// the renderer has changed the rule since the start, and for how many
			// seconds of the game keeping up it holds on to rule 3 now. unseen:
			// pictures of the game's that went back without the display thread
			// having had the chance to take them, since the start. wide: whether
			// the wide window after the eyes holds now (rule 3 and
			// debug.gxvk.gatewide), as decided at the end of the last count of
			// 72 frames of eyes (about a second): wide if the game's thread was
			// blocked on the GPU's fences for a fifth of that count's time or
			// more. waited: how long the game's thread was blocked on the GPU's
			// fences over the whole time since the last report (five seconds; a
			// wait still running is in it up to the last count's end); not the
			// count's, so wide=1 may come
			// with less than a fifth of the report's time, and wide=0 with more.
			// warm (debug.gxvk.warm): how often warm
			// work went behind the eyes since the last report, how long it took
			// on the GPU on average in microseconds, the blits the last had, and
			// how many of the game's Presents waited for it to finish.
			const unsigned warmSent=gate[13]-d.gateWarm,warmMicros=gate[14]-d.gateWarmMicros;
			XR_LOG("D5 display order=%u busy=%u changes=%u hold=%u unseen=%u wide=%u waited=%ums warm=%u/%u/%u/%u",gate[6],gate[7]-d.gateBusy,gate[8],gate[9],
				gate[10],gate[11],gate[12]-d.gateWaited,warmSent,warmSent ? warmMicros/warmSent:0u,gate[15],gate[16]-d.gateWarmWaited);
			d.gateBusy=gate[7];
			d.gateWaited=gate[12];
			d.gateWarm=gate[13];
			d.gateWarmMicros=gate[14];
			d.gateWarmWaited=gate[16];
			for(int i=0;i<5;++i) d.gate[i]=gate[i];
			for(int i=0;i<9;++i) d.stage[i]=d.stageWorst[i]=0;
			d.late=0;d.gpuSum=d.gpuWorst=0;d.gpuCount=d.gpuOver5=d.gpuOver9=d.gpuMissed=0;
			d.frames=d.shown=d.pictures=d.moved=d.roomOnly=0;d.spent=d.worst=0;d.reportedAt=now;
		}
	}
}

// ---- The game's thread -------------------------------------------------------

// A session is running: frames are made from here on.
static void xrDisplayStart(XrHello &x) {
	XrDisplayThread &d=x.display;
	if(!d.on) return;
	{
		std::lock_guard<std::mutex> hold(d.lock);
		d.wanted=true;d.resting=false; // from here on the thread may have a frame begun
		if(!d.thread.joinable()) d.thread=std::thread([&x] {xrDisplayLoop(x);});
	}
	d.changed.notify_all();
}

// Before the session ends: when this returns the display thread has no frame
// begun and begins none.
static void xrDisplayPause(XrHello &x) {
	XrDisplayThread &d=x.display;
	if(!d.on) return;
	std::unique_lock<std::mutex> hold(d.lock);
	d.wanted=false;d.changed.notify_all();
	if(!d.changed.wait_for(hold,std::chrono::seconds(5),[&] {return d.resting;}))
		XR_LOGE("display: the display thread did not come to rest within five seconds");
}

// For good: before the game's renderer shuts down and before the swapchains go.
static void xrDisplayStop(XrHello &x) {
	XrDisplayThread &d=x.display;
	if(!d.on || !d.thread.joinable()) return;
	xrDisplayPause(x);
	{
		std::lock_guard<std::mutex> hold(d.lock);
		d.quit=true;
	}
	d.changed.notify_all();
	d.thread.join();
	gxvk_DisplayForgetImages(); // its views of the swapchain images; the thread is gone, so from here
	XR_LOG("display: thread stopped");
}

// The game's frame begins with the newest frame the runtime asked for, and at
// most one begins per refresh. False: none came (failed: and none will).
static bool xrDisplayWait(XrHello &x,XrFrameState &state,bool &failed) {
	XrDisplayThread &d=x.display;
	std::unique_lock<std::mutex> hold(d.lock);
	d.changed.wait_for(hold,std::chrono::milliseconds(250),[&] {return d.tick>d.used || d.failed;});
	failed=d.failed;
	if(d.failed || d.tick<=d.used) return false;
	d.used=d.tick;state=d.state;
	return true;
}

// In place of drawing the two eyes: their draws are kept in the scene, with
// what the display thread needs to make them for other eye positions.
static bool xrDisplayKeep(XrHello &x,XrDisplayScene &scene,const XrView *views) {
	XrDisplayThread &d=x.display;
	d.keeping=&scene;
	bool ok=true;
	for(int eye=0;eye<2 && ok;++eye) {
		g_xrVk.keep=&scene.eye[eye];
		ok=renderEye(x,eye,views[eye].pose,views[eye].fov);
		scene.pose[eye]=views[eye].pose;scene.fov[eye]=views[eye].fov;
	}
	g_xrVk.keep=nullptr;d.keeping=nullptr;
	scene.seat=x.bench.active() && x.bench.pose;
	scene.board=x.surfaces[1];scene.observer=x.renderedObserver;
	scene.drawn=ok;
	return ok;
}
