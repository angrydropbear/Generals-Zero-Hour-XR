// GeneralsX @feature Vulkan 06/12/2026 Display mode (debug.gxvk.present, a
// Vulkan session only; off unless asked for): the headset's frame loop runs
// on a display thread of its own. At every refresh it draws the eyes from
// what the game's thread last published, for where the eyes are at that
// moment, while the game's thread goes on at its own pace. When the game
// makes 45 pictures a second the headset still gets 72, each with the world
// picture moved to where the board is for the head now (XrReaim.h) and the
// panels, hands and pointer drawn afresh.
//
// This header: what the two threads share. The loop itself is in
// XrDisplayLoop.h. Included by XrHello.cpp before struct XrHello.
#pragma once
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

// What the game's thread publishes with each picture (the payload of
// gxvk_Publish): everything the display thread needs to draw two eyes
// without asking the game's thread anything.
struct XrDisplayScene {
	XrVkList eye[2];        // the host's draws, kept (XrVkHost.h)
	bool drawn=false;       // there are eyes to draw; else only the room is shown, or nothing
	bool passthrough=false; // the room's layer goes under the eyes
	float clear[4]={};
	// The views the game's frame was made for, and with them the world
	// picture. seat: they are the bench's fixed seat, and the eyes are shown
	// from exactly there.
	XrPosef pose[2]={};XrFovf fov[2]={};bool seat=false;
	// What the world picture is re-aimed about: the board's plane as it lay
	// when the picture was drawn, or (the observer, who stands in the world)
	// what is far away.
	XrSurface board;bool observer=false;
	// The hands and the pointer are built to face each eye.
	bool hands=false,ghost=false;XrHandCapsules hand[2];int handStates[2]={};
	XrVector3f rayStart={},rayEnd={};float aspect=1;
};

struct XrDisplayThread {
	bool on=false;    // this session runs in display mode; set once, before the first frame
	bool reaim=true;  // debug.gxvk.reaim=0: the world picture stays where it was drawn (for comparison)
	std::thread thread;
	std::mutex lock;std::condition_variable changed;
	// Under the lock:
	bool wanted=false;  // the game's thread: a session is running, frames are to be made
	bool resting=true;  // the display thread: it is between frames, with none begun
	bool quit=false,failed=false;
	uint64_t tick=0;    // counts the frames the runtime asked for
	XrFrameState state={XR_TYPE_FRAME_STATE,nullptr}; // the newest of them
	// The game's thread only:
	uint64_t used=0;                 // the tick its last frame began with
	XrDisplayScene *keeping=nullptr; // not null while renderEye keeps its draws in it
	// Either thread:
	std::atomic<int> sessionState{0};
	// The display thread only:
	XrHandRenderer hands;
	unsigned frames=0,shown=0,pictures=0,moved=0,roomOnly=0;
	unsigned lastSerial=0;double reportedAt=0,worst=0,spent=0;
	// Where a frame's time goes (D3), mean and worst: 0 waiting for the queue's
	// lock (part of the others), 1 xrBeginFrame, 2 taking the publication,
	// 3 xrLocateViews, 4 the eye images, 5 the draws, 6 handing over,
	// 7 the images' release, 8 xrEndFrame.
	double stage[9]={},stageWorst[9]={},locked=0,mark=0;
	unsigned late=0; // frames that took more than 9 ms from the wake-up to their end
	void lap(int k,double now) {const double t=now-mark;mark=now;stage[k]+=t;if(t>stageWorst[k]) stageWorst[k]=t;}
	// debug.gxvk.dwait: after each frame the thread waits for its eyes to come
	// off the GPU and notes when that was, counted from the wake-up (D4).
	bool wait=false;
	double gpuSum=0,gpuWorst=0;unsigned gpuCount=0,gpuOver5=0,gpuOver9=0,gpuMissed=0;
	unsigned gate[5]={};
	unsigned gateBusy=0,gateWaited=0,gateWarm=0,gateWarmMicros=0,gateWarmWaited=0;
	// debug.gxvk.trace (gxvk_host.h): the frames' events are recorded; and
	// what gxvk_DisplayWaitEyes measured for the eyes of this refresh, for
	// their EYES_DONE at the next wake-up (-1: not called, -2: in vain).
	bool trace=false;
	long long traceWaited=-1;
	// With the trace: the GPU's clock, read at every wake-up (CLOCK). -2: not
	// opened yet; -1: it cannot be, and is not tried again.
	int clockFile=-2;
};
