// Reads one PNG picture out of memory: 8 bits a channel, red green blue with or without alpha, not interlaced.
// Only what a network picture needs, so that nothing else of an untrusted file is ever looked at: libobs reads
// pictures from files only, and lets FFmpeg guess what kind of file it is. No libobs calls in here.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace ntj::net {

// `data` must be a PNG of exactly width x height pixels (both above 0; the caller has limited them). `out` gets
// width * height * 4 bytes: red, green, blue, alpha, with the colours multiplied by the alpha. Memory use is bounded
// by the size given here, whatever the file says, and so is the time. The bytes of `data` may be moved about.
// False when anything is wrong, or when `interrupted` (asked now and then) says so; `out` holds nothing useful then.
bool decode_png(uint8_t *data, size_t size, uint32_t width, uint32_t height, std::vector<uint8_t> &out,
		const std::function<bool()> &interrupted = {});

// Unpacks a zlib stream that must hold exactly out_size bytes. For decode_png and its test.
bool inflate_exact(const uint8_t *data, size_t size, uint8_t *out, size_t out_size, const std::function<bool()> &interrupted = {});

uint32_t crc32(const uint8_t *data, size_t size);

} // namespace ntj::net
