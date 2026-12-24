#include "doctor_section.hpp"

#include <algorithm>
#include <cmath>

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

ntj::doctor::Section build_doctor_section(const std::vector<DoctorPhone> &phones, const std::string &plugin_version,
					  const DoctorNdi &ndi)
{
	using namespace ntj::doctor;
	Section s;
	s.plugin = "mcam";
	s.plugin_version = plugin_version;
	s.contract = kContract;

	int configured = 0, reachable = 0, live = 0;
	bool any_ndi = false, any_other = false;
	double down_kbps = 0;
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
			int ukbps = phone_bitrate_kbps(uw, uh, ufps);
			down_kbps += ukbps;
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
		int kbps = phone_bitrate_kbps(p.width, p.height, fps);
		down_kbps += kbps;
		if (p.protocol == Protocol::Ndi)
			any_ndi = true;
		else
			any_other = true;

		Workload w;
		w.kind = Kind::Receive;
		w.label = who + " (" + protocol_name(p.protocol) + ")";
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
								  " frames per second. 30 is enough for most shows and costs about half."});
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
	if (any_other)
		s.notes.push_back({Level::Ok, "WebRTC and SRT from a phone are about 10 Mbps at 1080p and 30 frames per second, "
					      "at most 20 Mbps."});
	if (any_ndi) {
		s.notes.push_back({Level::Advice, "NDI HX3 is about 10 Mbps. The phone does not tell OBS which NDI it sends. "
						  "Full NDI is far above " + std::to_string(kFullNdiMbps) +
						  " Mbps. Full NDI does not fit through a home router."});
	}
	add_ndi(s, ndi, any_ndi);
	if (down_kbps > 25000)
		s.notes.push_back({Level::Warning, "The phones send about " + mbps(down_kbps) +
							   " together. Wi-Fi at home may not carry that; use fewer phones or a smaller picture."});
	return s;
}

} // namespace mcam
