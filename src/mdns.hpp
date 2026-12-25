// The mDNS packets of the phone discovery: writes the question, reads the answers. No sockets and no libobs in here.
// The app announces itself with DNS-SD as _ntj-mcam._tcp in "local".
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace mcam {

constexpr size_t kMaxMdnsPacket = 9000; // the limit of the mDNS standard
constexpr int kMaxMdnsRecords = 256;
constexpr size_t kMaxMdnsInstances = 32; // in one packet

// "Which phones are there?", with the bit that asks for the answer straight to the port of the asker.
std::string mdns_query();

// What one packet says about one phone. The system on the phone may send only the part that has changed.
struct MdnsAnnouncement {
	std::string instance; // tells the entries of one network apart; only to compare
	std::string name; // for display
	std::string id; // empty when the packet has no TXT record for it
	int port = 0; // 0 when the packet has no SRV record for it
	uint32_t ip = 0; // host byte order; 0 when neither the A records nor the sender's address can be used
	bool goodbye = false;
};

// `source` is the address that the packet came from, in host byte order. A packet with anything wrong in it gives
// nothing at all. A phone with a wrong id or another API version is left out.
std::vector<MdnsAnnouncement> parse_mdns(const uint8_t *data, size_t size, uint32_t source);

// Private, link-local or loopback.
bool usable_ipv4(uint32_t ip);
std::string ipv4_text(uint32_t ip);

// Any bytes in, a text that can be shown out: valid UTF-8, no control characters and no HTML. Can be empty.
std::string display_name(const std::string &raw);

} // namespace mcam
