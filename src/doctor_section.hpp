// The section that NTJ MCam gives to the doctor (docs/doctor.md): what the phones cost this PC. No libobs
// calls in here, so that it is unit tested without OBS.
#pragma once

#include <string>
#include <vector>

#include "decision.hpp"
#include "doctor/section.hpp"

namespace mcam {

// What one "Bildfunk Phone" source knows about its phone. The address of the phone is not in here, and must not be.
struct DoctorPhone {
	bool configured = false; // an address is typed
	bool reachable = false;  // the phone answered in the last few seconds
	bool live = false;
	std::string name; // the name that the operator gave the camera in the app, "" when none
	Protocol protocol = Protocol::WebRtc;
	int width = 0;
	int height = 0;
	int fps = 0; // 0: the phone did not say
	Codec codec = Codec::None; // what the phone says. With NDI: compressed NDI. None can also mean that the phone is too old to say it
	Codec shown_codec = Codec::None; // of the picture that comes to this PC now, as in the status line of the source
};

// What a phone's compressed video costs on the network, from the picture size and the rate: about 10 Mbps at 1080p30,
// 6 at 720p, 3 below that, one and a half times as much above 30 frames per second, never more than 20 Mbps. This is
// the target of the app for WebRTC and SRT. A phone on NDI counts as full NDI (ntj::ndi::network_kbps),
// unless it names the codec of its compressed NDI.
int phone_bitrate_kbps(int width, int height, int fps);

// What all phones together may send to this PC: the most to plan with on a gigabit port.
constexpr int kGigabitPlanKbps = 700000;

// The phones of all "Bildfunk Phone" sources that exist now. Defined in mcam-source.cpp (libobs).
std::vector<DoctorPhone> doctor_phones();

// What the doctor is told about NDI: the runtime, the NDI cameras that are not phones, and the NDI output.
struct DoctorCamera {
	bool connected = false;
	int width = 0;
	int height = 0;
	double fps = 0;
};
enum class NdiRuntime { NotTried, Ready, UpdateAdvised, Missing, TooOld, CannotLoad };
struct DoctorNdi {
	NdiRuntime runtime = NdiRuntime::NotTried;
	std::vector<DoctorCamera> cameras;
	bool output_on = false;
	int output_receivers = 0;
	int output_width = 0;
	int output_height = 0;
	double output_fps = 0;
	int output_kbps = 0; // for one receiver
};

// Defined in plugin-main.cpp (libobs).
DoctorNdi doctor_ndi();

// What the doctor is told about "Send program by WHIP". Neither the address nor the token is in here, and must not be.
struct DoctorWhip {
	bool on = false;
	bool sending = false;
	bool on_card = true;                                          // false: the operator chose x264
	ntj::doctor::Encoder encoder = ntj::doctor::Encoder::None; // the one that runs now, None when not known
	int width = 0;
	int height = 0;
	double fps = 0;
	int mbps = 0;
};

// What the doctor is told about one network picture with transparency. Its address is not in here, and must not be.
struct DoctorPicture {
	bool connected = false;
	int width = 0;
	int height = 0;
	double pixels_per_second = 0; // unpacked, the most that went on for a while (ntj::net::Steady)
	int kbps = 0;                 // received, the same
};

ntj::doctor::Section build_doctor_section(const std::vector<DoctorPhone> &phones, const std::string &plugin_version,
					  const DoctorNdi &ndi = DoctorNdi(), const DoctorWhip &whip = DoctorWhip(),
					  const std::vector<DoctorPicture> &pictures = {});

} // namespace mcam
