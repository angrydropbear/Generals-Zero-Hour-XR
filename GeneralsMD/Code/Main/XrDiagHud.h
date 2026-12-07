// GeneralsX @feature Hands 03/12/2026 GPU and runtime side of the on-screen
// diagnostics (XrDiagnostics.h): the readout texture, where it floats in
// front of the head, and the headset's own performance counters
// (XR_META_performance_metrics, optional). Included by XrHello.cpp after the
// xr_gl* entry points; the per-frame glue is XrDiagFrame.h.
#pragma once
#include "XrDiagnostics.h"

// GeneralsX @feature Vulkan 07/12/2026 What the kernel's driver says of the
// GPU (Adreno: /sys/class/kgsl/kgsl-3d0, readable by the app on the Quest 3):
// its clock, how busy it was, its temperature and the level its clock is
// limited to for heat (0: not limited). The governor moves the clock between
// 285 and 690 MHz as it sees fit, so the same frame costs the GPU more or
// less time from one minute to the next, and what the clock was while the
// headset was worn cannot be read from outside afterwards. Sampled with every
// repaint of the readout, logged with every D1 line.
struct XrDiagGpu {
	long long clockSum=0,clockMin=0,clockMax=0,busySum=0,busyMax=0,temp=-1000,level=-1;
	int samples=0,busySamples=0;
	static bool number(const char *path,long long &value) {
		FILE *file=fopen(path,"r");
		if(!file) return false;
		const bool ok=fscanf(file,"%lld",&value)==1;
		fclose(file);
		return ok;
	}
	void sample() {
		long long clock=0,busy=0;
		if(!number("/sys/class/kgsl/kgsl-3d0/gpuclk",clock)) return;
		clock/=1000000;
		if(!samples || clock<clockMin) clockMin=clock;
		if(!samples || clock>clockMax) clockMax=clock;
		clockSum+=clock;++samples;
		if(number("/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage",busy)) {
			if(!busySamples || busy>busyMax) busyMax=busy;
			busySum+=busy;++busySamples;
		}
		if(!number("/sys/class/kgsl/kgsl-3d0/temp",temp)) temp=-1000;
		if(!number("/sys/class/kgsl/kgsl-3d0/thermal_pwrlevel",level)) level=-1;
	}
	// D6: clock mean/lowest/highest in MHz since the line before, busy
	// mean/highest in percent, temperature in degrees, thermal level. What
	// could not be read is -1.
	void log() {
		if(!samples) return;
		XR_LOG("D6 gpu clock=%lld/%lld/%lldMHz busy=%lld/%lld%% temp=%.1f level=%lld samples=%d",clockSum/samples,clockMin,clockMax,
			busySamples ? busySum/busySamples:-1,busySamples ? busyMax:-1,temp>-1000 ? double(temp)*1e-3:-1.0,level,samples);
		clockSum=busySum=0;samples=busySamples=0;
	}
};

struct XrDiagHud {
	XrDiagCanvas canvas;XrDiagPerf perf;XrDiagRuntime runtime;XrDiagGpu gpu;
	XrBuildVariant variant=XrBuildVariant::Standard;
	GLuint texture=0;bool allocated=false,visible=false;
	XrSurface surface;
	// Head-locked placement in metres (right, up, ahead) and width; tunable
	// live with adb shell setprop debug.gxdiag.{x_cm,y_cm,dist_cm,width_cm}.
	static constexpr float kRight=-.15f,kUp=.14f,kAhead=.80f,kWidth=.44f;
	float right=kRight,up=kUp,ahead=kAhead,width=kWidth;
	// debug.gxdiag.on: -1 follows the menu setting, 0 forces off, 1 forces on.
	int forced=-1;
	double nextPaint=0,nextLog=0,handsMs=0,hudMs=0;
	unsigned frames=0;
	bool metricsAvailable=false,metricsOn=false,metricsLogged=false;
	// The compositor's dropped-frame counter is a running total; the log line
	// reports the change since the line before. logEveryMs is shortened by the
	// benchmark.
	float droppedLogged=-1;double logEveryMs=5000;
#ifdef XR_META_performance_metrics
	enum {kAppCpu,kAppGpu,kCompositorCpu,kCompositorGpu,kDropped,kCpuAverage,kCpuWorst,kGpuLoad,kCounters};
	XrPath counter[kCounters]={};
	PFN_xrSetPerformanceMetricsStateMETA setState=nullptr;
	PFN_xrQueryPerformanceMetricsCounterMETA queryCounter=nullptr;
#endif

	void initMetrics(XrInstance instance,bool extensionEnabled) {
		metricsAvailable=metricsOn=false;
#ifdef XR_META_performance_metrics
		if(!extensionEnabled) {XR_LOG("D0 headset performance counters: extension MISSING");return;}
		PFN_xrEnumeratePerformanceMetricsCounterPathsMETA enumerate=nullptr;
		xrGetInstanceProcAddr(instance,"xrEnumeratePerformanceMetricsCounterPathsMETA",reinterpret_cast<PFN_xrVoidFunction *>(&enumerate));
		xrGetInstanceProcAddr(instance,"xrSetPerformanceMetricsStateMETA",reinterpret_cast<PFN_xrVoidFunction *>(&setState));
		xrGetInstanceProcAddr(instance,"xrQueryPerformanceMetricsCounterMETA",reinterpret_cast<PFN_xrVoidFunction *>(&queryCounter));
		if(!enumerate || !setState || !queryCounter) {XR_LOGE("D0 headset performance counter entry points missing");return;}
		uint32_t count=0;
		if(XR_FAILED(enumerate(instance,0,&count,nullptr)) || !count) {XR_LOG("D0 headset performance counters: none offered");return;}
		std::vector<XrPath> paths(count);
		if(XR_FAILED(enumerate(instance,count,&count,paths.data()))) return;
		static const char *const names[kCounters]={
			"/perfmetrics_meta/app/cpu_frametime","/perfmetrics_meta/app/gpu_frametime",
			"/perfmetrics_meta/compositor/cpu_frametime","/perfmetrics_meta/compositor/gpu_frametime",
			"/perfmetrics_meta/compositor/dropped_frame_count","/perfmetrics_meta/device/cpu_utilization_average",
			"/perfmetrics_meta/device/cpu_utilization_worst","/perfmetrics_meta/device/gpu_utilization"};
		int matched=0;
		for(uint32_t i=0;i<count && i<paths.size();++i) {
			char text[XR_MAX_PATH_LENGTH]={};uint32_t length=0;
			if(XR_FAILED(xrPathToString(instance,paths[i],sizeof(text),&length,text))) continue;
			for(int k=0;k<kCounters;++k) if(!strcmp(text,names[k])) {counter[k]=paths[i];++matched;}
		}
		metricsAvailable=matched>0;
		XR_LOG("D0 headset performance counters: %u offered, %d used",count,matched);
#else
		(void)instance;(void)extensionEnabled;
#endif
	}
	// Counters cost the runtime a little, so they only run while the readout
	// is showing.
	void setMetrics(XrSession session,bool on) {
#ifdef XR_META_performance_metrics
		if(!metricsAvailable || on==metricsOn) return;
		XrPerformanceMetricsStateMETA state={XR_TYPE_PERFORMANCE_METRICS_STATE_META};
		state.enabled=on ? XR_TRUE:XR_FALSE;
		const XrResult r=setState(session,&state);
		if(XR_FAILED(r)) {XR_LOGE("D0 xrSetPerformanceMetricsStateMETA(%d) failed: %d",int(on),int(r));metricsAvailable=false;return;}
		metricsOn=on;
#else
		(void)session;(void)on;
#endif
	}
	void queryMetrics(XrSession session) {
		runtime=XrDiagRuntime{};
#ifdef XR_META_performance_metrics
		runtime.available=metricsOn;
		if(!metricsOn) return;
		int units[kCounters];float values[kCounters];
		const auto read=[&](int index) {
			units[index]=-1;values[index]=-1;
			if(counter[index]==XR_NULL_PATH) return -1.0f;
			XrPerformanceMetricsCounterMETA c={XR_TYPE_PERFORMANCE_METRICS_COUNTER_META};
			if(XR_FAILED(queryCounter(session,counter[index],&c))) return -1.0f;
			float value=-1;
			if(c.counterFlags & XR_PERFORMANCE_METRICS_COUNTER_FLOAT_VALUE_VALID_BIT_META) value=c.floatValue;
			else if(c.counterFlags & XR_PERFORMANCE_METRICS_COUNTER_UINT_VALUE_VALID_BIT_META) value=float(c.uintValue);
			else return -1.0f;
			units[index]=int(c.counterUnit);values[index]=value;
			// Percentages arrive as 0..100 on this runtime (measured 03/12/2026:
			// cpuAvg=26.9, unit 1), so they are shown as they come.
			return std::isfinite(value) ? value:-1.0f;
		};
		runtime.appCpuMs=read(kAppCpu);runtime.appGpuMs=read(kAppGpu);
		runtime.compositorCpuMs=read(kCompositorCpu);runtime.compositorGpuMs=read(kCompositorGpu);
		runtime.dropped=read(kDropped);runtime.cpuPercent=read(kCpuAverage);
		runtime.cpuWorstPercent=read(kCpuWorst);runtime.gpuPercent=read(kGpuLoad);
		if(!metricsLogged && runtime.appCpuMs>=0) {
			// Once, raw: what unit each counter really arrives in.
			metricsLogged=true;
			XR_LOG("D0 raw counters (value/unit) appCpu=%g/%d appGpu=%g/%d compCpu=%g/%d compGpu=%g/%d dropped=%g/%d cpuAvg=%g/%d cpuWorst=%g/%d gpu=%g/%d",
				values[kAppCpu],units[kAppCpu],values[kAppGpu],units[kAppGpu],values[kCompositorCpu],units[kCompositorCpu],
				values[kCompositorGpu],units[kCompositorGpu],values[kDropped],units[kDropped],values[kCpuAverage],units[kCpuAverage],
				values[kCpuWorst],units[kCpuWorst],values[kGpuLoad],units[kGpuLoad]);
		}
#else
		(void)session;
#endif
	}

	// Leaves the texture bound on unit 2, like every other panel upload.
	void upload() {
		// GeneralsX @feature Vulkan 04/12/2026 In a Vulkan session the texture is the backend's.
		if(g_xrVk.active) {
			texture=gxvk_HostTexture(texture,XrDiagCanvas::kWidth,XrDiagCanvas::kHeight,canvas.rgba.data(),0);
			allocated=texture!=0;return;
		}
		if(!texture) {xr_glGenTextures(1,&texture);allocated=false;}
		xr_glActiveTexture(GL_TEXTURE2);xr_glBindTexture(GL_TEXTURE_2D,texture);
		xr_glBindBuffer(GL_PIXEL_UNPACK_BUFFER,0);xr_glPixelStorei(GL_UNPACK_ALIGNMENT,4);
		xr_glPixelStorei(GL_UNPACK_ROW_LENGTH,0);xr_glPixelStorei(GL_UNPACK_SKIP_ROWS,0);xr_glPixelStorei(GL_UNPACK_SKIP_PIXELS,0);
		if(!allocated) {
			// Shown at about one texel per display pixel: no mipmaps needed.
			xr_glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);xr_glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
			xr_glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);xr_glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
			xr_glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,XrDiagCanvas::kWidth,XrDiagCanvas::kHeight,0,GL_RGBA,GL_UNSIGNED_BYTE,canvas.rgba.data());
			allocated=true;
		} else xr_glTexSubImage2D(GL_TEXTURE_2D,0,0,0,XrDiagCanvas::kWidth,XrDiagCanvas::kHeight,GL_RGBA,GL_UNSIGNED_BYTE,canvas.rgba.data());
	}
	void shutdown() {
		if(texture && g_xrVk.active) gxvk_HostDeleteTexture(texture);
		else if(texture) xr_glDeleteTextures(1,&texture);
		texture=0;allocated=visible=false;metricsOn=false;
	}
};
