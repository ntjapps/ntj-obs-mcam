#include <obs-module.h>
#include <obs-frontend-api.h>
#include <util/platform.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <algorithm>
#include <mutex>
#include <utility>
#include <vector>

#include "decision.hpp"
#include "discovery.hpp"
#include "doctor_section.hpp"
#include "http.hpp"
#include "mdns.hpp"
#include "ndi/camera.hpp"
#include "ndi/runtime.hpp"
#include "phone_client.hpp"
#include "poller.hpp"

namespace {

// What stands between OBS and the phone on this system.
#ifdef _WIN32
constexpr const char *kAllowNetwork = "Allow OBS in the Windows firewall for private networks";
#elif defined(__APPLE__)
constexpr const char *kAllowNetwork = "Allow OBS in System Settings under Privacy & Security, Local Network, and in the firewall there,";
#else
constexpr const char *kAllowNetwork = "Allow OBS in the firewall of this computer if it has one,";
#endif
constexpr const char *kSourceId = "ntj_mcam_source";
constexpr const char *kPhone = "phone_id"; // "" when the address is typed
constexpr const char *kSearch = "search";
// The last address and name of the chosen phone, and the id that they belong to.
constexpr const char *kKnownPhone = "phone_known_id";
constexpr const char *kKnownAddress = "phone_known_address";
constexpr const char *kKnownName = "phone_known_name";
constexpr const char *kHost = "host";
constexpr const char *kSrtPort = "srt_port";
constexpr const char *kStatus = "status";
constexpr const char *kRefresh = "refresh";
constexpr const char *kUseName = "use_name";
constexpr int64_t kStepIntervalMs = 100;
constexpr int64_t kRuntimeRetryMs = 10000;
constexpr int64_t kNdiDarkMs = 5000;
constexpr int64_t kWindowSearchMs = 60000; // after a settings window was opened; nobody says when it is closed
constexpr int64_t kSourceSearchMs = 15000; // renewed for as long as a chosen phone does not answer
constexpr int64_t kMoveIntervalMs = 3000; // a new address gets this long to answer before another one is tried
constexpr int kFallbackWidth = 1280;
constexpr int kFallbackHeight = 720;

struct McamSource {
	obs_source_t *self = nullptr;
	std::unique_ptr<mcam::Poller> poller;

	// `lock` guards what other threads read: the children, the status and the size.
	std::mutex lock;
	obs_source_t *current = nullptr;
	obs_source_t *pending = nullptr;
	std::string status = "Phone not reachable";
	std::string phone_name;
	mcam::Codec codec = mcam::Codec::None; // of the picture that comes now
	int hint_width = 0;
	int hint_height = 0;
	std::string phone_id; // the phone chosen in the list, "" when the address is typed
	std::string known_address; // where that phone answered last; the poller has the one that is tried now
	std::string known_name;
	// What the doctor is told about the phone. No address in here.
	bool doctor_configured = false;
	bool doctor_reachable = false;
	mcam::PhoneStatus doctor_status;

	// Only the tick thread touches these.
	mcam::Switcher switcher;
	std::atomic<int64_t> last_step_ms{0};
	std::string logged_status;
	int64_t ndi_dark_since_ms = 0; // the phone sends NDI, but its picture has not come yet
	int64_t moved_ms = 0; // when another address of the chosen phone was taken
	mcam::AddressTurn turn;

	std::atomic<int64_t> window_until_ms{0}; // a settings window was opened lately: its list follows the phones
	std::atomic<bool> typing{false}; // an address was typed since then: drawing the window anew would take the focus
	std::string typed_host; // guarded by lock

	std::string phone_key; // which phone; guarded by g_sources_lock
};

// Every source that exists, so that the doctor can ask each one. Costs nothing while the doctor is closed.
std::mutex g_sources_lock;
std::vector<McamSource *> g_sources;

// The scene in the preview of Studio Mode, null without Studio Mode. OBS's window is asked on its own thread only
// (mcam_frontend_event); the tick thread reads this.
std::mutex g_preview_lock;
obs_weak_source_t *g_preview_scene = nullptr;

const char *text(const char *key, const char *fallback)
{
	const char *t = obs_module_text(key);
	return (!t || std::strcmp(t, key) == 0) ? fallback : t;
}

// Tells the open settings windows that the list of phones has changed. On the search thread, and on the tick thread
// when a phone changes its codec.
void phones_changed()
{
	std::vector<obs_source_t *> refs;
	{
		std::lock_guard<std::mutex> lk(g_sources_lock);
		const int64_t now = mcam::now_ms();
		for (const McamSource *s : g_sources) {
			if (s->window_until_ms <= now || s->typing)
				continue;
			if (obs_source_t *ref = obs_source_get_ref(s->self))
				refs.push_back(ref);
		}
	}
	for (obs_source_t *ref : refs) {
		obs_source_update_properties(ref);
		obs_source_release(ref);
	}
}

// One search for all sources. It does nothing until somebody takes a lease.
mcam::Discovery &discovery()
{
	static mcam::Discovery *d = [] {
		mcam::DiscoveryOptions options;
		// For the tests: ask only this address (IP:port), over the loopback.
		const char *test = std::getenv("NTJ_MCAM_DISCOVERY");
		if (auto to = mcam::parse_address(test ? test : ""); to && to->is_ip() && !to->ipv6) {
			options.group = to->host;
			options.port = to->port;
			options.adapters = [] { return std::vector<std::string>{"127.0.0.1"}; };
		}
		auto *made = new mcam::Discovery(options); // lives until the process ends, like the NDI finder
		made->on_change(phones_changed);
		return made;
	}();
	return *d;
}

obs_source_t *ref_current(McamSource *s)
{
	std::lock_guard<std::mutex> lk(s->lock);
	return s->current ? obs_source_get_ref(s->current) : nullptr;
}

mcam::Availability availability()
{
	mcam::Availability a;
	a.browser = obs_get_source_output_flags("browser_source") != 0;
	a.media = obs_get_source_output_flags("ffmpeg_source") != 0;
	const ntj::ndi::RuntimeInfo ndi = ntj::ndi::runtime_info();
	a.ndi = ndi.state == ntj::ndi::RuntimeState::Ready;
	a.ndi_text = ndi.text;
	return a;
}

// The NDI runtime is loaded when the first phone says that it sends NDI, on the polling thread: loading a DLL can
// take a while and must not hold up OBS's video thread. While it is missing it is looked for again now and then, so
// that installing it is noticed.
void load_ndi_for_phone()
{
	static std::atomic<int64_t> last_try_ms{0};
	const ntj::ndi::RuntimeState state = ntj::ndi::runtime_info().state;
	if (state == ntj::ndi::RuntimeState::NotTried) {
		ntj::ndi::load_runtime();
		return;
	}
	if (state != ntj::ndi::RuntimeState::Missing)
		return;
	const int64_t now = mcam::now_ms();
	int64_t last = last_try_ms;
	if (now - last >= kRuntimeRetryMs && last_try_ms.compare_exchange_strong(last, now))
		ntj::ndi::load_runtime();
}

mcam::FetchResult fetch_and_prepare(const mcam::Settings &settings, const mcam::PhoneAddress &address, const std::atomic<bool> &stop)
{
	mcam::FetchResult r = mcam::fetch_receiver(settings, address, stop);
	if (r.failure == mcam::Failure::None && r.status.live && r.status.protocol == mcam::Protocol::Ndi && !stop)
		load_ndi_for_phone();
	return r;
}

obs_source_t *create_child(const mcam::ChildSpec &spec)
{
	obs_data_t *settings = obs_data_create();
	for (const mcam::Setting &st : spec.settings) {
		switch (st.type) {
		case mcam::Setting::Type::String:
			obs_data_set_string(settings, st.key.c_str(), st.str.c_str());
			break;
		case mcam::Setting::Type::Int:
			obs_data_set_int(settings, st.key.c_str(), st.num);
			break;
		case mcam::Setting::Type::Bool:
			obs_data_set_bool(settings, st.key.c_str(), st.num != 0);
			break;
		}
	}
	obs_source_t *child = obs_source_create_private(spec.source_id.c_str(), "NTJ MCam child", settings);
	obs_data_release(settings);
	return child;
}

void drop_child(McamSource *s, obs_source_t *&slot)
{
	obs_source_t *c;
	{
		std::lock_guard<std::mutex> lk(s->lock);
		c = slot;
		slot = nullptr;
	}
	if (c) {
		obs_source_remove_active_child(s->self, c);
		obs_source_release(c);
	}
}

const char *mcam_get_name(void *)
{
	return text("SourceName", "Bildfunk Phone");
}

void *mcam_create(obs_data_t *settings, obs_source_t *source);
void mcam_update(void *data, obs_data_t *settings);

void *mcam_create(obs_data_t *settings, obs_source_t *source)
{
	auto *s = new McamSource();
	s->self = source;
	s->poller = std::make_unique<mcam::Poller>(fetch_and_prepare, mcam::resolve_ipv4);
	mcam_update(s, settings);
	std::lock_guard<std::mutex> lk(g_sources_lock);
	g_sources.push_back(s);
	return s;
}

void mcam_destroy(void *data)
{
	auto *s = static_cast<McamSource *>(data);
	{
		std::lock_guard<std::mutex> lk(g_sources_lock);
		g_sources.erase(std::remove(g_sources.begin(), g_sources.end(), s), g_sources.end());
	}
	if (!s->poller->stop())
		blog(LOG_WARNING, "[ntj-obs-mcam] the poll thread was still busy and has been let go");
	drop_child(s, s->pending);
	drop_child(s, s->current);
	delete s;
}

void mcam_update(void *data, obs_data_t *settings)
{
	auto *s = static_cast<McamSource *>(data);
	mcam::Settings cfg;
	cfg.srt_port = static_cast<int>(obs_data_get_int(settings, kSrtPort));
	cfg.phone_id = obs_data_get_string(settings, kPhone);
	if (!mcam::valid_phone_id(cfg.phone_id))
		cfg.phone_id.clear();
	const std::string host = obs_data_get_string(settings, kHost);
	if (cfg.phone_id.empty())
		cfg.address = host;
	const std::vector<mcam::FoundPhone> found = discovery().find(cfg.phone_id);
	{
		std::lock_guard<std::mutex> lk(s->lock);
		if (!cfg.phone_id.empty() || host.empty())
			s->typing = false;
		else if (host != s->typed_host)
			s->typing = true;
		s->typed_host = host;
		if (cfg.phone_id != s->phone_id) {
			s->phone_id = cfg.phone_id;
			s->known_address.clear();
			s->known_name.clear();
			if (!cfg.phone_id.empty() && cfg.phone_id == obs_data_get_string(settings, kKnownPhone)) {
				auto last = mcam::parse_address(obs_data_get_string(settings, kKnownAddress));
				if (last && last->is_ip())
					s->known_address = last->authority();
				s->known_name = mcam::display_name(obs_data_get_string(settings, kKnownName));
			}
			if (!found.empty())
				s->known_name = found.front().name;
			if (!cfg.phone_id.empty())
				cfg.address = found.empty() ? s->known_address : found.front().address;
		} else if (!cfg.phone_id.empty()) {
			cfg.address = s->poller->snapshot().settings.address;
		}
	}
	s->poller->set_settings(cfg);
	s->last_step_ms = 0;
}

// On OBS's own thread, when it saves the scenes. The settings object has no lock, so no other thread writes to it.
void mcam_save(void *data, obs_data_t *settings)
{
	auto *s = static_cast<McamSource *>(data);
	std::lock_guard<std::mutex> lk(s->lock);
	if (s->phone_id.empty())
		return;
	obs_data_set_string(settings, kKnownPhone, s->phone_id.c_str());
	obs_data_set_string(settings, kKnownAddress, s->known_address.c_str());
	obs_data_set_string(settings, kKnownName, s->known_name.c_str());
}

void mcam_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, kPhone, "");
	obs_data_set_default_string(settings, kHost, "");
	obs_data_set_default_int(settings, kSrtPort, mcam::kDefaultSrtPort);
}

std::string current_status(McamSource *s)
{
	std::lock_guard<std::mutex> lk(s->lock);
	return mcam::status_with_codec(s->status, s->codec);
}

bool mcam_refresh_clicked(obs_properties_t *props, obs_property_t *, void *data)
{
	auto *s = static_cast<McamSource *>(data);
	obs_property_t *p = obs_properties_get(props, kStatus);
	if (s && p)
		obs_property_set_description(p, current_status(s).c_str());
	return true;
}

// Gives this source the name of the phone in OBS's lists. OBS has every name only once, so one that is
// already used stays with its owner.
bool mcam_use_name_clicked(obs_properties_t *props, obs_property_t *, void *data)
{
	auto *s = static_cast<McamSource *>(data);
	obs_property_t *p = obs_properties_get(props, kStatus);
	if (!s || !p)
		return false;
	std::string name;
	{
		std::lock_guard<std::mutex> lk(s->lock);
		name = s->phone_name;
	}
	if (name.empty()) {
		obs_property_set_description(p, current_status(s).c_str());
		return true;
	}
	if (obs_source_t *owner = obs_get_source_by_name(name.c_str())) {
		if (owner != s->self) {
			std::string taken = "OBS already has something called " + name + ". Give the phone another name in the Bildfunk app.";
			obs_property_set_description(p, taken.c_str());
		}
		obs_source_release(owner);
		return true;
	}
	obs_source_set_name(s->self, name.c_str());
	return true;
}

void window_in_use(McamSource *s)
{
	s->window_until_ms = mcam::now_ms() + kWindowSearchMs;
}

// The address is only asked for when it is typed by hand.
bool mcam_phone_picked(void *data, obs_properties_t *props, obs_property_t *, obs_data_t *settings)
{
	if (auto *s = static_cast<McamSource *>(data)) {
		window_in_use(s);
		discovery().lease(kWindowSearchMs);
	}
	obs_property_t *host = obs_properties_get(props, kHost);
	const bool typed = !mcam::valid_phone_id(obs_data_get_string(settings, kPhone));
	if (!host || obs_property_visible(host) == typed)
		return false;
	obs_property_set_visible(host, typed);
	return true;
}

// "Cam 1 (192.168.1.24)". Two phones can have the same name.
std::string phone_label(const std::string &name, const std::string &address)
{
	const std::string usual = ":" + std::to_string(mcam::kDefaultPhonePort);
	std::string shown = address;
	if (shown.size() > usual.size() && shown.compare(shown.size() - usual.size(), usual.size(), usual) == 0)
		shown.resize(shown.size() - usual.size());
	std::string label = name.empty() ? text("Phone.NoName", "Phone") : name;
	return shown.empty() ? label : label + " (" + shown + ")";
}

// The codecs of the phones whose picture comes now, by the id of the phone.
std::vector<std::pair<std::string, mcam::Codec>> codecs_in_use()
{
	std::vector<std::pair<std::string, mcam::Codec>> out;
	std::lock_guard<std::mutex> reg(g_sources_lock);
	for (McamSource *s : g_sources) {
		std::lock_guard<std::mutex> lk(s->lock);
		if (s->codec != mcam::Codec::None && !s->doctor_status.id.empty())
			out.emplace_back(s->doctor_status.id, s->codec);
	}
	return out;
}

void fill_phone_list(obs_property_t *list, McamSource *s)
{
	obs_property_list_clear(list);
	obs_property_list_add_string(list, text("Phone.Typed", "Type the address by hand"), "");
	if (!s)
		return;
	std::string chosen, label;
	bool answers;
	{
		std::lock_guard<std::mutex> lk(s->lock);
		chosen = s->phone_id;
		label = phone_label(s->known_name, s->known_address);
		answers = s->doctor_reachable;
	}
	// The entries of a list in OBS have no colours, so only the name of the codec is there.
	const auto codecs = codecs_in_use();
	auto with_codec = [&codecs](const std::string &entry, const std::string &id) {
		for (const auto &c : codecs) {
			if (c.first == id)
				return entry + ", " + mcam::codec_name(c.second);
		}
		return entry;
	};
	for (const mcam::FoundPhone &p : discovery().phones()) {
		obs_property_list_add_string(list, with_codec(phone_label(p.name, p.address), p.id).c_str(), p.id.c_str());
		if (p.id == chosen)
			chosen.clear();
	}
	if (!chosen.empty()) {
		if (!answers)
			label += std::string(" ") + text("Phone.NotFound", "(not found now)");
		obs_property_list_add_string(list, with_codec(label, chosen).c_str(), chosen.c_str());
	}
	s->typing = false; // the window is drawn now, so nothing is missing in it
	window_in_use(s);
}

void add_phone_list(obs_properties_t *props, McamSource *s)
{
	obs_property_t *list = obs_properties_add_list(props, kPhone, text("Phone", "Phone"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	fill_phone_list(list, s);
	if (!s)
		return;
	obs_property_set_modified_callback2(list, mcam_phone_picked, s);
	discovery().lease(kWindowSearchMs);
}

bool mcam_search_clicked(obs_properties_t *props, obs_property_t *, void *data)
{
	discovery().search_again(kWindowSearchMs);
	auto *s = static_cast<McamSource *>(data);
	obs_property_t *list = obs_properties_get(props, kPhone);
	if (!s || !list)
		return false;
	fill_phone_list(list, s); // what came while an address was typed was not shown yet
	return true;
}

obs_properties_t *mcam_properties(void *data)
{
	auto *s = static_cast<McamSource *>(data);
	obs_properties_t *props = obs_properties_create();

	add_phone_list(props, s);
	obs_properties_add_button2(props, kSearch, text("Search", "Search again"), mcam_search_clicked, s);
	obs_property_t *host = obs_properties_add_text(props, kHost, text("Host", "Phone address (port 8080)"), OBS_TEXT_DEFAULT);
	if (s) {
		std::lock_guard<std::mutex> lk(s->lock);
		obs_property_set_visible(host, s->phone_id.empty());
	}
	obs_property_set_long_description(host, text("Host.Hint", "The Bildfunk app on the phone shows it at the top left, for example 192.168.1.24. An IP address or a name. Port 8080 is added by itself; type :port only if it is another one. A name is turned into an IPv4 address."));
	obs_properties_add_int(props, kSrtPort, text("SrtPort", "SRT port on this PC (for SRT only)"), 1, 65535, 1);

	// The label of an info text is its description, so the status goes there.
	std::string status = s ? current_status(s) : std::string();
	obs_properties_add_text(props, kStatus, status.c_str(), OBS_TEXT_INFO);
	obs_properties_add_button2(props, kRefresh, text("Refresh", "Refresh status"), mcam_refresh_clicked, s);
	obs_properties_add_button2(props, kUseName, text("UseName", "Name this source after the phone"), mcam_use_name_clicked, s);
	return props;
}

// The phone answers over HTTP, but its NDI picture does not come, or has stopped: another part of the network can
// block NDI alone, and the phone's own NDI can run out of time. Judged by the camera's picture now, not by the size
// it remembers.
std::string ndi_problem(McamSource *s, const mcam::Decision &d, int64_t now)
{
	obs_source_t *child = s->pending ? s->pending : s->current;
	if (!d.child || d.child->protocol != mcam::Protocol::Ndi || !child) {
		s->ndi_dark_since_ms = 0;
		return std::string();
	}
	const ntj::ndi::CameraStats st = ntj::ndi::camera_stats(child);
	if (st.width > 0) {
		s->ndi_dark_since_ms = 0;
		return std::string();
	}
	if (!s->ndi_dark_since_ms)
		s->ndi_dark_since_ms = now;
	if (now - s->ndi_dark_since_ms < kNdiDarkMs)
		return std::string();
	if (st.received > 0)
		return ". The picture has stopped: " + st.text +
		       " Look at the phone and its network cable. Before version 0.1.5 of the app, compressed NDI stops after "
		       "5 minutes: update the app, or close it completely and open it again.";
	return std::string(". No picture comes. ") + kAllowNetwork +
	       " and use the same network for the phone and this computer, or choose WebRTC or SRT on the phone.";
}

void set_preview_scene(obs_source_t *scene)
{
	obs_weak_source_t *fresh = scene ? obs_source_get_weak_source(scene) : nullptr;
	obs_weak_source_t *old;
	{
		std::lock_guard<std::mutex> lk(g_preview_lock);
		old = g_preview_scene;
		g_preview_scene = fresh;
	}
	obs_weak_source_release(old);
}

struct Search {
	obs_source_t *wanted;
	bool found;
};

// Visible items only, also inside groups and scenes in the scene. Not obs_source_enum_active_tree: OBS brings its list
// of active items up to date only while the scene gives sound, so an item hidden in the preview would stay in it.
bool search_item(obs_scene_t *, obs_sceneitem_t *item, void *param)
{
	auto *search = static_cast<Search *>(param);
	if (!obs_sceneitem_visible(item))
		return true;
	obs_source_t *source = obs_sceneitem_get_source(item);
	if (source == search->wanted)
		search->found = true;
	else if (obs_sceneitem_is_group(item))
		obs_sceneitem_group_enum_items(item, search_item, param);
	else if (obs_scene_t *inner = obs_scene_from_source(source))
		obs_scene_enum_items(inner, search_item, param);
	return !search->found;
}

bool in_preview_scene(obs_source_t *source)
{
	obs_source_t *scene;
	{
		std::lock_guard<std::mutex> lk(g_preview_lock);
		scene = g_preview_scene ? obs_weak_source_get_source(g_preview_scene) : nullptr;
	}
	if (!scene)
		return false;
	Search search = {source, false};
	obs_scene_enum_items(obs_scene_from_source(scene), search_item, &search);
	obs_source_release(scene);
	return search.found;
}

// "Showing" alone is not PREVIEW: the multiview, an open settings window and a recording of the source (NTJ ISO
// recorder) show it too.
mcam::Tally tally_of(obs_source_t *source)
{
	if (obs_source_active(source))
		return mcam::Tally::Program;
	return obs_source_showing(source) && in_preview_scene(source) ? mcam::Tally::Preview : mcam::Tally::Off;
}

// Two sources can show the same phone. Each tells it the highest of both, or the phone would hear "on air" and "off"
// in turn. The others are looked at now, not as they were at their last step: a cut from one to the other is no "off".
void update_tally(McamSource *s, const mcam::Snapshot &snap)
{
	auto phone = mcam::parse_address(snap.settings.address);
	// A chosen phone counts only once it has answered there: the address may belong to another phone by now, which must
	// not hear that it is on air.
	const bool confirmed = snap.settings.phone_id.empty() || snap.obs.last_ok;
	if (!confirmed)
		phone.reset();
	if (phone && !phone->is_ip() && !snap.obs.resolved_ip.empty())
		phone->host = snap.obs.resolved_ip; // one source may have the phone's name and the other its address
	std::vector<obs_source_t *> others;
	{
		std::lock_guard<std::mutex> lk(g_sources_lock);
		s->phone_key = phone ? phone->authority() : std::string();
		for (const McamSource *o : g_sources) {
			if (o == s || s->phone_key.empty() || o->phone_key != s->phone_key)
				continue;
			if (obs_source_t *ref = obs_source_get_ref(o->self))
				others.push_back(ref);
		}
	}
	mcam::Tally highest = tally_of(s->self);
	for (obs_source_t *o : others) {
		highest = std::max(highest, tally_of(o));
		obs_source_release(o);
	}
	s->poller->set_tally(confirmed ? highest : mcam::Tally::Off);
	// NDI tells the phone by itself, from the camera inside this source; it must not say something else.
	for (obs_source_t *child : {s->current, s->pending}) {
		if (child)
			ntj::ndi::camera_set_preview(child, highest != mcam::Tally::Off);
	}
}

// The chosen phone does not answer where it was: tries the addresses where the search has heard it, and the one where
// it answered last. Only memory is read here, the search has its own thread.
void follow_phone(McamSource *s, mcam::Snapshot &snap, int64_t now)
{
	if (snap.obs.last_ok)
		s->turn.answered();
	if (!mcam::must_search(snap.settings, snap.obs, now))
		return;
	discovery().lease(kSourceSearchMs, snap.settings.phone_id);
	if (s->moved_ms && now - s->moved_ms < kMoveIntervalMs)
		return;
	std::vector<std::string> heard;
	for (const mcam::FoundPhone &p : discovery().find(snap.settings.phone_id))
		heard.push_back(p.address);
	std::string last_good;
	{
		std::lock_guard<std::mutex> lk(s->lock);
		if (s->phone_id != snap.settings.phone_id)
			return; // another one was chosen just now
		last_good = s->known_address;
	}
	const std::string address = s->turn.next(heard, last_good, snap.settings.address);
	if (address.empty())
		return;
	s->moved_ms = now;
	snap.settings.address = address;
	s->poller->set_settings(snap.settings);
	snap = s->poller->snapshot();
}

// macOS says nothing to a program that may not use the local network, it only lets nothing out.
std::string search_problem(const mcam::Snapshot &snap, const mcam::Decision &d)
{
#ifdef __APPLE__
	const bool searches = !snap.settings.phone_id.empty() || snap.settings.address.empty();
	if (searches && !d.child && !snap.obs.last_ok && discovery().running() && discovery().refused())
		return ". Allow OBS in System Settings under Privacy & Security, Local Network.";
#else
	(void)snap;
	(void)d;
#endif
	return std::string();
}

// OBS's Browser Source starts its browser in the thread that makes the first one. On macOS that has to be OBS's main thread, or no
// page is ever loaded; this source makes its browser in the video thread. So the browser is started first, as OBS does it for its
// own windows with web pages. True when a Browser Source can be made now.
bool browser_started()
{
#ifdef __APPLE__
	enum { No, Asked, Yes };
	static std::atomic<int> state{No};
	int expected = No;
	if (state.compare_exchange_strong(expected, Asked)) {
		obs_queue_task(
			OBS_TASK_UI,
			[](void *) {
				obs_module_t *module = obs_get_module("obs-browser");
				void *lib = module ? obs_get_module_lib(module) : nullptr;
				auto start = lib ? reinterpret_cast<void (*)()>(os_dlsym(lib, "obs_browser_initialize")) : nullptr;
				if (start)
					start(); // does nothing when it runs already
				else
					blog(LOG_WARNING, "[ntj-obs-mcam] cannot start OBS's browser; WebRTC may show no picture");
				state = Yes;
			},
			nullptr, false);
	}
	return state == Yes;
#else
	return true;
#endif
}

void mcam_tick(void *data, float)
{
	auto *s = static_cast<McamSource *>(data);
	int64_t now = mcam::now_ms();
	if (s->last_step_ms && now - s->last_step_ms < kStepIntervalMs)
		return;
	s->last_step_ms = now;

	mcam::Snapshot snap = s->poller->snapshot();
	follow_phone(s, snap, now);
	{
		std::lock_guard<std::mutex> lk(s->lock);
		if (!s->phone_id.empty() && s->phone_id == snap.settings.phone_id) {
			if (snap.obs.last_ok)
				s->known_address = snap.settings.address;
			if (snap.obs.last_ok && !snap.obs.last_ok->name.empty())
				s->known_name = snap.obs.last_ok->name;
			snap.settings.phone_name = s->known_name;
		}
	}
	update_tally(s, snap);
	mcam::Decision d = mcam::decide(snap.settings, snap.obs, now, availability());
	std::string status = d.phone_name.empty() ? d.status : d.phone_name + ": " + d.status;
	const std::string problem = ndi_problem(s, d, now) + search_problem(snap, d);
	status += problem;
	const mcam::Codec codec = problem.empty() ? d.codec : mcam::Codec::None; // no picture comes, so none is in use
	bool codec_changed;
	{
		std::lock_guard<std::mutex> lk(s->lock);
		s->status = status;
		s->phone_name = d.phone_name;
		codec_changed = s->codec != codec;
		s->codec = codec;
		s->hint_width = d.width;
		s->hint_height = d.height;
		s->doctor_configured = !snap.settings.address.empty() || !snap.settings.phone_id.empty();
		s->doctor_reachable = snap.obs.last_ok && now - snap.obs.last_ok_ms < mcam::kGoneAfterMs;
		// empty after another address was typed: the old phone's figures are not those of the new one
		s->doctor_status = snap.obs.last_ok ? *snap.obs.last_ok : mcam::PhoneStatus();
	}
	if (codec_changed)
		phones_changed(); // an open window must not go on showing the old one
	if (codec != mcam::Codec::None)
		status += std::string(", ") + mcam::codec_name(codec);
	if (status != s->logged_status) {
		s->logged_status = status;
		blog(LOG_INFO, "[ntj-obs-mcam] '%s': %s%s%s", obs_source_get_name(s->self), status.c_str(),
		     snap.last_error.empty() ? "" : " - ", snap.last_error.c_str());
	}

	bool pending_ready = false;
	if (s->pending && s->switcher.pending()) {
		pending_ready = mcam::child_ready(s->switcher.pending()->protocol, static_cast<int>(obs_source_get_width(s->pending)),
						  static_cast<int>(obs_source_get_height(s->pending)),
						  now - s->switcher.pending_since());
	}

	if (d.child && d.child->protocol == mcam::Protocol::WebRtc && !browser_started())
		return; // what is shown now stays until then

	mcam::SwitchOps ops = s->switcher.tick(d.child, now, pending_ready);

	if (ops.drop_pending)
		drop_child(s, s->pending);
	if (ops.drop_current)
		drop_child(s, s->current);
	if (ops.create) {
		obs_source_t *child = create_child(ops.spec);
		if (!child) {
			blog(LOG_WARNING, "[ntj-obs-mcam] cannot create source '%s'", ops.spec.source_id.c_str());
			s->switcher.creation_failed(now);
		} else if (!obs_source_add_active_child(s->self, child)) {
			obs_source_release(child);
			s->switcher.creation_failed(now);
		} else {
			std::lock_guard<std::mutex> lk(s->lock);
			s->pending = child;
		}
	}
	if (ops.promote && s->pending) {
		obs_source_t *old;
		{
			std::lock_guard<std::mutex> lk(s->lock);
			old = s->current;
			s->current = s->pending;
			s->pending = nullptr;
		}
		if (old) {
			obs_source_remove_active_child(s->self, old);
			obs_source_release(old);
		}
	}
}

void mcam_render(void *data, gs_effect_t *)
{
	auto *s = static_cast<McamSource *>(data);
	obs_source_t *c = ref_current(s);
	if (!c)
		return;
	obs_source_video_render(c);
	obs_source_release(c);
}

uint32_t mcam_size(McamSource *s, bool width)
{
	obs_source_t *c = ref_current(s);
	uint32_t v = 0;
	if (c) {
		v = width ? obs_source_get_width(c) : obs_source_get_height(c);
		obs_source_release(c);
	}
	if (v == 0) {
		std::lock_guard<std::mutex> lk(s->lock);
		int hint = width ? s->hint_width : s->hint_height;
		v = hint > 0 ? static_cast<uint32_t>(hint) : (width ? kFallbackWidth : kFallbackHeight);
	}
	return v;
}

uint32_t mcam_width(void *data)
{
	return mcam_size(static_cast<McamSource *>(data), true);
}

uint32_t mcam_height(void *data)
{
	return mcam_size(static_cast<McamSource *>(data), false);
}

void mcam_enum_active_sources(void *data, obs_source_enum_proc_t cb, void *param)
{
	auto *s = static_cast<McamSource *>(data);
	obs_source_t *kids[2];
	{
		std::lock_guard<std::mutex> lk(s->lock);
		kids[0] = s->current ? obs_source_get_ref(s->current) : nullptr;
		kids[1] = s->pending ? obs_source_get_ref(s->pending) : nullptr;
	}
	for (obs_source_t *k : kids) {
		if (!k)
			continue;
		cb(s->self, k, param);
		obs_source_release(k);
	}
}

bool mcam_audio_render(void *data, uint64_t *ts_out, struct obs_source_audio_mix *audio, uint32_t mixers,
		       size_t channels, size_t)
{
	auto *s = static_cast<McamSource *>(data);
	obs_source_t *c = ref_current(s);
	if (!c)
		return false;

	bool ok = false;
	if (!obs_source_audio_pending(c)) {
		uint64_t ts = obs_source_get_audio_timestamp(c);
		if (ts) {
			struct obs_source_audio_mix child_audio;
			obs_source_get_audio_mix(c, &child_audio);
			for (size_t mix = 0; mix < MAX_AUDIO_MIXES; mix++) {
				if ((mixers & (1u << mix)) == 0)
					continue;
				for (size_t ch = 0; ch < channels; ch++) {
					std::memcpy(audio->output[mix].data[ch], child_audio.output[mix].data[ch],
						    AUDIO_OUTPUT_FRAMES * sizeof(float));
				}
			}
			*ts_out = ts;
			ok = true;
		}
	}
	obs_source_release(c);
	return ok;
}

} // namespace

namespace mcam {

std::vector<DoctorPhone> doctor_phones()
{
	std::vector<DoctorPhone> out;
	std::lock_guard<std::mutex> reg(g_sources_lock);
	for (McamSource *s : g_sources) {
		std::lock_guard<std::mutex> lk(s->lock);
		DoctorPhone p;
		p.configured = s->doctor_configured;
		p.reachable = s->doctor_reachable;
		p.live = s->doctor_status.live;
		p.name = s->phone_name;
		p.protocol = s->doctor_status.protocol;
		p.width = s->doctor_status.width;
		p.height = s->doctor_status.height;
		p.fps = s->doctor_status.fps;
		p.codec = s->doctor_status.codec;
		p.shown_codec = s->codec;
		out.push_back(std::move(p));
	}
	return out;
}

} // namespace mcam

void mcam_stop_discovery()
{
	if (!discovery().stop())
		blog(LOG_WARNING, "[ntj-obs-mcam] the search for phones was still busy and has been let go");
}

// On OBS's user interface thread.
void mcam_frontend_event(enum obs_frontend_event event)
{
	switch (event) {
	case OBS_FRONTEND_EVENT_STUDIO_MODE_ENABLED:
	case OBS_FRONTEND_EVENT_STUDIO_MODE_DISABLED:
	case OBS_FRONTEND_EVENT_PREVIEW_SCENE_CHANGED:
	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED:
	case OBS_FRONTEND_EVENT_FINISHED_LOADING: {
		obs_source_t *scene = obs_frontend_preview_program_mode_active() ? obs_frontend_get_current_preview_scene() : nullptr;
		set_preview_scene(scene);
		obs_source_release(scene);
		break;
	}
	case OBS_FRONTEND_EVENT_EXIT:
		mcam_stop_discovery();
		set_preview_scene(nullptr);
		break;
	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP:
		set_preview_scene(nullptr);
		break;
	default:
		break;
	}
}

void register_mcam_source()
{
	struct obs_source_info info = {};
	info.id = kSourceId;
	info.type = OBS_SOURCE_TYPE_INPUT;
	// libobs does not allow OBS_SOURCE_AUDIO together with OBS_SOURCE_COMPOSITE. The audio of the
	// child still reaches the mix through audio_render, like the audio of a scene.
	info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_COMPOSITE | OBS_SOURCE_DO_NOT_DUPLICATE;
	info.icon_type = OBS_ICON_TYPE_CAMERA;
	info.get_name = mcam_get_name;
	info.create = mcam_create;
	info.destroy = mcam_destroy;
	info.update = mcam_update;
	info.save = mcam_save;
	info.get_defaults = mcam_defaults;
	info.get_properties = mcam_properties;
	info.video_tick = mcam_tick;
	info.video_render = mcam_render;
	info.get_width = mcam_width;
	info.get_height = mcam_height;
	info.enum_active_sources = mcam_enum_active_sources;
	info.audio_render = mcam_audio_render;
	obs_register_source(&info);
}
