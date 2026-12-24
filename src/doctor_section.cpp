#include "doctor_section.hpp"

#include <algorithm>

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

ntj::doctor::Section build_doctor_section(const std::vector<DoctorPhone> &phones, const std::string &plugin_version)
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
	if (down_kbps > 25000)
		s.notes.push_back({Level::Warning, "The phones send about " + mbps(down_kbps) +
							   " together. Wi-Fi at home may not carry that; use fewer phones or a smaller picture."});
	return s;
}

} // namespace mcam
