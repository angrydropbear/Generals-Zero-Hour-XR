// GeneralsX @test Hands 03/12/2026 Unattended benchmark: property parsing, the
// phase machine, the moving view, the busiest-spot search, the fixed seat and
// window statistics.
// Build: c++ -std=c++17 -I GeneralsMD/Code/Main -I <openxr include> scripts/qa/xr-bench-test.cpp
#include "XrBench.h"
#include <map>
#include <string>
static int checks=0;
static void check(bool ok,const char *what) {
	++checks;if(!ok) {fprintf(stderr,"bench check %d failed: %s\n",checks,what);exit(1);}
}
static bool near(double a,double b,double tolerance=1e-4) {return fabs(a-b)<=tolerance;}

int main() {
	// ---- Properties. ----
	std::map<std::string,std::string> props;
	const auto get=[&](const char *name,char *value,size_t size) {
		const auto it=props.find(name);
		if(it==props.end() || it->second.empty()) return false;
		snprintf(value,size,"%s",it->second.c_str());return true;
	};
	check(!xrBenchRead(get).active(),"off without a replay");
	props["debug.gxbench.pose"]="1";props["debug.gxbench.from"]="9000";
	check(!xrBenchRead(get).active(),"other properties alone do nothing");
	props["debug.gxbench.replay"]="bench-01.rep";
	auto c=xrBenchRead(get);
	check(c.active() && !strcmp(c.replay,"bench-01.rep") && c.pose==1 && c.from==9000 && c.frames==0,"replay and window");
	check(c.zoom==0 && c.tier==-1 && c.look==1,"defaults leave zoom and tier alone");
	props["debug.gxbench.zoom"]="3";props["debug.gxbench.tier"]="2";props["debug.gxbench.frames"]="900";props["debug.gxbench.look"]="0";
	c=xrBenchRead(get);
	check(c.zoom==3 && c.tier==2 && c.frames==900 && c.look==0,"overrides");
	props["debug.gxbench.zoom"]="0.1";props["debug.gxbench.tier"]="9";props["debug.gxbench.from"]="junk";
	c=xrBenchRead(get);
	check(c.zoom==.5f && c.tier==2 && c.from==0,"clamped and junk ignored");
	char name[80];
	for(const char *bad:{"../x.rep","a/b.rep","x.txt",".rep","a b.rep","..rep","x..y.rep",""})
		check(!xrBenchReplayName(bad,name,sizeof(name)),bad);
	check(xrBenchReplayName("00000000.rep",name,sizeof(name)) && xrBenchReplayName("Last_Replay-2.rep",name,sizeof(name)),"plain names");
	props["debug.gxbench.replay"]="../../etc/passwd.rep";
	check(!xrBenchRead(get).active(),"a path is not a replay name");

	// ---- Phase machine: menu, load, fast-forward, settle, measure, done. ----
	XrBenchConfig cfg;snprintf(cfg.replay,sizeof(cfg.replay),"bench-01.rep");cfg.from=1000;cfg.frames=300;
	XrBenchState s;XrBenchInput in;
	check(!xrBenchStep(s,XrBenchConfig{},in).start && s.phase==XrBenchPhase::Off,"inactive config stays off");
	for(int i=0;i<50;++i) check(!xrBenchStep(s,cfg,in).start,"menu not ready");
	in.shellReady=true;
	int starts=0;
	for(int i=0;i<XrBenchState::kReadyFrames-1;++i) starts+=xrBenchStep(s,cfg,in).start;
	check(starts==0 && s.phase==XrBenchPhase::WaitShell,"waits for a steady menu");
	in.shellReady=false;xrBenchStep(s,cfg,in);in.shellReady=true;
	for(int i=0;i<XrBenchState::kReadyFrames;++i) starts+=xrBenchStep(s,cfg,in).start;
	check(starts==1 && s.phase==XrBenchPhase::Loading,"starts playback exactly once");
	in.shellReady=false;in.loading=true;
	check(xrBenchStep(s,cfg,in).ticks==0 && s.phase==XrBenchPhase::Loading,"no ticks while loading");
	in.loading=false;in.inReplay=true;in.frame=1;
	xrBenchStep(s,cfg,in);check(s.phase==XrBenchPhase::Forward,"replay running");
	auto a=xrBenchStep(s,cfg,in);
	check(a.ticks==1000-XrBenchState::kSettle-1 && !a.aim,"fast-forward stops short of the window");
	in.frame=1000-XrBenchState::kSettle;
	a=xrBenchStep(s,cfg,in);
	check(s.phase==XrBenchPhase::Settle && a.aim && a.ticks==0,"aims once, then settles at normal speed");
	in.frame=999;a=xrBenchStep(s,cfg,in);check(s.phase==XrBenchPhase::Settle && !a.aim,"still settling");
	in.frame=1000;xrBenchStep(s,cfg,in);check(s.phase==XrBenchPhase::Measure,"window opens on its first frame");
	in.frame=1299;xrBenchStep(s,cfg,in);check(s.phase==XrBenchPhase::Measure,"window still open");
	in.frame=1300;xrBenchStep(s,cfg,in);check(s.phase==XrBenchPhase::Done && s.finished(),"window closed");
	a=xrBenchStep(s,cfg,in);check(s.phase==XrBenchPhase::Done && !a.start && !a.ticks,"done is final");
	// Failures.
	{
		XrBenchState f;f.phase=XrBenchPhase::Forward;XrBenchInput gone;
		xrBenchStep(f,cfg,gone);check(f.phase==XrBenchPhase::Failed && *f.error,"replay ending early is reported");
		XrBenchState m;m.phase=XrBenchPhase::Measure;gone.frame=1100;
		xrBenchStep(m,cfg,gone);check(m.phase==XrBenchPhase::Failed,"replay ending inside the window is reported");
		XrBenchState w;XrBenchInput never;
		for(int i=0;i<=XrBenchState::kPatience+1;++i) xrBenchStep(w,cfg,never);
		check(w.phase==XrBenchPhase::Failed,"a menu that never appears gives up");
		XrBenchState look;look.phase=XrBenchPhase::Forward;XrBenchConfig still=cfg;still.look=0;still.from=0;still.frames=0;
		XrBenchInput running;running.inReplay=true;running.frame=5;
		check(!xrBenchStep(look,still,running).aim && look.phase==XrBenchPhase::Settle,"look=0 leaves the camera");
		xrBenchStep(look,still,running);check(look.phase==XrBenchPhase::Done,"no window: done once reached");
		// A match that stops ticking (it paused itself) gives up instead of waiting forever.
		XrBenchState stuck;stuck.phase=XrBenchPhase::Settle;XrBenchInput frozen;frozen.inReplay=true;frozen.frame=850;
		for(int i=0;i<=XrBenchState::kStall;++i) xrBenchStep(stuck,cfg,frozen);
		check(stuck.phase==XrBenchPhase::Settle,"a short pause is waited out");
		xrBenchStep(stuck,cfg,frozen);check(stuck.phase==XrBenchPhase::Failed && *stuck.error,"a match that stopped advancing is reported");
		XrBenchState halted;halted.phase=XrBenchPhase::Measure;frozen.frame=1100;
		for(int i=0;i<=XrBenchState::kStall+1;++i) xrBenchStep(halted,cfg,frozen);
		check(halted.phase==XrBenchPhase::Failed,"also inside the window");
		// 30 ticks per second at 72 frames per second: two or three frames per tick is progress.
		XrBenchState slow;slow.phase=XrBenchPhase::Settle;XrBenchInput paced;paced.inReplay=true;paced.frame=850;
		for(int i=0;i<3*XrBenchState::kStall && !slow.finished();++i) {if(i%3==0) ++paced.frame;xrBenchStep(slow,cfg,paced);}
		check(slow.phase==XrBenchPhase::Done,"slow ticking is not a stall");
	}

	// ---- Sweep (GeneralsX @feature Vulkan 09/12/2026): the moving view. ----
	{
		props["debug.gxbench.sweep"]="20";props["debug.gxbench.replay"]="bench-01.rep";
		check(xrBenchRead(get).sweep==20,"sweep read");
		props.erase("debug.gxbench.sweep");
		check(xrBenchRead(get).sweep==0,"no sweep by default");
		XrBenchConfig w=cfg;w.zoom=0;w.sweep=20; // 600 logic frames: five stops of 120, a 12-frame flick each
		check(!xrBenchSweeping(cfg,XrBenchPhase::Measure) && !xrBenchSweeping(w,XrBenchPhase::Forward) &&
			xrBenchSweeping(w,XrBenchPhase::Settle) && xrBenchSweeping(w,XrBenchPhase::Measure),"only while settling and measuring");
		const long long start=w.from-XrBenchState::kSettle;
		auto v=xrBenchSweep(w,start+12);
		check(near(v.x,.5f) && near(v.y,.5f) && near(v.zoom,3),"first stop: the centre, zoomed out to 3 when no zoom is held");
		v=xrBenchSweep(w,start+120+12);
		check(near(v.x,.25f) && near(v.y,.25f) && near(v.zoom,1),"second stop: a quarter, zoomed in");
		v=xrBenchSweep(w,start+120+6);
		check(v.x>.25f && v.x<.5f && v.zoom>1 && v.zoom<3,"halfway through the flick");
		v=xrBenchSweep(w,start+120+11);
		check(near(v.x,.25f,.01) && near(v.zoom,1,.05),"the flick is nearly over by its last frame");
		const auto again=xrBenchSweep(w,start+120+6+600*7);
		check(near(again.x,xrBenchSweep(w,start+120+6).x) && near(again.zoom,xrBenchSweep(w,start+120+6).zoom),"repeats every cycle");
		const auto before=xrBenchSweep(w,start-600+140);
		check(near(before.x,.25f) && near(before.zoom,1),"frames before settle wrap round");
		w.zoom=2;check(near(xrBenchSweep(w,start+12).zoom,2),"zoomed out to the held zoom");
		float lo=9,hi=0;
		for(long long f=start;f<start+600;++f) {const auto p=xrBenchSweep(w,f);lo=std::min(lo,p.zoom);hi=std::max(hi,p.zoom);
			check(p.x>=.25f-1e-5f && p.x<=.75f+1e-5f && p.y>=.25f-1e-5f && p.y<=.75f+1e-5f,"stays on the playable area");}
		check(near(lo,1) && near(hi,2),"zoom swings between 1 and the held zoom");
		w.sweep=1;double stop=0,flick=0;xrBenchSweepTiming(w,stop,flick);
		check(near(stop,6) && near(flick,1.5),"a short cycle shortens the flick");
		char line[200];xrBenchSweepDescribe(w,line,sizeof(line));check(strstr(line,"cycle=1.0s")!=nullptr,"log line");
		w.sweep=0;xrBenchSweepDescribe(w,line,sizeof(line));check(!line[0],"no line without a sweep");
	}

	// ---- Busiest spot. ----
	std::vector<XrBenchPoint> points;
	check(xrBenchBusiest(points,300)==-1,"no points");
	for(int i=0;i<5;++i) points.push_back({float(i*10),0,false});          // a cluster of five neutral points
	points.push_back({5000,5000,true});points.push_back({5010,5000,true});   // two of the player's own
	points.push_back({9000,0,true});
	int count=0;
	const int best=xrBenchBusiest(points,300,&count);
	check((best==5 || best==6) && count==2,"prefers the player's own cluster");
	for(auto &p:points) p.preferred=false;
	check(xrBenchBusiest(points,300,&count)<5 && count==5,"any point when none is preferred");

	// ---- Seat. ----
	XrPosef eyes[2];
	xrBenchSeat(kXrBenchHead,nullptr,eyes);
	check(near(eyes[0].orientation.w,1) && near(eyes[1].position.x-eyes[0].position.x,.064) && near(eyes[0].position.y,1.2),"level seat, 64 mm apart");
	const XrVector3f board={0,.66f,-.55f};
	xrBenchSeat(kXrBenchHead,&board,eyes);
	const auto forward=xrRotate(eyes[0].orientation,{0,0,-1});
	const auto want=xrScale(xrSub(board,kXrBenchHead),1/xrLength(xrSub(board,kXrBenchHead)));
	check(near(forward.x,want.x,1e-3) && near(forward.y,want.y,1e-3) && near(forward.z,want.z,1e-3),"looks at the board");
	const auto right=xrSub(eyes[1].position,eyes[0].position);
	check(near(right.y,0,1e-4) && right.x>0,"eyes stay level, left eye on the left");
	const XrVector3f side={1,.66f,0};
	xrBenchSeat(kXrBenchHead,&side,eyes);
	const auto turned=xrRotate(eyes[0].orientation,{0,0,-1});
	check(turned.x>.8f && fabsf(turned.z)<1e-3f,"turns toward a board at the side");

	// ---- Window statistics. ----
	XrBenchStats stats;
	check(stats.summary().frames==0,"empty summary");
	double now=5000;unsigned logic=1000;unsigned long long draws=100000;
	stats.add(now,20,13.889,10,1,0,5,8,60,40,logic,draws);
	check(stats.summary().frames==0,"closed window ignores samples");
	stats.begin(now,logic,draws);
	for(int i=0;i<100;++i) {
		const double step=i==50 ? 40:20;
		now+=step;logic+=1;draws+=300;
		stats.add(now,step,13.889,15,2,1,i<50 ? 6.0f:-1.0f,9,70,45,logic,draws);
	}
	stats.add(now+5000,5000,13.889,0,0,0,-1,-1,-1,-1,logic,draws); // a pause is not a frame
	const auto sum=stats.summary();
	check(sum.frames==100 && sum.logicFrames==100 && near(sum.seconds,2.02),"frames and time");
	check(near(sum.mean,20.2) && near(sum.p50,20) && near(sum.worst,40) && near(sum.fps,100/2.02,1e-3),"frame times");
	check(sum.stale==1,"only the 40 ms frame is stale at 72 Hz (20 ms is under 1.5 periods)");
	check(near(sum.engine,15) && near(sum.eyes,2) && near(sum.wait,1),"work means");
	check(near(sum.gpu,6) && near(sum.cpu,9) && near(sum.gpuLoad,70) && near(sum.cpuLoad,45),"runtime means skip missing samples");
	check(near(sum.tick,100/2.02,1e-3) && near(sum.draws,300),"ticks per second and draws per frame");
	printf("PASS %d bench checks\n",checks);
	return 0;
}
