#include <obs-module.h>
#include <obs-frontend-api.h>
#include <util/bmem.h>

#include <cstring>

#include "doctor/doctor.hpp"
#include "doctor_section.hpp"
#include "ndi/camera.hpp"
#include "ndi/output.hpp"
#include "ndi/runtime.hpp"
#include "netpicture/source.hpp"
#include "version.hpp"
#include "whip/output.hpp"

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("ntj-obs-mcam", "en-US")

void register_mcam_source();
void mcam_stop_discovery();
void mcam_frontend_event(enum obs_frontend_event event);

namespace mcam {

// Asked only while the doctor's window is open, on OBS's user interface thread.
DoctorNdi doctor_ndi()
{
	DoctorNdi d;
	const ntj::ndi::RuntimeInfo runtime = ntj::ndi::runtime_info();
	switch (runtime.state) {
	case ntj::ndi::RuntimeState::NotTried: d.runtime = NdiRuntime::NotTried; break;
	case ntj::ndi::RuntimeState::Ready:
		d.runtime = runtime.advise_update ? NdiRuntime::UpdateAdvised : NdiRuntime::Ready;
		break;
	case ntj::ndi::RuntimeState::Missing: d.runtime = NdiRuntime::Missing; break;
	case ntj::ndi::RuntimeState::TooOld: d.runtime = NdiRuntime::TooOld; break;
	case ntj::ndi::RuntimeState::CannotLoad: d.runtime = NdiRuntime::CannotLoad; break;
	}
	// The cameras that the phone sources use are private sources; they are not listed here, and are counted as phones.
	obs_enum_sources(
		[](void *data, obs_source_t *source) {
			const char *id = obs_source_get_unversioned_id(source);
			if (id && (std::strcmp(id, ntj::ndi::kCameraId) == 0 || std::strcmp(id, ntj::ndi::kDistroAvId) == 0)) {
				const ntj::ndi::CameraStats s = ntj::ndi::camera_stats(source);
				DoctorCamera c;
				c.connected = s.connected;
				c.width = static_cast<int>(s.width);
				c.height = static_cast<int>(s.height);
				c.fps = s.fps;
				static_cast<DoctorNdi *>(data)->cameras.push_back(c);
			}
			return true;
		},
		&d);
	const ntj::ndi::OutputStats out = ntj::ndi::output_stats();
	d.output_on = out.enabled;
	d.output_receivers = out.receivers;
	d.output_width = static_cast<int>(out.width);
	d.output_height = static_cast<int>(out.height);
	d.output_fps = out.fps;
	d.output_kbps = static_cast<int>(out.network_kbps);
	return d;
}

static std::vector<DoctorPicture> doctor_pictures()
{
	std::vector<DoctorPicture> all;
	for (const ntj::net::Load &l : ntj::net::loads()) {
		DoctorPicture p;
		p.connected = l.connected;
		p.width = static_cast<int>(l.width);
		p.height = static_cast<int>(l.height);
		p.pixels_per_second = l.pixels_per_second;
		p.kbps = l.kbps;
		all.push_back(p);
	}
	return all;
}

} // namespace mcam

namespace {

bool g_event_callback = false;

// The cameras stop together and with one limit before OBS removes its sources one by one.
void on_frontend_event(enum obs_frontend_event event, void *)
{
	mcam_frontend_event(event);
	if (event == OBS_FRONTEND_EVENT_EXIT)
		ntj::ndi::stop_all_cameras();
}

} // namespace

MODULE_EXPORT const char *obs_module_name(void)
{
	return "NTJ MCam";
}

MODULE_EXPORT const char *obs_module_description(void)
{
	return "Shows the phone camera of ntj-mcam with the protocol the phone uses (WebRTC, SRT or NDI), receives other NDI "
	       "cameras, shows pictures with transparency from the network, and sends the picture of OBS over NDI and by WHIP.";
}

bool obs_module_load(void)
{
	register_mcam_source();
	ntj::ndi::register_camera();
	ntj::net::register_source();
	// The module's config folder follows OBS's portable mode; the NDI output keeps its settings in it.
	char *config = obs_module_config_path("");
	ntj::ndi::register_output(config ? config : "");
	ntj::whip::register_output(config ? config : "");
	bfree(config);

	ntj::doctor::Provider doctor;
	doctor.plugin = "mcam";
	doctor.section = [] {
		return ntj::doctor::section_to_json(mcam::build_doctor_section(mcam::doctor_phones(), NTJ_OBS_MCAM_VERSION, mcam::doctor_ndi(),
									       ntj::whip::doctor_whip(), mcam::doctor_pictures()));
	};
	ntj::doctor::register_provider(doctor);

	blog(LOG_INFO, "[ntj-obs-mcam] version %s loaded", NTJ_OBS_MCAM_VERSION);
	return true;
}

MODULE_EXPORT void obs_module_post_load(void)
{
	ntj::doctor::post_load();
	// Which protocols this OBS can show; NDI is this plugin's own. Some packages of OBS for Linux have no Browser Source.
	blog(LOG_INFO, "[ntj-obs-mcam] Browser Source (for WebRTC): %s, Media Source (for SRT): %s",
	     obs_get_source_output_flags("browser_source") ? "yes" : "no", obs_get_source_output_flags("ffmpeg_source") ? "yes" : "no");
	// Every plugin has registered its sources by now, and OBS has not loaded the scenes yet.
	ntj::ndi::take_over_distroav_sources();
	ntj::ndi::output_post_load();
	ntj::whip::output_post_load();
	obs_frontend_add_event_callback(on_frontend_event, nullptr);
	g_event_callback = true;
}

MODULE_EXPORT void obs_module_unload(void)
{
	if (g_event_callback)
		obs_frontend_remove_event_callback(on_frontend_event, nullptr);
	g_event_callback = false;
	mcam_stop_discovery();
	ntj::doctor::unload();
	ntj::ndi::shut_down_output();
	ntj::whip::shut_down_output();
	ntj::ndi::stop_all_cameras();
	// The NDI library is never closed here, and NDIlib_destroy is not called: OBS does not unload plugins either and the
	// process ends next. A sender or thread that was left behind in a call that did not return would run in unmapped
	// code otherwise.
	if (ntj::ndi::cameras_still_running() || ntj::ndi::output_still_running())
		blog(LOG_WARNING, "[ntj-obs-mcam] a thread or NDI source is still inside the NDI library");
}
