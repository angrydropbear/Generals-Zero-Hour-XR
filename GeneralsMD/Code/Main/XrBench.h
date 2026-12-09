// GeneralsX @feature Hands 03/12/2026 Unattended benchmark ("bench mode").
// A script sets Android system properties, starts the app and reads logcat;
// nobody wears the headset. The app then plays a recorded match by itself,
// looks at the board from a fixed seat, fast-forwards to a chosen stretch of
// the match, measures it and logs one "B1 done" line.
//
//   debug.gxbench.replay   replay file name; bench mode is off without it
//   debug.gxbench.pose     1 = fixed seated head pose instead of the tracked one
//   debug.gxbench.zoom     board zoom to hold (0.5 .. 3; 1 = normal, 3 = furthest out)
//   debug.gxbench.tier     resolution tier: 0 Balanced, 1 High, 2 Ultra+
//   debug.gxbench.from     first logic frame of the measured window
//   debug.gxbench.frames   length of the window in logic frames
//   debug.gxbench.look     1 (default) = centre the board on the busiest spot
//   debug.gxbench.sweep    seconds per cycle of a moving view (0, the default,
//                          holds one view; see xrBenchSweep)
//
// Everything here is pure and host-testable (scripts/qa/xr-bench-test.cpp).
// Nothing runs unless the replay property is set, and nothing is saved.
#pragma once
#include "XrPlacement.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

struct XrBenchConfig {
	char replay[80]={};
	int pose=0;
	float zoom=0;   // 0 = leave the saved zoom
	int tier=-1;    // -1 = leave the saved tier
	int from=0,frames=0;
	int look=1;
	float sweep=0;  // seconds per cycle of the moving view; 0 = hold one view
	bool active() const {return replay[0]!=0;}
};

// A plain file name in the game's replay folder: no path, no surprises.
inline bool xrBenchReplayName(const char *text,char *out,size_t size) {
	if(!text || !out || size<6) return false;
	const size_t length=strlen(text);
	if(length<5 || length>=size || strcmp(text+length-4,".rep")!=0 || text[0]=='.') return false;
	for(size_t i=0;i<length;++i) {
		const char c=text[i];
		const bool ok=(c>='A' && c<='Z') || (c>='a' && c<='z') || (c>='0' && c<='9') || c=='-' || c=='_' || c=='.';
		if(!ok || (c=='.' && text[i+1]=='.')) return false;
	}
	memcpy(out,text,length+1);return true;
}

// `get(name,buffer,size)` returns false when the property is unset or empty.
template<class Get> XrBenchConfig xrBenchRead(Get get) {
	XrBenchConfig c;char value[96];
	const auto number=[&](const char *name,double fallback,double lo,double hi) {
		if(!get(name,value,sizeof(value))) return fallback;
		char *end=nullptr;const double parsed=strtod(value,&end);
		return end!=value && std::isfinite(parsed) ? std::clamp(parsed,lo,hi):fallback;
	};
	if(!get("debug.gxbench.replay",value,sizeof(value)) || !xrBenchReplayName(value,c.replay,sizeof(c.replay))) {
		c.replay[0]=0;return c;
	}
	c.pose=int(number("debug.gxbench.pose",0,0,1));
	const double zoom=number("debug.gxbench.zoom",0,0,3);
	c.zoom=zoom>0 ? float(std::max(zoom,.5)):0;
	c.tier=int(number("debug.gxbench.tier",-1,-1,2));
	c.from=int(number("debug.gxbench.from",0,0,2000000));
	c.frames=int(number("debug.gxbench.frames",0,0,200000));
	c.look=int(number("debug.gxbench.look",1,0,1));
	c.sweep=float(number("debug.gxbench.sweep",0,0,600));
	return c;
}

// ---- Engine side: what to do before each engine frame. --------------------
enum class XrBenchPhase {Off,WaitShell,Loading,Forward,Settle,Measure,Done,Failed};
inline const char *xrBenchPhaseName(XrBenchPhase phase) {
	static const char *const names[]={"off","wait-shell","loading","forward","settle","measure","done","failed"};
	return names[int(phase)];
}
struct XrBenchInput {
	bool shellReady=false; // the main menu is up and idle
	bool inReplay=false;   // a replay match is loaded
	bool loading=false;
	unsigned frame=0;      // logic frame
};
struct XrBenchAction {
	bool start=false; // start replay playback now
	bool aim=false;   // centre the board on the busiest spot now
	int ticks=0;      // extra logic-only ticks allowed this frame (fast-forward)
};
struct XrBenchState {
	XrBenchPhase phase=XrBenchPhase::Off;
	const char *error="";
	int ready=0,waited=0;
	unsigned lastFrame=0;int still=0; // engine frames in a row without a logic tick
	// Frames before the window in which the match runs normally again, so
	// animations, particles and the camera have caught up with fast-forward.
	static constexpr int kSettle=150;
	static constexpr int kReadyFrames=120;
	static constexpr int kPatience=40000; // engine frames; about ten minutes
	static constexpr int kStall=1440;     // engine frames without a tick; about 20 s
	void fail(const char *why) {phase=XrBenchPhase::Failed;error=why;}
	bool finished() const {return phase==XrBenchPhase::Done || phase==XrBenchPhase::Failed;}
};
inline XrBenchAction xrBenchStep(XrBenchState &s,const XrBenchConfig &c,const XrBenchInput &in) {
	XrBenchAction action;
	if(!c.active()) {s.phase=XrBenchPhase::Off;return action;}
	switch(s.phase) {
	case XrBenchPhase::Off:
		s.phase=XrBenchPhase::WaitShell;s.ready=s.waited=0;
		[[fallthrough]];
	case XrBenchPhase::WaitShell:
		s.ready=in.shellReady ? s.ready+1:0;
		if(s.ready>=XrBenchState::kReadyFrames) {action.start=true;s.phase=XrBenchPhase::Loading;s.waited=0;}
		else if(++s.waited>XrBenchState::kPatience) s.fail("the main menu never became ready");
		break;
	case XrBenchPhase::Loading:
		if(in.inReplay && !in.loading && in.frame>=1) s.phase=XrBenchPhase::Forward;
		else if(++s.waited>XrBenchState::kPatience) s.fail("the replay never started");
		break;
	case XrBenchPhase::Forward: {
		if(!in.inReplay) {s.fail("the replay ended before the window");break;}
		const long long target=(long long)c.from-XrBenchState::kSettle;
		if((long long)in.frame>=target) {s.phase=XrBenchPhase::Settle;action.aim=c.look!=0;}
		else action.ticks=int(std::min<long long>(target-in.frame,100000));
		break;
	}
	case XrBenchPhase::Settle:
	case XrBenchPhase::Measure:
		// A match that stops ticking (paused, halted) would otherwise wait forever.
		s.still=in.frame==s.lastFrame ? s.still+1:0;s.lastFrame=in.frame;
		if(s.still>XrBenchState::kStall) {s.fail("the match stopped advancing");break;}
		if(s.phase==XrBenchPhase::Measure) {
			if(in.frame>=unsigned(c.from)+unsigned(c.frames)) s.phase=XrBenchPhase::Done;
			else if(!in.inReplay) s.fail("the replay ended inside the window");
		}
		else if(!in.inReplay) s.fail("the replay ended before the window");
		else if(in.frame>=unsigned(c.from)) s.phase=c.frames>0 ? XrBenchPhase::Measure:XrBenchPhase::Done;
		break;
	default: break;
	}
	return action;
}

// GeneralsX @feature Vulkan 09/12/2026 The sweep (debug.gxbench.sweep): the
// view moves the way a player moves it, so the GPU load jumps as it does in
// play rather than holding steady. A cycle has five stops: the centre of the
// playable area, then the middle of each quarter in turn, corner to opposite
// corner. The stops are zoomed alternately out (the held zoom, 3 when none is
// set) and in (1). Getting to a stop is a quick flick (0.4 s, less on short
// cycles); the rest of the stop's time is a hold. The view follows the logic
// frame, counted from the start of settle, and not the clock, so the same
// frame of the replay always sees the same view.
struct XrBenchView {float x=.5f,y=.5f,zoom=1;}; // x, y: 0..1 across the playable area
constexpr int kXrBenchSweepStops=5;
constexpr double kXrBenchLogicRate=30;   // logic frames a second (LOGICFRAMES_PER_SECOND)
constexpr double kXrBenchFlick=.4*kXrBenchLogicRate;
inline bool xrBenchSweeping(const XrBenchConfig &c,XrBenchPhase phase) {
	return c.active() && c.sweep>0 && (phase==XrBenchPhase::Settle || phase==XrBenchPhase::Measure || phase==XrBenchPhase::Done);
}
// Logic frames a stop lasts and the flick at its start takes.
inline void xrBenchSweepTiming(const XrBenchConfig &c,double &stopFrames,double &flickFrames) {
	stopFrames=std::max(1.0,c.sweep*kXrBenchLogicRate/kXrBenchSweepStops);
	flickFrames=std::min(kXrBenchFlick,stopFrames*.25);
}
inline float xrBenchSweepOut(const XrBenchConfig &c) {return c.zoom>0 ? c.zoom:3;}
inline XrBenchView xrBenchSweep(const XrBenchConfig &c,long long frame) {
	struct Stop {float x,y;bool out;}; // out: zoomed out
	static constexpr Stop stops[kXrBenchSweepStops]={
		{.5f,.5f,true},{.25f,.25f,false},{.75f,.75f,true},{.25f,.75f,false},{.75f,.25f,true}};
	double stop=0,flick=0;xrBenchSweepTiming(c,stop,flick);
	const double cycle=stop*kXrBenchSweepStops;
	double t=fmod(double(frame-((long long)c.from-XrBenchState::kSettle)),cycle);
	if(t<0) t+=cycle; // a frame before settle wraps round like any other
	const int at=std::min(int(t/stop),kXrBenchSweepStops-1);
	double a=std::min(1.0,(t-at*stop)/flick);
	a=a*a*(3-2*a); // eased: slow to start and to stop, fastest in between
	const Stop &from=stops[(at+kXrBenchSweepStops-1)%kXrBenchSweepStops],&to=stops[at];
	const float out=xrBenchSweepOut(c),fromZoom=from.out ? out:1,toZoom=to.out ? out:1;
	XrBenchView view;
	view.x=float(from.x+(to.x-from.x)*a);view.y=float(from.y+(to.y-from.y)*a);
	view.zoom=float(fromZoom+(toZoom-fromZoom)*a);
	return view;
}
// One line for the log about the sweep ("" when there is none).
inline void xrBenchSweepDescribe(const XrBenchConfig &c,char *out,size_t size) {
	if(!out || !size) return;
	out[0]=0;
	if(c.sweep<=0) return;
	double stop=0,flick=0;xrBenchSweepTiming(c,stop,flick);
	snprintf(out,size,"cycle=%.1fs stops=%d (centre, then the middle of each quarter) zoom=%.2f..1 flick=%.2fs hold=%.2fs counted from lf=%d",
		c.sweep,kXrBenchSweepStops,xrBenchSweepOut(c),flick/kXrBenchLogicRate,(stop-flick)/kXrBenchLogicRate,c.from-XrBenchState::kSettle);
}

// The busiest spot: the point with the most neighbours within `radius`.
// `preferred` marks points that may be chosen (the local player's own);
// when none is marked any point may be. Returns -1 for no points.
struct XrBenchPoint {float x=0,y=0;bool preferred=false;};
inline int xrBenchBusiest(const std::vector<XrBenchPoint> &points,float radius,int *neighbours=nullptr) {
	bool any=false;for(const auto &p:points) any=any || p.preferred;
	int best=-1,bestCount=-1;const float limit=radius*radius;
	for(size_t i=0;i<points.size();++i) {
		if(any && !points[i].preferred) continue;
		int count=0;
		for(const auto &q:points) {
			const float dx=q.x-points[i].x,dy=q.y-points[i].y;
			if(dx*dx+dy*dy<=limit) ++count;
		}
		if(count>bestCount) {bestCount=count;best=int(i);}
	}
	if(neighbours) *neighbours=bestCount;
	return best;
}

// ---- Host side: the fixed seat and the measured window. -------------------
// A seated player at `head` looking at `target`; eyes 64 mm apart. With no
// target yet (the workspace is placed from the first pose) the head is level.
inline void xrBenchSeat(XrVector3f head,const XrVector3f *target,XrPosef eyes[2]) {
	XrQuaternionf facing={0,0,0,1};
	if(target) {
		const auto d=xrSub(*target,head);const float flat=sqrtf(d.x*d.x+d.z*d.z),length=xrLength(d);
		if(std::isfinite(length) && length>.05f) {
			const float yaw=flat>1e-4f ? atan2f(-d.x,-d.z):0,pitch=atan2f(d.y,flat);
			facing=xrMul(xrAxisAngle({0,1,0},yaw),xrAxisAngle({1,0,0},pitch));
		}
	}
	const auto right=xrRotate(facing,{.032f,0,0});
	eyes[0]={facing,xrSub(head,right)};eyes[1]={facing,xrAdd(head,right)};
}
constexpr XrVector3f kXrBenchHead={0,1.2f,0};

// Per-frame samples over the measured window, summarised once at its end.
struct XrBenchStats {
	std::vector<float> frame; // intervals between frames, ms
	double engine=0,eyes=0,wait=0,gpu=0,cpu=0,gpuLoad=0,cpuLoad=0;
	unsigned gpuSamples=0,cpuSamples=0,gpuLoadSamples=0,cpuLoadSamples=0,stale=0;
	double startMs=0,endMs=0;unsigned startFrame=0,endFrame=0;
	unsigned long long startDraws=0,endDraws=0;
	bool open=false;
	void begin(double nowMs,unsigned logicFrame,unsigned long long draws) {
		*this=XrBenchStats{};open=true;startMs=endMs=nowMs;startFrame=endFrame=logicFrame;startDraws=endDraws=draws;
		frame.reserve(8192);
	}
	// Once per rendered frame while the window is open. Negative runtime
	// values mean "not reported".
	void add(double nowMs,double intervalMs,double periodMs,double engineMs,double eyesMs,double waitMs,
		float gpuMs,float cpuMs,float gpuPercent,float cpuPercent,unsigned logicFrame,unsigned long long draws) {
		if(!open || intervalMs<=0 || intervalMs>=1000) return;
		frame.push_back(float(intervalMs));engine+=engineMs;eyes+=eyesMs;wait+=waitMs;
		if(periodMs>0 && intervalMs>1.5*periodMs) ++stale;
		if(gpuMs>=0) {gpu+=gpuMs;++gpuSamples;}
		if(cpuMs>=0) {cpu+=cpuMs;++cpuSamples;}
		if(gpuPercent>=0) {gpuLoad+=gpuPercent;++gpuLoadSamples;}
		if(cpuPercent>=0) {cpuLoad+=cpuPercent;++cpuLoadSamples;}
		endMs=nowMs;endFrame=logicFrame;endDraws=draws;
	}
	struct Summary {
		unsigned frames=0,logicFrames=0,stale=0;
		double seconds=0,fps=0,mean=0,p50=0,p95=0,p99=0,worst=0,engine=0,eyes=0,wait=0;
		double gpu=-1,cpu=-1,gpuLoad=-1,cpuLoad=-1,tick=0,draws=0;
	};
	Summary summary() const {
		Summary s;s.frames=unsigned(frame.size());s.stale=stale;
		s.logicFrames=endFrame>=startFrame ? endFrame-startFrame:0;
		if(!s.frames) return s;
		double total=0;for(float ms:frame) total+=ms;
		s.seconds=total*.001;s.mean=total/s.frames;s.fps=total>0 ? s.frames*1000.0/total:0;
		auto sorted=frame;std::sort(sorted.begin(),sorted.end());
		const auto at=[&](double q) {return double(sorted[std::min(sorted.size()-1,size_t(q*(sorted.size()-1)+.5))]);};
		s.p50=at(.5);s.p95=at(.95);s.p99=at(.99);s.worst=sorted.back();
		s.engine=engine/s.frames;s.eyes=eyes/s.frames;s.wait=wait/s.frames;
		if(gpuSamples) s.gpu=gpu/gpuSamples;
		if(cpuSamples) s.cpu=cpu/cpuSamples;
		if(gpuLoadSamples) s.gpuLoad=gpuLoad/gpuLoadSamples;
		if(cpuLoadSamples) s.cpuLoad=cpuLoad/cpuLoadSamples;
		// Ticks per second over the wall time the samples cover.
		if(endMs>startMs) s.tick=s.logicFrames*1000.0/(endMs-startMs);
		s.draws=double(endDraws-startDraws)/s.frames;
		return s;
	}
};
