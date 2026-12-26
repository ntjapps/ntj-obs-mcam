// A stand-in for libobs-frontend-api. The real one answers only inside OBS's window. This library has the same
// soname and the C functions that the plugin and the doctor call. A test links it first, opens the doctor's
// "window" through it, and sets whether OBS "streams" or "records".
#include <obs-frontend-api.h>
#include <util/bmem.h>
#include <util/config-file.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace {
std::mutex g_mx;
struct MenuItem {
	std::string name;
	obs_frontend_cb cb;
	void *data;
};
std::vector<MenuItem> g_menu;
obs_source_t *g_window = nullptr;
int g_opened = 0;
bool g_streaming = false;
bool g_recording = false;
obs_source_t *g_preview = nullptr;
config_t *g_profile = nullptr;
std::string g_profile_dir;
std::vector<std::pair<obs_frontend_event_cb, void *>> g_events;
std::vector<std::pair<obs_frontend_save_cb, void *>> g_saves;
void (*g_reset_video)(void) = nullptr;
} // namespace

extern "C" {

// ---- what the plugin calls

void obs_frontend_add_tools_menu_item(const char *name, obs_frontend_cb cb, void *data)
{
	std::lock_guard<std::mutex> lk(g_mx);
	g_menu.push_back({name, cb, data});
}

// The real window holds a reference to the source while it is open, and lets go of the one it had before.
void obs_frontend_open_source_properties(obs_source_t *source)
{
	obs_source_t *old;
	{
		std::lock_guard<std::mutex> lk(g_mx);
		old = g_window;
		g_window = obs_source_get_ref(source);
		g_opened++;
	}
	if (old)
		obs_source_release(old);
}

bool obs_frontend_streaming_active(void)
{
	std::lock_guard<std::mutex> lk(g_mx);
	return g_streaming;
}

bool obs_frontend_recording_active(void)
{
	std::lock_guard<std::mutex> lk(g_mx);
	return g_recording;
}

bool obs_frontend_preview_program_mode_active(void)
{
	std::lock_guard<std::mutex> lk(g_mx);
	return g_preview != nullptr;
}

obs_source_t *obs_frontend_get_current_preview_scene(void)
{
	std::lock_guard<std::mutex> lk(g_mx);
	return g_preview ? obs_source_get_ref(g_preview) : nullptr;
}

obs_output_t *obs_frontend_get_streaming_output(void)
{
	return nullptr;
}

config_t *obs_frontend_get_profile_config(void)
{
	std::lock_guard<std::mutex> lk(g_mx);
	return g_profile;
}

char *obs_frontend_get_current_profile_path(void)
{
	std::lock_guard<std::mutex> lk(g_mx);
	return g_profile_dir.empty() ? nullptr : bstrdup(g_profile_dir.c_str());
}

void obs_frontend_add_event_callback(obs_frontend_event_cb cb, void *data)
{
	std::lock_guard<std::mutex> lk(g_mx);
	g_events.emplace_back(cb, data);
}

void obs_frontend_remove_event_callback(obs_frontend_event_cb cb, void *data)
{
	std::lock_guard<std::mutex> lk(g_mx);
	g_events.erase(std::remove(g_events.begin(), g_events.end(), std::make_pair(cb, data)), g_events.end());
}

void obs_frontend_add_save_callback(obs_frontend_save_cb cb, void *data)
{
	std::lock_guard<std::mutex> lk(g_mx);
	g_saves.emplace_back(cb, data);
}

void obs_frontend_remove_save_callback(obs_frontend_save_cb cb, void *data)
{
	std::lock_guard<std::mutex> lk(g_mx);
	g_saves.erase(std::remove(g_saves.begin(), g_saves.end(), std::make_pair(cb, data)), g_saves.end());
}

void obs_frontend_reset_video(void)
{
	if (g_reset_video)
		g_reset_video();
}

// ---- what a test calls

// What OBS does when a plugin asks it to set up its video from the profile.
__attribute__((visibility("default"))) void fake_on_reset_video(void (*fn)(void))
{
	g_reset_video = fn;
}

// The scene in the preview of Studio Mode, or nullptr for no Studio Mode. The caller keeps the scene alive and fires the
// event.
__attribute__((visibility("default"))) void fake_set_preview(obs_source_t *scene)
{
	std::lock_guard<std::mutex> lk(g_mx);
	g_preview = scene;
}

// What OBS tells its plugins, on the calling thread. A callback may remove itself.
__attribute__((visibility("default"))) void fake_fire_event(int event)
{
	std::vector<std::pair<obs_frontend_event_cb, void *>> copy;
	{
		std::lock_guard<std::mutex> lk(g_mx);
		copy = g_events;
	}
	for (auto &e : copy)
		e.first(static_cast<enum obs_frontend_event>(event), e.second);
}

__attribute__((visibility("default"))) size_t fake_event_callbacks(void)
{
	std::lock_guard<std::mutex> lk(g_mx);
	return g_events.size() + g_saves.size();
}

__attribute__((visibility("default"))) size_t fake_menu_count(void)
{
	std::lock_guard<std::mutex> lk(g_mx);
	return g_menu.size();
}

__attribute__((visibility("default"))) const char *fake_menu_name(size_t i)
{
	std::lock_guard<std::mutex> lk(g_mx);
	return i < g_menu.size() ? g_menu[i].name.c_str() : "";
}

__attribute__((visibility("default"))) void fake_menu_click(size_t i)
{
	MenuItem item;
	{
		std::lock_guard<std::mutex> lk(g_mx);
		if (i >= g_menu.size())
			return;
		item = g_menu[i];
	}
	item.cb(item.data);
}

// A new reference to the source of the open window, or nullptr. The caller releases it.
__attribute__((visibility("default"))) obs_source_t *fake_window_source(void)
{
	std::lock_guard<std::mutex> lk(g_mx);
	return g_window ? obs_source_get_ref(g_window) : nullptr;
}

// What closing the window does.
__attribute__((visibility("default"))) void fake_close_window(void)
{
	obs_source_t *w;
	{
		std::lock_guard<std::mutex> lk(g_mx);
		w = g_window;
		g_window = nullptr;
	}
	if (w)
		obs_source_release(w);
}

__attribute__((visibility("default"))) int fake_windows_opened(void)
{
	std::lock_guard<std::mutex> lk(g_mx);
	return g_opened;
}

// A profile in `dir` (which the caller made): output mode "Simple" or "Advanced" and the id of the stream encoder.
// The config is kept until the next call. An empty `dir` takes the profile away again (a test ends with that, so that
// nothing is left allocated).
__attribute__((visibility("default"))) void fake_set_profile(const char *dir, const char *mode, const char *encoder_id)
{
	std::lock_guard<std::mutex> lk(g_mx);
	g_profile_dir = dir ? dir : "";
	if (g_profile)
		config_close(g_profile);
	g_profile = nullptr;
	if (g_profile_dir.empty())
		return;
	config_t *cfg = nullptr;
	std::string file = g_profile_dir + "/basic.ini";
	if (config_open(&cfg, file.c_str(), CONFIG_OPEN_ALWAYS) != CONFIG_SUCCESS)
		return;
	config_set_string(cfg, "Output", "Mode", mode);
	if (std::strcmp(mode, "Advanced") == 0)
		config_set_string(cfg, "AdvOut", "Encoder", encoder_id);
	else
		config_set_string(cfg, "SimpleOutput", "StreamEncoder", encoder_id);
	g_profile = cfg;
}

__attribute__((visibility("default"))) void fake_set_streaming(bool on)
{
	std::lock_guard<std::mutex> lk(g_mx);
	g_streaming = on;
}

__attribute__((visibility("default"))) void fake_set_recording(bool on)
{
	std::lock_guard<std::mutex> lk(g_mx);
	g_recording = on;
}

} // extern "C"
