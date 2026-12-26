// The OBS source "NTJ Network Picture (transparent)": a picture with transparency that another program sends over
// the network, for example the words of a song over a camera (docs/network-picture.md).
#pragma once

#include <vector>

#include "client.hpp"

namespace ntj::net {

constexpr char kSourceId[] = "ntj_network_picture";
constexpr char kSettingAddress[] = "address";

// In obs_module_load.
void register_source();

// Of every source of this kind that exists, for the doctor. No address is in it.
std::vector<Load> loads();

} // namespace ntj::net
