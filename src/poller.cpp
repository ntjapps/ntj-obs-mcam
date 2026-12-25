#include "poller.hpp"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace mcam {

struct Poller::Impl {
	mutable std::mutex m;
	std::condition_variable cv;
	std::atomic<bool> stop{false};
	bool finished = false;
	uint64_t generation = 0;
	Settings settings;
	Observation obs;
	std::string last_error;
	Fetch fetch;
	Resolver resolve;
	std::thread thread;
};

static void run(std::shared_ptr<Poller::Impl> impl)
{
	std::unique_lock<std::mutex> lk(impl->m);
	while (!impl->stop.load()) {
		Settings settings = impl->settings;
		const Tally tally = settings.tally;
		uint64_t gen = impl->generation;
		auto addr = parse_address(settings.address);
		if (!addr || settings.srt_port < 1 || settings.srt_port > 65535) {
			impl->cv.wait(lk, [&] { return impl->stop.load() || impl->generation != gen; });
			continue;
		}

		auto started = std::chrono::steady_clock::now();
		lk.unlock();
		std::string resolved;
		FetchResult r;
		if (addr->is_ip()) {
			r = impl->fetch(settings, *addr, impl->stop);
		} else {
			auto ip = impl->resolve(addr->host);
			if (ip) {
				resolved = *ip;
				PhoneAddress by_ip = *addr;
				by_ip.host = *ip;
				r = impl->fetch(settings, by_ip, impl->stop);
			} else {
				r.failure = Failure::Unresolved;
				r.error = "no IPv4 address for '" + addr->host + "'";
			}
		}
		lk.lock();
		if (impl->stop.load())
			break;

		if (gen == impl->generation) {
			if (!resolved.empty())
				impl->obs.resolved_ip = resolved;
			if (r.failure == Failure::None) {
				impl->obs.last_ok = r.status;
				impl->obs.last_ok_ms = now_ms();
				impl->obs.last_failure = Failure::None;
				impl->last_error.clear();
			} else {
				// One lost answer keeps the picture, but not when the address belongs to another phone now.
				if (r.failure == Failure::OtherPhone)
					impl->obs.last_ok.reset();
				impl->obs.last_failure = r.failure;
				impl->last_error = r.error;
			}
		}

		impl->cv.wait_until(lk, started + std::chrono::milliseconds(1000),
				    [&] { return impl->stop.load() || impl->generation != gen || impl->settings.tally != tally; });
	}
	impl->finished = true;
	impl->cv.notify_all();
}

Poller::Poller(Fetch fetch, Resolver resolve) : impl_(std::make_shared<Impl>())
{
	impl_->fetch = std::move(fetch);
	impl_->resolve = std::move(resolve);
	impl_->thread = std::thread(run, impl_);
}

Poller::~Poller()
{
	stop();
}

void Poller::set_settings(const Settings &settings)
{
	std::lock_guard<std::mutex> lk(impl_->m);
	// OBS calls update for many reasons; the same values change nothing.
	if (settings.address == impl_->settings.address && settings.srt_port == impl_->settings.srt_port &&
	    settings.phone_id == impl_->settings.phone_id)
		return;
	const Tally tally = impl_->settings.tally;
	impl_->settings = settings;
	impl_->settings.tally = tally;
	impl_->obs = Observation();
	impl_->last_error.clear();
	impl_->generation++;
	impl_->cv.notify_all();
}

void Poller::set_tally(Tally tally)
{
	std::lock_guard<std::mutex> lk(impl_->m);
	if (tally == impl_->settings.tally)
		return;
	impl_->settings.tally = tally;
	impl_->cv.notify_all();
}

Snapshot Poller::snapshot() const
{
	std::lock_guard<std::mutex> lk(impl_->m);
	Snapshot s;
	s.settings = impl_->settings;
	s.obs = impl_->obs;
	s.last_error = impl_->last_error;
	return s;
}

bool Poller::stop(int wait_ms)
{
	std::unique_lock<std::mutex> lk(impl_->m);
	if (!impl_->thread.joinable())
		return true;
	impl_->stop.store(true);
	impl_->cv.notify_all();
	bool ended = impl_->cv.wait_for(lk, std::chrono::milliseconds(wait_ms), [&] { return impl_->finished; });
	std::thread t = std::move(impl_->thread);
	lk.unlock();
	if (ended)
		t.join();
	else
		t.detach();
	return ended;
}

} // namespace mcam
