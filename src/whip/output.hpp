// "Send program by WHIP": sends OBS's program picture, without sound, to a WHIP server in the same network, next to
// OBS's own stream and recording. Nothing runs while it is off.
#pragma once

#include <cstdint>
#include <string>

#include "doctor_section.hpp"

namespace ntj::whip {

// In obs_module_load and obs_module_post_load: settings, hotkey, entry "Send program by WHIP" in the Tools menu.
// config_folder is the module's own config folder from OBS (obs_module_config_path("")); the settings file lives in it.
void register_output(const std::string &config_folder);
void output_post_load();
// At OBS_FRONTEND_EVENT_EXIT and in obs_module_unload; after it nothing of this runs, unless output_still_running().
void shut_down_output();
// After shut_down_output: a thread of ours sits in OBS's WHIP output and does not come back.
bool output_still_running();

// For the doctor. Neither the address nor the token is in it.
mcam::DoctorWhip doctor_whip();

} // namespace ntj::whip
