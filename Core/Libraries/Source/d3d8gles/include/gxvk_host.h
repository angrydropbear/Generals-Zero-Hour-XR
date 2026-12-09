// GeneralsX @feature Vulkan 04/12/2026 What the XR host needs from the native
// Vulkan backend (vk_pipeline.cpp) to show its frames in a headset:
//
//  1. the Vulkan device, made before the game boots and, if the host says
//     so, made by the OpenXR runtime (XR_KHR_vulkan_enable2);
//  2. the host's own drawing - the quads, panels, hands and keyboard it puts
//     around the game image - into the images the runtime hands out.
//
// Plain C types only: the host needs no Vulkan header for the second part.
// Every call does nothing (and returns 0 or false) unless the Vulkan backend
// is the one in use (d3d8gles_UseNativeVulkan). One thread only: the one the
// game renders on.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- 1. The device ---------------------------------------------------------

// Each hook returns a VkResult. A null hook means the backend calls Vulkan
// itself. The pointers are Vulkan's own types, passed as void * so that this
// header stands alone:
//   getInstanceProcAddr  PFN_vkGetInstanceProcAddr
//   createInfo           const VkInstanceCreateInfo * / const VkDeviceCreateInfo *
//   instance, physicalDevice, device   the handles themselves
typedef struct GXVkDeviceHooks {
	void *user;
	int (*createInstance)(void *user, void *getInstanceProcAddr, const void *createInfo, void **instance);
	int (*physicalDevice)(void *user, void *instance, void **physicalDevice);
	int (*createDevice)(void *user, void *getInstanceProcAddr, void *physicalDevice, const void *createInfo,
	                    void **device);
} GXVkDeviceHooks;

typedef struct GXVkDeviceInfo {
	void *instance, *physicalDevice, *device;
	uint32_t queueFamily, queueIndex;
} GXVkDeviceInfo;

// Creates the instance and device now instead of when the game first asks for
// a Direct3D device, which then adopts them. hooks may be null. False if no
// usable device came of it; the reason is in the log.
bool gxvk_CreateDevice(const GXVkDeviceHooks *hooks, GXVkDeviceInfo *info);

// The backend's own second thread, which makes the driver's calls for the
// commands the game's thread works out (debug.gxvk.thread): its id as the
// system's scheduler knows it (gettid), for a host that can tell the runtime
// which threads matter. 0 if there is none, or before gxvk_CreateDevice.
// setting, if not null, gets what debug.gxvk.thread was set to.
unsigned gxvk_RecorderThread(int *setting);

// ---- 2. The host's drawing -------------------------------------------------

// A shader pair in Vulkan GLSL (#version 450), compiled here. Conventions:
//  - vertex inputs are float vectors at locations 0, 1, ... in the order of
//    attributeFloats (their sizes: 2, 3 or 4), tightly packed in the vertex;
//  - clip space is OpenGL's (the host's matrices are): the vertex shader ends
//    with  gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5;
//    +y is up on screen, as in OpenGL;
//  - constants arrive as one push-constant block of at most 128 bytes;
//  - at most one texture, at set 0 binding 0.
// Returns 0 if it does not compile.
unsigned gxvk_HostProgram(const char *vertexGLSL, const char *fragmentGLSL, const int *attributeFloats,
                          int attributeCount);

// An RGBA8 texture of the host's own; row 0 of the data is v = 0. Pass the
// name of an existing one to replace its contents (0 makes a new one). With
// mipmaps it is sampled trilinearly, without them bilinearly; edges clamp.
unsigned gxvk_HostTexture(unsigned texture, int width, int height, const unsigned char *rgba, int mipmaps);
void gxvk_HostDeleteTexture(unsigned texture);

// The game's own images as textures. Unlike the OpenGL ES backend's, their
// row 0 is the TOP of the picture: sample them at (u, 1 - v). The stereo
// image is one two-layer array, layer = eye. 0 while an image is not valid.
// (These are also what d3d8gles_GetGameTexture and friends return.)
#define GXVK_HOST_IMAGE_COMPOSED 0x40000001u
#define GXVK_HOST_IMAGE_WORLD 0x40000002u
#define GXVK_HOST_IMAGE_UI 0x40000003u
#define GXVK_HOST_IMAGE_STEREO 0x40000004u

// Vertices that stay put, and optionally 32-bit indices. Pass the name of an
// existing mesh to replace it (0 makes a new one).
unsigned gxvk_HostMesh(unsigned mesh, const void *vertices, int vertexBytes, const uint32_t *indices, int indexCount);
void gxvk_HostDeleteMesh(unsigned mesh);

enum { GXVK_HOST_BLEND_OFF = 0, GXVK_HOST_BLEND_OVER /* ONE, 1 - srcAlpha */, GXVK_HOST_BLEND_CUT /* ZERO, 1 - srcAlpha */ };
enum { GXVK_HOST_DEPTH_OFF = 0, GXVK_HOST_DEPTH_LEQUAL, GXVK_HOST_DEPTH_LESS, GXVK_HOST_DEPTH_EQUAL };

typedef struct GXVkHostDraw {
	unsigned program;
	unsigned mesh;        // 0: the vertices below, copied for this one draw
	const void *vertices; // only read when mesh is 0
	int vertexBytes;
	int first, count;     // vertices, or indices if the mesh has them
	unsigned texture;     // a host texture, a GXVK_HOST_IMAGE_*, or 0
	const void *constants; // the push-constant block
	int constantBytes;
	int blend;            // GXVK_HOST_BLEND_*
	int depthTest;        // GXVK_HOST_DEPTH_*
	int depthWrite;
	int colorWrite;
} GXVkHostDraw;

// One eye: everything between begin and end is drawn into `image`, a VkImage
// from an OpenXR swapchain (2D, one layer, in COLOR_ATTACHMENT_OPTIMAL layout
// as the runtime hands it out, and left so). format is its VkFormat. The
// image starts as the clear colour, with a depth buffer of its own at 1.0.
// End submits the eye and waits for it: after it the image may be released.
bool gxvk_HostBeginEye(void *image, int format, int width, int height, const float *clearRGBA);
void gxvk_HostDraw(const GXVkHostDraw *draw);
void gxvk_HostClearDepth(void);
// False if the eye could not be submitted: its image must not be shown.
bool gxvk_HostEndEye(void);
// Forgets every swapchain image seen so far; call before destroying them.
void gxvk_HostForgetImages(void);

// ---- 3. Display mode (debug.gxvk.present; vk_display.cpp) -------------------
//
// With the switch set, the eyes are not drawn with the calls above. The
// game's thread publishes, and a display thread of the host's draws the eyes
// at every refresh from the newest publication, at its own pace.

// 1 if the backend was started in display mode, else 0.
int gxvk_DisplayMode(void);

// The game's thread, once a frame of the host's (after the game's frame, if
// there was one, and after the host's own texture and mesh calls): what the
// last Present produced, the host's textures and meshes as they are now, and
// `payload` (what the host wants drawn) become one publication. `release` is
// called with the payload, on the game's thread, at some later call into this
// header, when the display thread has done with it.
void gxvk_Publish(void *payload, void (*release)(void *payload));

// Everything below: the display thread only.

// Makes the newest publication that can be drawn the current one and returns
// its payload (null before the first). The payload stays good until the next
// call. serial, if not null, gets a number that grows with each publication.
void *gxvk_DisplayAcquire(unsigned *serial);
// One frame: Begin, then for each eye BeginEye, draws, EndEye, then Submit.
// Draws name textures and meshes as the game's thread does; they are the
// current publication's. The eye images are as for gxvk_HostBeginEye. After
// Submit the images may be released.
bool gxvk_DisplayBegin(void);
bool gxvk_DisplayBeginEye(void *image, int format, int width, int height, const float *clearRGBA);
void gxvk_DisplayDraw(const GXVkHostDraw *draw);
void gxvk_DisplayClearDepth(void);
void gxvk_DisplayEndEye(void);
bool gxvk_DisplaySubmit(void);
// Waits for everything the display thread handed over and lets go of the
// current publication: before the thread stops drawing for a while.
void gxvk_DisplayRest(void);
// Measurements. WaitEyes: waits, `microseconds` at most, for the eyes handed
// over last to come off the GPU; returns the microseconds from handing over
// to then, -1 if they are still there, -2 if there are none. GateStats:
// seventeen counts (vk_display.cpp, displayGateStats; the thirteenth is in
// milliseconds, the last four are the warm work's, debug.gxvk.warm).
int gxvk_DisplayWaitEyes(int microseconds);
// After a frame's end (xrEndFrame), before the wait for the next, every time
// gxvk_DisplaySubmit was called: only now does anything of the game's follow
// the eyes onto the queue. The display thread stays here while the window
// after its eyes is open, and hands on what the game's thread left waiting
// once the GPU is free for it. (debug.gxvk.gateone 0 or 1: nothing to do.
// While the game's frames are longer than a refresh they have followed the
// eyes already, in gxvk_DisplaySubmit: vk_pipeline.cpp, m_gateOne.)
void gxvk_DisplayAfterFrame(void);
void gxvk_DisplayGateStats(unsigned *out);
// The rig: the choice between the two orders, from one count (vk_display.cpp,
// gxvkOrderChoice). state is carried from call to call: counts of keeping up
// running, how many of them end rule 3, counts since rule 3 was given up.
// To begin with: 0, 2, 1000.
int gxvk_TestOrderChoice(int isLong, unsigned eyes, unsigned presents, unsigned busy, unsigned *state);
// The rig: whether the window after the eyes under rule 3 is the wide one,
// from one count (vk_display.cpp, gxvkWindowChoice): how long the count took,
// and how much of that the game's thread was blocked on the GPU's fences, both
// in microseconds (any values: those too large for nanoseconds are held at the
// largest that fit).
int gxvk_TestWindowChoice(long long elapsedMicros, long long waitedMicros);
// The rig: the game's thread's waits for the GPU as the counts take them
// (vk_pipeline.cpp, GXVkWaitClock). `count` steps, each two numbers: what
// happens (0: a wait begins, 1: it ends, 2: a count ends and takes what was
// waited) and when, in microseconds. What each count took is written to
// `taken`, in order; returns how many counts took.
int gxvk_TestWaitClock(const long long *steps, int count, long long *taken);
// The rig: the warm work's counts (debug.gxvk.warm), ten of them: handed
// over, microseconds measured on the GPU in all, blits of the last one, frames
// of eyes since the game's last Present went onto the queue, warm work handed
// over since then, refreshes without it for want of a free slot, the setting,
// 1 if its objects exist, blits for the next one, Presents that waited for
// warm work to finish. wait: everything the display thread handed over is
// waited for first. The display thread's thread, or while it rests.
void gxvk_TestWarm(unsigned *out, int wait);
// The rig: while busy is 1, warm work counts as still on the GPU wherever a
// Present of the game's would go onto the queue (vk_display.cpp,
// displayWarmIdle). Only with debug.gxvk.warm set is that asked at all.
void gxvk_TestWarmBusy(int busy);
// The rig: the blits of the next warm command buffer, from those of one the
// GPU has finished, the time asked for and the time it took (microseconds;
// vk_display.cpp, gxvkWarmStep).
int gxvk_TestWarmStep(int blits, int target, long long micros);
// A refresh of the display thread's without eyes: what the game's thread
// left waiting for the eyes goes onto the queue now.
void gxvk_DisplayIdle(void);
// DisplayRest, and every eye image seen so far is forgotten: before a
// swapchain is destroyed.
void gxvk_DisplayForgetImages(void);

// ---- The trace (debug.gxvk.trace 1, GXVK_TRACE=1 elsewhere) ----------------
//
// Events of display mode, refresh by refresh, with one clock (the backend's
// steady clock in nanoseconds), kept in a ring of the newest 131072 (about
// two minutes of the heavy match) for a look at the frames the runtime drops.
// Off unless the switch is 1: then there is no ring and every call below does
// nothing. Any thread; nothing here waits for anything.
//
// The kinds, and what a, b and c are. The backend records 3, 5 to 12 and 15;
// the host the rest.
#define GXVK_TRACE_WAKE 1u        // display thread, xrWaitFrame returned: predictedDisplayTime, predictedDisplayPeriod, shouldRender
#define GXVK_TRACE_BEGUN 2u       // display thread, xrBeginFrame returned: its XrResult
#define GXVK_TRACE_EYES_SENT 3u   // display thread, the eyes onto the queue: rule of the queue (2 or 3; 0 or 1 below gateone 2),
                                  // 1 if the GPU had not finished the game's commands, serial of the publication shown (-1 none)
#define GXVK_TRACE_END 4u         // display thread, xrEndFrame returned: eyes shown, a picture not shown before, 0
#define GXVK_TRACE_EYES_DONE 5u   // display thread, at the wake-up after eyes: 1 if they were off the GPU by then, their EYES_SENT
                                  // time, microseconds gxvk_DisplayWaitEyes measured (-1 not used, -2 it waited in vain)
#define GXVK_TRACE_PRESENT_IN 6u  // game's thread, a Present handed over: its serial, 1 parked / 0 straight on / 2 parked only
                                  // because warm work was still on the GPU (debug.gxvk.warm), ns since the eyes went on
#define GXVK_TRACE_PRESENT_ON 7u  // a parked Present onto the queue: its serial, why (0 behind the eyes, 1 the display thread's
                                  // watch after the frame's end, 2 sent after waiting in vain, 3 a refresh without eyes or at rest)
#define GXVK_TRACE_GAME_DONE 8u   // the backend learnt that the GPU finished the game's commands: 0 by a look (it finished
                                  // then or before: an upper bound), 1 the game's thread waited for them
#define GXVK_TRACE_PUBLISH 9u     // game's thread, gxvk_Publish: the publication's serial, 1 if one went back unseen for it
#define GXVK_TRACE_ORDER 10u      // display thread, rule 4 changed its choice: the new rule (2 or 3), eyes and Presents of the count
#define GXVK_TRACE_WIDE 11u       // display thread, the wide window changed: new value, ns the game waited and ns the count took
#define GXVK_TRACE_BOUNDARY 12u   // game's thread, a frame boundary waited more than 1 ms for the GPU: ns waited
#define GXVK_TRACE_DROPS 13u      // game's thread, the runtime's counters read (D1): frames dropped since the last, in total
#define GXVK_TRACE_BENCH 14u      // game's thread, the bench: 1 its measured window opens, 2 it closes
#define GXVK_TRACE_WARM 15u       // display thread, warm work onto the queue behind the eyes (debug.gxvk.warm): its blits,
                                  // microseconds the last one measured took on the GPU (-1 none yet), frames of eyes since
                                  // the game's last Present went onto the queue
#define GXVK_TRACE_CLOCK 16u      // display thread, at each wake-up (Android): the GPU's clock in MHz
// The thread an event of the host's is put down to goes in kind's high bits:
// kind | GXVK_TRACE_DISPLAY for the display thread; without it, the game's.
#define GXVK_TRACE_DISPLAY (1u << 16)

// 1 if the trace is on: the host can skip working out what it would record.
int gxvk_TraceOn(void);
// One event, the time taken here. kind: a GXVK_TRACE_*, | GXVK_TRACE_DISPLAY
// from the display thread.
void gxvk_Trace(unsigned kind, long long a, long long b, long long c);
// The display thread, right after the wake-up: EYES_DONE for the eyes handed
// over in the refresh before, if any (a look at their fence, no wait).
// waitedMicros: what gxvk_DisplayWaitEyes returned for them, -1 if it was
// not called, -2 if it waited in vain.
void gxvk_TraceEyesDone(long long waitedMicros);
// Writes the ring, oldest first, as text to `path`: "# gxvk trace v1", a line
// naming the kinds, then one record a line: ns,kind,thread,a,b,c. Returns the
// records written; 0 (and no file) with the trace off.
int gxvk_TraceDump(const char *path);

// Either thread. Both threads use one queue, and an OpenXR runtime uses it
// too inside xrBeginFrame, xrEndFrame and the calls that acquire, wait for
// and release a swapchain image: those calls go between these two.
void gxvk_QueueLock(void);
void gxvk_QueueUnlock(void);

// ---- Checking --------------------------------------------------------------

// Writes an RGBA8 image (top row first) as <name>.ppm where the backend's own
// capture images go: the app's own files folder. Unlike the rest of this
// file it works whichever backend is in use, so an OpenGL ES session can
// leave the same evidence as a Vulkan one (debug.gxvk.capture).
void gxvk_WriteCapture(const char *name, const unsigned char *rgba, int width, int height);

// An image like the ones a runtime hands out, for the desktop rig.
void *gxvk_TestEyeImage(int format, int width, int height);
// The contents of an image given to gxvk_HostBeginEye, as stored (RGBA8, top
// row first). False if it does not fit or is not known.
bool gxvk_ReadEyeImage(void *image, unsigned char *rgba, int capacityBytes, int *width, int *height);
// The same for a gxvk_TestEyeImage the display thread drew into; called on
// the game's thread while the display thread rests.
bool gxvk_DisplayReadEye(void *image, unsigned char *rgba, int capacityBytes, int *width, int *height);

#ifdef __cplusplus
}
#endif
