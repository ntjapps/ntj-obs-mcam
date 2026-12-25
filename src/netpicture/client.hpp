// Receives a network picture (docs/network-picture.md) on a thread of its own: connects, reads and checks what comes,
// unpacks it, and connects again by itself with growing pauses. No libobs calls in here.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "protocol.hpp"

namespace ntj::net {

// One changed part, ready for a texture.
struct Part {
	uint32_t picture_width = 0, picture_height = 0; // of the whole picture
	uint32_t x = 0, y = 0, width = 0, height = 0;   // of this part; the whole picture when `whole`
	bool whole = false;
	std::vector<uint8_t> pixels; // red, green, blue, alpha without gaps; the colours are multiplied by the alpha
};

struct Load { // the most that went on for a while since the address was set, see Steady
	bool connected = false;
	uint32_t width = 0, height = 0;
	double pixels_per_second = 0;
	int kbps = 0;
};

class Client {
public:
	Client();
	~Client(); // stop()
	Client(const Client &) = delete;
	Client &operator=(const Client &) = delete;

	// Another address ends the connection and takes the picture away at once. A short pause before connecting keeps
	// an address that is being typed from being tried letter by letter. The same address changes nothing.
	void set_address(const std::string &address);
	// Connects again to get the whole picture, for a texture that was lost.
	void ask_for_whole();

	// The next part, if there is one. Never waits for the network or for decoding. The sender is told that the part
	// is shown when it has been taken, and no further one is unpacked before, so at most one waits here.
	bool take(Part &out);
	// Whether take() would give one.
	bool waiting() const;
	// Whether what was taken last is to be shown: false when nothing came for kSilenceMs over the connection that
	// brought it, and after another address. Then a later picture must be taken first: one that only waits is not
	// what the caller has.
	bool visible() const;
	// The size the sender told last; 0 before.
	void size(uint32_t &width, uint32_t &height) const;

	Status status() const;
	Load load() const;

	// Waits up to wait_ms for the thread. One that is stuck in the system's name lookup is let go; it touches
	// only what it shares. True when it had ended.
	bool stop(int wait_ms = 2000);

	struct Shared;

private:
	std::shared_ptr<Shared> shared_;
};

} // namespace ntj::net
