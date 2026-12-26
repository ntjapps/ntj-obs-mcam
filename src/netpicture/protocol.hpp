// The messages of a network picture (docs/network-picture.md), the checks on everything that comes in, and the texts
// for the operator. No sockets, no threads and no libobs calls in here, so that all of it is unit tested.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ntj::net {

constexpr uint32_t kMaxSide = 4096;
constexpr uint64_t kMaxPixels = 4096ull * 2304;
constexpr size_t kPictureHead = 20;
constexpr size_t kMaxText = 64 * 1024; // of one text message
constexpr size_t kMaxAddress = 1024;
// The picture goes when no data came for this long, and the connection is made again.
constexpr int kSilenceMs = 3000;
constexpr int kDefaultPort = 80;

// ------------------------------------------------------------------------------------------------- the address

enum class AddressProblem { None, Empty, Encrypted, Unusable };
struct Address {
	AddressProblem problem = AddressProblem::Empty;
	std::string host; // without brackets
	bool ip = false;  // otherwise a name, which must be turned into an address first
	bool ipv6 = false;
	int port = kDefaultPort;
	std::string path; // often holds a secret: never in a log or a status

	bool ok() const { return problem == AddressProblem::None; }
	std::string authority(const std::string &numeric_host) const; // for the Host line
	std::string place() const { return authority(host); }         // for the operator
};
Address parse_picture_address(const std::string &text);

// ------------------------------------------------------------------------------------------------- the handshake

std::array<uint8_t, 20> sha1(const std::string &data);
std::string base64(const uint8_t *data, size_t size);
// What the server must answer to this key (RFC 6455, 4.2.2).
std::string accept_for(const std::string &key);
std::string upgrade_request(const std::string &path, const std::string &authority, const std::string &key);
// Whether the head of a 101 answer switches to WebSocket for this key, without extensions or subprotocols.
bool is_upgrade(const std::string &head, const std::string &key);

// ------------------------------------------------------------------------------------------------- frames (RFC 6455)

// From the client, so always masked. `payload` at most 65535 bytes.
enum class Op : uint8_t { Continuation = 0, Text = 1, Binary = 2, Close = 8, Ping = 9, Pong = 10 };
std::string client_frame(Op op, const std::string &payload, uint32_t mask);

// Puts the messages of the server together. Memory is only taken for what has arrived, never for what is announced,
// and never more than about twice the limits.
class FrameReader {
public:
	enum class Got { More, Message, Broken, TooLarge };

	// Takes what it needs of data; `size` is lowered to what is left and `data` moved on. Message: op() and
	// payload() are there until the next call.
	Got read(const uint8_t *&data, size_t &size);
	Op op() const { return control_ ? control_op_ : message_op_; }
	std::vector<uint8_t> &payload() { return control_ ? control_data_ : message_; }

	// The longest binary message that is taken. Text messages have kMaxText.
	void set_max_binary(size_t max) { max_binary_ = max; }
	// The kind of data message that has begun and is not complete, for how long it takes to arrive.
	bool inside_binary() const { return in_message_ && message_op_ == Op::Binary; }

private:
	Got head_done();

	uint8_t head_[10] = {};
	size_t head_have_ = 0;
	uint64_t left_ = 0; // of the frame
	bool in_payload_ = false;
	bool fin_ = false;
	bool control_ = false; // the frame, or the message that was returned last, is a control frame
	bool in_message_ = false;
	bool done_ = false; // message_ was given out and is to be emptied
	Op message_op_ = Op::Text, control_op_ = Op::Ping;
	std::vector<uint8_t> message_, control_data_;
	size_t max_binary_ = kPictureHead;
};

// ------------------------------------------------------------------------------------------------- the messages

struct Hello {
	uint32_t width = 0, height = 0;
};
enum class TextKind { Other, Hello, Newer, Bad };
// Other: also everything that is unknown or no JSON; it is ignored.
TextKind read_text(const uint8_t *data, size_t size, Hello &hello);

struct PictureHead {
	bool whole = false; // clear first
	uint32_t number = 0;
	uint32_t x = 0, y = 0, width = 0, height = 0;
};
enum class PictureKind { Other, Picture, Newer, Bad };
// Bad: too short, empty, or not inside of a picture of this size.
PictureKind read_picture_head(const uint8_t *data, size_t size, const Hello &hello, PictureHead &head);

// The longest picture message that makes sense for this size: more than an unpacked picture.
size_t max_picture_message(const Hello &hello);

std::string greeting(uint32_t width, uint32_t height);
std::string shown(uint32_t number);

// ------------------------------------------------------------------------------------------------- the state in words

enum class State {
	NoAddress,
	BadAddress,
	Encrypted,
	Connecting,
	Waiting,   // connected, but no picture yet
	Receiving,
	NoName,    // the network does not know the name
	NoAnswer,  // the other computer does not answer
	NotAllowed, // the same on macOS, where OBS may be the one that is not let out
	NobodyListens,
	WrongAddress, // 404
	Full,         // 503
	RefusedOther, // another HTTP answer
	NotASender,
	SwitchedOff, // the sender closed the connection
	Lost,
	Silent,
	Damaged,
	Newer,
};
struct Status {
	State state = State::NoAddress;
	std::string place; // host and port, never the path
	int http = 0;
	uint32_t width = 0, height = 0;
	double rate = 0; // pictures a second, over the last seconds
	int kbps = 0;
	bool slow_network = false, slow_pc = false;
};
std::string status_text(const Status &s);
// Worth a warning in the log.
bool is_problem(State s);

// How much came without letting up, for the doctor. Words cost something for the moment in which they change, and a slow
// fade sends them many times over, but then nothing comes until the next change. Moving pictures go on and on.
// So the time is cut into pieces of kPieceMs, and what counts is the emptiest of kPieces in a row.
class Steady {
public:
	static constexpr int kPieceMs = 3000, kPieces = 5;
	void add(int64_t now_ms, size_t bytes, uint64_t pixels); // now_ms never goes back
	// The most so far; 0 while nothing went on for that long.
	double pixels_per_second() const { return pixels_ * 1000 / kPieceMs; }
	int kbps() const { return static_cast<int>(bytes_ * 8 / kPieceMs); }

private:
	struct Piece {
		double bytes = 0, pixels = 0;
	};
	std::array<Piece, kPieces> done_{}; // the last complete ones, by their number modulo kPieces
	Piece now_;
	int64_t number_ = -1; // of now_
	double bytes_ = 0, pixels_ = 0;
};

// Before the next try, after this many failures in a row (from 1).
int pause_ms(int failures);

} // namespace ntj::net
