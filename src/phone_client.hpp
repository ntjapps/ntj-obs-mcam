#pragma once

#include "poller.hpp"

namespace mcam {

// Defined in status_json.cpp (uses libobs for the JSON).
ValidationResult parse_status_json(const std::string &body);

// The real Fetch: POST /api/receiver and check the answer.
FetchResult fetch_receiver(const Settings &settings, const PhoneAddress &address, const std::atomic<bool> &stop);

} // namespace mcam
