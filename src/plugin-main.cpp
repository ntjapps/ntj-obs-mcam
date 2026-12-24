#include <obs-module.h>

#include "doctor/doctor.hpp"
#include "doctor_section.hpp"
#include "version.hpp"

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("ntj-obs-mcam", "en-US")

void register_mcam_source();

MODULE_EXPORT const char *obs_module_name(void)
{
	return "NTJ MCam";
}

MODULE_EXPORT const char *obs_module_description(void)
{
	return "Shows the phone camera of ntj-mcam with the protocol the phone uses (WebRTC, SRT or NDI).";
}

bool obs_module_load(void)
{
	register_mcam_source();

	ntj::doctor::Provider doctor;
	doctor.plugin = "mcam";
	doctor.section = [] {
		return ntj::doctor::section_to_json(mcam::build_doctor_section(mcam::doctor_phones(), NTJ_OBS_MCAM_VERSION));
	};
	ntj::doctor::register_provider(doctor);

	blog(LOG_INFO, "[ntj-obs-mcam] version %s loaded", NTJ_OBS_MCAM_VERSION);
	return true;
}

MODULE_EXPORT void obs_module_post_load(void)
{
	ntj::doctor::post_load();
}

MODULE_EXPORT void obs_module_unload(void)
{
	ntj::doctor::unload();
}
