// GeneralsX @performance Hands 03/12/2026 Run-time switches for the
// performance changes of 03/12/2026. Each change can be turned off without a
// rebuild so a benchmark can compare it with itself:
//
//   adb shell setprop debug.gxperf.<name> <value>     (read once at app start)
//
//   logic30    1  simulation pinned to 30 ticks per second (0 = one per frame)
//   thread     1  tell the runtime which thread is the game's render thread
//   cpu_level  3  performance level asked for: 0 = do not ask, 1 power saving,
//   gpu_level  3    2 sustained low, 3 sustained high, 4 boost
//   refresh   72  display rate asked for in Hz (0 = do not ask)
//   lazy_fbo   1  world pass keeps the stereo framebuffer bound between draws
//
// All at 0 is the behaviour before these changes. The values in effect are
// logged in the "D0 build" line as perf=... . Pure and host-testable
// (scripts/qa/xr-perf-switches-test.cpp).
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

struct XrPerfSwitches {
	int logic30=1,thread=1,cpuLevel=3,gpuLevel=3,refresh=72,lazyFbo=1;
};

// `get(name,buffer,size)` returns false when the property is unset or empty.
template<class Get> XrPerfSwitches xrPerfRead(Get get) {
	XrPerfSwitches s;char value[96];
	const auto number=[&](const char *name,int fallback,int lo,int hi) {
		if(!get(name,value,sizeof(value))) return fallback;
		char *end=nullptr;const double parsed=strtod(value,&end);
		return end!=value && std::isfinite(parsed) ? int(std::clamp(parsed,double(lo),double(hi))):fallback;
	};
	s.logic30=number("debug.gxperf.logic30",s.logic30,0,1);
	s.thread=number("debug.gxperf.thread",s.thread,0,1);
	s.cpuLevel=number("debug.gxperf.cpu_level",s.cpuLevel,0,4);
	s.gpuLevel=number("debug.gxperf.gpu_level",s.gpuLevel,0,4);
	s.refresh=number("debug.gxperf.refresh",s.refresh,0,120);
	s.lazyFbo=number("debug.gxperf.lazy_fbo",s.lazyFbo,0,1);
	return s;
}

// One word for the log, with no spaces or commas: logic30:1/thread:1/...
inline void xrPerfDescribe(const XrPerfSwitches &s,char *out,size_t size) {
	snprintf(out,size,"logic30:%d/thread:%d/cpu:%d/gpu:%d/hz:%d/lazy_fbo:%d",s.logic30,s.thread,s.cpuLevel,s.gpuLevel,s.refresh,s.lazyFbo);
}

// XR_EXT_performance_settings level for a switch value 1..4 (0 = do not ask).
// The numbers are the extension's own: 0 power savings, 25 sustained low,
// 50 sustained high, 75 boost.
inline int xrPerfLevelValue(int level) {
	static const int values[]={-1,0,25,50,75};
	return level>=1 && level<=4 ? values[level]:-1;
}

// The rate to ask the runtime for: the wanted one if it is offered, else none.
inline float xrPerfRefreshChoice(const float *offered,unsigned count,int wanted) {
	if(wanted<=0) return 0;
	for(unsigned i=0;i<count;++i) if(std::fabs(offered[i]-float(wanted))<.5f) return offered[i];
	return 0;
}
