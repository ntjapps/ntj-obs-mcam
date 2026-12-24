#include "clock.hpp"

#include <algorithm>

namespace ntj::ndi {

namespace {
// A stamp above this cannot be turned into nanoseconds.
constexpr int64_t kMaxStamp = INT64_MAX / 100;
} // namespace

void Clock::reset()
{
	locked_ = false;
	offset_ = 0;
	stream_[0] = Stream();
	stream_[1] = Stream();
}

uint64_t Clock::map(Kind kind, int64_t ndi_timestamp, uint64_t arrival_ns)
{
	if (ndi_timestamp <= 0 || ndi_timestamp >= kMaxStamp)
		return arrival_ns; // unknown (INT64_MAX), not set (0) or nonsense
	const int64_t t = ndi_timestamp * 100;
	const int64_t arrival = static_cast<int64_t>(std::min<uint64_t>(arrival_ns, INT64_MAX / 2));
	Stream &s = stream_[static_cast<int>(kind)];
	Stream &other = stream_[1 - static_cast<int>(kind)];

	auto restart = [&] {
		offset_ = arrival - t;
		locked_ = true;
		resets_++;
		s = Stream();
		other = Stream(); // its stamps are from the old clock too
		s.has_last = true;
		s.last = t;
	};

	if (!locked_) {
		offset_ = arrival - t;
		locked_ = true;
		s.has_last = true;
		s.last = t;
		return arrival_ns;
	}
	if (s.has_last && t < s.last - static_cast<int64_t>(kBackwardsNs)) {
		restart();
		return arrival_ns;
	}
	s.has_last = true;
	s.last = std::max(s.last, t);

	const int64_t cand = arrival - t; // what the offset would be if this one had come without any delay
	if (cand < offset_) {
		offset_ = cand; // the least delay seen is the true one
		s.high = false;
	} else {
		const int64_t diff = cand - offset_;
		if (diff > static_cast<int64_t>(kHighNs)) {
			if (!s.high) {
				s.high = true;
				s.high_since = arrival_ns;
				s.high_min = cand;
			} else {
				s.high_min = std::min(s.high_min, cand);
				if (arrival_ns - s.high_since >= kSustainNs) {
					// It stays: the delay is real (or the clock of the sender runs on another rate). Take it, so
					// that the sound after it is not dropped for good.
					offset_ = s.high_min;
					resets_++;
					s.high = false;
				}
			}
		} else {
			s.high = false;
			offset_ += diff >> 8; // follows a sender whose clock runs a little slow
		}
	}

	const int64_t mapped = t + offset_;
	if (mapped <= 0 || mapped > arrival)
		return arrival_ns;
	return static_cast<uint64_t>(mapped);
}

} // namespace ntj::ndi
