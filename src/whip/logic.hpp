// The decisions of "Send program by WHIP": what a typed address and token become, which encoder is asked for and with
// which settings, how long to wait before the next try, and what the window says. No libobs in here, so that the unit
// tests run without OBS.
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "doctor/section.hpp"

namespace ntj::whip {

// ------------------------------------------------------------ settings

enum class EncoderChoice {
	Card, // an encoder on the graphics card, never the processor
	X264, // the processor, only because the operator chose it
};

constexpr int kDefaultMbps = 10, kMinMbps = 1, kMaxMbps = 50;

// What the user chooses. The defaults are what a new profile starts with.
struct Settings {
	bool enabled = false;        // sending is on
	bool start_with_obs = false; // turn it on when OBS starts
	std::string address;         // as clean_address() gives it
	std::string token;           // as clean_token() gives it; never logged, never in the doctor's report
	int mbps = kDefaultMbps;
	EncoderChoice encoder = EncoderChoice::Card;
};
Settings sanitize(Settings s);
// The part that needs a new connection when it changes.
bool same_connection(const Settings &a, const Settings &b);

struct Address {
	bool ok = false;
	std::string error; // for the user, when not ok; "" when nothing was typed
	std::string url;   // what OBS gets
	bool https = false;
	std::string host; // without the brackets of IPv6
	int port = 0;
	std::string authority; // what goes into "Host:"
	std::string path;      // with the query, at least "/"
};
// http:// is added when there is no scheme.
Address parse_address(const std::string &typed);
// parse_address().url, or the trimmed text when it is not an address: the user sees and corrects what was typed.
std::string clean_address(const std::string &typed);
// Spaces around it, a typed "Bearer " in front and everything that may not stand in an HTTP header are dropped.
std::string clean_token(const std::string &typed);

// ------------------------------------------------------------ the encoder

struct EncoderKind {
	std::string id;    // OBS's id
	std::string title; // what a person calls it
	doctor::Encoder doctor = doctor::Encoder::None;
};
// Which of OBS's H.264 encoders are asked, in this order. `h264_ids` are the ids of all H.264 encoders of this OBS.
std::vector<EncoderKind> encoder_candidates(const std::vector<std::string> &h264_ids, EncoderChoice choice);

struct EncoderSettings {
	std::vector<std::pair<std::string, std::string>> strings;
	std::vector<std::pair<std::string, long long>> ints;
	std::vector<std::pair<std::string, bool>> bools;
};
// Constant bit rate, a key frame every second, no B-frames, the headers in front of every key frame, and the setting
// for little delay that the encoder has. A receiver cannot ask OBS for a key frame, and OBS sends the headers only
// inside the pictures, so both must come by themselves.
EncoderSettings encoder_settings(const EncoderKind &kind, int mbps);

// ------------------------------------------------------------ one try after another

enum class Failure {
	None,
	Unreachable,  // nobody accepts a connection at the address
	NotAllowed,   // the same on macOS, where OBS may be the one that is not let out
	NoAnswer,     // connected, but no usable answer
	Unauthorized, // 401
	Forbidden,    // 403
	NotFound,     // 404
	Busy,         // 409: somebody else is sending
	TooMany,      // 503
	Refused,      // another answer than 201, not known which
	NoPicture,    // accepted, but the pictures do not get through
	Lost,         // was sending
	NoEncoder,
	Internal, // OBS could not make the output
};
// From the HTTP status of the question that is asked after a refusal. That question carries no real offer, so an answer
// about the offer (400, 415, 422) says nothing: Refused.
Failure failure_from_status(int status);
// How long to wait after the n-th failure in a row (n from 1): it grows from 2 to 30 seconds.
int retry_pause_ms(int failures);
// True when trying again cannot help until the operator changes something. With https the plugin cannot ask for the
// reason of a refusal, and it may be the token: it stops after three refusals in a row.
bool gives_up(Failure f, bool https, int refusals_in_a_row);
// After this long of sending, the next failure counts as the first one.
constexpr int kSteadyMs = 10000;

// The tries with one set of settings.
class Tries {
public:
	// `accepted`: the server said yes in this try, `sent_ms`: how long pictures went out. True when it gives up. Settings
	// that the server has accepted once are right, so an unexplained refusal after that is only waited for.
	bool failed(Failure f, bool https, bool accepted, int64_t sent_ms);
	int pause_ms() const { return retry_pause_ms(failures_); }

private:
	int failures_ = 0, refusals_ = 0; // in a row
	bool accepted_ = false;
};

// ------------------------------------------------------------ the texts

enum class Tone { Normal, Warning, Bad };

enum class Phase {
	Off,
	Connecting,
	Waiting, // for the next try, see `failure`
	Stopped, // gave up, see `failure`
	Accepted, // the server said yes, no picture has gone out yet
	Sending,
	Paused, // OBS is changing its profile
};

struct StateInput {
	bool enabled = false;
	bool obs_has_whip = true;
	bool address_ok = true;
	std::string address_error;
	bool https = false;
	Phase phase = Phase::Off;
	Failure failure = Failure::None;
	std::string detail; // what OBS says about it, in its own words; may be empty
	int retry_in_s = 0; // 0 while Waiting: OBS still ends the connection, the pause has not begun
	EncoderChoice choice = EncoderChoice::Card;
	std::string encoder; // title
	int width = 0, height = 0;
	double fps = 0;
	double mbps = 0;       // measured
	uint64_t lost = 0;     // pictures that were skipped because an encoder was too slow
	bool nothing_passes = false; // Accepted for too long
};

struct StateText {
	std::string headline;
	Tone tone = Tone::Normal;
	std::vector<std::string> notes;
};
StateText build_state_text(const StateInput &in);

} // namespace ntj::whip
