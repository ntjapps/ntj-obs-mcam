// The section that NTJ MCam gives to the doctor (docs/doctor.md): what the phones cost this PC. No libobs
// calls in here, so that it is unit tested without OBS.
#pragma once

#include <string>
#include <vector>

#include "decision.hpp"
#include "doctor/section.hpp"

namespace mcam {

// What one "NTJ MCam Phone" source knows about its phone. The address of the phone is not in here, and must not be.
struct DoctorPhone {
	bool configured = false; // an address is typed
	bool reachable = false;  // the phone answered in the last few seconds
	bool live = false;
	std::string name; // the name that the operator gave the camera in the app, "" when none
	Protocol protocol = Protocol::WebRtc;
	int width = 0;
	int height = 0;
	int fps = 0; // 0: the phone did not say
};

// What the phone's video costs on the network, from the picture size and the rate: about 10 Mbps at 1080p30, 6 at
// 720p, 3 below that, one and a half times as much above 30 frames per second, never more than 20 Mbps. This is the
// target of the app for WebRTC, SRT and NDI HX3.
int phone_bitrate_kbps(int width, int height, int fps);

// Estimate of full NDI for the note: far above 100 Mbps.
constexpr int kFullNdiMbps = 100;

// The phones of all "NTJ MCam Phone" sources that exist now. Defined in mcam-source.cpp (libobs).
std::vector<DoctorPhone> doctor_phones();

ntj::doctor::Section build_doctor_section(const std::vector<DoctorPhone> &phones, const std::string &plugin_version);

} // namespace mcam
