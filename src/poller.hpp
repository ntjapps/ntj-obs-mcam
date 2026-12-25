// One worker thread that asks the phone once a second. No libobs calls in here.
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <optional>

#include "decision.hpp"
#include "http.hpp"

namespace mcam {

struct FetchResult {
	Failure failure = Failure::None;
	PhoneStatus status;
	std::string error; // for the log only
};

// Runs on the worker thread. Must return soon after `stop` turns true.
using Fetch = std::function<FetchResult(const Settings &settings, const PhoneAddress &address,
					const std::atomic<bool> &stop)>;

struct Snapshot {
	Settings settings;
	Observation obs;
	std::string last_error;
};

// Turns a host name into an IPv4 address. Runs on the worker thread.
using Resolver = std::function<std::optional<std::string>(const std::string &host)>;

class Poller {
public:
	explicit Poller(Fetch fetch, Resolver resolve = resolve_ipv4);
	~Poller();
	Poller(const Poller &) = delete;
	Poller &operator=(const Poller &) = delete;

	// Forgets what it knew about the phone and asks again at once. Does nothing
	// when the address, the port and the chosen phone are the same as before. The tally in `settings` is not used.
	void set_settings(const Settings &settings);
	// Tells the phone at once, not at the next second. What is known about the phone stays.
	void set_tally(Tally tally);
	Snapshot snapshot() const;

	// Asks the thread to end and waits for it up to `wait_ms`. A thread that is
	// still stuck then (a slow name lookup) is let go; it only touches its own state.
	// Returns true when the thread had ended.
	bool stop(int wait_ms = 2000);

	struct Impl; // public only so that the thread function can reach it

private:
	std::shared_ptr<Impl> impl_;
};

} // namespace mcam
