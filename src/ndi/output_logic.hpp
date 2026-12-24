// The decisions of the NDI output: when to attach to OBS, which divisor, how much network it takes, what the
// window says, how a name is cleaned. No libobs and no NDI in here, so that the unit tests run without them.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace ntj::ndi {

// What the user chooses. The defaults are what a new profile starts with.
struct OutputSettings {
	bool enabled = false;       // sending is on
	bool start_with_obs = false; // turn it on when OBS starts
	std::string name = "OBS";    // the NDI name, see clean_ndi_name()
	int fps = 30;                // 30 or 60
	bool half_size = false;      // 1280x720 instead of OBS's own size
	bool boost_20db = false;     // sound "+20 dB" instead of "as in OBS"
};

constexpr size_t kMaxNameChars = 40;
constexpr char kDefaultName[] = "OBS";

// The NDI name as it is sent: invalid UTF-8, control characters and the characters / \ : * ? " < > | ( ) are
// dropped, spaces are squeezed and trimmed, at most kMaxNameChars characters, and "OBS" when nothing is left.
std::string clean_ndi_name(const std::string &in);
// fps is 30 or 60, the name is clean.
OutputSettings sanitize(OutputSettings s);

enum class PixelFormat { Nv12, I420, Bgra, Unsupported };
// "NV12", "I420", "BGRA"; the other formats of OBS by their name in OBS's own list, "" when unknown.
const char *pixel_format_name(PixelFormat f);

// OBS makes one picture per frame of its own rate. Every divisor-th one goes to NDI: 60 fps on a 60 fps OBS is 1,
// 30 on a 60 fps OBS is 2. Never below 1, so a slow OBS cannot be asked for more than it has.
uint32_t frame_divisor(uint32_t obs_fps_num, uint32_t obs_fps_den, int wanted_fps);
// The rate the pictures really come at: OBS's rate divided by the divisor, as a fraction for NDI.
struct Rate {
	uint32_t num = 30, den = 1;
	double fps() const { return den ? static_cast<double>(num) / den : 0.0; }
};
Rate send_rate(uint32_t obs_fps_num, uint32_t obs_fps_den, uint32_t divisor);

struct Size {
	uint32_t w = 0, h = 0;
	bool operator==(const Size &o) const { return w == o.w && h == o.h; }
};
// The size that goes out: OBS's own, or 720 lines at the same shape (even sizes) when half_size is on and OBS has
// more than that.
Size send_size(uint32_t obs_w, uint32_t obs_h, bool half_size);

// The pictures are kept without padding: every row is exactly as long as the picture is wide. This is where each
// plane lies in such a buffer.
struct PlaneLayout {
	int planes = 0;
	size_t row_bytes[3] = {0, 0, 0};
	uint32_t rows[3] = {0, 0, 0};
	size_t offset[3] = {0, 0, 0};
	size_t total = 0;
};
PlaneLayout plane_layout(PixelFormat f, uint32_t w, uint32_t h);

// Network load for all receivers together in kbit/s, from what was measured with one receiver: 1080p60 137 Mbps,
// 1080p30 113, 720p60 103, 720p30 75. Other sizes and rates are in proportion to those.
uint32_t network_kbps(uint32_t w, uint32_t h, double fps, int receivers);

// OBS hands over a block of sound later than a picture of the same time by what it has collected as audio buffering
// (up to 960 ms). audio_lag_ns and video_lag_ns are how long ago, on arrival, the time stamp of a sound block and of a
// picture was (averages). Returns by how many ms the sound lags the picture in the NDI output, in steps of 10, or 0
// when that is below kSoundBehindMs (the normal gap of one block of sound and the jitter of the measurement).
constexpr int kSoundBehindMs = 60;
int sound_behind_ms(int64_t audio_lag_ns, int64_t video_lag_ns);

// The sound factor: +20 dB is a factor 10.
float audio_gain(bool boost_20db);

// ------------------------------------------------------------ when to attach

// A receiver that has gone is waited for this long before the callbacks are taken off OBS again, so that a
// reconnecting receiver finds everything as it was.
constexpr int64_t kIdleDetachMs = 10000;

enum class Action { None, Attach, Detach };

struct Situation {
	bool enabled = false;
	bool sender_ready = false;   // the NDI source exists
	bool blocked = false;        // OBS is changing its profile or scene collection
	bool attached = false;       // the callbacks are on OBS now
	bool format_ok = true;       // OBS's colour format can be sent
	bool config_changed = false; // attached with other settings (rate, size) than the ones now wanted
	int receivers = 0;
	int64_t ms_without_receiver = 0; // since the last time somebody watched
};
Action decide_action(const Situation &s);

// ------------------------------------------------------------ the texts

enum class RuntimeKind { Ready, Missing, TooOld, CannotLoad, Unknown };
enum class Tone { Normal, Warning, Bad };

struct StateInput {
	bool enabled = false;
	RuntimeKind runtime = RuntimeKind::Unknown;
	std::string runtime_text;     // from the runtime's loader, "" when everything is fine
	bool advise_update = false;   // the runtime works but is older than 6.4
	bool starting = false;        // the NDI source is being made
	bool failed = false;          // the NDI source could not be made; it is tried again by itself
	bool format_ok = true;
	std::string format_name;      // OBS's colour format when it cannot be sent
	bool sending = false;         // the callbacks are on OBS
	int receivers = 0;
	Size size;                    // what goes out
	double fps = 0;               // what goes out
	uint64_t dropped = 0;         // pictures that NDI did not manage
	bool full_range = false;      // OBS is set to full colour range
	int sound_behind_ms = 0;      // see sound_behind_ms(): 0 = in step
};

struct StateText {
	std::string headline;
	Tone tone = Tone::Normal;
	std::vector<std::string> notes; // always the cable and the video-lock notes, more when they apply
	bool runtime_link = false;      // show the link to the runtime
};
StateText build_state_text(const StateInput &in);

// "1080p30", "720p60": the picture's height and its rate rounded to whole pictures.
std::string resolution_label(uint32_t h, double fps);
// "Sending 1080p30, about 113 Mbps for each receiver"
std::string sending_text(Size size, double fps);

} // namespace ntj::ndi
