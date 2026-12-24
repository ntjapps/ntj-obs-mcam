#include "output_logic.hpp"

#include <algorithm>
#include <cmath>

namespace ntj::ndi {

namespace {

// Length of the valid UTF-8 sequence at s[i], 0 when there is none (overlong forms, surrogates and values above
// U+10FFFF count as invalid).
size_t seq_len(const std::string &s, size_t i)
{
	const unsigned char c = static_cast<unsigned char>(s[i]);
	size_t n;
	uint32_t cp;
	if (c < 0x80)
		return 1;
	if (c >= 0xC2 && c <= 0xDF) {
		n = 2;
		cp = c & 0x1F;
	} else if (c >= 0xE0 && c <= 0xEF) {
		n = 3;
		cp = c & 0x0F;
	} else if (c >= 0xF0 && c <= 0xF4) {
		n = 4;
		cp = c & 0x07;
	} else {
		return 0;
	}
	if (i + n > s.size())
		return 0;
	for (size_t k = 1; k < n; k++) {
		const unsigned char d = static_cast<unsigned char>(s[i + k]);
		if ((d & 0xC0) != 0x80)
			return 0;
		cp = (cp << 6) | (d & 0x3F);
	}
	if ((n == 3 && cp < 0x800) || (n == 4 && cp < 0x10000) || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
		return 0;
	return n;
}

bool is_forbidden(char c)
{
	switch (c) {
	case '/':
	case '\\':
	case ':':
	case '*':
	case '?':
	case '"':
	case '<':
	case '>':
	case '|':
	case '(':
	case ')':
		return true;
	default:
		return false;
	}
}

} // namespace

std::string clean_ndi_name(const std::string &in)
{
	std::string out;
	size_t chars = 0;
	bool space = true; // swallows leading spaces
	for (size_t i = 0; i < in.size() && chars < kMaxNameChars;) {
		const size_t n = seq_len(in, i);
		if (n == 0) {
			i++;
			continue;
		}
		if (n == 1) {
			const unsigned char u = static_cast<unsigned char>(in[i]);
			const char c = in[i];
			i++;
			if (u < 0x20 || u == 0x7F || is_forbidden(c))
				continue;
			if (c == ' ') {
				if (!space) {
					out += ' ';
					chars++;
				}
				space = true;
				continue;
			}
			space = false;
			out += c;
			chars++;
			continue;
		}
		// U+00A0 and the other no-break or invisible spaces are not worth a special case; U+0085 is a control.
		if (n == 2 && static_cast<unsigned char>(in[i]) == 0xC2 && static_cast<unsigned char>(in[i + 1]) < 0xA0) {
			i += n;
			continue;
		}
		out.append(in, i, n);
		i += n;
		chars++;
		space = false;
	}
	while (!out.empty() && out.back() == ' ')
		out.pop_back();
	return out.empty() ? std::string(kDefaultName) : out;
}

OutputSettings sanitize(OutputSettings s)
{
	s.fps = s.fps >= 45 ? 60 : 30;
	s.name = clean_ndi_name(s.name);
	return s;
}

const char *pixel_format_name(PixelFormat f)
{
	switch (f) {
	case PixelFormat::Nv12:
		return "NV12";
	case PixelFormat::I420:
		return "I420";
	case PixelFormat::Bgra:
		return "BGRA";
	default:
		return "";
	}
}

uint32_t frame_divisor(uint32_t obs_fps_num, uint32_t obs_fps_den, int wanted_fps)
{
	if (obs_fps_den == 0 || obs_fps_num == 0 || wanted_fps <= 0)
		return 1;
	const double ratio = (static_cast<double>(obs_fps_num) / obs_fps_den) / wanted_fps;
	const double d = std::floor(ratio + 0.5);
	return d < 1.0 ? 1u : static_cast<uint32_t>(d);
}

Rate send_rate(uint32_t obs_fps_num, uint32_t obs_fps_den, uint32_t divisor)
{
	Rate r;
	if (obs_fps_num == 0 || obs_fps_den == 0) {
		r.num = 30;
		r.den = 1;
		return r;
	}
	if (divisor == 0)
		divisor = 1;
	uint64_t den = static_cast<uint64_t>(obs_fps_den) * divisor;
	r.num = obs_fps_num;
	r.den = den > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(den);
	return r;
}

Size send_size(uint32_t obs_w, uint32_t obs_h, bool half_size)
{
	if (!half_size || obs_h <= 720 || obs_w == 0)
		return {obs_w, obs_h};
	uint64_t w = (static_cast<uint64_t>(obs_w) * 720 + obs_h / 2) / obs_h;
	w = (w + 1) & ~static_cast<uint64_t>(1);
	if (w < 2)
		w = 2;
	return {static_cast<uint32_t>(w), 720};
}

PlaneLayout plane_layout(PixelFormat f, uint32_t w, uint32_t h)
{
	PlaneLayout l;
	const uint32_t cw = (w + 1) / 2, ch = (h + 1) / 2;
	switch (f) {
	case PixelFormat::Nv12:
		l.planes = 2;
		l.row_bytes[0] = w;
		l.rows[0] = h;
		l.row_bytes[1] = static_cast<size_t>(cw) * 2;
		l.rows[1] = ch;
		break;
	case PixelFormat::I420:
		l.planes = 3;
		l.row_bytes[0] = w;
		l.rows[0] = h;
		l.row_bytes[1] = l.row_bytes[2] = cw;
		l.rows[1] = l.rows[2] = ch;
		break;
	case PixelFormat::Bgra:
		l.planes = 1;
		l.row_bytes[0] = static_cast<size_t>(w) * 4;
		l.rows[0] = h;
		break;
	default:
		return l;
	}
	size_t at = 0;
	for (int i = 0; i < l.planes; i++) {
		l.offset[i] = at;
		at += l.row_bytes[i] * l.rows[i];
	}
	l.total = at;
	return l;
}

uint32_t network_kbps(uint32_t w, uint32_t h, double fps, int receivers)
{
	if (receivers <= 0 || w == 0 || h == 0 || !(fps > 0))
		return 0;
	// kbit/s for one receiver, measured: {30 fps, 60 fps}
	static const double k720[2] = {75000, 103000};
	static const double k1080[2] = {113000, 137000};
	auto at_rate = [fps](const double (&k)[2]) {
		if (fps >= 30)
			return k[0] + (k[1] - k[0]) * (fps - 30) / 30;
		return k[0] * fps / 30;
	};
	constexpr double px720 = 1280.0 * 720, px1080 = 1920.0 * 1080;
	const double px = static_cast<double>(w) * h;
	const double v720 = at_rate(k720), v1080 = at_rate(k1080);
	double one;
	if (px <= px720)
		one = v720 * std::max(px / px720, 0.1);
	else if (px >= px1080)
		one = v1080 * (px / px1080);
	else
		one = v720 + (v1080 - v720) * (px - px720) / (px1080 - px720);
	const double total = std::max(one, 0.0) * receivers;
	return total > 4e9 ? 4000000000u : static_cast<uint32_t>(total + 0.5);
}

int sound_behind_ms(int64_t audio_lag_ns, int64_t video_lag_ns)
{
	const int64_t ms = (audio_lag_ns - video_lag_ns) / 1000000;
	if (ms < kSoundBehindMs)
		return 0;
	return static_cast<int>(std::min<int64_t>((ms + 5) / 10 * 10, 5000));
}

float audio_gain(bool boost_20db)
{
	return boost_20db ? 10.0f : 1.0f;
}

Action decide_action(const Situation &s)
{
	if (!s.enabled || !s.sender_ready || s.blocked)
		return s.attached ? Action::Detach : Action::None;
	if (!s.attached)
		return s.receivers > 0 && s.format_ok ? Action::Attach : Action::None;
	if (s.config_changed)
		return Action::Detach;
	if (s.receivers > 0)
		return Action::None;
	return s.ms_without_receiver >= kIdleDetachMs ? Action::Detach : Action::None;
}

// ------------------------------------------------------------ texts

std::string resolution_label(uint32_t h, double fps)
{
	return std::to_string(h) + "p" + std::to_string(static_cast<long>(std::lround(fps)));
}

namespace {
std::string mbps(uint32_t kbps)
{
	return std::to_string((kbps + 500) / 1000) + " Mbps";
}
} // namespace

std::string sending_text(Size size, double fps)
{
	// No receiver count: NDI's count differs by platform (a Windows receiver shows up as two connections).
	return "Sending " + resolution_label(size.h, fps) + ", about " + mbps(network_kbps(size.w, size.h, fps, 1)) +
	       " for each receiver";
}

StateText build_state_text(const StateInput &in)
{
	StateText t;
	const bool runtime_bad = in.runtime == RuntimeKind::Missing || in.runtime == RuntimeKind::TooOld ||
				 in.runtime == RuntimeKind::CannotLoad;
	std::string runtime_line;
	if (runtime_bad) {
		runtime_line = in.runtime_text;
		if (runtime_line.empty()) {
			runtime_line = in.runtime == RuntimeKind::Missing
					       ? "The NDI runtime is not installed. Install it, then restart OBS."
				       : in.runtime == RuntimeKind::TooOld
					       ? "The installed NDI runtime is too old. Version 6 or newer is needed."
					       : "The NDI runtime is installed but cannot be loaded on this PC.";
		}
		t.runtime_link = true;
	}

	if (!in.enabled) {
		t.headline = "Off. Nothing is sent and OBS is not slowed down.";
		if (runtime_bad)
			t.notes.push_back(runtime_line);
	} else if (runtime_bad) {
		t.headline = runtime_line;
		t.tone = Tone::Bad;
	} else if (in.failed) {
		t.headline = "The NDI source could not be started. Trying again.";
		t.tone = Tone::Bad;
	} else if (in.starting) {
		t.headline = "Starting, one moment";
	} else if (!in.format_ok) {
		t.headline = "Set Color Format to NV12 in OBS under Settings, Advanced.";
		if (!in.format_name.empty())
			t.headline += " The current format (" + in.format_name + ") cannot be sent.";
		t.tone = Tone::Bad;
	} else if (in.sending && in.receivers > 0) {
		t.headline = sending_text(in.size, in.fps);
	} else {
		t.headline = "Ready, nobody is watching";
	}

	if (in.enabled && !runtime_bad && in.format_ok && in.receivers <= 0 && in.size.w > 0)
		t.notes.push_back("Each receiver takes about " + mbps(network_kbps(in.size.w, in.size.h, in.fps, 1)) +
				  " at " + resolution_label(in.size.h, in.fps) + ".");

	t.notes.push_back("Full NDI needs a network cable: gigabit ports and cables all the way to the receiver. "
			  "Wi-Fi is too slow for it.");
	t.notes.push_back("OBS locks its video settings (size, frame rate, colour format) while it sends. They unlock "
			  "again a few seconds after the last receiver has gone.");
	if (in.enabled && in.dropped > 0 && !runtime_bad)
		t.notes.push_back("This PC was too busy for " + std::to_string(in.dropped) +
				  (in.dropped == 1 ? " picture" : " pictures") +
				  ". They were left out of the NDI picture only: the stream and the recording are not affected.");
	if (in.enabled && in.sound_behind_ms > 0 && in.sending && !runtime_bad && !in.failed)
		t.notes.push_back("In the NDI picture the sound is about " + std::to_string(in.sound_behind_ms) +
				  " ms behind the picture, because OBS holds sound back after a source delivered it late. "
				  "The stream and the recording are in step. Restarting OBS clears it.");
	if (in.enabled && in.full_range && !runtime_bad)
		t.notes.push_back("OBS uses the full colour range, but NDI receivers expect the limited one, so colours "
				  "may look off. Set Color Range to Limited in OBS under Settings, Advanced.");
	if (in.advise_update && !runtime_bad) {
		t.notes.push_back("The NDI runtime is older than 6.4. Please update it: with older ones, closing a sender "
				  "can hang.");
		t.runtime_link = true;
	}
	return t;
}

} // namespace ntj::ndi
