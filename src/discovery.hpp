// Looks for phones on the network with mDNS, on a thread of its own, and only while somebody asks for it.
// No libobs calls in here.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace mcam {

struct FoundPhone {
	std::string id;
	std::string name; // for display, can be empty
	std::string address; // IPv4 address and port

	bool operator==(const FoundPhone &o) const { return id == o.id && name == o.name && address == o.address; }
};

// IPv4 addresses of the adapters that are up, can do multicast and are not the loopback.
std::vector<std::string> local_adapters();

// The defaults are the real network. The tests put in their own.
struct DiscoveryOptions {
	std::string group = "224.0.0.251"; // where the question goes. An address of one computer also works, for tests
	int port = 5353;
	std::function<std::vector<std::string>()> adapters = local_adapters;
	std::vector<int> first_gaps_ms = {1000, 2000}; // so asked at 0, 1 and 3 seconds
	int gap_ms = 10000; // and then this often
	int forget_after_ms = 35000;
	int round_ms = 15000; // a phone that is there has been heard again within this time
	int tell_after_ms = 200; // several phones answer at about the same time; that is one change
	int tell_gap_ms = 3000; // a settings window is drawn anew each time, which closes an open list in it
	int settle_ms = 2000; // so long after a start a phone that has not answered yet does not count as gone
	size_t max_phones = 64; // and those that somebody wants
};

class Discovery {
public:
	explicit Discovery(DiscoveryOptions options = DiscoveryOptions());
	~Discovery();
	Discovery(const Discovery &) = delete;
	Discovery &operator=(const Discovery &) = delete;

	// Called on the search thread, without a lock, when phones() gives something new. Set it before the first lease.
	void on_change(std::function<void()> changed);

	// The search runs for `ms` from now, or longer if somebody else wants that. Starts it when it does not run.
	// This and the functions that read do no network calls and wait for none.
	// `wanted` is the id of a phone that is looked for: it is taken in for as long also when the table is full.
	void lease(int64_t ms, const std::string &wanted = std::string());
	// The same, and asks at once.
	void search_again(int64_t ms);

	// Every phone once, in the order of the names.
	std::vector<FoundPhone> phones() const;
	// Where this phone was heard, the latest first. A phone can be on two networks.
	std::vector<FoundPhone> find(const std::string &id) const;

	bool running() const;
	uint64_t rounds() const; // how often it has asked
	// The system did not let the last question out on any adapter. macOS does this to a program that may not use the local network.
	bool refused() const;

	// For good: a later lease does nothing. Waits up to `wait_ms` for the thread; true when it has ended. A thread that
	// is stuck in a call of the system is let go, it only touches its own state.
	bool stop(int wait_ms = 2000);

	struct Impl; // public only so that the thread function can reach it

private:
	std::shared_ptr<Impl> impl_;
};

} // namespace mcam
