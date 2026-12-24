// Time stamps of an NDI camera on OBS's clock. No libobs and no NDI, so the unit tests run without both.
//
// The sender's time stamp (units of 100 ns, from the sender's own clock) is mapped to os_gettime_ns with ONE
// offset that picture and sound share, so they keep the sync that the sender made. The offset follows the lower
// envelope of "arrival time minus stamp": the least delay seen is the true one, and a picture or sound chunk
// that comes later than that is late by exactly the difference. The idea is the one of src/pacing.* in
// ntj-obs-capture, written new and small.
//
// A stamp that is unknown, or a clock that jumps back or restarts, gives the arrival time.
#pragma once

#include <cstdint>

namespace ntj::ndi {

constexpr int64_t kNdiTimestampUnknown = INT64_MAX;

class Clock {
public:
	enum class Kind { Video = 0, Audio = 1 };

	// A stamp may differ from the earlier ones of its own kind by this much backwards before it counts as a
	// restart of the sender's clock (stamps of picture and sound are not in order with each other).
	static constexpr uint64_t kBackwardsNs = 500000000ULL;
	// Everything later than the envelope by this much counts as "much later" ...
	static constexpr uint64_t kHighNs = 200000000ULL;
	// ... and when it stays so this long, the delay is real and the envelope moves up to it.
	static constexpr uint64_t kSustainNs = 1000000000ULL;
	// Sound later than this is dropped: late sound makes OBS raise its audio delay for the whole program for good.
	static constexpr uint64_t kAudioLateNs = 100000000ULL;

	// Time of this picture or sound chunk in OBS's clock. Never later than `arrival_ns`.
	uint64_t map(Kind kind, int64_t ndi_timestamp, uint64_t arrival_ns);

	// A new connection: the clock of the sender is not known any more.
	void reset();

	// Sound that starts at `mapped_ns` is too late to be played when it is `now_ns`.
	static bool audio_too_late(uint64_t mapped_ns, uint64_t now_ns, uint64_t limit_ns = kAudioLateNs)
	{
		return now_ns > mapped_ns && now_ns - mapped_ns > limit_ns;
	}

	bool locked() const { return locked_; }
	// OBS time minus stamp, in ns; only meaningful when locked().
	int64_t offset_ns() const { return offset_; }
	// How often the envelope was set again (a restart, or a delay that stayed).
	uint32_t resets() const { return resets_; }

private:
	struct Stream {
		bool has_last = false;
		int64_t last = 0;
		bool high = false; // later than the envelope by kHighNs or more, since high_since
		uint64_t high_since = 0;
		int64_t high_min = 0;
	};

	bool locked_ = false;
	int64_t offset_ = 0;
	uint32_t resets_ = 0;
	Stream stream_[2];
};

} // namespace ntj::ndi
