// An own OBS source that receives one NDI camera. It is the child of "Bildfunk Phone" for the phones, and
// a visible source for any other NDI camera.
#pragma once

#include <string>

#include <obs-module.h>

namespace ntj::ndi {

// Settings use DistroAV's name for the camera, so that its sources can be taken over.
constexpr char kCameraId[] = "ntj_ndi_source";
constexpr char kCameraName[] = "ndi_source_name"; // "MACHINE (Source)"
constexpr char kCameraKeepReady[] = "ntj_keep_ready"; // bool: stay connected while hidden
constexpr char kDistroAvId[] = "ndi_source";

// In obs_module_load.
void register_camera();
// In obs_module_post_load: takes over scenes made with DistroAV when DistroAV is not there any more.
// Returns true when it did.
bool take_over_distroav_sources();
// In obs_module_unload and on OBS_FRONTEND_EVENT_EXIT: tells all receivers to stop, then waits for them
// with one limit for all together.
void stop_all_cameras();
// After stop_all_cameras: a thread sits in the NDI library and does not come back. The library must stay loaded.
bool cameras_still_running();

struct CameraStats {
	bool connected = false;
	bool hidden = false; // not connected because nobody shows it
	uint32_t width = 0, height = 0;
	double fps = 0;
	uint64_t received = 0, dropped = 0;
	std::string text; // one plain sentence for the user
};
// Of a source of type kCameraId; empty for others. Any thread, never waits for the network.
CameraStats camera_stats(obs_source_t *source);

// For a camera inside another source, which knows better than "somebody shows it" whether it is in the preview. From
// then on only this counts for the camera's PREVIEW. Any thread; does nothing for other sources.
void camera_set_preview(obs_source_t *source, bool preview);

} // namespace ntj::ndi
