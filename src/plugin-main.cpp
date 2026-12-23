#include <obs-module.h>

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
	blog(LOG_INFO, "[ntj-obs-mcam] version %s loaded", NTJ_OBS_MCAM_VERSION);
	return true;
}
