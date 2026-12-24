// Sends OBS's program picture and sound as one NDI source. Nothing runs while it is off, and next to
// nothing while nobody is watching.
#pragma once

#include <cstdint>
#include <string>

namespace ntj::ndi {

struct OutputStats {
	bool enabled = false;
	bool sending = false; // somebody is watching
	int receivers = 0;
	uint32_t width = 0, height = 0;
	double fps = 0;
	uint64_t sent = 0, dropped = 0;
	uint32_t network_kbps = 0; // for one receiver, an estimate
	std::string text; // one plain sentence for the user
};

// In obs_module_load and obs_module_post_load: settings, hotkey, entry "NTJ NDI output" in the Tools menu.
// config_folder is the module's own config folder from OBS (obs_module_config_path("")), which follows OBS's portable
// mode; the settings file lives in it. Empty: the folder of the installed OBS in the user's profile.
void register_output(const std::string &config_folder = std::string());
void output_post_load();
// Last of all OBS_FRONTEND_EVENT_EXIT and obs_module_unload; after it nothing of the output runs.
void shut_down_output();
// After shut_down_output: a thread sits in the NDI library and does not come back, or an NDI source was left alive
// because of that. The library must stay loaded.
bool output_still_running();

OutputStats output_stats();
// The full NDI name of our source as NDI itself reports it ("COMPUTER (OBS)"), "" while there is none: the list of
// cameras leaves out exactly this name.
std::string output_ndi_name();

} // namespace ntj::ndi
