// GeneralsX @feature Hands 03/12/2026 Optional Quest hand tracking. Joints
// are located once per XR frame at the predicted display time, in the same
// LOCAL space as the controllers and the board. Everything here is optional:
// a runtime (or a user) without hand tracking leaves `available` false and
// the Touch-controller path untouched.
#pragma once
#include "XrHandGeometry.h"
#include "XrTracking.h"

struct XrHands {
	bool available=false,aimAvailable=false,sourceAvailable=false;
	XrHandTrackerEXT tracker[2]={XR_NULL_HANDLE,XR_NULL_HANDLE};
	PFN_xrCreateHandTrackerEXT createTracker=nullptr;
	PFN_xrLocateHandJointsEXT locateJoints=nullptr;
	PFN_xrDestroyHandTrackerEXT destroyTracker=nullptr;
	// Index 0 = physical left, 1 = physical right.
	XrHandJoints joints[2];
	// Meta's system pointer pose and pinch state (XR_FB_hand_tracking_aim).
	XrPosef aim[2]={{{0,0,0,1},{0,0,0}},{{0,0,0,1},{0,0,0}}};
	bool aimValid[2]={},pinching[2]={},systemGesture[2]={},menuPressed[2]={};
	float pinchStrength[2]={};
	unsigned frames=0;

	bool init(XrInstance instance,XrSession session,XrSystemId system,bool wantHands,bool wantAim,bool wantSource) {
		available=aimAvailable=sourceAvailable=false;
		if(!wantHands) {XR_LOG("H1 hand tracking: extension MISSING (controllers only)");return false;}
		XrSystemHandTrackingPropertiesEXT handProps={XR_TYPE_SYSTEM_HAND_TRACKING_PROPERTIES_EXT};
		XrSystemProperties props={XR_TYPE_SYSTEM_PROPERTIES,&handProps};
		if(XR_FAILED(xrGetSystemProperties(instance,system,&props)) || !handProps.supportsHandTracking) {
			XR_LOG("H1 hand tracking: system reports unsupported (permission or setting off)");return false;
		}
		xrGetInstanceProcAddr(instance,"xrCreateHandTrackerEXT",reinterpret_cast<PFN_xrVoidFunction *>(&createTracker));
		xrGetInstanceProcAddr(instance,"xrLocateHandJointsEXT",reinterpret_cast<PFN_xrVoidFunction *>(&locateJoints));
		xrGetInstanceProcAddr(instance,"xrDestroyHandTrackerEXT",reinterpret_cast<PFN_xrVoidFunction *>(&destroyTracker));
		if(!createTracker || !locateJoints || !destroyTracker) {XR_LOGE("H1 hand tracking entry points missing");return false;}
		for(int i=0;i<2;++i) {
			XrHandTrackerCreateInfoEXT info={XR_TYPE_HAND_TRACKER_CREATE_INFO_EXT};
			info.hand=i==0 ? XR_HAND_LEFT_EXT:XR_HAND_RIGHT_EXT;info.handJointSet=XR_HAND_JOINT_SET_DEFAULT_EXT;
#ifdef XR_EXT_hand_tracking_data_source
			// Bare hands only: poses synthesized from a held controller must
			// never cast a shadow or count as a hand for input.
			XrHandTrackingDataSourceEXT sources[]={XR_HAND_TRACKING_DATA_SOURCE_UNOBSTRUCTED_EXT};
			XrHandTrackingDataSourceInfoEXT source={XR_TYPE_HAND_TRACKING_DATA_SOURCE_INFO_EXT};
			source.requestedDataSourceCount=1;source.requestedDataSources=sources;
			if(wantSource) info.next=&source;
#endif
			const XrResult r=createTracker(session,&info,&tracker[i]);
			if(XR_FAILED(r)) {
				XR_LOGE("H1 xrCreateHandTrackerEXT(%s) failed: %d",i==0 ? "left":"right",(int)r);
				shutdown();return false;
			}
		}
		available=true;aimAvailable=wantAim;
#ifdef XR_EXT_hand_tracking_data_source
		sourceAvailable=wantSource;
#endif
		XR_LOG("H1 hand tracking ready: aim=%d dataSource=%d",int(aimAvailable),int(sourceAvailable));
		return true;
	}

	void locate(XrSpace base,XrTime time,bool focused) {
		for(int i=0;i<2;++i) {
			joints[i]=XrHandJoints{};aimValid[i]=pinching[i]=systemGesture[i]=menuPressed[i]=false;pinchStrength[i]=0;
		}
		if(!available || !focused) return;
		for(int i=0;i<2;++i) {
			XrHandJointLocationEXT located[XR_HAND_JOINT_COUNT_EXT];
			XrHandJointLocationsEXT locations={XR_TYPE_HAND_JOINT_LOCATIONS_EXT};
			locations.jointCount=XR_HAND_JOINT_COUNT_EXT;locations.jointLocations=located;
			void *chain=nullptr;
#ifdef XR_FB_hand_tracking_aim
			XrHandTrackingAimStateFB aimState={XR_TYPE_HAND_TRACKING_AIM_STATE_FB};
			if(aimAvailable) {aimState.next=chain;chain=&aimState;}
#endif
#ifdef XR_EXT_hand_tracking_data_source
			XrHandTrackingDataSourceStateEXT sourceState={XR_TYPE_HAND_TRACKING_DATA_SOURCE_STATE_EXT};
			if(sourceAvailable) {sourceState.next=chain;chain=&sourceState;}
#endif
			locations.next=chain;
			XrHandJointsLocateInfoEXT info={XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT};info.baseSpace=base;info.time=time;
			if(XR_FAILED(locateJoints(tracker[i],&info,&locations)) || !locations.isActive) continue;
#ifdef XR_EXT_hand_tracking_data_source
			if(sourceAvailable && (!sourceState.isActive || sourceState.dataSource!=XR_HAND_TRACKING_DATA_SOURCE_UNOBSTRUCTED_EXT)) continue;
#endif
			auto &hand=joints[i];
			for(int j=0;j<kXrHandJointCount;++j) {
				const auto &l=located[j];
				hand.valid[j]=(l.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)!=0 && std::isfinite(xrLength(l.pose.position));
				hand.position[j]=l.pose.position;hand.radius[j]=l.radius;
			}
			const auto tracked=[&](int j) {return hand.valid[j] && (located[j].locationFlags & XR_SPACE_LOCATION_POSITION_TRACKED_BIT)!=0;};
			hand.active=hand.valid[kXrJointWrist] && hand.valid[kXrJointPalm];
			hand.tracked=hand.active && tracked(kXrJointWrist) && tracked(kXrJointPalm) && tracked(kXrJointIndexTip);
#ifdef XR_FB_hand_tracking_aim
			if(aimAvailable && hand.active && (aimState.status & XR_HAND_TRACKING_AIM_VALID_BIT_FB)) {
				aim[i]=aimState.aimPose;aimValid[i]=std::isfinite(xrLength(aimState.aimPose.position));
				pinchStrength[i]=aimState.pinchStrengthIndex;
				pinching[i]=(aimState.status & XR_HAND_TRACKING_AIM_INDEX_PINCHING_BIT_FB)!=0;
				systemGesture[i]=(aimState.status & XR_HAND_TRACKING_AIM_SYSTEM_GESTURE_BIT_FB)!=0;
				menuPressed[i]=(aimState.status & XR_HAND_TRACKING_AIM_MENU_PRESSED_BIT_FB)!=0;
			}
#endif
		}
		if((frames++%300)==0) {
			const auto &l=joints[0],&r=joints[1];
			XR_LOG("H1 hands L=%d/%d R=%d/%d aim=%d/%d pinch=%.2f/%.2f tipR=(%.3f,%.3f,%.3f)",
				int(l.active),int(l.tracked),int(r.active),int(r.tracked),int(aimValid[0]),int(aimValid[1]),
				pinchStrength[0],pinchStrength[1],r.position[kXrJointIndexTip].x,r.position[kXrJointIndexTip].y,r.position[kXrJointIndexTip].z);
		}
	}

	bool anyActive() const {return joints[0].active || joints[1].active;}

	void shutdown() {
		for(auto &t:tracker) {
			if(t!=XR_NULL_HANDLE && destroyTracker) destroyTracker(t);
			t=XR_NULL_HANDLE;
		}
		available=false;
	}
};
