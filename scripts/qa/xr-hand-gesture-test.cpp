// GeneralsX @test Hands 03/12/2026 Bare-hand gesture recognizer regressions.
// Build: c++ -std=c++20 -I GeneralsMD/Code/Main -I <openxr include> scripts/qa/xr-hand-gesture-test.cpp
#include "XrHandGestures.h"
#include <cstdio>
#include <cstdlib>
static int checks=0;
static void check(bool ok,const char *what) {
	++checks;if(!ok) {fprintf(stderr,"hand gesture check %d failed: %s\n",checks,what);exit(1);}
}
static constexpr double kStep=1.0/72;
static constexpr float kHalfWidth=.825f,kHalfDepth=.46f;

// Deterministic jitter in [-1,1].
static unsigned s_seed=12345;
static float noise() {s_seed=s_seed*1664525u+1013904223u;return float((s_seed>>8)&0xffff)/32767.5f-1.0f;}

enum class Shape {Point,Two,Flat,Open,Pinch};
// A right hand whose index tip is at `tip` (board frame, metres).
static XrHandFrame makeHand(Shape shape,XrVector3f tip,float surface=0) {
	XrHandFrame h;h.active=h.tracked=h.surfaceValid=true;h.indexRadius=.008f;
	h.surfaceIndex=h.surfaceMiddle=h.surfacePinch=surface;
	for(auto &v:h.valid) v=true;
	const auto straight=[&](int base,XrVector3f end) {
		// Proximal 8 cm behind and above the tip; a straight chain to it.
		const XrVector3f proximal=xrAdd(end,{0,-.06f,.05f});
		h.joint[base]=xrAdd(proximal,{0,-.06f,.01f});h.joint[base+1]=proximal;
		for(int j=2;j<=4;++j) h.joint[base+j]=xrAdd(proximal,xrScale(xrSub(end,proximal),float(j-1)/3));
	};
	const auto curled=[&](int base,XrVector3f end) {
		const XrVector3f proximal=xrAdd(end,{0,-.010f,.025f});
		h.joint[base]=xrAdd(proximal,{0,-.06f,.01f});h.joint[base+1]=proximal;
		h.joint[base+2]=xrAdd(proximal,{0,.03f,0});h.joint[base+3]=xrAdd(h.joint[base+2],{0,0,-.025f});h.joint[base+4]=end;
	};
	const float up=shape==Shape::Flat || shape==Shape::Open ? 0.0f:.045f; // curled tips ride higher
	const XrVector3f middle=xrAdd(tip,{.022f,0,shape==Shape::Two ? 0.0f:up});
	const XrVector3f ring=xrAdd(tip,{.044f,0,up}),little=xrAdd(tip,{.066f,0,up});
	straight(kXrJointIndexMetacarpal,tip);
	if(shape==Shape::Two || shape==Shape::Flat || shape==Shape::Open) straight(kXrJointMiddleMetacarpal,middle);else curled(kXrJointMiddleMetacarpal,middle);
	if(shape==Shape::Flat || shape==Shape::Open) {straight(kXrJointRingMetacarpal,ring);straight(kXrJointLittleMetacarpal,little);}
	else {curled(kXrJointRingMetacarpal,ring);curled(kXrJointLittleMetacarpal,little);}
	h.joint[kXrJointThumbTip]=shape==Shape::Pinch ? xrAdd(tip,{-.006f,0,.004f}):xrAdd(tip,{-.06f,-.03f,.05f});
	h.joint[kXrJointThumbDistal]=xrAdd(h.joint[kXrJointThumbTip],{0,-.02f,.01f});
	h.joint[kXrJointThumbProximal]=xrAdd(h.joint[kXrJointThumbTip],{0,-.04f,.02f});
	h.joint[kXrJointThumbMetacarpal]=xrAdd(h.joint[kXrJointThumbTip],{0,-.07f,.03f});
	h.joint[kXrJointPalm]=xrAdd(tip,{.03f,-.10f,shape==Shape::Open ? 0.0f:.06f});
	h.joint[kXrJointWrist]=xrAdd(h.joint[kXrJointPalm],{0,-.07f,.01f});
	return h;
}
// The pad is 8 mm, so a tip at z = pad + d sits d above the surface.
static XrVector3f tipAt(float x,float y,float above) {return {x,y,.008f+above};}

struct Run {
	XrHandGestures g;double t=0;
	int selectRises=0,selectFalls=0,taps=0,attacks=0,swipes=0,cancels=0,navEnds=0;
	bool select=false;XrHandGestureOutput last;
	XrVector3f attackPoint={};
	XrHandGestureOutput step(const XrHandFrame &right,const XrHandFrame &left=XrHandFrame{}) {
		const XrHandFrame frames[2]={left,right};
		last=g.update(frames,kHalfWidth,kHalfDepth,t);t+=kStep;
		if(last.select && !select) ++selectRises;
		if(!last.select && select) ++selectFalls;
		select=last.select;
		taps+=last.tap;attacks+=last.attackMove;swipes+=last.cancelSwipe;cancels+=last.cancelPress;navEnds+=last.navEnded;
		if(last.attackMove) attackPoint=last.attackPoint;
		return last;
	}
};

int main() {
	// --- Pose classification -------------------------------------------------
	XrHandTuning k;
	check(xrClassifyHand(makeHand(Shape::Point,tipAt(0,0,.02f)),false,k)==XrHandPose::Point,"point pose");
	check(xrClassifyHand(makeHand(Shape::Two,tipAt(0,0,.02f)),false,k)==XrHandPose::TwoFinger,"two-finger pose");
	check(xrClassifyHand(makeHand(Shape::Flat,tipAt(0,0,.02f)),false,k)==XrHandPose::Flat,"flat pose");
	check(xrClassifyHand(makeHand(Shape::Point,tipAt(0,0,.02f)),true,k)==XrHandPose::Pinch,"pinch overrides");

	// --- 1. Plain tap: one press, one release, one tap, frozen pointer --------
	{
		Run r;
		for(int i=0;i<20;++i) r.step(makeHand(Shape::Point,tipAt(.1f,.05f,.05f-.0025f*i)));
		check(r.last.owner==1 && r.last.hover,"hovering hand owns the pointer");
		for(int i=0;i<12;++i) r.step(makeHand(Shape::Point,tipAt(.1f+.0005f*i,.05f,.001f)));
		check(r.select,"held contact asserts select after the grace period");
		check(fabsf(r.last.pointer.x-.1f)<.004f,"pointer frozen near touch-down");
		for(int i=0;i<10;++i) r.step(makeHand(Shape::Point,tipAt(.105f,.05f,.004f*i)));
		check(r.selectRises==1 && r.selectFalls==1,"tap is exactly one press and release");
		check(r.taps==1 && r.attacks==0 && r.cancels==0,"tap reports once, nothing else");
	}
	// --- 2. Very short tap still clicks --------------------------------------
	{
		Run r;
		for(int i=0;i<6;++i) r.step(makeHand(Shape::Point,tipAt(0,0,.03f-.005f*i)));
		for(int i=0;i<3;++i) r.step(makeHand(Shape::Point,tipAt(0,0,.001f)));
		for(int i=0;i<8;++i) r.step(makeHand(Shape::Point,tipAt(0,0,.02f+.01f*i)));
		check(r.selectRises==1 && r.selectFalls==1 && r.taps==1,"short tap delivers one click");
	}
	// --- 3. Jitter while touching never chatters -----------------------------
	{
		Run r;
		for(int i=0;i<10;++i) r.step(makeHand(Shape::Point,tipAt(0,0,.02f-.002f*i)));
		for(int i=0;i<72;++i) r.step(makeHand(Shape::Point,tipAt(.002f*noise(),.002f*noise(),.002f+.003f*noise())));
		check(r.selectRises==1 && r.selectFalls==0 && r.select,"3 mm jitter holds one steady press");
		check(xrLateral(r.last.pointer,{0,0,0})<.004f,"jitter does not move the frozen pointer");
	}
	// --- 4. Drag past 2 cm follows the finger and is not a tap ----------------
	{
		Run r;
		for(int i=0;i<10;++i) r.step(makeHand(Shape::Point,tipAt(0,0,.02f-.002f*i)));
		for(int i=0;i<10;++i) r.step(makeHand(Shape::Point,tipAt(0,0,.001f)));
		for(int i=0;i<30;++i) r.step(makeHand(Shape::Point,tipAt(.003f*i,0,.004f)));
		check(r.select && fabsf(r.last.pointer.x-.087f)<.002f,"dragging pointer follows the fingertip");
		// Lifting a little while dragging must not drop the box.
		r.step(makeHand(Shape::Point,tipAt(.09f,0,.018f)));r.step(makeHand(Shape::Point,tipAt(.09f,0,.018f)));
		check(r.select,"drag tolerates a higher fingertip");
		for(int i=0;i<10;++i) r.step(makeHand(Shape::Point,tipAt(.09f,0,.03f+.01f*i)));
		check(r.selectFalls==1 && r.taps==0,"drag releases once and is not a tap");
	}
	// --- 5. Two-finger tap: attack-move once, never a select ------------------
	{
		Run r;
		for(int i=0;i<10;++i) r.step(makeHand(Shape::Two,tipAt(.2f,-.1f,.02f-.002f*i)));
		for(int i=0;i<8;++i) r.step(makeHand(Shape::Two,tipAt(.2f,-.1f,.001f)));
		for(int i=0;i<10;++i) r.step(makeHand(Shape::Two,tipAt(.2f,-.1f,.004f*i)));
		check(r.attacks==1 && r.selectRises==0 && r.taps==0,"two-finger tap is one attack-move only");
		check(fabsf(r.attackPoint.x-.211f)<.002f && fabsf(r.attackPoint.y+.1f)<.002f,"attack point is the fingertip midpoint");
	}
	// --- 6. Two-finger tap with the index landing first -----------------------
	{
		Run r;
		for(int i=0;i<10;++i) r.step(makeHand(Shape::Two,tipAt(0,0,.02f-.002f*i)));
		for(int i=0;i<3;++i) {
			auto h=makeHand(Shape::Two,tipAt(0,0,.001f));
			h.joint[kXrJointMiddleTip].z+=.009f; // middle still 9 mm up for ~40 ms
			r.step(h);
		}
		for(int i=0;i<8;++i) r.step(makeHand(Shape::Two,tipAt(0,0,.001f)));
		for(int i=0;i<10;++i) r.step(makeHand(Shape::Two,tipAt(0,0,.004f*i)));
		check(r.attacks==1 && r.selectRises==0,"staggered two-finger landing is still an attack-move");
	}
	// --- 7. A held two-finger touch expires without an order ------------------
	{
		Run r;
		for(int i=0;i<10;++i) r.step(makeHand(Shape::Two,tipAt(0,0,.02f-.002f*i)));
		for(int i=0;i<90;++i) r.step(makeHand(Shape::Two,tipAt(0,0,.001f)));
		for(int i=0;i<10;++i) r.step(makeHand(Shape::Two,tipAt(0,0,.004f*i)));
		check(r.attacks==0 && r.selectRises==0,"long two-finger hold issues nothing");
	}
	// --- 8. Flat hand on the board is never a touch ---------------------------
	{
		Run r;
		for(int i=0;i<10;++i) r.step(makeHand(Shape::Flat,tipAt(0,0,.02f-.002f*i)));
		for(int i=0;i<40;++i) r.step(makeHand(Shape::Flat,tipAt(0,0,.0f)));
		check(r.selectRises==0 && r.attacks==0 && !r.last.touching[1],"resting palm is rejected");
	}
	// --- 9. Tracking loss during a press cancels; it never clicks -------------
	{
		Run r;
		for(int i=0;i<10;++i) r.step(makeHand(Shape::Point,tipAt(0,0,.02f-.002f*i)));
		for(int i=0;i<12;++i) r.step(makeHand(Shape::Point,tipAt(0,0,.001f)));
		check(r.select,"press established before the loss");
		auto lost=makeHand(Shape::Point,tipAt(0,0,.001f));lost.tracked=false;
		for(int i=0;i<4;++i) r.step(lost);
		check(r.select && r.cancels==0,"brief loss holds the press");
		for(int i=0;i<12;++i) r.step(lost);
		check(!r.select && r.cancels==1 && r.taps==0,"long loss cancels without a tap");
		for(int i=0;i<10;++i) r.step(makeHand(Shape::Point,tipAt(0,0,.05f)));
		check(r.taps==0 && r.selectRises==1,"recovery above the board does nothing");
	}
	// --- 10. Off the board edge: no touch --------------------------------------
	{
		Run r;
		for(int i=0;i<20;++i) r.step(makeHand(Shape::Point,tipAt(kHalfWidth+.05f,0,.001f)));
		check(r.selectRises==0 && r.last.owner<0,"touch outside the footprint is ignored");
	}
	// --- 10b. A finger already down when tracking begins must lift first -------
	{
		Run r;
		for(int i=0;i<30;++i) r.step(makeHand(Shape::Point,tipAt(0,0,.001f)));
		check(r.selectRises==0 && r.taps==0,"a finger found already on the board does not press");
		for(int i=0;i<6;++i) r.step(makeHand(Shape::Point,tipAt(0,0,.03f)));
		for(int i=0;i<12;++i) r.step(makeHand(Shape::Point,tipAt(0,0,.001f)));
		check(r.selectRises==1,"after lifting, the next touch presses");
	}
	// --- 10c. A map pinch can end away from the board --------------------------
	{
		Run r;
		auto pinched=makeHand(Shape::Pinch,tipAt(0,0,.05f));
		for(int i=0;i<10;++i) r.step(pinched);
		check(r.last.navPinch[1] || r.last.navPinch[0],"pinch low over the board claims the hand");
		auto away=pinched;away.surfaceValid=false; // carried past the probed area, still pinching
		for(int i=0;i<10;++i) r.step(away);
		check((r.last.navPinch[1] || r.last.navPinch[0]) && !r.last.navActive,"still claimed, but the map holds still");
		auto open=makeHand(Shape::Point,tipAt(0,0,.05f));open.surfaceValid=false;
		for(int i=0;i<4;++i) r.step(open);
		check(!r.last.navPinch[0] && !r.last.navPinch[1] && !r.last.pinch[0] && !r.last.pinch[1],"opening the hand there releases it");
	}
	// --- 11. Hills: the probed surface, not the board plane, defines contact ---
	{
		Run r;
		for(int i=0;i<20;++i) r.step(makeHand(Shape::Point,tipAt(0,0,.20f),.19f)); // 1 cm above a 19 cm hill
		check(r.selectRises==0 && r.last.hover,"hovering over a hill");
		for(int i=0;i<12;++i) r.step(makeHand(Shape::Point,tipAt(0,0,.191f),.19f));
		check(r.select,"touching the hill top");
	}
	// --- 12. Palm swipe cancels; a slow wave does not --------------------------
	{
		Run r;
		for(int i=0;i<18;++i) r.step(makeHand(Shape::Open,tipAt(-.2f+1.5f*float(kStep)*i,0,.15f)));
		check(r.swipes==1,"fast open-palm swipe fires once");
		for(int i=18;i<30;++i) r.step(makeHand(Shape::Open,tipAt(-.2f+1.5f*float(kStep)*i,0,.15f)));
		check(r.swipes==1,"cooldown prevents a double swipe");
		Run slow;
		for(int i=0;i<72;++i) slow.step(makeHand(Shape::Open,tipAt(-.2f+.3f*float(kStep)*i,0,.15f)));
		check(slow.swipes==0,"slow wave is not a swipe");
		Run fist;
		for(int i=0;i<18;++i) fist.step(makeHand(Shape::Point,tipAt(-.2f+1.5f*float(kStep)*i,0,.15f)));
		check(fist.swipes==0,"a fast pointing hand is not a swipe");
	}
	// --- 13. One-hand pinch pans; a pinch high above the board does not --------
	{
		Run r;float moved=0;
		for(int i=0;i<5;++i) r.step(makeHand(Shape::Point,tipAt(0,0,.05f)));
		for(int i=0;i<40;++i) {const auto o=r.step(makeHand(Shape::Pinch,tipAt(.0025f*i,0,.05f)));moved+=o.navShift.x;
			check(!o.select && !o.touching[1],"pinching hand never touches");}
		check(r.last.navPinch[1] && fabsf(moved-(.0975f-.01f))<.006f,"pan follows the pinch after the dead zone");
		for(int i=0;i<5;++i) r.step(makeHand(Shape::Point,tipAt(.1f,0,.05f)));
		check(r.navEnds==1,"release ends navigation once");
		Run far;
		for(int i=0;i<20;++i) far.step(makeHand(Shape::Pinch,tipAt(.0025f*i,0,.30f)));
		check(far.last.pinch[1] && !far.last.navPinch[1] && !far.last.navActive,"far pinch is left to the ray");
	}
	// --- 14. Two-hand pinch: zoom keeps the midpoint under the fingers ---------
	{
		Run r;
		XrVector3f tracked={};bool seeded=false;float scale=1;
		for(int i=0;i<60;++i) {
			const float half=.10f+.001f*i,cx=.05f+.0005f*i;
			const auto right=makeHand(Shape::Pinch,tipAt(cx+half,0,.05f)),left=makeHand(Shape::Pinch,tipAt(cx-half,0,.05f));
			const auto o=r.step(right,left);
			const XrVector3f mid={(r.g.hands[0].pinchPoint.x+r.g.hands[1].pinchPoint.x)*.5f,(r.g.hands[0].pinchPoint.y+r.g.hands[1].pinchPoint.y)*.5f,0};
			if(!seeded) {if(o.navActive || r.g.navCount==2) {tracked=mid;seeded=true;}continue;}
			if(!o.navActive) {tracked=mid;continue;}
			const float co=cosf(o.navYaw),si=sinf(o.navYaw);
			tracked={(co*tracked.x-si*tracked.y)*o.navScale+o.navShift.x,(si*tracked.x+co*tracked.y)*o.navScale+o.navShift.y,0};
			scale*=o.navScale;
			check(xrLateral(tracked,mid)<.0015f,"map point stays under the pinch midpoint");
		}
		check(scale>1.4f && scale<1.6f,"spreading the pinches zooms in proportionally");
	}
	// --- 15. Two-hand twist rotates ---------------------------------------------
	{
		Run r;float yaw=0;
		for(int i=0;i<60;++i) {
			const float a=.01f*i;
			const auto right=makeHand(Shape::Pinch,tipAt(.12f*cosf(a),.12f*sinf(a),.05f));
			const auto left=makeHand(Shape::Pinch,tipAt(-.12f*cosf(a),-.12f*sinf(a),.05f));
			yaw+=r.step(right,left).navYaw;
		}
		check(yaw>.45f && yaw<.60f,"twisting the pinches rotates by the same angle");
	}
	printf("xr-hand-gesture-test: %d checks passed\n",checks);
	return 0;
}
