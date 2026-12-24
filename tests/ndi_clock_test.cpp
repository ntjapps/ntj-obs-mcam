// Unit tests of src/ndi/clock.*: the mapping of an NDI camera's time stamps to OBS's clock.
// No libobs and no NDI.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "../src/ndi/clock.hpp"
#include "check.hpp"

using ntj::ndi::Clock;
using Kind = Clock::Kind;

namespace {
constexpr uint64_t kMs = 1000000ULL;
constexpr uint64_t kSec = 1000000000ULL;
// The sender's clock starts far from ours: stamp = (sender ns) / 100.
constexpr int64_t kSenderEpoch = 7000000000000000LL; // in 100 ns units
int64_t stamp(uint64_t sender_ns) { return kSenderEpoch + static_cast<int64_t>(sender_ns / 100); }
constexpr uint64_t kOurEpoch = 5000 * kSec;
int64_t signed_diff(uint64_t a, uint64_t b) { return static_cast<int64_t>(a) - static_cast<int64_t>(b); }

void test_first_sample_is_arrival()
{
	Clock c;
	CHECK(!c.locked());
	uint64_t t = c.map(Kind::Video, stamp(0), kOurEpoch + 50 * kMs);
	CHECK_EQ(t, kOurEpoch + 50 * kMs);
	CHECK(c.locked());
}

void test_steady_stream_follows_sender_spacing()
{
	Clock c;
	uint64_t prev = 0;
	int64_t worst_spacing_error = 0;
	for (int i = 0; i < 300; i++) {
		uint64_t sender = (uint64_t)i * 33333333ULL;
		uint64_t arrival = kOurEpoch + sender + 8 * kMs; // a fixed delay of 8 ms
		uint64_t m = c.map(Kind::Video, stamp(sender), arrival);
		CHECK(m <= arrival);
		if (i) {
			int64_t err = signed_diff(m - prev, 33333333ULL);
			worst_spacing_error = std::max<int64_t>(worst_spacing_error, std::llabs(err));
		}
		prev = m;
	}
	CHECK(worst_spacing_error < 1000); // under a microsecond: the stamps give the spacing, not the arrival
	CHECK_EQ(c.resets(), 0u);
}

void test_jitter_does_not_enter_the_stamp()
{
	Clock c;
	uint32_t seed = 12345;
	int64_t worst_lateness = 0;
	for (int i = 0; i < 600; i++) {
		seed = seed * 1664525u + 1013904223u;
		uint64_t jitter = (seed >> 8) % (15 * kMs); // 0 .. 15 ms of network jitter
		uint64_t sender = (uint64_t)i * 33333333ULL;
		uint64_t arrival = kOurEpoch + sender + 5 * kMs + jitter;
		uint64_t m = c.map(Kind::Video, stamp(sender), arrival);
		CHECK(m <= arrival);
		if (i > 50)
			worst_lateness = std::max<int64_t>(worst_lateness, signed_diff(arrival, m));
	}
	// The mapped time is "when it would have arrived without jitter" plus what the envelope has not yet learned:
	// never more than the jitter itself.
	CHECK(worst_lateness <= (int64_t)(16 * kMs));
	CHECK_EQ(c.resets(), 0u);
}

void test_envelope_takes_the_least_delay()
{
	Clock c;
	// The first picture came late (50 ms), the second on time: from then on the delay is 0.
	c.map(Kind::Video, stamp(0), kOurEpoch + 50 * kMs);
	uint64_t arr = kOurEpoch + 33 * kMs;
	uint64_t m = c.map(Kind::Video, stamp(33 * kMs), arr);
	CHECK_EQ(m, arr);
	CHECK_EQ(c.offset_ns(), (int64_t)kOurEpoch - (int64_t)stamp(0) * 100);
}

void test_slow_sender_clock_is_followed()
{
	Clock c;
	// The sender's clock runs 0.05 % slow: every second its stamps fall 0.5 ms behind ours.
	int64_t worst = 0;
	for (int i = 0; i < 30 * 30; i++) { // 30 s at 30 fps
		uint64_t ours = (uint64_t)i * 33333333ULL;
		uint64_t sender = ours - ours / 2000;
		uint64_t arrival = kOurEpoch + ours + 4 * kMs;
		uint64_t m = c.map(Kind::Video, stamp(sender), arrival);
		CHECK(m <= arrival);
		if (i > 100)
			worst = std::max<int64_t>(worst, signed_diff(arrival, m));
	}
	CHECK(worst < (int64_t)(10 * kMs));
}

void test_fast_sender_clock_is_followed()
{
	Clock c;
	int64_t worst = 0;
	for (int i = 0; i < 30 * 30; i++) {
		uint64_t ours = (uint64_t)i * 33333333ULL;
		uint64_t sender = ours + ours / 2000;
		uint64_t arrival = kOurEpoch + ours + 4 * kMs;
		uint64_t m = c.map(Kind::Video, stamp(sender), arrival);
		CHECK(m <= arrival);
		if (i > 100)
			worst = std::max<int64_t>(worst, signed_diff(arrival, m));
	}
	CHECK(worst < (int64_t)(10 * kMs));
}

void test_picture_and_sound_share_one_offset()
{
	Clock c;
	// Sound arrives 20 ms earlier than the picture of the same moment (the picture is decoded). Their stamps are equal.
	int64_t picture_behind_sound = 0;
	for (int i = 0; i < 200; i++) {
		uint64_t sender = (uint64_t)i * 33333333ULL;
		uint64_t a_arr = kOurEpoch + sender + 3 * kMs;
		uint64_t v_arr = a_arr + 20 * kMs;
		uint64_t ma = c.map(Kind::Audio, stamp(sender), a_arr);
		uint64_t mv = c.map(Kind::Video, stamp(sender), v_arr);
		CHECK(ma <= a_arr && mv <= v_arr);
		if (i > 10)
			picture_behind_sound = std::max<int64_t>(picture_behind_sound, std::llabs(signed_diff(mv, ma)));
	}
	// Equal stamps give (nearly) equal times: the sync of the sender is kept.
	CHECK(picture_behind_sound < (int64_t)kMs);
	CHECK_EQ(c.resets(), 0u);
}

void test_unknown_stamp_gives_arrival()
{
	Clock c;
	uint64_t arr = kOurEpoch + 123456;
	CHECK_EQ(c.map(Kind::Video, ntj::ndi::kNdiTimestampUnknown, arr), arr);
	CHECK(!c.locked()); // does not teach the clock anything
	CHECK_EQ(c.map(Kind::Audio, 0, arr + 1), arr + 1);
	CHECK_EQ(c.map(Kind::Audio, -5, arr + 2), arr + 2);
	CHECK_EQ(c.map(Kind::Audio, INT64_MAX - 3, arr + 3), arr + 3); // x 100 would overflow
	CHECK(!c.locked());

	// A known stream with one unknown stamp in it: that one gets the arrival time, the others stay on the grid.
	c.map(Kind::Video, stamp(0), kOurEpoch);
	uint64_t m1 = c.map(Kind::Video, stamp(33333333ULL), kOurEpoch + 33333333ULL + 2 * kMs);
	uint64_t mu = c.map(Kind::Video, ntj::ndi::kNdiTimestampUnknown, kOurEpoch + 66 * kMs);
	uint64_t m3 = c.map(Kind::Video, stamp(100000000ULL), kOurEpoch + 100 * kMs + 1 * kMs);
	CHECK_EQ(mu, kOurEpoch + 66 * kMs);
	CHECK(m3 > m1);
	CHECK(c.resets() == 0);
}

void test_stall_and_catch_up_is_not_a_restart()
{
	Clock c;
	uint64_t sender = 0;
	for (int i = 0; i < 60; i++, sender += 33333333ULL)
		c.map(Kind::Video, stamp(sender), kOurEpoch + sender + 5 * kMs);
	int64_t offset_before = c.offset_ns();
	// The network stands still for 1.5 s; then the queued pictures come at once, newest last.
	uint64_t arrive = kOurEpoch + sender + 1500 * kMs;
	int late_pictures = 0;
	for (int i = 0; i < 45; i++, sender += 33333333ULL) {
		uint64_t m = c.map(Kind::Video, stamp(sender), arrive + (uint64_t)i * kMs);
		if (signed_diff(arrive + (uint64_t)i * kMs, m) > (int64_t)(100 * kMs))
			late_pictures++;
	}
	CHECK(late_pictures > 20); // the old ones are known to be old ...
	CHECK_EQ(c.resets(), 0u);   // ... and the envelope did not give in
	CHECK(std::llabs(c.offset_ns() - offset_before) < (int64_t)(5 * kMs));
	// Sound of that time is dropped by the caller.
	CHECK(Clock::audio_too_late(kOurEpoch, kOurEpoch + 101 * kMs));
}

void test_delay_that_stays_is_accepted()
{
	Clock c;
	uint64_t sender = 0;
	uint64_t now = kOurEpoch;
	for (int i = 0; i < 60; i++, sender += 20 * kMs, now += 20 * kMs)
		c.map(Kind::Audio, stamp(sender), now + 3 * kMs);
	// The network is now 400 ms slower for good.
	int dropped = 0, total = 0;
	for (int i = 0; i < 200; i++, sender += 20 * kMs, now += 20 * kMs) {
		uint64_t arr = now + 403 * kMs;
		uint64_t m = c.map(Kind::Audio, stamp(sender), arr);
		total++;
		if (Clock::audio_too_late(m, arr))
			dropped++;
	}
	CHECK(c.resets() == 1);
	CHECK(dropped > 0);           // the first second is dropped ...
	CHECK(dropped <= 55);         // ... and then sound comes through again, not never
	uint64_t arr = now + 403 * kMs;
	uint64_t m = c.map(Kind::Audio, stamp(sender), arr);
	CHECK(!Clock::audio_too_late(m, arr));
	CHECK(total == 200);
}

void test_clock_restart_backwards()
{
	Clock c;
	uint64_t now = kOurEpoch;
	uint64_t sender = 600 * kSec; // the sender has been up for 10 minutes
	for (int i = 0; i < 90; i++, sender += 33333333ULL, now += 33333333ULL) {
		c.map(Kind::Video, stamp(sender), now + 2 * kMs);
		c.map(Kind::Audio, stamp(sender), now + 1 * kMs);
	}
	// The phone restarts its stream: stamps begin at 0 again.
	uint64_t arr = now + 2 * kMs;
	uint64_t m = c.map(Kind::Audio, stamp(0) + 1, arr);
	CHECK_EQ(m, arr);
	CHECK_EQ(c.resets(), 1u);
	// The picture that follows is on the new clock; it must not start a second restart or be dropped.
	uint64_t varr = arr + 5 * kMs;
	uint64_t vm = c.map(Kind::Video, stamp(0) + 100, varr);
	CHECK(vm <= varr);
	CHECK(!Clock::audio_too_late(vm, varr));
	CHECK_EQ(c.resets(), 1u);
	// And the stream goes on at the sender's spacing.
	uint64_t prev = vm;
	for (int i = 1; i < 30; i++) {
		uint64_t s = (uint64_t)i * 33333333ULL + 10000;
		uint64_t a = varr + (uint64_t)i * 33333333ULL;
		uint64_t mm = c.map(Kind::Video, stamp(s), a);
		CHECK(mm > prev);
		prev = mm;
	}
}

void test_clock_jump_forwards()
{
	Clock c;
	uint64_t now = kOurEpoch;
	uint64_t sender = 0;
	for (int i = 0; i < 60; i++, sender += 33333333ULL, now += 33333333ULL)
		c.map(Kind::Video, stamp(sender), now + 6 * kMs);
	// The sender's clock is stepped forward by an hour (a time sync).
	sender += 3600 * kSec;
	for (int i = 0; i < 10; i++, sender += 33333333ULL, now += 33333333ULL) {
		uint64_t arr = now + 6 * kMs;
		uint64_t m = c.map(Kind::Video, stamp(sender), arr);
		CHECK(m <= arr);
		CHECK(arr - m < 10 * kMs);
	}
	CHECK_EQ(c.resets(), 0u);
}

void test_reset_for_new_connection()
{
	Clock c;
	c.map(Kind::Video, stamp(1000 * kSec), kOurEpoch);
	CHECK(c.locked());
	c.reset();
	CHECK(!c.locked());
	// A different camera, with a clock that is far behind: the first picture is the arrival time again.
	uint64_t arr = kOurEpoch + 10 * kSec;
	CHECK_EQ(c.map(Kind::Video, stamp(5 * kSec), arr), arr);
	CHECK_EQ(c.resets(), 0u);
}

void test_never_later_than_arrival_and_never_zero()
{
	Clock c;
	uint32_t seed = 99;
	for (int i = 0; i < 5000; i++) {
		seed = seed * 1664525u + 1013904223u;
		uint64_t sender = (uint64_t)i * 16666667ULL;
		uint64_t jitter = (seed >> 4) % (300 * kMs);
		uint64_t arr = kOurEpoch + sender + jitter;
		int64_t st = (seed & 7) == 0 ? ntj::ndi::kNdiTimestampUnknown : stamp(sender);
		uint64_t m = c.map((seed & 1) ? Kind::Video : Kind::Audio, st, arr);
		CHECK(m <= arr);
		CHECK(m > 0);
	}
}

void test_audio_late_limit()
{
	CHECK(!Clock::audio_too_late(1000 * kMs, 1000 * kMs));
	CHECK(!Clock::audio_too_late(1000 * kMs, 1100 * kMs)); // exactly 100 ms: kept
	CHECK(Clock::audio_too_late(1000 * kMs, 1100 * kMs + 1));
	CHECK(!Clock::audio_too_late(1100 * kMs, 1000 * kMs)); // in the future is never late
	CHECK(Clock::audio_too_late(1000 * kMs, 1060 * kMs, 50 * kMs));
}

void test_small_arrival_times()
{
	// A sender stamp larger than the arrival time in ns must not make the mapped time wrap around.
	Clock c;
	c.map(Kind::Video, stamp(0), 1000);
	uint64_t m = c.map(Kind::Video, stamp(1000000), 2000);
	CHECK(m <= 2000);
}
} // namespace

int main()
{
	test_first_sample_is_arrival();
	test_steady_stream_follows_sender_spacing();
	test_jitter_does_not_enter_the_stamp();
	test_envelope_takes_the_least_delay();
	test_slow_sender_clock_is_followed();
	test_fast_sender_clock_is_followed();
	test_picture_and_sound_share_one_offset();
	test_unknown_stamp_gives_arrival();
	test_stall_and_catch_up_is_not_a_restart();
	test_delay_that_stays_is_accepted();
	test_clock_restart_backwards();
	test_clock_jump_forwards();
	test_reset_for_new_connection();
	test_never_later_than_arrival_and_never_zero();
	test_audio_late_limit();
	test_small_arrival_times();
	std::printf("ndi_clock_test: %d passed, %d failed\n", check::passes(), check::failures());
	return check::failures() ? 1 : 0;
}
