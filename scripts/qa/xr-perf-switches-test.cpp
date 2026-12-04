// GeneralsX @test Hands 03/12/2026 Performance switches (debug.gxperf.*) and
// the deferred flat-framebuffer bind of the stereo world pass.
// Build: c++ -std=c++17 -I GeneralsMD/Code/Main -I Core/Libraries/Source/d3d8gles/include scripts/qa/xr-perf-switches-test.cpp
#include "XrPerfSwitches.h"
#include "XRDeferredTarget.h"
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>
static int checks=0;
static void check(bool ok,const char *what) {
	++checks;if(!ok) {fprintf(stderr,"perf switch check %d failed: %s\n",checks,what);exit(1);}
}

int main() {
	// ---- Switches. ----
	std::map<std::string,std::string> props;
	const auto get=[&](const char *name,char *value,size_t size) {
		const auto it=props.find(name);
		if(it==props.end() || it->second.empty()) return false;
		snprintf(value,size,"%s",it->second.c_str());return true;
	};
	auto s=xrPerfRead(get);
	check(s.logic30==1 && s.thread==1 && s.cpuLevel==3 && s.gpuLevel==3 && s.refresh==72 && s.lazyFbo==1,"everything is on by default");
	check(s.lazyProgram==1 && s.frameConstants==1 && s.multiviewClear==1 && s.hygiene==1 && xrPerfRendererBits(s)==31,"including the later renderer switches");
	char text[192];xrPerfDescribe(s,text,sizeof(text));
	check(!strcmp(text,"logic30:1/thread:1/cpu:3/gpu:3/hz:72/lazy_fbo:1/lazy_program:1/xr_const:1/mv_clear:1/hygiene:1"),"description of the defaults");
	check(!strchr(text,' ') && !strchr(text,','),"the description is one word for the log and the results table");
	for(const char *name:{"logic30","thread","cpu_level","gpu_level","refresh","lazy_fbo","lazy_program","xr_const","mv_clear","hygiene"}) props[std::string("debug.gxperf.")+name]="0";
	s=xrPerfRead(get);
	check(!s.logic30 && !s.thread && !s.cpuLevel && !s.gpuLevel && !s.refresh && !s.lazyFbo,"every switch can be turned off");
	check(!s.lazyProgram && !s.frameConstants && !s.multiviewClear && !s.hygiene && xrPerfRendererBits(s)==0,"and then the renderer is told nothing");
	xrPerfDescribe(s,text,sizeof(text));
	check(!strcmp(text,"logic30:0/thread:0/cpu:0/gpu:0/hz:0/lazy_fbo:0/lazy_program:0/xr_const:0/mv_clear:0/hygiene:0"),"description with everything off");
	props["debug.gxperf.logic30"]="yes";props["debug.gxperf.cpu_level"]="9";props["debug.gxperf.refresh"]="-5";props["debug.gxperf.lazy_fbo"]="";
	s=xrPerfRead(get);
	check(s.logic30==1,"text that is not a number keeps the default");
	check(s.cpuLevel==4 && s.refresh==0,"numbers are held to their range");
	check(s.lazyFbo==1,"an empty property is an unset one");
	props["debug.gxperf.lazy_program"]="1";props["debug.gxperf.mv_clear"]="1";
	check(xrPerfRendererBits(xrPerfRead(get))==(1u|2u|8u),"each renderer switch has its own bit");
	props["debug.gxperf.refresh"]="90";
	check(xrPerfRead(get).refresh==90,"another display rate can be asked for");

	// Performance levels: the extension's own numbers.
	check(xrPerfLevelValue(0)<0 && xrPerfLevelValue(5)<0 && xrPerfLevelValue(-1)<0,"no level outside 1..4");
	check(xrPerfLevelValue(1)==0 && xrPerfLevelValue(2)==25 && xrPerfLevelValue(3)==50 && xrPerfLevelValue(4)==75,"level values");

	// Display rate: only one the headset offers.
	const float rates[]={72.0f,80.0f,90.0f,120.0f};
	check(xrPerfRefreshChoice(rates,4,72)==72.0f && xrPerfRefreshChoice(rates,4,90)==90.0f,"offered rates are chosen");
	check(xrPerfRefreshChoice(rates,4,60)==0 && xrPerfRefreshChoice(rates,4,0)==0 && xrPerfRefreshChoice(rates,0,72)==0,"no request otherwise");
	const float exact[]={71.999f};
	check(xrPerfRefreshChoice(exact,1,72)==71.999f,"the runtime's own spelling of the rate is used");

	// ---- Deferred flat-framebuffer bind. ----
	enum : unsigned {kAll=GXDeferredTarget::kFramebuffer,kRead=GXDeferredTarget::kReadFramebuffer,kDraw=GXDeferredTarget::kDrawFramebuffer};
	const unsigned flat=7,stereo=9,other=11;
	std::vector<std::pair<unsigned,unsigned>> calls;
	const auto bind=[&](unsigned target,unsigned framebuffer) {calls.push_back({target,framebuffer});};
	GXDeferredTarget d;
	d.need(bind);
	check(calls.empty(),"nothing owed, nothing bound");
	d.bind(kAll,flat,bind);
	check(calls.size()==1 && calls[0]==std::make_pair(unsigned(kAll),flat),"binds pass straight through when nothing is owed");
	calls.clear();

	// World draw after world draw: no bind at all.
	d.defer(flat,stereo);
	for(int draw=0;draw<5;++draw) {d.bind(kAll,stereo,bind);check(!d.armed,"asking for the stereo target settles the debt");d.defer(flat,stereo);}
	check(calls.empty() && d.avoided==5 && d.issued==0,"consecutive world draws never touch the framebuffer binding");

	// World draw, then a draw that needs the flat target (UI, an unomitted world draw).
	d.need(bind);
	check(calls.size()==1 && calls[0]==std::make_pair(unsigned(kAll),flat) && !d.armed && d.issued==1,"the flat target is bound before a call that needs it");
	d.need(bind);
	check(calls.size()==1,"and only once");
	calls.clear();

	// World draw, then render-to-texture: the new target replaces the debt.
	d.defer(flat,stereo);d.bind(kAll,other,bind);
	check(calls.size()==1 && calls[0]==std::make_pair(unsigned(kAll),other) && !d.armed,"another whole-framebuffer bind replaces the owed one");
	d.need(bind);
	check(calls.size()==1,"the flat target is not bound over the new one afterwards");
	calls.clear();

	// World draw, then a capture: a read-only bind must first restore the flat
	// target, because the draw half stays whatever was bound.
	d.defer(flat,stereo);d.bind(kRead,other,bind);
	check(calls.size()==2 && calls[0]==std::make_pair(unsigned(kAll),flat) && calls[1]==std::make_pair(unsigned(kRead),other),"read-only bind: flat first");
	calls.clear();
	d.defer(flat,stereo);d.bind(kDraw,other,bind);
	check(calls.size()==2 && calls[0]==std::make_pair(unsigned(kAll),flat) && calls[1]==std::make_pair(unsigned(kDraw),other),"draw-only bind: flat first");
	calls.clear();

	// World draw, then the flat target is asked for explicitly (end of the pass).
	d.defer(flat,stereo);d.bind(kAll,flat,bind);
	check(calls.size()==1 && calls[0]==std::make_pair(unsigned(kAll),flat) && !d.armed,"an explicit return is made as asked");
	calls.clear();

	// The end state always equals what the unoptimised sequence leaves bound.
	// Reference: every bind issued at once. Compare the binding in force at
	// each framebuffer-dependent call.
	struct Step {int kind;unsigned target,framebuffer;}; // 0 bind, 1 defer(flat,stereo) in place of bind(flat), 2 use
	const std::vector<Step> script={
		{0,kAll,flat},{2,0,0},{0,kAll,stereo},{2,0,0},{1,0,0},{0,kAll,stereo},{2,0,0},{1,0,0},{2,0,0},
		{0,kAll,stereo},{2,0,0},{1,0,0},{0,kRead,other},{2,0,0},{0,kAll,stereo},{2,0,0},{1,0,0},{0,kAll,other},{2,0,0},
		{0,kAll,stereo},{2,0,0},{1,0,0},{0,kDraw,other},{2,0,0},{0,kAll,flat},{2,0,0},
	};
	unsigned wantDraw=0,wantRead=0,haveDraw=0,haveRead=0,realBinds=0,plainBinds=0;
	const auto apply=[](unsigned target,unsigned framebuffer,unsigned &draw,unsigned &read) {
		if(target!=kRead) draw=framebuffer;
		if(target!=kDraw) read=framebuffer;
	};
	const auto real=[&](unsigned target,unsigned framebuffer) {apply(target,framebuffer,haveDraw,haveRead);++realBinds;};
	GXDeferredTarget lazy;bool same=true;
	for(const auto &step:script) {
		if(step.kind==0) {apply(step.target,step.framebuffer,wantDraw,wantRead);++plainBinds;lazy.bind(step.target,step.framebuffer,real);}
		else if(step.kind==1) {apply(kAll,flat,wantDraw,wantRead);++plainBinds;lazy.defer(flat,stereo);}
		else {lazy.need(real);same=same && wantDraw==haveDraw && wantRead==haveRead;}
	}
	check(same,"every framebuffer-dependent call sees the binding the plain sequence would give it");
	check(realBinds<plainBinds,"with fewer binds issued");

	printf("PASS %d perf switch checks\n",checks);
	return 0;
}
