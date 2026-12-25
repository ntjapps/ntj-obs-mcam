#include "decision.hpp"

#include <algorithm>
#include <chrono>

namespace mcam {

int64_t now_ms()
{
	using namespace std::chrono;
	return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

RawValue RawValue::boolean(bool v)
{
	RawValue r;
	r.type = Type::Bool;
	r.b = v;
	return r;
}

RawValue RawValue::integer(int64_t v)
{
	RawValue r;
	r.type = Type::Int;
	r.i = v;
	return r;
}

RawValue RawValue::real(double v)
{
	RawValue r;
	r.type = Type::Double;
	r.d = v;
	return r;
}

RawValue RawValue::string(const std::string &v)
{
	RawValue r;
	r.type = Type::String;
	r.s = v;
	return r;
}

RawValue RawValue::object()
{
	RawValue r;
	r.type = Type::Object;
	return r;
}

RawValue RawValue::null()
{
	RawValue r;
	r.type = Type::Null;
	return r;
}

// --------------------------------------------------------------------- codec

namespace {
struct CodecInfo {
	Codec codec;
	const char *code; // as the phone sends it
	const char *name;
	const char *color;
};
// The same colours as in the side panel of the other NTJ plugins.
constexpr const char *kGrey = "#4a5058";
constexpr CodecInfo kCodecs[] = {
	{Codec::H265, "h265", "H.265", "#1b6e2e"}, // green
	{Codec::H264, "h264", "H.264", "#1a5a9e"}, // blue
	{Codec::Vp8, "vp8", "VP8", kGrey},
	{Codec::Vp9, "vp9", "VP9", kGrey},
	{Codec::Av1, "av1", "AV1", kGrey},
};
} // namespace

const char *codec_name(Codec c)
{
	for (const CodecInfo &i : kCodecs) {
		if (i.codec == c)
			return i.name;
	}
	return "";
}

std::string codec_label(Codec c)
{
	for (const CodecInfo &i : kCodecs) {
		if (i.codec == c)
			return std::string("<span style=\"background-color:") + i.color + ";color:#ffffff;font-weight:bold\">&nbsp;" + i.name +
			       "&nbsp;</span>";
	}
	return std::string();
}

std::string status_with_codec(const std::string &status, Codec codec)
{
	const std::string label = codec_label(codec);
	if (label.empty())
		return status;
	// The label makes the whole line rich text, so a name with a "&" must be written for that.
	std::string line;
	for (char c : status)
		line += c == '&' ? std::string("&amp;") : std::string(1, c);
	return line + "&nbsp; " + label;
}

// ---------------------------------------------------------------- validation

static bool int_in_range(const RawValue &v, int64_t lo, int64_t hi, int &out)
{
	if (v.type != RawValue::Type::Int || v.i < lo || v.i > hi)
		return false;
	out = static_cast<int>(v.i);
	return true;
}

static bool clean_text(const std::string &s, size_t max_len)
{
	if (s.empty() || s.size() > max_len)
		return false;
	for (unsigned char c : s) {
		if (c < 0x20 || c == 0x7f)
			return false;
	}
	return true;
}

bool valid_phone_id(const std::string &id)
{
	return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == std::string::npos;
}

void expect_phone(ValidationResult &result, const std::string &id)
{
	if (id.empty() || result.failure != Failure::None || result.status.id == id)
		return;
	result.failure = Failure::OtherPhone;
	result.status = PhoneStatus();
}

ValidationResult validate_status(const RawStatus &raw)
{
	ValidationResult res;
	auto fail = [&](Failure f) {
		res.failure = f;
		res.status = PhoneStatus();
		return res;
	};

	if (raw.app.type != RawValue::Type::String || raw.app.s != "ntj-mcam")
		return fail(Failure::NotMcam);
	if (raw.api.type != RawValue::Type::Int || raw.api.i != kApiVersion)
		return fail(Failure::WrongApi);

	PhoneStatus st;
	// Without an id the phone can still be used by its typed address.
	if (raw.id.type == RawValue::Type::String && valid_phone_id(raw.id.s))
		st.id = raw.id.s;
	// The name is for display only, so a bad one is no reason to refuse the phone.
	if (raw.name.type == RawValue::Type::String && clean_text(raw.name.s, kMaxPhoneNameLength)) {
		st.name = raw.name.s;
		// OBS shows the status as rich text. The name must not become a part of it.
		std::replace(st.name.begin(), st.name.end(), '<', '(');
		std::replace(st.name.begin(), st.name.end(), '>', ')');
	}

	if (raw.live.type != RawValue::Type::Bool)
		return fail(Failure::Invalid);
	st.live = raw.live.b;

	if (raw.protocol.type != RawValue::Type::String)
		return fail(Failure::Invalid);
	if (raw.protocol.s == "webrtc")
		st.protocol = Protocol::WebRtc;
	else if (raw.protocol.s == "srt")
		st.protocol = Protocol::Srt;
	else if (raw.protocol.s == "ndi")
		st.protocol = Protocol::Ndi;
	else
		return fail(Failure::Invalid);

	if (!int_in_range(raw.width, 1, kMaxSize, st.width) || !int_in_range(raw.height, 1, kMaxSize, st.height))
		return fail(Failure::Invalid);

	// The frame rate only feeds the doctor's figures, so a missing or odd one is no reason to refuse the phone.
	if (!int_in_range(raw.fps, 1, kMaxFps, st.fps))
		st.fps = 0;

	// Only a label, so an unknown one is no reason to refuse the phone. A phone that sends nothing uses none.
	if (st.live && raw.codec.type == RawValue::Type::String) {
		for (const CodecInfo &i : kCodecs) {
			if (raw.codec.s == i.code)
				st.codec = i.codec;
		}
	}

	if (st.protocol == Protocol::Srt) {
		if (raw.srt.type != RawValue::Type::Object)
			return fail(Failure::Invalid);
		if (!int_in_range(raw.srt_latency_ms, 0, kMaxLatencyMs, st.srt_latency_ms))
			return fail(Failure::Invalid);
		if (raw.srt_to_you.type != RawValue::Type::Bool)
			return fail(Failure::Invalid);
		st.srt_to_you = raw.srt_to_you.b;
	}

	if (st.protocol == Protocol::Ndi && st.live) {
		if (raw.ndi.type != RawValue::Type::Object || raw.ndi_source.type != RawValue::Type::String)
			return fail(Failure::Invalid);
		if (!clean_text(raw.ndi_source.s, kMaxNdiNameLength))
			return fail(Failure::Invalid);
		st.ndi_source = raw.ndi_source.s;
	}

	res.status = st;
	return res;
}

// ------------------------------------------------------------------- address

static bool is_alnum(char c)
{
	return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static bool valid_hostname(const std::string &h)
{
	if (h.empty() || h.size() > 253)
		return false;
	size_t start = 0;
	for (;;) {
		size_t dot = h.find('.', start);
		size_t end = dot == std::string::npos ? h.size() : dot;
		size_t len = end - start;
		if (len == 0 || len > 63)
			return false;
		if (h[start] == '-' || h[end - 1] == '-')
			return false;
		for (size_t i = start; i < end; i++) {
			if (!is_alnum(h[i]) && h[i] != '-')
				return false;
		}
		if (dot == std::string::npos)
			break;
		start = dot + 1;
	}
	return true;
}

static bool valid_ipv6(const std::string &h)
{
	if (h.size() < 2 || h.size() > 45)
		return false;
	int colons = 0;
	for (char c : h) {
		if (c == ':')
			colons++;
		else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') || c == '.'))
			return false;
	}
	return colons >= 2;
}

static bool parse_port(const std::string &s, int &out)
{
	if (s.empty() || s.size() > 5)
		return false;
	int v = 0;
	for (char c : s) {
		if (c < '0' || c > '9')
			return false;
		v = v * 10 + (c - '0');
	}
	if (v < 1 || v > 65535)
		return false;
	out = v;
	return true;
}

static bool is_ipv4_literal(const std::string &h)
{
	int groups = 0;
	size_t i = 0;
	while (i <= h.size()) {
		size_t j = i;
		int v = 0;
		while (j < h.size() && h[j] >= '0' && h[j] <= '9' && j - i < 4) {
			v = v * 10 + (h[j] - '0');
			j++;
		}
		if (j == i || j - i > 3 || v > 255)
			return false;
		groups++;
		if (j == h.size())
			break;
		if (h[j] != '.')
			return false;
		i = j + 1;
	}
	return groups == 4;
}

bool PhoneAddress::is_ip() const
{
	return ipv6 || is_ipv4_literal(host);
}

std::string PhoneAddress::host_for_url() const
{
	return ipv6 ? "[" + host + "]" : host;
}

std::string PhoneAddress::authority() const
{
	return host_for_url() + ":" + std::to_string(port);
}

std::optional<PhoneAddress> parse_address(const std::string &text)
{
	size_t b = 0, e = text.size();
	while (b < e && (text[b] == ' ' || text[b] == '\t'))
		b++;
	while (e > b && (text[e - 1] == ' ' || text[e - 1] == '\t'))
		e--;
	std::string t = text.substr(b, e - b);
	if (t.empty())
		return std::nullopt;

	PhoneAddress a;
	std::string port_text;
	if (t[0] == '[') {
		size_t close = t.find(']');
		if (close == std::string::npos)
			return std::nullopt;
		a.host = t.substr(1, close - 1);
		if (!valid_ipv6(a.host))
			return std::nullopt;
		a.ipv6 = true;
		std::string rest = t.substr(close + 1);
		if (!rest.empty()) {
			if (rest[0] != ':')
				return std::nullopt;
			port_text = rest.substr(1);
			if (!parse_port(port_text, a.port))
				return std::nullopt;
		}
		return a;
	}

	size_t colon = t.find(':');
	if (colon != std::string::npos) {
		if (t.find(':', colon + 1) != std::string::npos)
			return std::nullopt;
		a.host = t.substr(0, colon);
		if (!parse_port(t.substr(colon + 1), a.port))
			return std::nullopt;
	} else {
		a.host = t;
	}
	if (!valid_hostname(a.host))
		return std::nullopt;
	return a;
}

// ------------------------------------------------------------------ settings

Setting Setting::string(const std::string &key, const std::string &value)
{
	Setting s;
	s.key = key;
	s.type = Type::String;
	s.str = value;
	return s;
}

Setting Setting::integer(const std::string &key, int64_t value)
{
	Setting s;
	s.key = key;
	s.type = Type::Int;
	s.num = value;
	return s;
}

Setting Setting::boolean(const std::string &key, bool value)
{
	Setting s;
	s.key = key;
	s.type = Type::Bool;
	s.num = value ? 1 : 0;
	return s;
}

bool Setting::operator==(const Setting &o) const
{
	return key == o.key && type == o.type && str == o.str && num == o.num;
}

bool ChildSpec::operator==(const ChildSpec &o) const
{
	return protocol == o.protocol && source_id == o.source_id && settings == o.settings;
}

// ------------------------------------------------------------------ decision

static ChildSpec webrtc_child(const PhoneAddress &addr, const PhoneStatus &st)
{
	ChildSpec c;
	c.protocol = Protocol::WebRtc;
	c.source_id = "browser_source";
	c.settings = {
		Setting::boolean("is_local_file", false),
		Setting::string("url", "http://" + addr.authority() + "/"),
		Setting::integer("width", st.width),
		Setting::integer("height", st.height),
		Setting::boolean("shutdown", false),
		Setting::boolean("restart_when_active", false),
		Setting::boolean("reroute_audio", true),
	};
	return c;
}

const char *tally_code(Tally t)
{
	switch (t) {
	case Tally::Program: return "program";
	case Tally::Preview: return "preview";
	case Tally::Off: break;
	}
	return "off";
}

std::string receiver_body(const Settings &settings)
{
	std::string body = "{\"srtPort\":" + std::to_string(settings.srt_port) + ",\"tally\":\"" + tally_code(settings.tally) + "\"";
	if (valid_phone_id(settings.phone_id))
		body += ",\"phone\":\"" + settings.phone_id + "\"";
	return body + "}";
}

static ChildSpec srt_child(int srt_port, const PhoneStatus &st)
{
	ChildSpec c;
	c.protocol = Protocol::Srt;
	c.source_id = "ffmpeg_source";
	std::string url = "srt://0.0.0.0:" + std::to_string(srt_port) +
			  "?mode=listener&latency=" + std::to_string(static_cast<int64_t>(st.srt_latency_ms) * 1000);
	c.settings = {
		Setting::boolean("is_local_file", false),
		Setting::string("input", url),
		Setting::string("input_format", "mpegts"),
		Setting::string("ffmpeg_options", "fflags=nobuffer probesize=500000 analyzeduration=500000"),
		Setting::integer("buffering_mb", 1),
		Setting::integer("reconnect_delay_sec", 1),
		Setting::boolean("restart_on_activate", false),
		Setting::boolean("close_when_inactive", false),
		Setting::boolean("clear_on_media_end", true),
		Setting::boolean("looping", false),
		Setting::boolean("hw_decode", false),
		Setting::boolean("seekable", false),
		Setting::boolean("log_changes", false),
	};
	return c;
}

static ChildSpec ndi_child(const PhoneStatus &st)
{
	ChildSpec c;
	c.protocol = Protocol::Ndi;
	c.source_id = "ntj_ndi_source"; // src/ndi/camera.hpp; decision.cpp stays free of libobs and NDI
	c.settings = {
		Setting::string("ndi_source_name", st.ndi_source),
		Setting::boolean("ntj_keep_ready", true), // a cut to a hidden phone must not wait for a connection
		Setting::integer("ntj_colorspace", 2), // the phone app sends BT.709 at every size, also below 576 lines
	};
	return c;
}

static const char *failure_text(Failure f)
{
	switch (f) {
	case Failure::Unresolved:
		return "Cannot find the phone address";
	case Failure::Refused:
		return "Phone refused the request";
	case Failure::NotMcam:
		return "Not a Bildfunk phone";
	case Failure::WrongApi:
		return "Phone uses another API version";
	case Failure::Invalid:
		return "Phone sent invalid data";
	case Failure::OtherPhone:
		return "Another phone has this address now";
	case Failure::NotAllowed:
		return "Phone not reachable (allow OBS in System Settings, Privacy & Security, Local Network)";
	case Failure::Unreachable:
	case Failure::None:
	default:
		return "Phone not reachable";
	}
}

// The chosen phone is looked for by itself, so the status says that next to the reason.
static std::string problem_text(const Settings &settings, Failure f)
{
	const std::string text = failure_text(f);
	if (settings.phone_id.empty())
		return text;
	return text + ", looking for " + (settings.phone_name.empty() ? "the chosen phone" : settings.phone_name);
}

bool must_search(const Settings &settings, const Observation &obs, int64_t now)
{
	if (settings.phone_id.empty())
		return false;
	if (settings.address.empty() || obs.last_failure == Failure::OtherPhone)
		return true;
	return obs.last_failure != Failure::None && (!obs.last_ok || now - obs.last_ok_ms > kSearchAfterMs);
}

std::string AddressTurn::next(const std::vector<std::string> &heard, const std::string &last_good, const std::string &current)
{
	std::vector<std::string> all = heard;
	if (!last_good.empty())
		all.push_back(last_good);
	auto in = [](const std::vector<std::string> &list, const std::string &a) { return std::find(list.begin(), list.end(), a) != list.end(); };
	tried_.erase(std::remove_if(tried_.begin(), tried_.end(), [&](const std::string &a) { return a == current || !in(all, a); }),
		     tried_.end());
	const std::string longest_ago = tried_.empty() ? std::string() : tried_.front();
	tried_.push_back(current);
	for (const std::string &a : all) {
		if (!in(tried_, a))
			return a;
	}
	return longest_ago;
}

Decision decide(const Settings &settings, const Observation &obs, int64_t now, const Availability &avail)
{
	Decision d;

	if (settings.address.find_first_not_of(" \t") == std::string::npos) {
		if (settings.phone_id.empty())
			d.status = "Choose the phone in the list, or type its address (the Bildfunk app shows it at the top left)";
		else
			d.status = "Looking for " + (settings.phone_name.empty() ? std::string("the chosen phone") : settings.phone_name);
		return d;
	}
	auto addr = parse_address(settings.address);
	if (!addr) {
		d.status = "Phone address is not valid";
		return d;
	}
	if (settings.srt_port < 1 || settings.srt_port > 65535) {
		d.status = "SRT port is not valid";
		return d;
	}

	if (!obs.last_ok || now - obs.last_ok_ms > kGoneAfterMs) {
		d.status = problem_text(settings, obs.last_failure);
		return d;
	}
	// The poller has refused it already. The picture of another phone must not get through, so it is checked here too.
	if (!settings.phone_id.empty() && obs.last_ok->id != settings.phone_id) {
		d.status = problem_text(settings, Failure::OtherPhone);
		return d;
	}

	// The phone only accepts an IP address in the Host header, so a typed name is
	// replaced by the address that the poller found for it.
	if (!addr->is_ip()) {
		if (obs.resolved_ip.empty()) {
			d.status = failure_text(Failure::Unresolved);
			return d;
		}
		addr->host = obs.resolved_ip;
	}

	const PhoneStatus &st = *obs.last_ok;
	d.phone_name = st.name;
	d.width = st.width;
	d.height = st.height;
	if (!st.live) {
		d.status = "Phone is not live";
		return d;
	}

	std::string size = std::to_string(st.width) + " x " + std::to_string(st.height);
	switch (st.protocol) {
	case Protocol::WebRtc:
		if (!avail.browser) {
			d.status = "Browser Source is not available";
			return d;
		}
		d.status = "WebRTC, " + size;
		d.child = webrtc_child(*addr, st);
		break;
	case Protocol::Srt:
		if (!avail.media) {
			d.status = "Media Source is not available";
			return d;
		}
		if (!st.srt_to_you) {
			d.status = "SRT is sent to another PC";
			return d;
		}
		d.status = "SRT, " + size + ", " + std::to_string(st.srt_latency_ms) + " ms";
		d.child = srt_child(settings.srt_port, st);
		break;
	case Protocol::Ndi:
		if (!avail.ndi) {
			d.status = avail.ndi_text.empty() ? "NDI is not available" : avail.ndi_text;
			return d;
		}
		d.status = "NDI, " + size;
		d.child = ndi_child(st);
		break;
	}
	d.codec = st.codec;
	return d;
}

bool child_ready(Protocol protocol, int width, int height, int64_t age_ms)
{
	if (width <= 0 || height <= 0)
		return false;
	if (protocol == Protocol::WebRtc)
		return age_ms >= kWebRtcSettleMs;
	return true;
}

// ------------------------------------------------------------------ switcher

static bool exclusive(const ChildSpec &a, const ChildSpec &b)
{
	// Two SRT listeners cannot hold the same port, so the old one must go first.
	return a.protocol == Protocol::Srt && b.protocol == Protocol::Srt;
}

SwitchOps Switcher::tick(const std::optional<ChildSpec> &want, int64_t now, bool pending_ready)
{
	SwitchOps ops;

	if (!want) {
		if (pending_) {
			ops.drop_pending = true;
			pending_.reset();
		}
		if (current_) {
			ops.drop_current = true;
			current_.reset();
		}
		last_tried_.reset();
		return ops;
	}

	if (pending_ && !(*pending_ == *want)) {
		ops.drop_pending = true;
		pending_.reset();
	}

	if (pending_) {
		if (pending_ready || now - pending_since_ >= kSwitchTimeoutMs) {
			ops.promote = true;
			current_ = pending_;
			pending_.reset();
		}
		return ops;
	}

	if (current_ && *current_ == *want)
		return ops;

	if (last_tried_ && *last_tried_ == *want && now < retry_at_)
		return ops;

	if (current_ && exclusive(*current_, *want)) {
		ops.drop_current = true;
		current_.reset();
	}

	ops.create = true;
	ops.spec = *want;
	last_tried_ = *want;
	retry_at_ = 0;
	pending_ = *want;
	pending_since_ = now;
	created_as_current_ = false;
	if (!current_) {
		ops.promote = true;
		current_ = pending_;
		pending_.reset();
		created_as_current_ = true;
	}
	return ops;
}

void Switcher::creation_failed(int64_t now)
{
	retry_at_ = now + kRetryAfterFailureMs;
	pending_.reset();
	if (created_as_current_)
		current_.reset();
	created_as_current_ = false;
}

} // namespace mcam
