// GeneralsX @test Hands 03/12/2026 Hand capsule set and board-frame helpers.
// Build: c++ -std=c++20 -I GeneralsMD/Code/Main -I Core/Libraries/Source/d3d8gles/include -I <openxr include> scripts/qa/xr-hand-geometry-test.cpp
#include "XrWorld.h"
#include <cstdio>
#include <cstdlib>
static int checks=0;
static void check(bool ok,const char *what) {
	++checks;if(!ok) {fprintf(stderr,"hand geometry check %d failed: %s\n",checks,what);exit(1);}
}
static void near(float a,float b,const char *what) {check(std::isfinite(a) && fabsf(a-b)<.0002f,what);}
int main() {
	// A plausible open right hand: fingers along -Z (away), palm 10 cm behind.
	XrHandJoints hand;hand.active=hand.tracked=true;
	for(auto &v:hand.valid) v=true;
	hand.position[kXrJointWrist]={0,1,-.30f};hand.position[kXrJointPalm]={0,1,-.36f};
	for(int finger=0;finger<4;++finger) {
		const int base=kXrJointIndexMetacarpal+finger*5;const float x=-.03f+.02f*finger;
		for(int j=0;j<5;++j) hand.position[base+j]={x,1,-.33f-.03f*j};
	}
	for(int j=0;j<4;++j) hand.position[kXrJointThumbMetacarpal+j]={-.04f-.012f*j,1,-.33f-.015f*j};
	const auto capsules=xrHandCapsules(hand);
	check(capsules.count==24,"every bone of a fully valid hand is covered");
	check(capsules.count<=kXrHandMaxCapsules,"capsule set fits the shader array");
	for(int i=0;i<capsules.count;++i) {
		const auto &c=capsules.capsule[i];
		check(c.radius>=.005f && c.radius<=.03f,"radius falls back to a sane default when the runtime gives none");
		check(std::isfinite(xrLength(c.a)) && std::isfinite(xrLength(c.b)) && xrLength(xrSub(c.a,c.b))<.25f,"finite, bone-length capsule");
	}
	// Runtime radii are honoured when sane.
	for(auto &r:hand.radius) r=.012f;
	check(fabsf(xrHandCapsules(hand).capsule[3].radius-.012f)<1e-5f,"runtime joint radius is used");
	// Missing joints drop only their own bones; an inactive hand casts nothing.
	hand.valid[kXrJointIndexTip]=false;
	check(xrHandCapsules(hand).count==23,"an invalid tip removes one bone");
	hand.active=false;check(xrHandCapsules(hand).count==0,"inactive hand has no capsules");

	// Board frame: a flat board 1.65 m wide, lying on a table at y=0.7.
	XrSurface board;board.width=1.65f;
	board.pose.position={.2f,.7f,-.6f};board.pose.orientation=xrAxisAngle({1,0,0},-1.57079633f);
	const XrVector3f above={.2f,.9f,-.6f};        // 20 cm over the board centre
	const auto local=xrRoomToBoard(board,above);
	near(local.x,0,"centre x");near(local.y,0,"centre y");near(local.z,.2f/1.65f,"height in board widths");
	const auto back=xrBoardToRoom(board,local);
	near(back.x,above.x,"round trip x");near(back.y,above.y,"round trip y");near(back.z,above.z,"round trip z");
	// Room -Z (away from the player) is board +Y; room +X is board +X.
	near(xrRoomToBoard(board,{.2f,.7f,-1.0f}).y,.4f/1.65f,"away is +Y");
	near(xrRoomToBoard(board,{.53f,.7f,-.6f}).x,.2f,"right is +X");

	XrHandCapsules one;one.count=1;one.capsule[0]={{.2f,.9f,-.6f},{.3f,.9f,-.6f},.0165f};
	XrVector3f lo,hi;check(xrHandBoardBounds(board,one,lo,hi),"bounds exist");
	near(lo.x,-.01f,"padded low x");near(hi.x,(.1f+.0165f)/1.65f,"padded high x");
	near(lo.z,(.2f-.0165f)/1.65f,"padded low z");
	check(!xrHandBoardBounds(board,XrHandCapsules{},lo,hi),"empty set has no bounds");

	// The world frame carries hands by value and defaults to no shadow.
	XrWorldFrame frame;check(frame.handShadow==0 && frame.hands[0].count==0 && !frame.handTipValid[1],"world frame defaults");
	printf("xr-hand-geometry-test: %d checks passed\n",checks);
	return 0;
}
