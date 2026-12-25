// Decision logic of the NTJ MCam plugin. No libobs calls in here, so it can
// be unit tested on its own.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace mcam {

constexpr int kApiVersion = 1;
constexpr int kDefaultPhonePort = 8080;
constexpr int kDefaultSrtPort = 9999;
constexpr int kMaxSize = 7680;
constexpr int kMaxLatencyMs = 10000;
constexpr int kMaxFps = 240;
constexpr size_t kMaxNdiNameLength = 256;
constexpr size_t kMaxPhoneNameLength = 200;

// The phone counts as gone when it has not answered for this long.
constexpr int64_t kGoneAfterMs = 5000;
// A chosen phone that has not answered for this long is looked for at other addresses. One lost answer is no reason.
constexpr int64_t kSearchAfterMs = 2500;
// The old child stays on screen until the new one has a picture, at most this long.
constexpr int64_t kSwitchTimeoutMs = 5000;
// A Browser Source gives no sign that the video plays, so it counts as ready after this.
constexpr int64_t kWebRtcSettleMs = 1500;
// After a child could not be created, wait this long before trying the same again.
constexpr int64_t kRetryAfterFailureMs = 5000;

// Milliseconds on a steady clock. Every time stamp in this plugin uses it.
int64_t now_ms();

enum class Protocol { WebRtc, Srt, Ndi };

// How the phone compresses the picture that it sends now. None: it did not say, sends nothing, or sends full NDI.
enum class Codec { None, H265, H264, Vp8, Vp9, Av1 };
const char *codec_name(Codec c); // "H.265"; "" for None
// The name on a coloured field, for a text that OBS shows as rich text: H.265 green, H.264 blue, the others grey. The
// letters are white on a dark field of their own, so that they can be read in OBS's dark and light themes alike.
std::string codec_label(Codec c);

// What OBS does with the phone's picture, told to the phone. In the order of their weight.
enum class Tally { Off, Preview, Program };
const char *tally_code(Tally t); // as the phone expects it

// What the phone said, field by field, before any checking. The libobs layer
// fills this from the JSON; validate_status() checks it.
struct RawValue {
	enum class Type { Missing, Null, Bool, Int, Double, String, Object, Other };
	Type type = Type::Missing;
	bool b = false;
	int64_t i = 0;
	double d = 0;
	std::string s;

	static RawValue boolean(bool v);
	static RawValue integer(int64_t v);
	static RawValue real(double v);
	static RawValue string(const std::string &v);
	static RawValue object();
	static RawValue null();
};

struct RawStatus {
	RawValue app, api, id, name, live, protocol, width, height, fps, codec;
	RawValue srt, srt_latency_ms, srt_to_you;
	RawValue ndi, ndi_source;
};

struct PhoneStatus {
	std::string id; // empty when the phone sent none, or none that is valid: an app from before the discovery
	std::string name; // empty when the phone sent none that can be shown
	bool live = false;
	Protocol protocol = Protocol::WebRtc;
	int width = 0;
	int height = 0;
	int fps = 0; // 0 when the phone did not say, or said something that is not a frame rate
	Codec codec = Codec::None;
	int srt_latency_ms = 0;
	bool srt_to_you = false;
	std::string ndi_source;
};

// Unresolved: the typed name has no IPv4 address. Refused: HTTP answer other than 200 (403 for example).
// OtherPhone: a phone was chosen from the list, and this is not the one.
// NotAllowed: no way to the phone on macOS, where that is also what a program gets that may not use the local network.
enum class Failure { None, Unreachable, NotAllowed, Unresolved, Refused, NotMcam, WrongApi, Invalid, OtherPhone };

struct ValidationResult {
	Failure failure = Failure::None;
	PhoneStatus status;
};

// Strict check of an answer. Fields that the chosen protocol does not use
// (the srt block for NDI, for example) are not required.
ValidationResult validate_status(const RawStatus &raw);

// 32 lower-case hexadecimal digits.
bool valid_phone_id(const std::string &id);
// Refuses the answer of every phone but the chosen one. Without a chosen phone (id "") each will do.
void expect_phone(ValidationResult &result, const std::string &id);

struct PhoneAddress {
	std::string host; // without brackets
	bool ipv6 = false;
	int port = kDefaultPhonePort;

	// True for an IPv4 or IPv6 address. The phone refuses requests whose Host is a name,
	// so anything else must be resolved before it is used.
	bool is_ip() const;
	std::string host_for_url() const;
	std::string authority() const; // host:port, as in a URL or Host header
};

// "host" or "host:port"; "[::1]" or "[::1]:8080" for IPv6. Anything else is rejected.
std::optional<PhoneAddress> parse_address(const std::string &text);

struct Setting {
	enum class Type { String, Int, Bool };
	std::string key;
	Type type = Type::String;
	std::string str;
	int64_t num = 0;

	static Setting string(const std::string &key, const std::string &value);
	static Setting integer(const std::string &key, int64_t value);
	static Setting boolean(const std::string &key, bool value);
	bool operator==(const Setting &o) const;
};

// Which private source to create and with which settings.
struct ChildSpec {
	Protocol protocol = Protocol::WebRtc;
	std::string source_id;
	std::vector<Setting> settings;

	bool operator==(const ChildSpec &o) const;
};

struct Settings {
	std::string address;
	int srt_port = kDefaultSrtPort;
	Tally tally = Tally::Off; // changes nothing on this PC, only what the phone is told
	std::string phone_id; // the phone chosen from the list; empty when the address was typed
	std::string phone_name; // of the chosen phone, for the status text only
};

// What the phone is sent once a second, as JSON.
std::string receiver_body(const Settings &settings);

// Which OBS source types exist in this OBS.
struct Availability {
	bool browser = true;
	bool media = true;
	bool ndi = true;
	std::string ndi_text; // why NDI does not work here, "" when it does
};

// What the poller knows about the phone.
struct Observation {
	std::optional<PhoneStatus> last_ok;
	int64_t last_ok_ms = 0;
	Failure last_failure = Failure::None;
	std::string resolved_ip; // IPv4 address of a typed name, empty when not (yet) resolved
};

struct Decision {
	std::optional<ChildSpec> child;
	std::string status;
	std::string phone_name; // empty while the phone is not reachable
	Codec codec = Codec::None; // of the picture that this PC gets, None when it gets none
	int width = 0; // size of the phone's video, 0 when unknown
	int height = 0;
};

// True when the chosen phone is not where it was last, so that it has to be looked for.
bool must_search(const Settings &settings, const Observation &obs, int64_t now);

// Takes the addresses of a phone that does not answer in turn. Anybody can announce a wrong one, so the newest is not
// always the right one.
class AddressTurn {
public:
	// `heard`: the latest first. `last_good`: where the phone answered last, "" when unknown. `current` has just been
	// tried. Gives one that was not tried yet, else the one tried longest ago; "" when there is no other.
	std::string next(const std::vector<std::string> &heard, const std::string &last_good, const std::string &current);
	void answered() { tried_.clear(); }

private:
	std::vector<std::string> tried_; // the latest at the end
};

Decision decide(const Settings &settings, const Observation &obs, int64_t now, const Availability &avail);

// The status line as OBS shows it: with the label of the codec behind it, or as it is.
std::string status_with_codec(const std::string &status, Codec codec);

// Has the child a picture? width and height are what OBS reports for it.
bool child_ready(Protocol protocol, int width, int height, int64_t age_ms);

struct SwitchOps {
	// Run in this order.
	bool drop_pending = false;
	bool drop_current = false;
	bool create = false; // create `spec` as the pending child
	bool promote = false; // pending becomes current, the old current is dropped
	ChildSpec spec;
};

// Keeps track of the child on screen and the one that is coming.
class Switcher {
public:
	SwitchOps tick(const std::optional<ChildSpec> &want, int64_t now, bool pending_ready);
	// Call when the child of the last `create` could not be made.
	void creation_failed(int64_t now);

	const std::optional<ChildSpec> &current() const { return current_; }
	const std::optional<ChildSpec> &pending() const { return pending_; }
	int64_t pending_since() const { return pending_since_; }

private:
	std::optional<ChildSpec> current_;
	std::optional<ChildSpec> pending_;
	int64_t pending_since_ = 0;
	std::optional<ChildSpec> last_tried_;
	int64_t retry_at_ = 0;
	bool created_as_current_ = false;
};

} // namespace mcam
