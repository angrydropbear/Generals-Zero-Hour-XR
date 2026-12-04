// GeneralsX @feature Hands 03/12/2026 On-screen touch and performance
// diagnostics for the personal hand-tracking builds. Everything in this
// header is pure and host-testable:
//   - a 5x7 bitmap font drawn straight into an RGBA canvas (no Java Canvas
//     round trip, so reading the numbers does not disturb them),
//   - rolling frame statistics with a frame-time history,
//   - a recorder for what the gesture recognizer decided, with a fingertip
//     height history,
//   - the layout of the readout itself.
// The GL texture and the optional runtime counters live in XrDiagHud.h; the
// per-frame glue lives in XrDiagFrame.h.
#pragma once
#include "XrHandGestures.h"
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

// Which side-by-side build this is, from its package id. The Ghost build is
// the same native library as the Hands build; only its defaults differ.
// GeneralsX @feature Vulkan 03/12/2026 The Vulkan build (vulkan branch) is the
// Ghost build with the Vulkan renderer: it takes every Ghost default.
enum class XrBuildVariant {Standard,Hands,Ghost,Vulkan};
inline XrBuildVariant xrBuildVariant(const char *package) {
	const std::string id=package ? package:"";
	const auto ends=[&](const char *suffix) {
		const size_t n=strlen(suffix);
		return id.size()>=n && id.compare(id.size()-n,n,suffix)==0;
	};
	return ends(".vulkan") ? XrBuildVariant::Vulkan:ends(".ghost") ? XrBuildVariant::Ghost:
		ends(".hands") ? XrBuildVariant::Hands:XrBuildVariant::Standard;
}
inline const char *xrBuildVariantTitle(XrBuildVariant variant) {
	return variant==XrBuildVariant::Vulkan ? "ZH XR VULKAN":variant==XrBuildVariant::Ghost ? "ZH XR GHOST":
		variant==XrBuildVariant::Hands ? "ZH XR HANDS":"ZH XR";
}
// Ghost hands and the diagnostics readout start switched on.
inline bool xrBuildVariantGhostDefaults(XrBuildVariant variant) {
	return variant==XrBuildVariant::Ghost || variant==XrBuildVariant::Vulkan;
}

// Classic 5x7 column font, ASCII 0x20..0x7E. Bit 0 is the top row.
inline const unsigned char *xrDiagGlyph(char ch) {
	static const unsigned char glyphs[95][5]={
		{0x00,0x00,0x00,0x00,0x00},{0x00,0x00,0x5F,0x00,0x00},{0x00,0x07,0x00,0x07,0x00},{0x14,0x7F,0x14,0x7F,0x14},
		{0x24,0x2A,0x7F,0x2A,0x12},{0x23,0x13,0x08,0x64,0x62},{0x36,0x49,0x55,0x22,0x50},{0x00,0x05,0x03,0x00,0x00},
		{0x00,0x1C,0x22,0x41,0x00},{0x00,0x41,0x22,0x1C,0x00},{0x08,0x2A,0x1C,0x2A,0x08},{0x08,0x08,0x3E,0x08,0x08},
		{0x00,0x50,0x30,0x00,0x00},{0x08,0x08,0x08,0x08,0x08},{0x00,0x60,0x60,0x00,0x00},{0x20,0x10,0x08,0x04,0x02},
		{0x3E,0x51,0x49,0x45,0x3E},{0x00,0x42,0x7F,0x40,0x00},{0x42,0x61,0x51,0x49,0x46},{0x21,0x41,0x45,0x4B,0x31},
		{0x18,0x14,0x12,0x7F,0x10},{0x27,0x45,0x45,0x45,0x39},{0x3C,0x4A,0x49,0x49,0x30},{0x01,0x71,0x09,0x05,0x03},
		{0x36,0x49,0x49,0x49,0x36},{0x06,0x49,0x49,0x29,0x1E},{0x00,0x36,0x36,0x00,0x00},{0x00,0x56,0x36,0x00,0x00},
		{0x00,0x08,0x14,0x22,0x41},{0x14,0x14,0x14,0x14,0x14},{0x41,0x22,0x14,0x08,0x00},{0x02,0x01,0x51,0x09,0x06},
		{0x32,0x49,0x79,0x41,0x3E},{0x7E,0x11,0x11,0x11,0x7E},{0x7F,0x49,0x49,0x49,0x36},{0x3E,0x41,0x41,0x41,0x22},
		{0x7F,0x41,0x41,0x22,0x1C},{0x7F,0x49,0x49,0x49,0x41},{0x7F,0x09,0x09,0x01,0x01},{0x3E,0x41,0x41,0x51,0x32},
		{0x7F,0x08,0x08,0x08,0x7F},{0x00,0x41,0x7F,0x41,0x00},{0x20,0x40,0x41,0x3F,0x01},{0x7F,0x08,0x14,0x22,0x41},
		{0x7F,0x40,0x40,0x40,0x40},{0x7F,0x02,0x04,0x02,0x7F},{0x7F,0x04,0x08,0x10,0x7F},{0x3E,0x41,0x41,0x41,0x3E},
		{0x7F,0x09,0x09,0x09,0x06},{0x3E,0x41,0x51,0x21,0x5E},{0x7F,0x09,0x19,0x29,0x46},{0x46,0x49,0x49,0x49,0x31},
		{0x01,0x01,0x7F,0x01,0x01},{0x3F,0x40,0x40,0x40,0x3F},{0x1F,0x20,0x40,0x20,0x1F},{0x7F,0x20,0x18,0x20,0x7F},
		{0x63,0x14,0x08,0x14,0x63},{0x03,0x04,0x78,0x04,0x03},{0x61,0x51,0x49,0x45,0x43},{0x00,0x00,0x7F,0x41,0x41},
		{0x02,0x04,0x08,0x10,0x20},{0x41,0x41,0x7F,0x00,0x00},{0x04,0x02,0x01,0x02,0x04},{0x40,0x40,0x40,0x40,0x40},
		{0x00,0x01,0x02,0x04,0x00},{0x20,0x54,0x54,0x54,0x78},{0x7F,0x48,0x44,0x44,0x38},{0x38,0x44,0x44,0x44,0x20},
		{0x38,0x44,0x44,0x48,0x7F},{0x38,0x54,0x54,0x54,0x18},{0x08,0x7E,0x09,0x01,0x02},{0x08,0x14,0x54,0x54,0x3C},
		{0x7F,0x08,0x04,0x04,0x78},{0x00,0x44,0x7D,0x40,0x00},{0x20,0x40,0x44,0x3D,0x00},{0x00,0x7F,0x10,0x28,0x44},
		{0x00,0x41,0x7F,0x40,0x00},{0x7C,0x04,0x18,0x04,0x78},{0x7C,0x08,0x04,0x04,0x78},{0x38,0x44,0x44,0x44,0x38},
		{0x7C,0x14,0x14,0x14,0x08},{0x08,0x14,0x14,0x18,0x7C},{0x7C,0x08,0x04,0x04,0x08},{0x48,0x54,0x54,0x54,0x20},
		{0x04,0x3F,0x44,0x40,0x20},{0x3C,0x40,0x40,0x20,0x7C},{0x1C,0x20,0x40,0x20,0x1C},{0x3C,0x40,0x30,0x40,0x3C},
		{0x44,0x28,0x10,0x28,0x44},{0x0C,0x50,0x50,0x50,0x3C},{0x44,0x64,0x54,0x4C,0x44},{0x00,0x08,0x36,0x41,0x00},
		{0x00,0x00,0x7F,0x00,0x00},{0x00,0x41,0x36,0x08,0x00},{0x08,0x04,0x08,0x10,0x08}
	};
	return glyphs[ch>=0x20 && ch<=0x7E ? ch-0x20:'?'-0x20];
}

struct XrDiagColor {unsigned char r,g,b;};
constexpr XrDiagColor kDiagText={236,241,245},kDiagDim={140,158,174},kDiagGood={96,226,132},
	kDiagWarn={255,198,64},kDiagBad={255,96,84},kDiagAccent={84,214,255},kDiagTouch={255,150,48},
	kDiagDrag={226,120,255},kDiagLine={58,74,90};

// The readout bitmap: a fixed grid of 12x18 px cells. Rows are stored bottom
// first (GL order) with straight alpha and display-space colour, exactly
// like the Canvas panels the quad shader already draws.
struct XrDiagCanvas {
	enum {kCols=52,kRows=19,kCellW=12,kCellH=18,kPadX=8,kPadY=7,
		kWidth=kCols*kCellW+2*kPadX,kHeight=kRows*kCellH+2*kPadY};
	std::vector<unsigned char> rgba;
	XrDiagCanvas():rgba(size_t(kWidth)*kHeight*4) {clear();}
	static int cellX(int col) {return kPadX+col*kCellW;}
	static int cellY(int row) {return kPadY+row*kCellH;}
	void clear() {
		for(size_t i=0;i<rgba.size();i+=4) {rgba[i]=7;rgba[i+1]=12;rgba[i+2]=18;rgba[i+3]=218;}
	}
	// x, y from the top-left corner.
	void rect(int x,int y,int w,int h,XrDiagColor c) {
		const int x0=std::max(x,0),y0=std::max(y,0),x1=std::min(x+w,int(kWidth)),y1=std::min(y+h,int(kHeight));
		for(int py=y0;py<y1;++py) {
			unsigned char *p=&rgba[(size_t(kHeight-1-py)*kWidth+x0)*4];
			for(int px=x0;px<x1;++px,p+=4) {p[0]=c.r;p[1]=c.g;p[2]=c.b;p[3]=255;}
		}
	}
	// Returns the column after the last character drawn.
	int text(int col,int row,XrDiagColor c,const char *s) {
		if(row<0 || row>=kRows || !s) return col;
		for(;*s && col<kCols;++s,++col) {
			if(col<0 || *s==' ') continue;
			const unsigned char *glyph=xrDiagGlyph(*s);
			const int x=cellX(col)+1,y=cellY(row)+2;
			for(int gx=0;gx<5;++gx) for(int gy=0;gy<7;++gy)
				if(glyph[gx]&(1<<gy)) rect(x+gx*2,y+gy*2,2,2,c);
		}
		return col;
	}
#if defined(__GNUC__)
	__attribute__((format(printf,5,6)))
#endif
	int print(int col,int row,XrDiagColor c,const char *format,...) {
		char line[96];va_list args;va_start(args,format);vsnprintf(line,sizeof(line),format,args);va_end(args);
		return text(col,row,c,line);
	}
};

// Frame pacing as the player gets it: the time between consecutive frames
// leaving xrWaitFrame, against the display's own period.
struct XrDiagPerf {
	enum {kHistory=156};
	float history[kHistory]={};int head=0,count=0; // frame intervals, ms; newest at head
	struct Window {double frame=0,frameMax=0,engine=0,eyes=0,hands=0,wait=0,hud=0;unsigned frames=0,stale=0;};
	Window shown;            // averages over the last published window
	float fps=0,periodMs=0;  // measured rate; the display's frame period
	unsigned staleTotal=0;   // frames that took more than 1.5 periods, since start

	void frame(double nowMs,double waitMs,double displayPeriodMs) {
		if(displayPeriodMs>1 && displayPeriodMs<100) periodMs=float(displayPeriodMs);
		const double interval=last>0 ? nowMs-last:-1;
		last=nowMs;
		// The first frame, or the first one after a pause (headset off, system
		// menu), has no meaningful interval.
		if(interval<=0 || interval>=1000) return;
		head=(head+1)%kHistory;history[head]=float(interval);if(count<kHistory) ++count;
		acc.frame+=interval;acc.frameMax=std::max(acc.frameMax,interval);acc.wait+=waitMs;++acc.frames;
		if(periodMs>0 && interval>1.5*periodMs) {++acc.stale;++staleTotal;}
	}
	void work(double engineMs,double eyesMs,double handsMs,double hudMs) {
		acc.engine+=engineMs;acc.eyes+=eyesMs;acc.hands+=handsMs;acc.hud+=hudMs;++works;
	}
	// Folds the running window into `shown` every `everyMs`.
	bool publish(double nowMs,double everyMs=500) {
		if(started<=0) started=nowMs;
		if(nowMs-started<everyMs) return false;
		shown=Window{};fps=0;
		if(acc.frames && acc.frame>0) {
			fps=float(acc.frames*1000.0/acc.frame);
			shown.frame=acc.frame/acc.frames;shown.frameMax=acc.frameMax;shown.wait=acc.wait/acc.frames;
			shown.frames=acc.frames;shown.stale=acc.stale;
		}
		if(works) {
			shown.engine=acc.engine/works;shown.eyes=acc.eyes/works;shown.hands=acc.hands/works;shown.hud=acc.hud/works;
		}
		acc=Window{};works=0;started=nowMs;
		return true;
	}
	// back = 0 is the newest interval.
	float at(int back) const {return back>=0 && back<count ? history[(head-back+kHistory)%kHistory]:-1.0f;}
	// GeneralsX @feature Hands 03/12/2026 Simulation rate and draw load, from two
	// running totals fed in once per rendered frame: the logic frame number and
	// the draw calls issued so far. Published about once a second; -1 = not yet.
	float tick=-1,draws=-1; // logic ticks per second; draw calls per rendered frame
	void counters(double nowMs,unsigned logicFrame,unsigned long long drawTotal) {
		// A new match, a new process or a pause starts a fresh window.
		const bool restart=rateStart<=0 || logicFrame<rateFrame || drawTotal<rateDraws || nowMs-rateLast>=1000;
		rateLast=nowMs;
		if(restart) {rateStart=nowMs;rateFrame=logicFrame;rateDraws=drawTotal;rateFrames=0;return;}
		++rateFrames;
		if(nowMs-rateStart<1000) return;
		tick=float((logicFrame-rateFrame)*1000.0/(nowMs-rateStart));
		draws=float(double(drawTotal-rateDraws)/rateFrames);
		rateStart=nowMs;rateFrame=logicFrame;rateDraws=drawTotal;rateFrames=0;
	}
private:
	Window acc;unsigned works=0;double last=0,started=0;
	double rateStart=0,rateLast=0;unsigned rateFrame=0,rateFrames=0;unsigned long long rateDraws=0;
};

// A running total turned into "since the last call"; -1 while not reported.
inline float xrDiagSince(float total,float &previous) {
	if(total<0) return -1;
	const float delta=previous>=0 && total>=previous ? total-previous:0;
	previous=total;return delta;
}

// What the headset itself reports (XR_META_performance_metrics); -1 = not
// reported. Times in ms, loads in percent.
struct XrDiagRuntime {
	bool available=false;
	float appCpuMs=-1,appGpuMs=-1,compositorCpuMs=-1,compositorGpuMs=-1;
	float cpuPercent=-1,cpuWorstPercent=-1,gpuPercent=-1,dropped=-1;
};

// Records what the gesture recognizer did with each touch, so a missed tap
// can be told apart from a tap that was refused, cancelled or never seen.
struct XrHandDiag {
	enum {kHistory=XrDiagPerf::kHistory};
	enum State {kNone=0,kIdle,kHover,kDown,kTouch,kDrag};
	struct Hand {
		bool tipValid=false,snapped=false,wasTracked=false;
		float boardX=0,boardY=0,surfaceTop=0;
		XrHandContact previous=XrHandContact::Idle;
		unsigned lost=0; // times optical tracking dropped while the hand was in view
	} hand[2];
	// Why the board takes no touches right now ("" while it does).
	const char *block="";
	unsigned downs=0,taps=0,drags=0,attackMoves=0,swipes=0,voids=0,cancels=0;
	char last[48]="";double lastTime=-1;
	// Fingertip height (metres above the surface) of the hand nearest the
	// board, one sample per frame, with what the recognizer made of it.
	float height[kHistory]={};unsigned char state[kHistory]={};int head=0,count=0;

	void tracking(int index,bool active,bool tracked) {
		auto &h=hand[index];
		if(h.wasTracked && active && !tracked) ++h.lost;
		h.wasTracked=active && tracked;
	}
#if defined(__GNUC__)
	__attribute__((format(printf,3,4)))
#endif
	void event(double time,const char *format,...) {
		va_list args;va_start(args,format);vsnprintf(last,sizeof(last),format,args);va_end(args);
		lastTime=time;
	}
	static State stateOf(const XrHandGestures::Hand &h) {
		if(!h.usable) return kNone;
		switch(h.contact) {
		case XrHandContact::One: return h.dragging ? kDrag:kTouch;
		case XrHandContact::Flush: return kTouch;
		case XrHandContact::Grace: case XrHandContact::Two: case XrHandContact::Void: return kDown;
		default: return h.hover ? kHover:kIdle;
		}
	}
	// The board is not taking touches this frame.
	void idle(const char *reason) {
		block=reason;
		for(auto &h:hand) {h.tipValid=false;h.snapped=false;h.previous=XrHandContact::Idle;}
		push(0,kNone);
	}
	// Once per frame, right after XrHandGestures::update().
	void observe(const XrHandGestures &gestures,const XrHandGestureOutput &out,const XrHandFrame frames[2],double time) {
		block="";
		int nearest=-1;
		for(int i=0;i<2;++i) {
			auto &d=hand[i];const auto &g=gestures.hands[i];const auto &f=frames[i];
			d.tipValid=f.active && f.valid[kXrJointIndexTip];
			if(d.tipValid) {d.boardX=f.joint[kXrJointIndexTip].x;d.boardY=f.joint[kXrJointIndexTip].y;}
			const char side=i==0 ? 'L':'R';
			const auto now=g.contact,before=d.previous;
			const float ms=float((time-g.contactStart)*1000),mm=g.travel*1000;
			if(now!=before) {
				if(before==XrHandContact::Idle && now==XrHandContact::Grace) ++downs;
				else if(now==XrHandContact::Void) {++voids;event(time,"VOID %c (NOT AN INDEX TOUCH)",side);}
				else if(now==XrHandContact::Release && before==XrHandContact::One && g.dragging) {
					++drags;event(time,"DRAG %c %.0fMS %.0fMM",side,ms,mm);
				} else if(now==XrHandContact::Release) {
					++taps;event(time,"TAP %c %.0fMS %.0fMM%s",side,ms,mm,d.snapped ? " SNAP":"");
				} else if(before==XrHandContact::Two && now==XrHandContact::Idle) {
					if(out.attackMove) {++attackMoves;event(time,"ATTACK-MOVE %c %.0fMS",side,ms);}
					else event(time,"2-FINGER %c REFUSED %.0fMS %.0fMM",side,ms,mm);
				} else if(before==XrHandContact::One && now==XrHandContact::Idle) {
					++cancels;event(time,"CANCEL %c (TRACKING LOST)",side);
				}
			}
			d.previous=now;
			if(g.usable && (nearest<0 || g.dIndex<gestures.hands[nearest].dIndex)) nearest=i;
		}
		if(out.cancelSwipe) {++swipes;event(time,"PALM SWIPE (CANCEL)");}
		const int shown=out.owner>=0 && gestures.hands[out.owner].usable ? out.owner:nearest;
		if(shown<0) push(0,kNone);
		else push(gestures.hands[shown].dIndex,stateOf(gestures.hands[shown]));
	}
	// back = 0 is the newest sample.
	State stateAt(int back) const {return back>=0 && back<count ? State(state[(head-back+kHistory)%kHistory]):kNone;}
	float heightAt(int back) const {return back>=0 && back<count ? height[(head-back+kHistory)%kHistory]:0.0f;}
private:
	void push(float metres,State s) {
		head=(head+1)%kHistory;height[head]=metres;state[head]=(unsigned char)s;if(count<kHistory) ++count;
	}
};

// Everything else the readout shows, gathered by the host each repaint.
struct XrDiagInfo {
	const char *title="ZH XR";int build=0;
	int eyeWidth=0,eyeHeight=0;const char *quality="";const char *stereo="";
	// 0 controllers, 1 hands, 2 hand input switched off, 3 no hand tracking.
	int source=0;
	bool boardLive=false,select=false;
	int touchOwner=-1,rayOwner=-1; // which hand carries the board pointer / the far ray
	bool handActive[2]={},handTracked[2]={};
	float pinchGap[2]={-1,-1},pinchStrength[2]={};
	float snapMetres=0;
	double now=0; // seconds, same clock as XrHandDiag event times
};

inline void xrDiagCompose(XrDiagCanvas &c,const XrDiagInfo &info,const XrDiagPerf &perf,const XrDiagRuntime &runtime,
	const XrHandGestures &gestures,const XrHandDiag &touch,const XrHandTuning &tuning) {
	const int graphWidth=XrDiagCanvas::kCols*XrDiagCanvas::kCellW;
	const int bar=graphWidth/XrDiagPerf::kHistory; // 4 px per frame
	const int left=XrDiagCanvas::cellX(0);

	// ---- Row 0: which build, who owns input, is the board listening. ----
	c.print(0,0,kDiagAccent,"%s R%d",info.title,info.build);
	const char *sources[]={"CONTROLLERS","HANDS","HANDS OFF","NO TRACKING"};
	const int source=info.source<0 || info.source>3 ? 0:info.source;
	c.print(17,0,source==1 ? kDiagGood:source==0 ? kDiagText:kDiagWarn,"INPUT %s",sources[source]);
	if(source!=1) c.text(38,0,kDiagDim,"BOARD --");
	else if(info.boardLive) c.text(38,0,kDiagGood,"BOARD LIVE");
	else c.print(38,0,kDiagWarn,"BOARD %s",touch.block);

	// ---- Rows 1-3: frame pacing and where the frame time goes. ----
	const float target=perf.periodMs>0 ? 1000/perf.periodMs:0;
	const auto pace=target<=0 ? kDiagText:perf.fps>=target*.97f ? kDiagGood:perf.fps>=target*.8f ? kDiagWarn:kDiagBad;
	int col=c.print(0,1,pace,"FPS %.1f/%.0f",perf.fps,target);
	col=c.print(col+2,1,kDiagText,"FRAME %.1f MAX %.1f MS",perf.shown.frame,perf.shown.frameMax);
	c.print(col+2,1,perf.shown.stale ? kDiagBad:kDiagDim,"STALE %u (%u)",perf.shown.stale,perf.staleTotal);
	c.print(0,2,kDiagText,"CPU GAME %.1f EYES %.1f HANDS %.2f HUD %.2f WAIT %.1f",
		perf.shown.engine,perf.shown.eyes,perf.shown.hands,perf.shown.hud,perf.shown.wait);
	char line[96];int used=0;
	const auto add=[&](const char *format,double value) {
		if(value<0 || used>=int(sizeof(line))) return;
		used+=snprintf(line+used,sizeof(line)-used,format,value);
	};
	line[0]=0;
	if(runtime.available) {
		add("GPU %.1f MS ",runtime.appGpuMs);add("%.0f%%  ",runtime.gpuPercent);
		add("CPU %.1f MS ",runtime.appCpuMs);add("%.0f%%  ",runtime.cpuPercent);
		add("DROP %.0f",runtime.dropped);
		if(!line[0]) snprintf(line,sizeof(line),"HEADSET COUNTERS: NO DATA YET");
	} else snprintf(line,sizeof(line),"HEADSET COUNTERS UNAVAILABLE");
	c.text(0,3,runtime.available ? kDiagText:kDiagDim,line);

	// ---- Rows 4-6: frame-time history, newest on the right. ----
	{
		const int top=XrDiagCanvas::cellY(4)+3,height=3*XrDiagCanvas::kCellH-6,base=top+height;
		const float full=perf.periodMs>0 ? perf.periodMs*2.5f:35.0f; // ms at the top of the graph
		for(int i=0;i<XrDiagPerf::kHistory;++i) {
			const float ms=perf.at(i);if(ms<0) break;
			const int h=std::clamp(int(ms/full*height+.5f),1,height);
			const auto colour=perf.periodMs<=0 ? kDiagText:ms<=perf.periodMs*1.15f ? kDiagGood:ms<=perf.periodMs*1.6f ? kDiagWarn:kDiagBad;
			c.rect(left+graphWidth-(i+1)*bar,base-h,bar-1,h,colour);
		}
		if(perf.periodMs>0) c.rect(left,base-int(perf.periodMs/full*height+.5f),graphWidth,1,kDiagText);
		c.rect(left,base,graphWidth,1,kDiagLine);
		c.text(0,4,kDiagDim,"FRAME MS");
		// Simulation ticks per second (30 is the game's own speed) and draw
		// calls per frame, between the label and the eye size.
		if(perf.tick>=0) {
			const auto rate=perf.tick>28.5f && perf.tick<31.5f ? kDiagGood:kDiagWarn;
			const int next=c.print(9,4,rate,"TICK %.0f",perf.tick);
			if(perf.draws>=0) c.print(next+1,4,kDiagText,"DRAW %.0f",perf.draws);
		}
		char eye[40];snprintf(eye,sizeof(eye),"%dX%d %s %s",info.eyeWidth,info.eyeHeight,info.quality,info.stereo);
		c.text(XrDiagCanvas::kCols-int(strlen(eye)),4,kDiagDim,eye);
	}

	// ---- Rows 7-12: one column per hand. ----
	const int column[2]={6,29};
	const char *names[2]={"LEFT","RIGHT"};
	const char *labels[]={"TRACK","STATE","TIP","PINCH","XY"};
	for(int row=0;row<5;++row) c.text(0,8+row,kDiagDim,labels[row]);
	for(int i=0;i<2;++i) {
		const int x=column[i];const auto &g=gestures.hands[i];const auto &d=touch.hand[i];
		col=c.text(x,7,kDiagAccent,names[i]);
		if(info.touchOwner==i) c.text(col+1,7,info.select ? kDiagTouch:kDiagAccent,info.select ? "[TOUCH DOWN]":"[TOUCH]");
		else if(info.rayOwner==i) c.text(col+1,7,info.select ? kDiagTouch:kDiagAccent,info.select ? "[RAY PINCH]":"[RAY]");
		// Tracking.
		if(!info.handActive[i]) col=c.text(x,8,kDiagDim,"--");
		else if(info.handTracked[i]) col=c.text(x,8,kDiagGood,"OK");
		else col=c.text(x,8,kDiagWarn,"GUESSED");
		c.print(col+2,8,d.lost ? kDiagWarn:kDiagDim,"LOST %u",d.lost);
		// Pose and contact state.
		const char *poses[]={"NO POSE","POINT","2-FINGER","FLAT","PINCH"};
		const auto state=XrHandDiag::stateOf(g);
		if(state==XrHandDiag::kNone) {c.text(x,9,kDiagDim,info.handActive[i] ? "OFF BOARD":"--");c.text(x,10,kDiagDim,"--");}
		else {
			col=c.text(x,9,kDiagText,poses[int(g.pose)]);
			const char *contact=g.contact==XrHandContact::Grace ? "DOWN":g.contact==XrHandContact::One ? (g.dragging ? "DRAG":"TOUCH"):
				g.contact==XrHandContact::Two ? "TWO DOWN":g.contact==XrHandContact::Void ? "VOID":
				g.contact==XrHandContact::Flush ? "TAP":g.contact==XrHandContact::Release ? "UP":
				g.navPinch ? "MAP":g.hover ? (g.primed ? "HOVER":"HOVER (LIFT FIRST)"):"IDLE";
			c.text(col+1,9,state==XrHandDiag::kDrag ? kDiagDrag:state>=XrHandDiag::kDown ? kDiagTouch:
				state==XrHandDiag::kHover ? kDiagAccent:kDiagDim,contact);
			// Fingertip pad above whatever is under it.
			col=c.print(x,10,g.dIndex<=tuning.touchEnter ? kDiagTouch:g.dIndex<tuning.touchExit ? kDiagWarn:kDiagText,
				"%+.1f MM",g.dIndex*1000);
			c.print(col+1,10,kDiagDim,"SURF %.0f%s",d.surfaceTop*1000,d.snapped ? " SNAP":"");
		}
		if(info.pinchGap[i]>=0)
			c.print(x,11,g.pinch ? kDiagTouch:kDiagText,"%.0f MM %.2f%s",info.pinchGap[i]*1000,info.pinchStrength[i],
				g.navPinch ? " MAP":g.pinch ? " ON":"");
		else c.text(x,11,kDiagDim,"--");
		if(d.tipValid) c.print(x,12,kDiagText,"%+.3f %+.3f M",d.boardX,d.boardY);
		else c.text(x,12,kDiagDim,"--");
	}

	// ---- Rows 13-15: fingertip height history against the thresholds. ----
	{
		// The height trace sits above a strip that shows, frame by frame, when
		// the recognizer held the finger to be down (a touch is only a pixel
		// or two tall in the trace itself).
		const int strip=6,top=XrDiagCanvas::cellY(13)+3,height=3*XrDiagCanvas::kCellH-6-strip-2;
		const float low=-.010f,high=.040f; // metres shown
		const auto y=[&](float metres) {
			return top+height-int((std::clamp(metres,low,high)-low)/(high-low)*height+.5f);
		};
		const int zero=y(0);
		for(int i=0;i<XrHandDiag::kHistory;++i) {
			const auto state=touch.stateAt(i);if(state==XrHandDiag::kNone) continue;
			const int at=y(touch.heightAt(i)),x=left+graphWidth-(i+1)*bar;
			const auto colour=state==XrHandDiag::kDrag ? kDiagDrag:state==XrHandDiag::kTouch ? kDiagTouch:
				state==XrHandDiag::kDown ? kDiagWarn:state==XrHandDiag::kHover ? kDiagAccent:kDiagDim;
			if(at<=zero) c.rect(x,at,bar-1,std::max(1,zero-at),colour);
			else c.rect(x,zero,bar-1,at-zero,kDiagBad); // below the surface
			if(state>=XrHandDiag::kDown) c.rect(x,top+height+2,bar,strip,colour);
		}
		c.rect(left,zero,graphWidth,1,kDiagText);
		c.rect(left,y(tuning.touchEnter),graphWidth,1,kDiagTouch);
		c.rect(left,y(tuning.touchExit),graphWidth,1,kDiagWarn);
		c.text(0,13,kDiagDim,"TIP MM");
		c.text(XrDiagCanvas::kCols-3,13,kDiagDim,"+40");
	}

	// ---- Rows 16-18: thresholds in force, counters, the last decision. ----
	c.print(0,16,kDiagDim,"ENTER %.0f EXIT %.0f/%.0f DRAG %.0f HOVER %.0f SNAP %.0f MM",tuning.touchEnter*1000,
		tuning.touchExit*1000,tuning.touchExitDrag*1000,tuning.dragStart*1000,tuning.hoverEnter*1000,info.snapMetres*1000);
	c.print(0,17,kDiagText,"DOWN %u TAP %u DRAG %u ATK %u SWIPE %u VOID %u CANCEL %u",touch.downs,touch.taps,touch.drags,
		touch.attackMoves,touch.swipes,touch.voids,touch.cancels);
	if(touch.lastTime>=0) {
		const double age=info.now-touch.lastTime;
		col=c.print(0,18,age<1.5 ? kDiagTouch:kDiagText,"LAST %s",touch.last);
		if(age<600) c.print(col+2,18,kDiagDim,"%.1fS",age);
	} else c.text(0,18,kDiagDim,"LAST --");
}
