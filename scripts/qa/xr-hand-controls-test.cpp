// GeneralsX @test Hands 03/12/2026 Controllers-vs-hands arbitration and the
// virtual controller built from hand rays and board touches.
// Build: c++ -std=c++20 -I GeneralsMD/Code/Main -I <openxr include> scripts/qa/xr-hand-controls-test.cpp
#include "XrHandControls.h"
#include <cstdio>
#include <cstdlib>
static int checks=0;
static void check(bool ok,const char *what) {
	++checks;if(!ok) {fprintf(stderr,"hand controls check %d failed: %s\n",checks,what);exit(1);}
}
int main() {
	const long long ms=1000000;long long t=1000*ms;
	const auto C=XrInputSource::Controllers,H=XrInputSource::Hands;
	// ---- Arbitration ----
	XrHandControls a;
	check(a.arbitrate(true,false,true,false,true,t,false)==C,"controllers by default");
	// Hands appear (controllers put down but still in view, bare-hand data only).
	check(a.arbitrate(true,true,true,false,true,t+=10*ms,false)==C,"no switch on the first frame");
	check(a.arbitrate(true,true,true,false,true,t+=200*ms,false)==C,"nor inside the debounce");
	check(a.arbitrate(true,true,true,false,true,t+=60*ms,false)==H,"hands after 250 ms");
	check(a.settle && a.owner==1,"switch starts settled on the right hand");
	// A flicker back resets the debounce.
	XrHandControls flicker;
	flicker.arbitrate(true,true,false,false,true,t,false);
	flicker.arbitrate(true,false,true,false,true,t+200*ms,false);
	check(flicker.arbitrate(true,true,false,false,true,t+300*ms,false)==C,"interrupted debounce starts over");
	// Hands leave view: stay in hand mode until a controller really shows up.
	check(a.arbitrate(true,false,false,false,true,t+=500*ms,false)==H,"hands out of view keep hand mode");
	check(a.arbitrate(true,false,false,false,true,t+=5000*ms,false)==H,"for as long as it takes");
	check(a.arbitrate(true,false,true,false,true,t+=10*ms,false)==H,"a tracked controller starts the debounce");
	check(a.arbitrate(true,false,true,false,true,t+=260*ms,false)==C,"and wins after it");
	// A controller button takes over immediately; so does switching hands off.
	a.arbitrate(true,true,true,false,true,t+=10*ms,false);
	check(a.arbitrate(true,true,true,false,true,t+=260*ms,false)==H,"back to hands");
	check(a.arbitrate(true,true,true,true,true,t+=1*ms,false)==C,"trigger pull is instant");
	a.arbitrate(true,true,true,false,true,t+=10*ms,true);
	check(a.arbitrate(true,true,true,false,true,t+=260*ms,true)==H && a.owner==0,"left-handed players start on the left hand");
	check(a.arbitrate(false,true,true,false,true,t+=1*ms,true)==C,"setting off is instant");
	// Without the bare-hand data source, a tracked controller means it is held.
	XrHandControls shared;
	shared.arbitrate(true,true,true,false,false,t,false);
	check(shared.arbitrate(true,true,true,false,false,t+400*ms,false)==C,"synthesized hands never override a tracked controller");
	shared.arbitrate(true,true,false,false,false,t+410*ms,false);
	check(shared.arbitrate(true,true,false,false,false,t+700*ms,false)==H,"but hands alone still do");

	// ---- Far pointer ----
	XrHandControls c;c.source=H;c.owner=1;
	XrHandRay rays[2];XrHandTouch none;
	rays[1].active=rays[1].aimValid=true;rays[1].aim.position={.2f,1,-.3f};
	auto s=c.compose(rays,none,false);
	check(s.hand==1 && s.aimValid && !s.select && !s.rayHidden && s.aim.position.x==.2f,"right hand points");
	check(s.physicalAimValid[1] && !s.physicalAimValid[0],"physical validity per hand");
	rays[1].pinching=true;s=c.compose(rays,none,false);
	check(s.select && s.physicalSelect[1] && !s.tilt && !s.secondary,"pinch is the trigger, nothing else");
	// The other hand cannot steal a held pinch.
	rays[0].active=rays[0].aimValid=rays[0].pinching=true;rays[0].aim.position={-.2f,1,-.3f};
	s=c.compose(rays,none,false);check(s.select && s.aim.position.x==.2f,"held pinch keeps the pointer");
	rays[1].pinching=false;s=c.compose(rays,none,false);
	check(!s.select && s.aim.position.x==-.2f,"released: the pinching hand takes over, hovering first");
	s=c.compose(rays,none,false);check(s.select && s.aim.position.x==-.2f,"then its pinch counts");
	rays[0].pinching=false;s=c.compose(rays,none,false);check(!s.select && c.owner==0,"release keeps the owner");
	// Owner lost: the other hand takes over without a click.
	rays[0].active=false;rays[1].pinching=true;s=c.compose(rays,none,false);
	check(!s.select && c.owner==1,"takeover frame never clicks");
	s=c.compose(rays,none,false);check(s.select,"next frame does");
	// Blocked (system gesture or low over the board): not a pointer at all.
	rays[1].blocked=true;s=c.compose(rays,none,false);
	check(s.aimValid && s.rayHidden && !s.select && s.aim.position.y<-10,"no usable hand: hidden idle ray");
	check(!s.physicalAimValid[1] && !s.physicalSelect[1],"blocked hand offers nothing to the keyboard");
	const auto down=xrRotate(s.aim.orientation,{0,0,-1});
	check(down.y<-.99f,"idle ray points down, away from every panel");
	rays[1].blocked=false;rays[1].pinching=true;
	// ---- Board touch has priority and hides the ray ----
	XrHandTouch touch;touch.active=true;touch.aim.position={0,2,-.5f};
	s=c.compose(rays,touch,false);
	check(s.hand==2 && s.rayHidden && !s.select && s.aim.position.y==2,"hovering finger: board pointer, trigger up");
	touch.select=true;s=c.compose(rays,touch,false);check(s.select,"touching finger: trigger down");
	// ---- Settle after a source switch ----
	XrHandControls fresh;fresh.source=H;fresh.settle=true;fresh.owner=1;
	XrHandRay held[2];held[1].active=held[1].aimValid=held[1].pinching=true;
	s=fresh.compose(held,none,false);check(!s.select && !s.physicalSelect[1],"pinch held through the switch is ignored");
	s=fresh.compose(held,none,false);check(!s.select,"until it is released");
	held[1].pinching=false;fresh.compose(held,none,false);held[1].pinching=true;
	s=fresh.compose(held,none,false);check(s.select,"a new pinch works");
	// A blocked pinch (it belongs to the board) also holds the settle.
	XrHandControls wait;wait.source=H;wait.settle=true;
	XrHandRay busy[2];busy[0].active=busy[0].aimValid=busy[0].pinching=busy[0].blocked=true;
	wait.compose(busy,none,false);check(wait.settle,"a board pinch held through the switch keeps settling");
	XrHandTouch press;press.active=press.select=true;busy[0].pinching=false;
	s=wait.compose(busy,press,false);check(wait.settle && !s.select,"so does a finger already on the board");
	press.select=false;wait.compose(busy,press,false);check(!wait.settle,"lifting it ends the settle");
	// ---- Handoff: controllers put down, hands not yet in charge ----
	XrHandControls hand;
	check(!hand.handoffPending(),"no handoff while controllers are in use");
	hand.arbitrate(true,true,false,false,true,10*ms,false);
	check(hand.source==XrInputSource::Controllers && hand.handoffPending(),"hands seen: handoff pending");
	const auto quiet=XrHandControls::idle();
	check(quiet.aimValid && quiet.rayHidden && !quiet.select && !quiet.back && quiet.hand==1,"idle keeps the aim valid with nothing pressed");
	hand.arbitrate(true,true,false,false,true,300*ms,false);
	check(hand.source==H && !hand.handoffPending() && hand.settle,"after 250 ms the hands own input and settle");
	hand.arbitrate(true,true,true,true,true,301*ms,false);
	check(hand.source==XrInputSource::Controllers && !hand.handoffPending(),"a pressed controller button takes over at once");
	// ---- Menu gesture is Back ----
	s=c.compose(rays,none,true);check(s.back && s.buttonsHeld,"palm pinch is the menu/back button");
	XrControllerState plain;check(plain.hand==0 && !plain.rayHidden,"controllers are the default source");
	printf("xr-hand-controls-test: %d checks passed\n",checks);
	return 0;
}
