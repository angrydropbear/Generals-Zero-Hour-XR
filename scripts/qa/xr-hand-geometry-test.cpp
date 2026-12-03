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

	// Billboards: six vertices per capsule, facing the eye, wide enough for
	// the padded radius, and carrying the capsule's own 2D shape.
	{
		XrHandCapsules bone;bone.count=1;bone.capsule[0]={{0,1,-.5f},{.04f,1,-.5f},.008f};
		float v[kXrHandMaxCapsules*kXrHandBillboardVertices*kXrHandBillboardFloats];
		const XrVector3f eye={0,1,0};
		check(xrHandBillboards(bone,eye,.02f,v)==6,"one quad per capsule");
		float lo[3]={1e9f,1e9f,1e9f},hi[3]={-1e9f,-1e9f,-1e9f};
		for(int i=0;i<6;++i) for(int k=0;k<3;++k) {
			lo[k]=std::min(lo[k],v[i*7+k]);hi[k]=std::max(hi[k],v[i*7+k]);
			near(v[i*7+5],.04f,"projected bone length");near(v[i*7+6],.008f,"bone radius");
		}
		near(lo[0],-.028f,"quad starts a padded radius before the bone");near(hi[0],.068f,"and ends one after it");
		near(hi[1]-lo[1],.056f,"quad is two padded radii across");
		near(v[3],-.028f,"along coordinate starts at minus reach");near(fabsf(v[4]),.028f,"across coordinate is the reach");
		// End-on: the bone points at the eye, so its silhouette is a disc.
		bone.capsule[0]={{0,1,-.5f},{0,1,-.54f},.008f};
		check(xrHandBillboards(bone,eye,.02f,v)==6,"end-on bone still draws");
		near(v[5],0,"end-on bone has no projected length");
		for(int i=0;i<6*7;++i) check(std::isfinite(v[i]),"end-on quad is finite");
		// A bone at the eye, or with no radius, is skipped rather than exploding.
		bone.capsule[0]={{0,1,0},{0,1,0},.008f};check(xrHandBillboards(bone,eye,.02f,v)==0,"degenerate view skipped");
		bone.capsule[0]={{0,1,-.5f},{.04f,1,-.5f},0};check(xrHandBillboards(bone,eye,.02f,v)==0,"zero radius skipped");
		check(xrHandBillboards(xrHandCapsules(XrHandJoints{}),eye,.02f,v)==0,"no hand, no quads");
	}
	// Trail: the cutout follows the hand as the camera saw it, a few frames ago.
	{
		XrHandTrail trail;check(trail.delayed(0,0).count==0,"empty trail");
		XrHandCapsules none,frame;frame.count=1;
		for(int i=0;i<5;++i) {frame.capsule[0].radius=float(i);trail.push(1000+i*14,i<2 ? none:frame,frame);}
		near(trail.delayed(1,0).capsule[0].radius,4,"no lag is the newest frame");
		near(trail.delayed(1,28).capsule[0].radius,2,"28 ns back is two frames ago");
		near(trail.delayed(1,30).capsule[0].radius,1,"between frames rounds to the older one");
		near(trail.delayed(1,100000).capsule[0].radius,0,"older than the trail is its oldest frame");
		// The left hand appeared two frames in: before that, show it at once.
		near(trail.delayed(0,56).capsule[0].radius,4,"a new hand is not hidden while history fills");
		near(trail.delayed(0,14).capsule[0].radius,3,"then it lags like the other");
		check(trail.delayed(2,0).count==0 && trail.delayed(-1,0).count==0,"bad hand index is empty");
		for(int i=0;i<40;++i) trail.push(2000+i,frame,none);
		check(trail.count==XrHandTrail::kFrames && trail.delayed(1,5).count==0 && trail.delayed(0,5).count==1,"ring wraps");
	}

	// The world frame carries hands by value and defaults to no shadow.
	XrWorldFrame frame;check(frame.handShadow==0 && frame.hands[0].count==0 && !frame.handTipValid[1],"world frame defaults");
	printf("xr-hand-geometry-test: %d checks passed\n",checks);
	return 0;
}
