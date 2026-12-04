// GeneralsX @test Hands 03/12/2026 On-screen diagnostics: build variant, font,
// frame statistics, touch recorder and the readout layout.
// Build: c++ -std=c++20 -I GeneralsMD/Code/Main -I <openxr include> scripts/qa/xr-diagnostics-test.cpp
// Run with a file name to also write the composed readout as a PPM image.
#include "XrDiagnostics.h"
#include "XrLayout.h"
#include <cstdlib>
static int checks=0;
static void check(bool ok,const char *what) {
	++checks;if(!ok) {fprintf(stderr,"diagnostics check %d failed: %s\n",checks,what);exit(1);}
}
static constexpr double kStep=1.0/72;

// A right hand pointing down with its index pad `above` the surface.
static XrHandFrame pointing(float x,float y,float above) {
	XrHandFrame h;h.active=h.tracked=h.surfaceValid=true;h.indexRadius=.008f;
	for(auto &v:h.valid) v=true;
	const XrVector3f tip={x,y,.008f+above};
	for(int j=0;j<kXrHandJointCount;++j) h.joint[j]=xrAdd(tip,{.03f,-.08f,.07f});
	h.joint[kXrJointIndexTip]=tip;
	h.joint[kXrJointMiddleTip]=xrAdd(tip,{.022f,0,.045f});
	h.joint[kXrJointRingTip]=xrAdd(tip,{.044f,0,.045f});
	h.joint[kXrJointLittleTip]=xrAdd(tip,{.066f,0,.045f});
	h.joint[kXrJointThumbTip]=xrAdd(tip,{-.06f,-.03f,.05f});
	return h;
}
static bool lit(const XrDiagCanvas &c,int x,int y) {
	const unsigned char *p=&c.rgba[(size_t(XrDiagCanvas::kHeight-1-y)*XrDiagCanvas::kWidth+x)*4];
	return p[3]==255;
}

int main(int argc,char **argv) {
	// ---- Build variant from the package id. ----
	check(xrBuildVariant("com.generalsx.zerohour.xr")==XrBuildVariant::Standard,"published id");
	check(xrBuildVariant("com.generalsx.zerohour.xr.hands")==XrBuildVariant::Hands,"hands id");
	check(xrBuildVariant("com.generalsx.zerohour.xr.ghost")==XrBuildVariant::Ghost,"ghost id");
	check(xrBuildVariant(nullptr)==XrBuildVariant::Standard && xrBuildVariant("")==XrBuildVariant::Standard,"no id");
	check(xrBuildVariant("ghost")==XrBuildVariant::Standard,"suffix needs its dot");
	check(xrBuildVariant("com.generalsx.zerohour.xr.vulkan")==XrBuildVariant::Vulkan,"vulkan id");
	check(xrBuildVariantGhostDefaults(XrBuildVariant::Vulkan) && xrBuildVariantGhostDefaults(XrBuildVariant::Ghost),"ghost defaults on");
	check(!xrBuildVariantGhostDefaults(XrBuildVariant::Hands) && !xrBuildVariantGhostDefaults(XrBuildVariant::Standard),"ghost defaults off");

	// ---- The readout switch lives in the hand settings side file (v2). ----
	{
		const char *path="xr-diagnostics-test-hands.tmp";
		const auto write=[&](const char *text) {FILE *f=fopen(path,"w");check(f!=nullptr,"side file");fputs(text,f);fclose(f);};
		XrLayout ghost;ghost.handVisual=1;ghost.diagnostics=1; // the Ghost build's defaults
		check(!ghost.loadHandSettings("xr-diagnostics-test-missing.tmp") && ghost.handVisual==1 && ghost.diagnostics==1,"no file keeps defaults");
		// A version 1 file knows nothing about the readout: the default stays.
		write("GENERALS_XR_HANDS 1\n1 2\n");
		check(ghost.loadHandSettings(path) && ghost.handInput==1 && ghost.handVisual==2 && ghost.diagnostics==1,"v1 side file");
		ghost.diagnostics=0;ghost.handVisual=1;
		remove(path); // rename() only replaces an existing file on POSIX hosts
		check(ghost.saveHandSettings(path),"save side file");
		XrLayout hands;
		check(hands.diagnostics==0 && hands.handVisual==0,"hands build defaults");
		hands.diagnostics=1;
		check(hands.loadHandSettings(path) && hands.handVisual==1 && hands.diagnostics==0,"v2 round trip");
		write("GENERALS_XR_HANDS 2\n1 1 7\n");
		check(!hands.loadHandSettings(path) && hands.diagnostics==0,"bad value rejected whole");
		write("GENERALS_XR_HANDS 2\n1 1\n");
		check(!hands.loadHandSettings(path),"short v2 file rejected");
		write("GENERALS_XR_HANDS 3\n1 1 1\n");
		check(!hands.loadHandSettings(path),"unknown version rejected");
		remove(path);
	}

	// ---- Font and canvas. ----
	check(XrDiagCanvas::kWidth==640 && XrDiagCanvas::kHeight==356,"canvas size");
	const unsigned char *a=xrDiagGlyph('A');
	check(a[0]==0x7E && a[2]==0x11 && a[4]==0x7E,"glyph A");
	check(xrDiagGlyph('\x01')==xrDiagGlyph('?') && xrDiagGlyph(char(200))==xrDiagGlyph('?'),"unknown glyphs fall back");
	XrDiagCanvas canvas;
	check(!lit(canvas,XrDiagCanvas::cellX(0)+1,XrDiagCanvas::cellY(0)+2),"cleared canvas is translucent");
	check(canvas.text(0,0,kDiagText,"I")==1,"text returns next column");
	// 'I' is 0x41,0x7F,0x41 in columns 1..3: the middle column is a full stem.
	check(lit(canvas,XrDiagCanvas::cellX(0)+1+2*2,XrDiagCanvas::cellY(0)+2+3*2),"glyph stem drawn");
	check(!lit(canvas,XrDiagCanvas::cellX(0)+1,XrDiagCanvas::cellY(0)+2+3*2),"glyph side clear");
	// Clipping: too long, off the grid, and rectangles past every edge.
	check(canvas.print(50,1,kDiagText,"%s","ABCDEFGH")==XrDiagCanvas::kCols,"text clipped at the last column");
	canvas.text(0,-1,kDiagText,"X");canvas.text(0,XrDiagCanvas::kRows,kDiagText,"X");canvas.text(-3,2,kDiagText,"ABCDE");
	canvas.rect(-50,-50,10000,10000,kDiagLine);
	check(lit(canvas,0,0) && lit(canvas,XrDiagCanvas::kWidth-1,XrDiagCanvas::kHeight-1),"clipped fill covers the canvas");

	// ---- Frame statistics: steady 72 Hz with two long frames. ----
	XrDiagPerf perf;double now=1000;
	check(!perf.publish(now),"nothing to publish yet");
	for(int i=0;i<72;++i) {
		const double step=i==30 || i==31 ? 27.8:13.9;
		now+=step;perf.frame(now,5.0,13.889);perf.work(6.0,1.0,.1,.2);
	}
	check(perf.publish(now),"window published");
	check(perf.shown.frames==71 && perf.shown.stale==2 && perf.staleTotal==2,"stale frames counted");
	check(fabs(perf.shown.frameMax-27.8)<1e-3 && fabs(perf.shown.engine-6.0)<1e-6 && fabs(perf.shown.wait-5.0)<1e-6,"window means");
	check(perf.fps>68 && perf.fps<72,"measured rate");
	check(fabsf(perf.at(0)-13.9f)<1e-3f && fabsf(perf.at(40)-27.8f)<1e-3f && perf.at(71)<0,"history order");
	// A pause is not a frame.
	now+=5000;perf.frame(now,5.0,13.889);
	check(perf.staleTotal==2 && fabsf(perf.at(0)-13.9f)<1e-3f,"pause ignored");
	for(int i=0;i<400;++i) {now+=13.9;perf.frame(now,5,13.889);}
	check(perf.count==XrDiagPerf::kHistory,"history is bounded");

	// ---- Simulation rate and draw load from two running totals. ----
	{
		XrDiagPerf rate;double at=100;unsigned logic=500;unsigned long long drawn=0;
		check(rate.tick<0 && rate.draws<0,"no rate before any sample");
		// 72 rendered frames a second, one logic tick on 30 of them, 326 draws each.
		for(int i=0;i<200;++i) {
			at+=1000.0/72;if((i*30)/72!=((i+1)*30)/72) ++logic;drawn+=326;
			rate.counters(at,logic,drawn);
		}
		check(fabsf(rate.tick-30)<1.0f && fabsf(rate.draws-326)<.5f,"30 ticks a second at 72 fps");
		// Logic on every rendered frame at 46 fps: the game runs fast.
		for(int i=0;i<120;++i) {at+=1000.0/46;++logic;drawn+=500;rate.counters(at,logic,drawn);}
		check(fabsf(rate.tick-46)<1.5f && fabsf(rate.draws-500)<.5f,"one tick per frame shows as the frame rate");
		// A new match restarts the window instead of reporting nonsense.
		const float before=rate.tick;
		rate.counters(at+10,3,drawn);
		check(rate.tick==before,"frame counter going back restarts quietly");
		at+=5000;rate.counters(at,4,drawn);
		for(int i=0;i<80;++i) {at+=1000.0/72;rate.counters(at,4,drawn+=100);}
		check(rate.tick==0 && fabsf(rate.draws-100)<.5f,"paused simulation reads zero");
		float previous=-1;
		check(xrDiagSince(-1,previous)==-1 && previous==-1,"unreported total stays unreported");
		check(xrDiagSince(40,previous)==0 && xrDiagSince(47,previous)==7 && xrDiagSince(47,previous)==0,"change since the last call");
		check(xrDiagSince(3,previous)==0 && previous==3,"a counter that restarts does not go negative");
	}

	// ---- Touch recorder: a tap, a drag, a refused press, tracking loss. ----
	XrHandGestures gestures;XrHandDiag touch;double t=0;
	const auto step=[&](const XrHandFrame &right) {
		const XrHandFrame frames[2]={XrHandFrame{},right};
		const auto out=gestures.update(frames,.825f,.46f,t);
		touch.observe(gestures,out,frames,t);t+=kStep;
		return out;
	};
	for(int i=0;i<10;++i) step(pointing(.1f,.05f,.05f));
	check(touch.stateAt(0)==XrHandDiag::kHover && fabsf(touch.heightAt(0)-.05f)<.002f,"hover sample");
	check(touch.hand[1].tipValid && fabsf(touch.hand[1].boardX-.1f)<1e-5f && !touch.hand[0].tipValid,"tip position");
	for(int i=0;i<14;++i) step(pointing(.1f,.05f,-.001f));
	check(touch.downs==1 && touch.stateAt(0)==XrHandDiag::kTouch,"touch-down seen");
	for(int i=0;i<10;++i) step(pointing(.1f,.05f,.05f));
	check(touch.taps==1 && touch.drags==0 && !strncmp(touch.last,"TAP R ",6),touch.last);
	// Drag: down, slide 6 cm, lift.
	for(int i=0;i<14;++i) step(pointing(.1f,.05f,-.001f));
	for(int i=0;i<20;++i) step(pointing(.1f+.003f*i,.05f,-.001f));
	check(touch.stateAt(0)==XrHandDiag::kDrag,"drag state");
	for(int i=0;i<10;++i) step(pointing(.16f,.05f,.05f));
	check(touch.downs==2 && touch.taps==1 && touch.drags==1 && !strncmp(touch.last,"DRAG R ",7),touch.last);
	// A press whose tracking disappears is cancelled, never clicked.
	for(int i=0;i<14;++i) step(pointing(.1f,.05f,-.001f));
	for(int i=0;i<12;++i) step(XrHandFrame{});
	check(touch.cancels==1 && touch.taps==1 && !strncmp(touch.last,"CANCEL R",8),touch.last);
	check(touch.stateAt(0)==XrHandDiag::kNone,"no hand, no sample");
	touch.tracking(1,true,true);touch.tracking(1,true,false);touch.tracking(1,true,false);touch.tracking(1,false,false);
	touch.tracking(1,true,true);touch.tracking(1,false,false);
	check(touch.hand[1].lost==1,"only a visible hand losing tracking counts");
	touch.idle("MENU");
	check(!strcmp(touch.block,"MENU") && !touch.hand[1].tipValid,"blocked board");

	// ---- Layout: draws with nothing known and with everything known. ----
	XrDiagCanvas empty;
	xrDiagCompose(empty,XrDiagInfo{},XrDiagPerf{},XrDiagRuntime{},XrHandGestures{},XrHandDiag{},XrHandTuning{});
	for(int i=0;i<30;++i) step(pointing(-.2f,.1f,.03f-.001f*i));
	XrDiagInfo info;info.title=xrBuildVariantTitle(XrBuildVariant::Ghost);info.build=3;
	info.eyeWidth=2064;info.eyeHeight=2208;info.quality="HIGH";info.stereo="MULTIVIEW";
	info.source=1;info.boardLive=true;info.select=true;info.touchOwner=1;
	info.handActive[0]=info.handActive[1]=info.handTracked[1]=true;
	info.pinchGap[0]=.061f;info.pinchGap[1]=.034f;info.pinchStrength[1]=.12f;info.snapMetres=.008f;info.now=t+.4;
	XrDiagRuntime runtime;runtime.available=true;runtime.appGpuMs=7.4f;runtime.gpuPercent=63;runtime.appCpuMs=9.1f;
	runtime.cpuPercent=41;runtime.dropped=0;
	perf.publish(now+1000);
	// The tick and draw fields sit between the label and the eye size on row 4.
	{
		XrDiagCanvas without,with;XrDiagPerf plain=perf,counted=perf;
		double at=100;unsigned logic=0;unsigned long long drawn=0;
		for(int i=0;i<200;++i) {at+=1000.0/72;if((i*30)/72!=((i+1)*30)/72) ++logic;counted.counters(at,logic,drawn+=1234);}
		xrDiagCompose(without,info,plain,runtime,gestures,touch,XrHandTuning{});
		xrDiagCompose(with,info,counted,runtime,gestures,touch,XrHandTuning{});
		const auto rowPixels=[&](const XrDiagCanvas &c,int fromCol,int toCol) {
			int count=0;
			for(int y=XrDiagCanvas::cellY(4);y<XrDiagCanvas::cellY(4)+16;++y)
				for(int x=XrDiagCanvas::cellX(fromCol);x<XrDiagCanvas::cellX(toCol);++x) count+=lit(c,x,y);
			return count;
		};
		check(rowPixels(with,9,26)>rowPixels(without,9,26)+100,"tick and draw fields drawn");
		// "2064X2208 HIGH MULTIVIEW" is 24 characters, right-aligned from column 28.
		check(rowPixels(with,28,52)==rowPixels(without,28,52) && rowPixels(with,0,8)==rowPixels(without,0,8),"neighbours untouched");
		perf=counted;
	}
	XrDiagCanvas full;
	xrDiagCompose(full,info,perf,runtime,gestures,touch,XrHandTuning{});
	int litPixels=0;
	for(int y=0;y<XrDiagCanvas::kHeight;++y) for(int x=0;x<XrDiagCanvas::kWidth;++x) litPixels+=lit(full,x,y);
	check(litPixels>8000,"readout has content");
	if(argc>1) {
		FILE *f=fopen(argv[1],"wb");check(f!=nullptr,"image file");
		fprintf(f,"P6\n%d %d\n255\n",int(XrDiagCanvas::kWidth),int(XrDiagCanvas::kHeight));
		for(int y=0;y<XrDiagCanvas::kHeight;++y) for(int x=0;x<XrDiagCanvas::kWidth;++x) {
			const unsigned char *p=&full.rgba[(size_t(XrDiagCanvas::kHeight-1-y)*XrDiagCanvas::kWidth+x)*4];
			// Over a mid-grey backdrop, as it would sit over the room.
			unsigned char rgb[3];for(int k=0;k<3;++k) rgb[k]=(unsigned char)((p[k]*p[3]+96*(255-p[3]))/255);
			fwrite(rgb,1,3,f);
		}
		fclose(f);
	}
	printf("PASS %d diagnostics checks\n",checks);
	return 0;
}
