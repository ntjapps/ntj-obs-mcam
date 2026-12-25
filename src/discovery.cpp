#include "discovery.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>

#include "decision.hpp"
#include "mdns.hpp"
#include "net.hpp"

#ifdef _WIN32
#include <iphlpapi.h>
#else
#include <ifaddrs.h>
#include <net/if.h>
#endif

namespace mcam {

namespace {

constexpr int kSliceMs = 100; // so long until a stop is noticed
constexpr size_t kMaxAdapters = 32; // select() on Windows takes 64 sockets
constexpr size_t kMaxPlaces = 4; // addresses of one phone
constexpr int kMaxPacketsAtOnce = 64;

struct Packet {
	std::vector<uint8_t> data;
	uint32_t source = 0;
};

sockaddr_in address_of(const std::string &ip, int port)
{
	sockaddr_in a;
	std::memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons(static_cast<uint16_t>(port));
	if (inet_pton(AF_INET, ip.c_str(), &a.sin_addr) != 1)
		a.sin_addr.s_addr = htonl(INADDR_ANY);
	return a;
}

template <typename T> bool set_option(sock_t s, int level, int option, const T &value)
{
	return setsockopt(s, level, option, reinterpret_cast<const char *>(&value), sizeof(value)) == 0;
}

// The sockets of one search: one for each adapter that asks, and one that hears what phones tell everybody.
class Sockets {
public:
	explicit Sockets(const DiscoveryOptions &options) : o_(options), to_(address_of(options.group, options.port))
	{
		ensure_net();
		multicast_ = (ntohl(to_.sin_addr.s_addr) >> 28) == 14;
	}
	~Sockets()
	{
		for (auto &a : asking_)
			close_sock(a.second);
		if (listening_ != kBadSock)
			close_sock(listening_);
	}
	Sockets(const Sockets &) = delete;
	Sockets &operator=(const Sockets &) = delete;

	// Adapters come and go while OBS runs (Wi-Fi, a cable, a hotspot).
	void refresh()
	{
		std::vector<std::string> now = o_.adapters();
		std::sort(now.begin(), now.end());
		now.erase(std::unique(now.begin(), now.end()), now.end());
		if (now.size() > kMaxAdapters)
			now.resize(kMaxAdapters);

		for (auto it = asking_.begin(); it != asking_.end();) {
			if (std::binary_search(now.begin(), now.end(), it->first)) {
				++it;
				continue;
			}
			close_sock(it->second);
			it = asking_.erase(it);
		}
		for (const std::string &ip : now) {
			if (asking_.count(ip))
				continue;
			const sock_t s = open_asking(ip);
			if (s != kBadSock)
				asking_[ip] = s;
		}
		if (multicast_ && now != joined_) {
			if (listening_ != kBadSock)
				close_sock(listening_);
			listening_ = open_listening(now);
			joined_ = now;
		}
	}

	// False when the system took the question on no adapter at all.
	bool ask(const std::string &question)
	{
		const bool tried = !asking_.empty();
		for (auto it = asking_.begin(); it != asking_.end();) {
			const auto n = sendto(it->second, question.data(), static_cast<int>(question.size()), 0,
					      reinterpret_cast<const sockaddr *>(&to_), sizeof(to_));
			if (n < 0 && !would_block()) {
				// opened again in the next round, if its adapter is still there
				close_sock(it->second);
				it = asking_.erase(it);
			} else {
				++it;
			}
		}
		return !tried || !asking_.empty();
	}

	std::vector<Packet> wait(int ms)
	{
		std::vector<sock_t> all;
		for (auto &a : asking_)
			all.push_back(a.second);
		if (listening_ != kBadSock)
			all.push_back(listening_);
		std::vector<Packet> out;
		if (all.empty()) {
			std::this_thread::sleep_for(std::chrono::milliseconds(ms));
			return out;
		}
#ifdef _WIN32
		fd_set set;
		FD_ZERO(&set);
		for (sock_t s : all)
			FD_SET(s, &set);
		timeval tv;
		tv.tv_sec = ms / 1000;
		tv.tv_usec = (ms % 1000) * 1000;
		const int ready = select(0, &set, nullptr, nullptr, &tv);
		auto is_ready = [&](size_t i) { return FD_ISSET(all[i], &set) != 0; };
#else
		std::vector<pollfd> set;
		for (sock_t s : all)
			set.push_back({s, POLLIN, 0});
		const int ready = poll(set.data(), static_cast<nfds_t>(set.size()), ms);
		auto is_ready = [&](size_t i) { return set[i].revents != 0; };
#endif
		if (ready < 0) // not expected; it must not become a busy loop
			std::this_thread::sleep_for(std::chrono::milliseconds(ms));
		if (ready <= 0)
			return out;
		for (size_t i = 0; i < all.size(); i++) {
			if (is_ready(i))
				receive(all[i], out);
		}
		return out;
	}

private:
	static void receive(sock_t s, std::vector<Packet> &out)
	{
		uint8_t buf[kMaxMdnsPacket];
		for (int i = 0; i < kMaxPacketsAtOnce; i++) {
			sockaddr_in from;
			std::memset(&from, 0, sizeof(from));
#ifdef _WIN32
			int len = sizeof(from);
#else
			socklen_t len = sizeof(from);
#endif
			const auto n = recvfrom(s, reinterpret_cast<char *>(buf), sizeof(buf), 0, reinterpret_cast<sockaddr *>(&from), &len);
			if (n < 0) {
				if (would_block())
					return;
				continue; // Windows reports here that an earlier question reached nobody, and packets that are too large
			}
			if (n == 0 || from.sin_family != AF_INET)
				continue;
			Packet p;
			p.data.assign(buf, buf + n);
			p.source = ntohl(from.sin_addr.s_addr);
			out.push_back(std::move(p));
		}
	}

	sock_t open_asking(const std::string &ip) const
	{
		const sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		if (s == kBadSock)
			return s;
		const sockaddr_in own = address_of(ip, 0);
		bool ok = set_nonblocking(s) && bind(s, reinterpret_cast<const sockaddr *>(&own), sizeof(own)) == 0;
		if (ok && multicast_) {
			ok = set_option(s, IPPROTO_IP, IP_MULTICAST_IF, own.sin_addr);
			set_option(s, IPPROTO_IP, IP_MULTICAST_TTL, 255); // what the mDNS standard asks for
		}
		if (ok)
			return s;
		close_sock(s);
		return kBadSock;
	}

	// Other programs and the system itself use this port too, so this may fail or hear nothing. The answers to our own
	// questions come to the other sockets.
	sock_t open_listening(const std::vector<std::string> &adapters) const
	{
		const sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		if (s == kBadSock)
			return s;
		const int on = 1;
		set_option(s, SOL_SOCKET, SO_REUSEADDR, on);
#ifdef _WIN32
		const sockaddr_in own = address_of("0.0.0.0", o_.port);
#else
		set_option(s, SOL_SOCKET, SO_REUSEPORT, on);
		// Not every address of this PC: then we would take unicast answers away from the system's own mDNS service.
		const sockaddr_in own = to_;
#endif
		if (!set_nonblocking(s) || bind(s, reinterpret_cast<const sockaddr *>(&own), sizeof(own)) != 0) {
			close_sock(s);
			return kBadSock;
		}
		bool any = false;
		for (const std::string &ip : adapters) {
			ip_mreq group;
			group.imr_multiaddr = to_.sin_addr;
			group.imr_interface = address_of(ip, 0).sin_addr;
			any = set_option(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, group) || any;
		}
		if (any)
			return s;
		close_sock(s);
		return kBadSock;
	}

	const DiscoveryOptions &o_;
	const sockaddr_in to_;
	bool multicast_ = false;
	std::map<std::string, sock_t> asking_; // by the address of the adapter
	sock_t listening_ = kBadSock;
	std::vector<std::string> joined_;
};

// One address at which a phone was heard.
struct Place {
	uint32_t ip = 0;
	int port = 0;
	uint32_t source = 0;
	std::string instance;
	std::string name;
	int64_t heard_ms = 0;

	std::string address() const { return ipv4_text(ip) + ":" + std::to_string(port); }
};

struct Phone {
	std::vector<Place> places;
	uint32_t shown_ip = 0; // stays while it is good, so that a phone on two networks does not change all the time
};

} // namespace

std::vector<std::string> local_adapters()
{
	std::vector<std::string> out;
	char text[64];
#ifdef _WIN32
	ensure_net();
	const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_SKIP_FRIENDLY_NAME;
	ULONG size = 16 * 1024;
	std::vector<uint64_t> buf; // 64 bit, for the alignment of the structures
	ULONG rc = ERROR_BUFFER_OVERFLOW;
	// An adapter can come between two calls, so the size that was right may be too small.
	for (int i = 0; i < 4 && rc == ERROR_BUFFER_OVERFLOW; i++) {
		buf.assign(size / sizeof(uint64_t) + 1, 0);
		size = static_cast<ULONG>(buf.size() * sizeof(uint64_t));
		rc = GetAdaptersAddresses(AF_INET, flags, nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES *>(buf.data()), &size);
	}
	if (rc != NO_ERROR)
		return out;
	for (auto *a = reinterpret_cast<const IP_ADAPTER_ADDRESSES *>(buf.data()); a; a = a->Next) {
		if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK || (a->Flags & IP_ADAPTER_NO_MULTICAST))
			continue;
		for (auto *u = a->FirstUnicastAddress; u; u = u->Next) {
			if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET)
				continue;
			const auto *sin = reinterpret_cast<const sockaddr_in *>(u->Address.lpSockaddr);
			if (inet_ntop(AF_INET, &sin->sin_addr, text, sizeof(text)))
				out.push_back(text);
		}
	}
#else
	ifaddrs *list = nullptr;
	if (getifaddrs(&list) != 0)
		return out;
	for (const ifaddrs *a = list; a; a = a->ifa_next) {
		if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET)
			continue;
		if (!(a->ifa_flags & IFF_UP) || !(a->ifa_flags & IFF_MULTICAST) || (a->ifa_flags & IFF_LOOPBACK))
			continue;
		const auto *sin = reinterpret_cast<const sockaddr_in *>(a->ifa_addr);
		if (inet_ntop(AF_INET, &sin->sin_addr, text, sizeof(text)))
			out.push_back(text);
	}
	freeifaddrs(list);
#endif
	return out;
}

struct Discovery::Impl {
	DiscoveryOptions options;
	std::function<void()> changed;

	// Held for a moment only, never during a system call or the callback: OBS's video thread takes it too.
	mutable std::mutex m;
	std::condition_variable cv;
	std::thread thread;
	bool running = false;
	std::atomic<bool> stop{false};
	int64_t lease_until = 0;
	bool ask_now = false;
	std::map<std::string, Phone> phones; // by id
	std::map<std::string, int64_t> wanted; // ids, and until when

	std::vector<FoundPhone> told; // the list at the last callback
	bool read_another = false; // since then phones() gave another list, so some window does not show `told`
	std::atomic<uint64_t> rounds{0};
	std::atomic<bool> refused{false};

	void forget_old(int64_t now)
	{
		for (auto it = wanted.begin(); it != wanted.end();)
			it = now >= it->second ? wanted.erase(it) : std::next(it);
		for (auto it = phones.begin(); it != phones.end();) {
			auto &places = it->second.places;
			places.erase(std::remove_if(places.begin(), places.end(),
						    [&](const Place &p) { return now - p.heard_ms > options.forget_after_ms; }),
				     places.end());
			it = places.empty() ? phones.erase(it) : std::next(it);
		}
	}

	void hear(const MdnsAnnouncement &a, uint32_t source, int64_t now)
	{
		if (a.id.empty() || !a.port || a.goodbye) {
			// Only a part: it belongs to the entry that the same sender announced before.
			for (auto it = phones.begin(); it != phones.end();) {
				auto &places = it->second.places;
				for (auto p = places.begin(); p != places.end();) {
					if (p->instance != a.instance || p->source != source || (!a.id.empty() && a.id != it->first)) {
						++p;
						continue;
					}
					if (a.goodbye) {
						p = places.erase(p);
						continue;
					}
					p->heard_ms = now;
					if (a.port)
						p->port = a.port;
					++p;
				}
				it = places.empty() ? phones.erase(it) : std::next(it);
			}
			return;
		}
		if (!a.ip)
			return;
		auto it = phones.find(a.id);
		if (it == phones.end()) {
			if (phones.size() >= options.max_phones && !wanted.count(a.id))
				return;
			it = phones.emplace(a.id, Phone()).first;
		}
		auto &places = it->second.places;
		auto p = std::find_if(places.begin(), places.end(), [&](const Place &x) { return x.ip == a.ip; });
		if (p == places.end()) {
			if (places.size() >= kMaxPlaces) {
				places.erase(std::min_element(places.begin(), places.end(),
							      [](const Place &x, const Place &y) { return x.heard_ms < y.heard_ms; }));
			}
			p = places.insert(places.end(), Place());
		}
		p->ip = a.ip;
		p->port = a.port;
		p->source = source;
		p->instance = a.instance;
		p->name = a.name;
		p->heard_ms = now;
	}

	std::vector<FoundPhone> list(int64_t now)
	{
		forget_old(now);
		std::vector<FoundPhone> out;
		for (auto &kv : phones) {
			Phone &phone = kv.second;
			const Place *shown = nullptr;
			const Place *latest = &phone.places.front();
			for (const Place &p : phone.places) {
				if (p.ip == phone.shown_ip && now - p.heard_ms <= options.round_ms)
					shown = &p;
				if (p.heard_ms > latest->heard_ms)
					latest = &p;
			}
			if (!shown)
				shown = latest;
			phone.shown_ip = shown->ip;
			out.push_back({kv.first, shown->name, shown->address()});
		}
		std::sort(out.begin(), out.end(), [](const FoundPhone &a, const FoundPhone &b) {
			return a.name != b.name ? a.name < b.name : a.address != b.address ? a.address < b.address : a.id < b.id;
		});
		return out;
	}
};

static void search(Discovery::Impl &d)
{
	const DiscoveryOptions &o = d.options;
	Sockets sockets(o);
	const std::string question = mdns_query();
	const int64_t started = now_ms();
	int64_t next_question = started;
	size_t asked = 0;
	int64_t changed_at = 0;
	int64_t told_at = 0;

	for (;;) {
		int64_t now = now_ms();
		{
			std::lock_guard<std::mutex> lk(d.m);
			if (d.stop || now >= d.lease_until) {
				d.running = false;
				d.cv.notify_all();
				return; // no lock and no callback after this: lease() and stop() join the thread
			}
			if (d.ask_now) {
				d.ask_now = false;
				asked = 0;
				next_question = now;
			}
		}
		if (now >= next_question) {
			sockets.refresh();
			d.refused = !sockets.ask(question);
			d.rounds++;
			next_question = now + (asked < o.first_gaps_ms.size() ? o.first_gaps_ms[asked] : o.gap_ms);
			asked++;
		}

		const std::vector<Packet> packets = sockets.wait(kSliceMs);
		now = now_ms();
		bool tell = false;
		{
			std::vector<std::pair<MdnsAnnouncement, uint32_t>> heard;
			for (const Packet &p : packets) {
				for (MdnsAnnouncement &a : parse_mdns(p.data.data(), p.data.size(), p.source))
					heard.emplace_back(std::move(a), p.source);
			}
			std::lock_guard<std::mutex> lk(d.m);
			for (const auto &h : heard)
				d.hear(h.first, h.second, now);
			const std::vector<FoundPhone> list = d.list(now);
			// After a pause every phone counts as gone until it answers again. That is not worth a flicker.
			const bool only_gone = std::all_of(list.begin(), list.end(), [&](const FoundPhone &p) {
				return std::find(d.told.begin(), d.told.end(), p) != d.told.end();
			});
			if ((list == d.told && !d.read_another) || (list != d.told && only_gone && now - started < o.settle_ms))
				changed_at = 0;
			else if (!changed_at)
				changed_at = now;
			tell = changed_at && now - changed_at >= o.tell_after_ms && (!told_at || now - told_at >= o.tell_gap_ms);
			if (tell) {
				d.told = list;
				d.read_another = false;
			}
		}
		if (!tell)
			continue;
		told_at = now;
		changed_at = 0;
		if (d.changed && !d.stop)
			d.changed();
	}
}

static void run(std::shared_ptr<Discovery::Impl> impl)
{
	try {
		search(*impl);
	} catch (...) { // no memory; the next lease tries again
		std::lock_guard<std::mutex> lk(impl->m);
		impl->running = false;
		impl->cv.notify_all();
	}
}

Discovery::Discovery(DiscoveryOptions options) : impl_(std::make_shared<Impl>())
{
	impl_->options = std::move(options);
}

Discovery::~Discovery()
{
	stop();
}

void Discovery::on_change(std::function<void()> changed)
{
	impl_->changed = std::move(changed);
}

void Discovery::lease(int64_t ms, const std::string &wanted)
{
	std::lock_guard<std::mutex> lk(impl_->m);
	const int64_t until = now_ms() + ms;
	impl_->lease_until = std::max(impl_->lease_until, until);
	if (!wanted.empty()) {
		int64_t &end = impl_->wanted[wanted];
		end = std::max(end, until);
	}
	if (impl_->running || impl_->stop)
		return;
	if (impl_->thread.joinable())
		impl_->thread.join(); // it has nothing left to do but close its sockets
	impl_->running = true;
	try {
		impl_->thread = std::thread(run, impl_);
	} catch (...) { // no thread to be had; the next lease tries again
		impl_->running = false;
	}
}

void Discovery::search_again(int64_t ms)
{
	{
		std::lock_guard<std::mutex> lk(impl_->m);
		impl_->ask_now = true;
	}
	lease(ms);
}

std::vector<FoundPhone> Discovery::phones() const
{
	std::lock_guard<std::mutex> lk(impl_->m);
	std::vector<FoundPhone> now = impl_->list(now_ms());
	if (now != impl_->told)
		impl_->read_another = true;
	return now;
}

std::vector<FoundPhone> Discovery::find(const std::string &id) const
{
	std::lock_guard<std::mutex> lk(impl_->m);
	impl_->forget_old(now_ms());
	const auto it = impl_->phones.find(id);
	if (it == impl_->phones.end())
		return {};
	std::vector<Place> places = it->second.places;
	std::sort(places.begin(), places.end(), [](const Place &a, const Place &b) { return a.heard_ms > b.heard_ms; });
	std::vector<FoundPhone> out;
	for (const Place &p : places) {
		// Where the phone was before it moved.
		if (places.front().heard_ms - p.heard_ms > impl_->options.round_ms)
			break;
		out.push_back({id, p.name, p.address()});
	}
	return out;
}

bool Discovery::running() const
{
	std::lock_guard<std::mutex> lk(impl_->m);
	return impl_->running;
}

bool Discovery::refused() const
{
	return impl_->refused;
}

uint64_t Discovery::rounds() const
{
	return impl_->rounds;
}

bool Discovery::stop(int wait_ms)
{
	std::unique_lock<std::mutex> lk(impl_->m);
	impl_->stop = true;
	if (!impl_->thread.joinable())
		return true;
	const bool ended = impl_->cv.wait_for(lk, std::chrono::milliseconds(wait_ms), [&] { return !impl_->running; });
	std::thread t = std::move(impl_->thread);
	lk.unlock();
	if (ended)
		t.join();
	else
		t.detach();
	return ended;
}

} // namespace mcam
