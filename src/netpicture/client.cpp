#include "client.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <random>
#include <thread>

#include "connection.hpp"
#include "http.hpp"
#include "png.hpp"

namespace ntj::net {

namespace {

constexpr int kConnectMs = 5000; // Windows takes 2 seconds to notice that nobody listens
constexpr int kAnswerMs = 5000;  // for the answer to the request, for the first message, and for sending
constexpr int kTypingMs = 700;
constexpr int kRateMs = 2000;
constexpr int kSlowMs = 400;     // a picture that takes longer to arrive or to be unpacked
constexpr int kSlowShownMs = 5000;

int64_t now_ms()
{
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

} // namespace

struct Client::Shared {
	mutable std::mutex m;
	std::condition_variable cv;
	std::thread thread;
	bool finished = false;
	std::atomic<bool> stop{false};
	std::atomic<uint64_t> generation{0}; // goes up with each address, and when the whole picture is asked for

	// Under the mutex:
	std::string address;
	int64_t not_before = 0; // the address may still be being typed
	Status status;
	int64_t slow_network_until = 0, slow_pc_until = 0;
	std::optional<Part> part; // waits to be taken
	struct Arrived {
		int64_t at;
		size_t bytes;
		uint64_t pixels;
	};
	std::deque<Arrived> arrived; // over kRateMs; no more than the video frames of that time
	double peak_pixels = 0;
	int peak_kbps = 0;

	// When data came last over the connection that brought the picture. 0: there is no picture.
	std::atomic<int64_t> alive{0};
	std::atomic<uint64_t> size{0}; // width << 32 | height
};

namespace {

using Shared = Client::Shared;

// One try, from the name to the end of the connection. Runs on the client's thread.
class Session {
public:
	Session(Shared &shared, uint64_t generation, Address address)
		: s_(shared), generation_(generation), address_(std::move(address)),
		  interrupted_([this] { return s_.stop || s_.generation != generation_; })
	{
	}

	// Why it ended. Without a meaning when it was interrupted.
	State run()
	{
		std::string host = address_.host;
		if (!address_.ip) {
			// The sender wants numbers as Host, so that no name can be pointed at it.
			const auto ip = mcam::resolve_ipv4(host);
			if (!ip)
				return State::NoName;
			host = *ip;
		}
		switch (net_.open(host, address_.port, kConnectMs, interrupted_)) {
		case Connection::Opened::Yes: break;
		case Connection::Opened::Refused: return State::NobodyListens;
		default: return State::NoAnswer;
		}
		std::vector<uint8_t> rest;
		if (const State state = shake_hands(address_.authority(host), rest); state != State::Waiting)
			return state;
		{
			const uint64_t size = s_.size;
			if (!send(Op::Text, greeting(static_cast<uint32_t>(size >> 32), static_cast<uint32_t>(size))))
				return State::Lost;
		}
		return listen(rest);
	}

	// It went well long enough for the next pause to be a short one.
	bool was_good() const { return greeted_at_ && now_ms() - greeted_at_ >= kSilenceMs; }
	int http() const { return http_; }

private:
	uint32_t random() { return random_(); }

	bool send(Op op, const std::string &payload)
	{
		return net_.send_all(client_frame(op, payload, random()), kAnswerMs, interrupted_);
	}

	State shake_hands(const std::string &authority, std::vector<uint8_t> &rest)
	{
		uint8_t raw[16];
		for (uint8_t &b : raw)
			b = static_cast<uint8_t>(random());
		const std::string key = base64(raw, sizeof(raw));
		if (!net_.send_all(upgrade_request(address_.path, authority, key), kAnswerMs, interrupted_))
			return State::Lost;
		std::string got;
		mcam::ResponseHead head;
		const int64_t until = now_ms() + kAnswerMs;
		for (;;) {
			if (net_.wait_readable(static_cast<int>(std::max<int64_t>(0, until - now_ms())), interrupted_) !=
			    Connection::Ready::Yes)
				return State::NotASender;
			uint8_t chunk[2048];
			const int n = net_.read(chunk, sizeof(chunk));
			if (n < 0) // also a sender that has too many connections already
				return got.empty() ? State::Lost : State::NotASender;
			got.append(reinterpret_cast<const char *>(chunk), static_cast<size_t>(n));
			const mcam::HeadParse parsed = mcam::parse_response_head(got, head);
			if (parsed == mcam::HeadParse::Bad)
				return State::NotASender;
			if (parsed == mcam::HeadParse::Ok)
				break;
		}
		http_ = head.status;
		if (head.status == 404)
			return State::WrongAddress;
		if (head.status == 503)
			return State::Full;
		if (head.status != 101)
			return State::RefusedOther;
		if (!is_upgrade(got.substr(0, head.head_size), key))
			return State::NotASender;
		rest.assign(got.begin() + static_cast<std::ptrdiff_t>(head.head_size), got.end());
		return State::Waiting;
	}

	State listen(const std::vector<uint8_t> &rest)
	{
		std::vector<uint8_t> inbox(64 * 1024);
		const int64_t begin = now_ms();
		int64_t last = begin;
		if (const auto end = feed(rest.data(), rest.size()))
			return *end;
		for (;;) {
			const auto ready = net_.wait_readable(static_cast<int>(std::max<int64_t>(0, last + kSilenceMs - now_ms())),
							      interrupted_);
			if (ready == Connection::Ready::Interrupted)
				return State::Lost;
			if (ready == Connection::Ready::No)
				return State::Silent;
			const int n = net_.read(inbox.data(), inbox.size());
			if (n < 0)
				return State::Lost;
			if (n > 0) {
				came();
				if (const auto end = feed(inbox.data(), static_cast<size_t>(n)))
					return *end;
				// What came meanwhile waits in the system: being busy is not silence.
				came();
				last = now_ms();
			}
			if (!greeted_at_ && now_ms() - begin > kAnswerMs)
				return State::NotASender;
		}
	}

	void came()
	{
		int64_t before = s_.alive;
		// Another thread may take the picture away just now, and then it stays away.
		if (picture_is_ours_ && before)
			s_.alive.compare_exchange_strong(before, now_ms());
	}

	std::optional<State> feed(const uint8_t *data, size_t size)
	{
		while (size) {
			const auto got = reader_.read(data, size);
			if (got == FrameReader::Got::Broken || got == FrameReader::Got::TooLarge)
				return greeted_at_ ? State::Damaged : State::NotASender;
			if (got == FrameReader::Got::More) {
				if (reader_.inside_binary() && !picture_since_)
					picture_since_ = now_ms();
				continue;
			}
			std::vector<uint8_t> &payload = reader_.payload();
			std::optional<State> end;
			switch (reader_.op()) {
			case Op::Text: end = text(payload); break;
			case Op::Binary: end = picture(payload); break;
			case Op::Ping:
				if (!send(Op::Pong, std::string(payload.begin(), payload.end())))
					end = State::Lost;
				break;
			case Op::Close:
				send(Op::Close, std::string(payload.begin(), payload.begin() + (payload.size() < 2 ? 0 : 2)));
				end = State::SwitchedOff;
				break;
			default: break;
			}
			if (end)
				return end;
		}
		return std::nullopt;
	}

	std::optional<State> text(const std::vector<uint8_t> &payload)
	{
		Hello hello;
		switch (read_text(payload.data(), payload.size(), hello)) {
		case TextKind::Other: return std::nullopt;
		case TextKind::Newer: return State::Newer;
		case TextKind::Bad: return State::Damaged;
		case TextKind::Hello: break;
		}
		hello_ = hello;
		reader_.set_max_binary(max_picture_message(hello));
		if (!greeted_at_)
			greeted_at_ = now_ms();
		const uint64_t size = static_cast<uint64_t>(hello.width) << 32 | hello.height;
		std::lock_guard<std::mutex> lk(s_.m);
		if (interrupted_())
			return State::Lost;
		if (s_.size.exchange(size) != size) {
			// The old picture belongs to the old size. The whole new one is on its way.
			s_.alive = 0;
			picture_is_ours_ = false;
		}
		s_.status.width = hello.width;
		s_.status.height = hello.height;
		if (!picture_is_ours_)
			s_.status.state = State::Waiting;
		return std::nullopt;
	}

	std::optional<State> picture(std::vector<uint8_t> &payload)
	{
		const int64_t begun = now_ms(), since = picture_since_ ? picture_since_ : begun;
		picture_since_ = 0;
		PictureHead head;
		switch (read_picture_head(payload.data(), payload.size(), hello_, head)) {
		case PictureKind::Other: return std::nullopt;
		case PictureKind::Newer: return State::Newer;
		case PictureKind::Bad: return State::Damaged;
		case PictureKind::Picture: break;
		}
		// The first one of a connection must be whole: what is there may be anything.
		if (!head.whole && !picture_is_ours_)
			return State::Damaged;
		const size_t bytes = payload.size();
		Part part;
		if (!decode_png(payload.data() + kPictureHead, bytes - kPictureHead, head.width, head.height, part.pixels))
			return State::Damaged;
		const uint64_t pixels = static_cast<uint64_t>(head.width) * head.height;
		part.picture_width = hello_.width;
		part.picture_height = hello_.height;
		part.whole = head.whole;
		part.x = head.x;
		part.y = head.y;
		part.width = head.width;
		part.height = head.height;
		if (head.whole && (head.width != hello_.width || head.height != hello_.height))
			spread(part);
		const int64_t done = now_ms();

		{
			std::unique_lock<std::mutex> lk(s_.m);
			if (interrupted_())
				return State::Lost;
			s_.part = std::move(part);
			s_.alive = done;
			picture_is_ours_ = true;
			s_.status.state = State::Receiving;
			count(done, bytes, pixels);
			if (begun - since > kSlowMs)
				s_.slow_network_until = done + kSlowShownMs;
			if (done - begun > kSlowMs)
				s_.slow_pc_until = done + kSlowShownMs;
			// The next one is unpacked when OBS has taken this one: more than OBS shows is never worked on.
			s_.cv.wait(lk, [&] { return !s_.part || interrupted_(); });
			if (interrupted_())
				return State::Lost;
		}
		if (!send(Op::Text, shown(head.number)))
			return State::Lost;
		return std::nullopt;
	}

	// A whole picture of which only a part was sent: the rest is empty.
	static void spread(Part &part)
	{
		std::vector<uint8_t> all(static_cast<size_t>(part.picture_width) * part.picture_height * 4);
		for (uint32_t y = 0; y < part.height; y++)
			std::memcpy(all.data() + (static_cast<size_t>(part.y + y) * part.picture_width + part.x) * 4,
				    part.pixels.data() + static_cast<size_t>(y) * part.width * 4, static_cast<size_t>(part.width) * 4);
		part.pixels = std::move(all);
		part.x = part.y = 0;
		part.width = part.picture_width;
		part.height = part.picture_height;
	}

	void count(int64_t now, size_t bytes, uint64_t pixels) // under the mutex
	{
		s_.arrived.push_back({now, bytes, pixels});
		while (now - s_.arrived.front().at > kRateMs)
			s_.arrived.pop_front();
		double second_bytes = 0, second_pixels = 0;
		for (const Shared::Arrived &a : s_.arrived) {
			if (now - a.at < 1000) {
				second_bytes += static_cast<double>(a.bytes);
				second_pixels += static_cast<double>(a.pixels);
			}
		}
		s_.peak_kbps = std::max(s_.peak_kbps, static_cast<int>(second_bytes * 8 / 1000));
		s_.peak_pixels = std::max(s_.peak_pixels, second_pixels);
	}

	Shared &s_;
	const uint64_t generation_;
	const Address address_;
	const Interrupted interrupted_;
	std::random_device random_;
	Connection net_;
	FrameReader reader_;
	Hello hello_;
	int http_ = 0;
	int64_t greeted_at_ = 0;
	int64_t picture_since_ = 0; // when the first bytes of a picture came that is not complete
	bool picture_is_ours_ = false; // what is shown came over this connection
};

void run(std::shared_ptr<Shared> shared)
{
	Shared &s = *shared;
	int failures = 0;
	uint64_t seen = 0;
	std::unique_lock<std::mutex> lk(s.m);
	while (!s.stop) {
		const uint64_t generation = s.generation;
		const auto changed = [&] { return s.stop || s.generation != generation; };
		if (generation != seen)
			failures = 0;
		seen = generation;
		const Address address = parse_picture_address(s.address);
		if (!address.ok()) {
			s.status = Status();
			s.status.state = address.problem == AddressProblem::Empty       ? State::NoAddress
					 : address.problem == AddressProblem::Encrypted ? State::Encrypted
											: State::BadAddress;
			s.cv.wait(lk, changed);
			continue;
		}
		if (failures == 0)
			s.status.state = State::Connecting;
		s.status.place = address.place();
		if (s.cv.wait_until(lk, std::chrono::steady_clock::time_point(std::chrono::milliseconds(s.not_before)), changed))
			continue;
		lk.unlock();
		State ended = State::Lost;
		int http = 0;
		bool good = false;
		try {
			Session session(s, generation, address);
			ended = session.run();
			http = session.http();
			good = session.was_good();
		} catch (...) { // no memory
			ended = State::Lost;
		}
		lk.lock();
		if (changed())
			continue;
		failures = good ? 1 : failures + 1;
		s.status.state = ended;
		s.status.http = http;
		s.arrived.clear();
		s.cv.wait_for(lk, std::chrono::milliseconds(pause_ms(failures)), changed);
	}
	s.part.reset();
	s.finished = true;
	s.cv.notify_all();
}

} // namespace

Client::Client() : shared_(std::make_shared<Shared>())
{
	shared_->thread = std::thread(run, shared_);
}

Client::~Client()
{
	stop();
}

void Client::set_address(const std::string &address)
{
	std::lock_guard<std::mutex> lk(shared_->m);
	if (address == shared_->address)
		return;
	shared_->not_before = shared_->address.empty() ? 0 : now_ms() + kTypingMs;
	shared_->address = address;
	shared_->status = Status();
	shared_->status.state = State::Connecting;
	shared_->slow_network_until = shared_->slow_pc_until = 0;
	shared_->arrived.clear();
	shared_->peak_pixels = 0;
	shared_->peak_kbps = 0;
	shared_->part.reset();
	shared_->alive = 0;
	shared_->generation++;
	shared_->cv.notify_all();
}

void Client::ask_for_whole()
{
	std::lock_guard<std::mutex> lk(shared_->m);
	shared_->part.reset();
	shared_->alive = 0;
	shared_->generation++;
	shared_->cv.notify_all();
}

bool Client::take(Part &out)
{
	std::lock_guard<std::mutex> lk(shared_->m);
	if (!shared_->part)
		return false;
	out = std::move(*shared_->part);
	shared_->part.reset();
	shared_->cv.notify_all();
	return true;
}

bool Client::visible() const
{
	const int64_t alive = shared_->alive;
	return alive && now_ms() - alive < kSilenceMs;
}

void Client::size(uint32_t &width, uint32_t &height) const
{
	const uint64_t size = shared_->size;
	width = static_cast<uint32_t>(size >> 32);
	height = static_cast<uint32_t>(size);
}

Status Client::status() const
{
	std::lock_guard<std::mutex> lk(shared_->m);
	Status s = shared_->status;
	const int64_t now = now_ms();
	s.slow_network = now < shared_->slow_network_until;
	s.slow_pc = now < shared_->slow_pc_until;
	size_t count = 0;
	double bytes = 0;
	for (const Shared::Arrived &a : shared_->arrived) {
		if (now - a.at < kRateMs) {
			count++;
			bytes += static_cast<double>(a.bytes);
		}
	}
	s.rate = static_cast<double>(count) * 1000 / kRateMs;
	s.kbps = static_cast<int>(bytes * 8 / kRateMs);
	return s;
}

Load Client::load() const
{
	std::lock_guard<std::mutex> lk(shared_->m);
	Load l;
	l.connected = shared_->status.state == State::Receiving || shared_->status.state == State::Waiting;
	l.width = shared_->status.width;
	l.height = shared_->status.height;
	l.pixels_per_second = shared_->peak_pixels;
	l.kbps = shared_->peak_kbps;
	return l;
}

bool Client::stop(int wait_ms)
{
	std::unique_lock<std::mutex> lk(shared_->m);
	if (!shared_->thread.joinable())
		return true;
	shared_->stop = true;
	shared_->cv.notify_all();
	const bool ended = shared_->cv.wait_for(lk, std::chrono::milliseconds(wait_ms), [&] { return shared_->finished; });
	std::thread t = std::move(shared_->thread);
	lk.unlock();
	if (ended)
		t.join();
	else
		t.detach();
	return ended;
}

} // namespace ntj::net
