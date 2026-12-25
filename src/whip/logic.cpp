#include "logic.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace ntj::whip {

namespace {

std::string trim(const std::string &s)
{
	size_t b = 0, e = s.size();
	while (b < e && static_cast<unsigned char>(s[b]) <= ' ')
		b++;
	while (e > b && static_cast<unsigned char>(s[e - 1]) <= ' ')
		e--;
	return s.substr(b, e - b);
}

std::string lower(std::string s)
{
	for (char &c : s)
		if (c >= 'A' && c <= 'Z')
			c = static_cast<char>(c - 'A' + 'a');
	return s;
}

bool starts_with(const std::string &s, const char *part)
{
	return s.rfind(part, 0) == 0;
}

bool contains(const std::string &s, const char *part)
{
	return s.find(part) != std::string::npos;
}

Address bad(const char *error)
{
	Address a;
	a.error = error;
	return a;
}

} // namespace

// ------------------------------------------------------------ settings

Settings sanitize(Settings s)
{
	s.address = clean_address(s.address);
	s.token = clean_token(s.token);
	s.mbps = std::clamp(s.mbps, kMinMbps, kMaxMbps);
	if (s.encoder != EncoderChoice::X264)
		s.encoder = EncoderChoice::Card;
	return s;
}

bool same_connection(const Settings &a, const Settings &b)
{
	return a.address == b.address && a.token == b.token && a.mbps == b.mbps && a.encoder == b.encoder;
}

Address parse_address(const std::string &typed)
{
	std::string s = trim(typed);
	if (s.empty())
		return Address();
	if (s.size() > 1000)
		return bad("The server address is too long.");
	for (char c : s)
		if (static_cast<unsigned char>(c) <= ' ' || static_cast<unsigned char>(c) >= 0x7F || c == '"' || c == '<' || c == '>' ||
		    c == '\\')
			return bad("The server address has a space or another character that cannot be in an address.");

	Address a;
	std::string rest;
	const size_t scheme = s.find("://");
	if (scheme == std::string::npos) {
		rest = s;
	} else {
		const std::string name = lower(s.substr(0, scheme));
		if (name == "https")
			a.https = true;
		else if (name != "http")
			return bad("The server address must start with http:// or https://.");
		rest = s.substr(scheme + 3);
	}
	rest = rest.substr(0, rest.find('#'));
	const size_t end = rest.find_first_of("/?");
	std::string authority = rest.substr(0, end);
	a.path = end == std::string::npos ? "/" : rest.substr(end);
	if (a.path[0] == '?')
		a.path = "/" + a.path;
	if (contains(authority, "@"))
		return bad("The server address must not have a user name or password in it. Use the token field.");

	std::string port;
	bool has_port = false;
	if (!authority.empty() && authority[0] == '[') {
		const size_t close = authority.find(']');
		if (close == std::string::npos)
			return bad("The server address is not complete.");
		a.host = authority.substr(1, close - 1);
		const std::string after = authority.substr(close + 1);
		if (!after.empty() && after[0] != ':')
			return bad("The server address is not complete.");
		has_port = !after.empty();
		port = has_port ? after.substr(1) : "";
	} else {
		const size_t colon = authority.find(':');
		a.host = authority.substr(0, colon);
		has_port = colon != std::string::npos;
		port = has_port ? authority.substr(colon + 1) : "";
	}
	if (a.host.empty())
		return bad("The server address has no PC name or IP address in it.");
	a.port = a.https ? 443 : 80;
	if (has_port) {
		if (port.empty() || port.size() > 5 || port.find_first_not_of("0123456789") != std::string::npos)
			return bad("The port in the server address is not a number.");
		a.port = std::stoi(port);
		if (a.port < 1 || a.port > 65535)
			return bad("The port in the server address must be from 1 to 65535.");
	}
	a.authority = authority;
	a.url = (a.https ? "https://" : "http://") + authority + a.path;
	a.ok = true;
	return a;
}

std::string clean_address(const std::string &typed)
{
	const Address a = parse_address(typed);
	return a.ok ? a.url : trim(typed);
}

std::string clean_token(const std::string &typed)
{
	std::string s = trim(typed);
	if (starts_with(lower(s), "bearer "))
		s = trim(s.substr(7));
	std::string out;
	for (char c : s)
		if (static_cast<unsigned char>(c) > ' ' && static_cast<unsigned char>(c) < 0x7F)
			out += c;
	return out.substr(0, 1000);
}

// ------------------------------------------------------------ the encoder

std::vector<EncoderKind> encoder_candidates(const std::vector<std::string> &h264_ids, EncoderChoice choice)
{
	std::vector<EncoderKind> out;
	auto add = [&](const std::string &id, const char *title, doctor::Encoder d) {
		if (std::find(h264_ids.begin(), h264_ids.end(), id) != h264_ids.end())
			out.push_back({id, title, d});
	};
	if (choice == EncoderChoice::X264) {
		add("obs_x264", "x264", doctor::Encoder::X264);
		return out;
	}
	add("obs_nvenc_h264_tex", "NVENC", doctor::Encoder::Nvenc);
	add("h264_texture_amf", "AMD", doctor::Encoder::Amf);
	add("obs_qsv11_v2", "Quick Sync", doctor::Encoder::QuickSync);
	// macOS names its encoders itself. The one in software has another name.
	for (const std::string &id : h264_ids)
		if (starts_with(id, "com.apple.videotoolbox.videoencoder.") && id != "com.apple.videotoolbox.videoencoder.h264")
			out.push_back({id, "Apple VideoToolbox", doctor::Encoder::None});
	add("ffmpeg_vaapi_tex", "VAAPI", doctor::Encoder::None);
	return out;
}

EncoderSettings encoder_settings(const EncoderKind &kind, int mbps)
{
	EncoderSettings s;
	const long long kbps = static_cast<long long>(std::clamp(mbps, kMinMbps, kMaxMbps)) * 1000;
	s.strings = {{"rate_control", "CBR"}};
	s.ints = {{"bitrate", kbps}, {"keyint_sec", 1}, {"bf", 0}};
	s.bools = {{"repeat_headers", true}};
	// OBS reads the profile of VAAPI as FFmpeg's number. A name there counts as 0, and with that FFmpeg opens no encoder.
	if (kind.id == "ffmpeg_vaapi_tex")
		s.ints.push_back({"profile", 100}); // High
	else
		s.strings.push_back({"profile", "high"});
	if (kind.id == "obs_nvenc_h264_tex") {
		s.strings.push_back({"preset", "p4"});
		s.strings.push_back({"tune", "ull"});
		s.strings.push_back({"multipass", "disabled"});
		s.bools.push_back({"lookahead", false});
	} else if (kind.id == "obs_qsv11_v2") {
		s.strings.push_back({"target_usage", "TU4"});
		s.strings.push_back({"latency", "ultra-low"});
		s.ints.push_back({"bframes", 0});
	} else if (kind.id == "h264_texture_amf") {
		s.strings.push_back({"preset", "balanced"});
		s.bools.push_back({"pre_analysis", false});
		// OBS has no setting of its own for little delay here; this is AMD's name for it.
		s.strings.push_back({"ffmpeg_opts", "LowLatencyInternal=true"});
	} else if (kind.id == "obs_x264") {
		s.strings.push_back({"preset", "veryfast"});
		s.strings.push_back({"tune", "zerolatency"});
		s.strings.push_back({"x264opts", "scenecut=0"}); // no key frames in between: each one is a jump in the bit rate
	} else if (starts_with(kind.id, "com.apple.")) {
		s.bools.push_back({"bframes", false});
	}
	return s;
}

// ------------------------------------------------------------ one try after another

Failure failure_from_status(int status)
{
	switch (status) {
	case 401: return Failure::Unauthorized;
	case 403: return Failure::Forbidden;
	case 404: return Failure::NotFound;
	case 409: return Failure::Busy;
	case 503: return Failure::TooMany;
	default: return Failure::Refused;
	}
}

int retry_pause_ms(int failures)
{
	static const int pauses[] = {2000, 3000, 5000, 8000, 12000, 20000, 30000};
	const int last = static_cast<int>(sizeof(pauses) / sizeof(pauses[0])) - 1;
	return pauses[std::clamp(failures - 1, 0, last)];
}

bool gives_up(Failure f, bool https, int refusals_in_a_row)
{
	if (f == Failure::Unauthorized || f == Failure::Forbidden)
		return true;
	return f == Failure::Refused && https && refusals_in_a_row >= 3;
}

bool Tries::failed(Failure f, bool https, bool accepted, int64_t sent_ms)
{
	accepted_ = accepted_ || accepted;
	failures_ = sent_ms >= kSteadyMs ? 1 : failures_ + 1;
	refusals_ = f == Failure::Refused && !accepted_ ? refusals_ + 1 : 0;
	return gives_up(f, https, refusals_);
}

// ------------------------------------------------------------ the texts

namespace {

std::string number(double v)
{
	char buf[32];
	std::snprintf(buf, sizeof(buf), v < 1.95 ? "%.1f" : "%.0f", v);
	return buf;
}

std::string failure_text(const StateInput &in, Failure failure)
{
	switch (failure) {
	case Failure::Unreachable:
		return "The server does not answer. Is the program on the other PC running, is the address right, and does its "
		       "firewall let it through?";
	case Failure::NotAllowed:
		return "The server cannot be reached. Allow OBS in System Settings under Privacy & Security, Local Network. If it is "
		       "allowed there, see that the other PC is on and in the same network.";
	case Failure::NoAnswer:
		return "The server gave no usable answer.";
	case Failure::Unauthorized:
		return "Refused: the token is wrong.";
	case Failure::Forbidden:
		return "Refused: the server does not allow this PC or this token.";
	case Failure::NotFound:
		return "Refused: the server does not know this address. Check the part after the port.";
	case Failure::Busy:
		return "Refused: somebody else is already sending to this address.";
	case Failure::TooMany:
		return "Refused: the server has no room for another sender now.";
	case Failure::Refused:
		return in.https ? "Refused by the server. The token may be wrong. The number of the answer is in OBS's log."
				: "Refused by the server. The number of the answer is in OBS's log.";
	case Failure::NoPicture:
		return "The server accepted, but the pictures do not get through. A firewall may block UDP between the two PCs.";
	case Failure::Lost:
		return "The connection was lost.";
	case Failure::NoEncoder:
		if (in.choice == EncoderChoice::X264)
			return "No encoder: x264 does not start.";
		return "No encoder: no H.264 encoder on the graphics card is free. The stream and the recording are not touched. "
		       "x264 can do it on the processor if you choose it below.";
	case Failure::Internal:
	case Failure::None:
		break;
	}
	return "OBS could not start sending.";
}

} // namespace

StateText build_state_text(const StateInput &in)
{
	StateText t;
	auto say = [&](const std::string &text, Tone tone) {
		t.headline = text;
		t.tone = tone;
	};
	if (!in.obs_has_whip) {
		say("This OBS cannot send by WHIP: its WHIP output is missing. OBS Studio 33.0 or later from obsproject.com has it.",
		    Tone::Bad);
		return t;
	}
	if (!in.address_ok) {
		if (in.address_error.empty())
			say(in.enabled ? "Type the server address first." : "Off. Type the server address first.",
			    in.enabled ? Tone::Warning : Tone::Normal);
		else
			say(in.address_error, Tone::Warning);
		return t;
	}
	if (!in.enabled) {
		say("Off.", Tone::Normal);
		return t;
	}
	switch (in.phase) {
	case Phase::Off:
	case Phase::Connecting:
		say("Connecting...", Tone::Normal);
		break;
	case Phase::Paused:
		say("Waits while OBS changes its profile.", Tone::Normal);
		break;
	case Phase::Accepted:
		if (in.nothing_passes)
			say(failure_text(in, Failure::NoPicture), Tone::Warning);
		else
			say("Connecting... The server accepted, the first pictures are on their way.", Tone::Normal);
		break;
	case Phase::Sending: {
		std::string s = "Sending";
		if (in.height > 0)
			s += " " + std::to_string(in.height) + "p" + std::to_string(static_cast<int>(std::lround(in.fps)));
		s += ", " + number(in.mbps) + " Mbps" + (in.encoder.empty() ? "" : ", encoder " + in.encoder) + ". ";
		s += in.lost == 0 ? "No pictures lost on this PC."
				  : std::to_string(in.lost) + (in.lost == 1 ? " picture" : " pictures") +
					    " lost, because this PC could not encode fast enough.";
		say(s, in.lost > 0 ? Tone::Warning : Tone::Normal);
		break;
	}
	case Phase::Waiting:
	case Phase::Stopped: {
		std::string s = failure_text(in, in.failure);
		if (in.phase == Phase::Waiting)
			s += in.retry_in_s > 0 ? " It is tried again after " + std::to_string(in.retry_in_s) + " s."
					       : " It is tried again in a moment.";
		else
			s += " It is not tried again until you change a setting, or turn it off and on.";
		say(s, in.phase == Phase::Stopped || in.failure == Failure::NoEncoder ? Tone::Bad : Tone::Warning);
		if (!in.detail.empty())
			t.notes.push_back("OBS says: " + in.detail);
		break;
	}
	}
	return t;
}

} // namespace ntj::whip
