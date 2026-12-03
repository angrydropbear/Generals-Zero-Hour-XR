// GeneralsX @performance Hands 03/12/2026 Stereo-first world pass, stage 1:
// the flat framebuffer is bound only when something needs it.
//
// Every world draw goes to the stereo (multiview) framebuffer and then
// returns to the flat one. While the flat copy of the world is omitted, the
// next thing to happen is usually another stereo draw, so the return trip is
// two framebuffer switches for nothing. Here the return is only noted; the
// GL call layer (gles_dispatch.cpp) issues it as soon as any call that
// depends on the bound framebuffer arrives, and drops it when the stereo
// framebuffer is asked for again.
//
// Pure and host-testable (scripts/qa/xr-deferred-target-test.cpp).
#pragma once

struct GXDeferredTarget {
	enum : unsigned {kFramebuffer=0x8D40,kReadFramebuffer=0x8CA8,kDrawFramebuffer=0x8CA9};
	bool armed=false;     // a return to `flat` is owed; GL still has `stereo` bound
	unsigned flat=0,stereo=0;
	unsigned avoided=0,issued=0; // return trips saved / made after all (running totals)

	// After a stereo draw: GL has `stereoTarget` bound, the caller wants `flatTarget`.
	void defer(unsigned flatTarget,unsigned stereoTarget) {armed=true;flat=flatTarget;stereo=stereoTarget;}

	// Before any call that reads or writes the bound framebuffer.
	template<class Bind> void need(Bind bind) {
		if(!armed) return;
		armed=false;++issued;bind(unsigned(kFramebuffer),flat);
	}
	// A framebuffer bind request from the caller.
	template<class Bind> void bind(unsigned target,unsigned framebuffer,Bind bind) {
		if(armed && target==kFramebuffer) {
			// The whole binding is replaced, so the owed return no longer matters;
			// asking for the stereo target again costs nothing at all.
			armed=false;
			if(framebuffer==stereo) {++avoided;return;}
		} else need(bind); // read-only or draw-only binds leave the other half in place
		bind(target,framebuffer);
	}
};
