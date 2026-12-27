#include "doctor_section.hpp"

#include <algorithm>
#include <cmath>

#include "ndi/output_logic.hpp"

namespace mcam {

namespace {

const char *protocol_name(Protocol p)
{
	switch (p) {
	case Protocol::WebRtc: return "WebRTC";
	case Protocol::Srt: return "SRT";
	case Protocol::Ndi: return "NDI";
	}
	return "";
}

std::string mbps(double kbps)
{
	return std::to_string(static_cast<int>(kbps / 1000.0 + 0.5)) + " Mbps";
}

// Only compressed NDI has a codec, and only versions of the app before 0.1.5 send it. The oldest ones name none, so
// without a codec NDI is taken for full NDI, which is all that newer ones send, and the higher figure.
bool full_ndi(const DoctorPhone &p)
{
	return p.protocol == Protocol::Ndi && p.codec == Codec::None;
}

// What one phone takes on this PC's network.
int phone_network_kbps(const DoctorPhone &p, int width, int height, int fps)
{
	if (full_ndi(p))
		return static_cast<int>(ntj::ndi::network_kbps(width, height, fps, 1));
	return phone_bitrate_kbps(width, height, fps);
}

} // namespace

int phone_bitrate_kbps(int width, int height, int fps)
{
	double pixels = static_cast<double>(width) * height;
	int kbps;
	if (pixels >= 1920.0 * 1080.0 * 0.9)
		kbps = 10000;
	else if (pixels >= 1280.0 * 720.0 * 0.9)
		kbps = 6000;
	else
		kbps = 3000;
	if (fps > 35)
		kbps = kbps * 3 / 2;
	return std::min(kbps, 20000);
}

// The NDI part. It uses only one workload for all cameras of the same size, because a section has a limited number.
static void add_ndi(ntj::doctor::Section &s, const DoctorNdi &ndi, bool phones_use_ndi)
{
	using namespace ntj::doctor;
	int connected = 0;
	for (const DoctorCamera &c : ndi.cameras) {
		if (!c.connected || c.width <= 0 || c.height <= 0)
			continue;
		connected++;
		double fps = c.fps > 0 ? c.fps : 30;
		auto same = std::find_if(s.workloads.begin(), s.workloads.end(), [&](const Workload &w) {
			return w.label == "NDI cameras" && w.width == c.width && w.height == c.height && std::fabs(w.fps - fps) < 0.5;
		});
		if (same != s.workloads.end()) {
			same->count++;
			continue;
		}
		Workload w;
		w.kind = Kind::Receive;
		w.label = "NDI cameras";
		w.width = c.width;
		w.height = c.height;
		w.fps = fps;
		w.active = true;
		s.workloads.push_back(w);
	}
	if (connected > 0)
		s.notes.push_back({Level::Advice, "How much the NDI cameras need on the network is not known: about 10 Mbps each with NDI HX, "
						  "100 Mbps and more with full NDI."});
	if (ndi.output_on && ndi.output_width > 0 && ndi.output_height > 0) {
		Workload w;
		w.kind = Kind::Send;
		w.label = "NDI output";
		w.width = ndi.output_width;
		w.height = ndi.output_height;
		w.fps = ndi.output_fps;
		w.active = ndi.output_receivers > 0;
		s.workloads.push_back(w);
		s.notes.push_back({Level::Advice, "The NDI output needs about " + mbps(ndi.output_kbps) +
						  " in your local network for each receiver, so use a network cable. It does not use "
						  "the internet upload."});
	}

	if (!phones_use_ndi && ndi.cameras.empty() && !ndi.output_on)
		return; // nobody uses NDI, so its runtime does not matter
	switch (ndi.runtime) {
	case NdiRuntime::Missing:
		s.notes.push_back({Level::Warning, "NDI is used, but the free NDI 6 Runtime is not installed. The settings of an "
						   "NTJ Camera (NDI) source show where to get it."});
		break;
	case NdiRuntime::TooOld:
		s.notes.push_back({Level::Warning, "NDI is used, but the NDI Runtime on this PC is older than version 6. The settings of an "
						   "NTJ Camera (NDI) source show where to get the new one."});
		break;
	case NdiRuntime::CannotLoad:
		s.notes.push_back({Level::Warning, "NDI is used, but the NDI Runtime does not run on this PC."});
		break;
	case NdiRuntime::UpdateAdvised:
		s.notes.push_back({Level::Advice, "The NDI Runtime works, but a newer one closes connections more reliably. Version 6.4 or "
						  "later is best."});
		break;
	case NdiRuntime::NotTried:
	case NdiRuntime::Ready:
		break;
	}
}

static void add_whip(ntj::doctor::Section &s, const DoctorWhip &whip)
{
	using namespace ntj::doctor;
	if (!whip.on || whip.width <= 0 || whip.height <= 0)
		return;
	const Encoder encoder = whip.on_card ? whip.encoder : Encoder::X264;
	if (encoder != Encoder::None) {
		Workload w;
		w.kind = Kind::Encode;
		w.label = "Program by WHIP";
		w.width = whip.width;
		w.height = whip.height;
		w.fps = whip.fps;
		w.encoder = encoder;
		w.preset = encoder == Encoder::X264        ? "veryfast"
			   : encoder == Encoder::Nvenc     ? "p4"
			   : encoder == Encoder::QuickSync ? "TU4"
							   : "balanced";
		w.rate_control = "cbr";
		w.bitrate_kbps = whip.mbps * 1000;
		w.bframes = 0;
		w.profile = "high";
		w.no_fallback = true; // it never goes over to x264 by itself
		w.active = whip.sending;
		s.workloads.push_back(w);
	} else if (whip.sending) {
		// The contract has no name for VideoToolbox and VAAPI, and an encoder without a name counts as x264.
		s.notes.push_back({Level::Advice, "Send program by WHIP is sending, with an encoder that the doctor does not know. Its share is "
						  "not in the figures. Turn it off before you measure this PC."});
	}
	s.notes.push_back({Level::Advice, "Send program by WHIP needs an encoder of its own and about " + std::to_string(whip.mbps) +
						  " Mbps in your local network, so use a network cable. It does not use the internet "
						  "upload when the server is in the same network."});
}

// Words cost something only while they change, so a picture counts with what it took without letting up, and only when
// that can load this PC or its network: more than a twentieth of what a 1080p30 camera takes to decode, or more than 5 Mbps.
static void add_pictures(ntj::doctor::Section &s, const std::vector<DoctorPicture> &pictures)
{
	using namespace ntj::doctor;
	double kbps = 0;
	for (const DoctorPicture &p : pictures) {
		if (!p.connected || p.width <= 0 || p.height <= 0 ||
		    (p.pixels_per_second < 1920.0 * 1080.0 * 30 / 20 && p.kbps < 5000))
			continue;
		Workload w;
		w.kind = Kind::Receive;
		w.label = "Network picture, when most of it moves";
		w.width = p.width;
		w.height = p.height;
		w.fps = std::max(0.1, p.pixels_per_second / p.width / p.height); // as if whole pictures had come
		w.bitrate_kbps = p.kbps;
		// Not running: it is a peak, and the doctor may measure this PC while it is connected.
		w.active = false;
		s.workloads.push_back(w);
		kbps += p.kbps;
	}
	if (kbps <= 0)
		return;
	s.network_down_kbps = s.network_down_kbps.value_or(0) + kbps;
	s.notes.push_back({Level::Advice, "Network pictures that moved all the time took " +
						  (kbps < 500 ? "less than 1 Mbps" : "up to " + mbps(kbps)) +
						  " so far. They are made for words and still pictures; send moving pictures over NDI."});
}

ntj::doctor::Section build_doctor_section(const std::vector<DoctorPhone> &phones, const std::string &plugin_version,
					  const DoctorNdi &ndi, const DoctorWhip &whip, const std::vector<DoctorPicture> &pictures)
{
	using namespace ntj::doctor;
	Section s;
	s.plugin = "mcam";
	s.plugin_version = plugin_version;
	s.contract = kContract;

	int configured = 0, reachable = 0, live = 0;
	bool any_ndi = false, any_full_ndi = false, any_compressed_ndi = false;
	double down_kbps = 0, other_kbps = 0; // all phones, and those that compress their picture
	auto count_download = [&](const DoctorPhone &p, int kbps) {
		down_kbps += kbps;
		if (p.protocol == Protocol::Ndi)
			any_ndi = true;
		if (full_ndi(p))
			any_full_ndi = true;
		else
			other_kbps += kbps;
		if (p.protocol == Protocol::Ndi && !full_ndi(p))
			any_compressed_ndi = true;
	};
	int index = 0;
	for (const DoctorPhone &p : phones) {
		index++;
		if (!p.configured)
			continue;
		configured++;
		std::string who = p.name.empty() ? "Phone " + std::to_string(index) : p.name;
		if (!p.reachable) {
			// A phone that is off now will be on during the show, so its load is counted with its last known
			// picture, or with 1280x720 at 30 when nothing is known. It is not running, so it is only planned.
			int uw = p.width > 0 && p.height > 0 ? p.width : 1280, uh = p.width > 0 && p.height > 0 ? p.height : 720;
			int ufps = p.fps > 0 ? p.fps : 30;
			int ukbps = phone_network_kbps(p, uw, uh, ufps);
			count_download(p, ukbps);
			Workload u;
			u.kind = Kind::Receive;
			u.label = who + " (" + protocol_name(p.protocol) + ", off now)";
			u.count = 1;
			u.width = uw;
			u.height = uh;
			u.fps = ufps;
			u.bitrate_kbps = ukbps;
			u.active = false;
			s.workloads.push_back(u);
			s.notes.push_back({Level::Advice, who + " cannot be reached now. For its load " + std::to_string(uw) + "x" +
								  std::to_string(uh) + " at " + std::to_string(ufps) +
								  " frames per second is assumed."});
			continue;
		}
		reachable++;
		if (p.live)
			live++;
		int fps = p.fps > 0 ? p.fps : 30;
		int kbps = phone_network_kbps(p, p.width, p.height, fps);
		count_download(p, kbps);

		Workload w;
		w.kind = Kind::Receive;
		w.label = who + " (" + protocol_name(p.protocol) + (p.shown_codec == Codec::None ? "" : ", ") +
			  codec_name(p.shown_codec) + ")";
		w.count = 1;
		w.width = p.width;
		w.height = p.height;
		w.fps = fps;
		w.bitrate_kbps = kbps;
		w.active = p.live;
		s.workloads.push_back(w);

		if (p.fps <= 0)
			s.notes.push_back({Level::Advice, who + " did not say its frame rate. 30 frames per second is assumed."});
		else if (p.fps > 35)
			s.notes.push_back({Level::Advice, who + " sends " + std::to_string(p.fps) +
								  " frames per second. 30 is enough for most shows and " +
								  (p.protocol == Protocol::Ndi ? "takes about half the processor time."
											       : "costs about half.")});
	}

	if (configured == 0) {
		s.state = phones.empty() ? "There is no phone source in OBS." : "No phone source has an address yet.";
	} else if (reachable == 0) {
		s.state = "No phone can be reached.";
	} else {
		s.state = std::to_string(reachable) + (reachable == 1 ? " phone" : " phones") + " reached, " + std::to_string(live) +
			  " live.";
	}

	s.network_down_kbps = down_kbps;
	s.network_up_kbps = 0; // phones are only received from
	const std::string compressed = any_compressed_ndi ? "WebRTC, SRT and compressed NDI" : "WebRTC and SRT";
	if (other_kbps > 0)
		s.notes.push_back({Level::Ok, compressed + " from a phone are about 10 Mbps at 1080p and 30 frames per second, "
					      "at most 20 Mbps."});
	if (any_full_ndi) {
		s.notes.push_back({Level::Advice, "A phone on NDI is counted as full NDI: it needs a gigabit cable and is too much "
						  "for most Wi-Fi. An app older than version 0.1.5 with \"Full NDI\" turned off "
						  "needs about a tenth of that."});
	}
	add_ndi(s, ndi, any_ndi);
	add_whip(s, whip);
	add_pictures(s, pictures);
	if (down_kbps > kGigabitPlanKbps)
		s.notes.push_back({Level::Warning, "The phones send about " + mbps(down_kbps) + " together. Plan with at most about " +
							   mbps(kGigabitPlanKbps) +
							   " on a gigabit port: use fewer phones, a smaller picture, or SRT or WebRTC."});
	else if (other_kbps > 25000)
		s.notes.push_back({Level::Warning, (any_full_ndi ? "The phones on " + compressed : std::string("The phones")) + " send about " +
							   mbps(other_kbps) +
							   " together. Wi-Fi at home may not carry that; use fewer phones or a smaller picture."});
	return s;
}

} // namespace mcam
