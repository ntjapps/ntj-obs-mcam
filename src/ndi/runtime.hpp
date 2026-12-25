// The free NDI runtime that the user installs. It is loaded at run time and never linked or shipped.
#pragma once

#include <string>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h> // before the NDI headers, which define INFINITE when it is missing
#endif
#include <cstddef>

#include <Processing.NDI.Lib.h>

namespace ntj::ndi {

// The one place for the address: README, installer and status texts use the same one.
// Linux has no installer of the runtime alone: the library is part of NDI's SDK there.
#ifdef _WIN32
constexpr char kRuntimeUrl[] = "https://ndi.link/NDIRedistV6";
#elif defined(__APPLE__)
constexpr char kRuntimeUrl[] = "https://ndi.link/NDIRedistV6Apple";
#else
constexpr char kRuntimeUrl[] = "https://ndi.video/for-developers/ndi-sdk/";
#endif
constexpr char kNdiUrl[] = "https://ndi.video/";
constexpr char kTrademark[] = "NDI\xC2\xAE is a registered trademark of Vizrt NDI AB.";

enum class RuntimeState {
	NotTried,
	Ready,
	Missing,    // not installed
	TooOld,     // older than version 6
	CannotLoad, // there, but it does not load or does not run on this processor
};

struct RuntimeInfo {
	RuntimeState state = RuntimeState::NotTried;
	std::string version; // "6.4.0.2", "" when it is not known
	bool advise_update = false; // works, but older than 6.4: closing a sender can hang
	std::string text;    // for the user, "" when everything is fine; never a folder or file name
};

// Loads the runtime at the first call (or again after Missing, so that an installation is noticed) and
// keeps it until unload_runtime(). Any thread but the video thread.
RuntimeInfo load_runtime();
// What the last load_runtime() found. Any thread, never waits for a load.
RuntimeInfo runtime_info();
// The function table, nullptr unless the state is Ready. Only entries up to version 5 may be used: an
// older runtime has a shorter table.
const NDIlib_v5 *api();
// Last of all in obs_module_unload, when every receiver, finder and sender is gone.
void unload_runtime();

} // namespace ntj::ndi
