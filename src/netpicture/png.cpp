#include "png.hpp"

#include <array>
#include <cstring>

namespace ntj::net {

namespace {

// ------------------------------------------------------------------------------------------------- inflate (RFC 1951)

constexpr int kFastBits = 11;
constexpr int kMaxBits = 15;

// A Huffman code. Codes of up to kFastBits are looked up at once; longer ones, which are rare, are counted out.
struct Huffman {
	std::array<uint16_t, 1 << kFastBits> fast{}; // symbol << 4 | length, 0 when it is longer or does not exist
	std::array<uint16_t, kMaxBits + 1> count{};
	std::array<uint16_t, 288> symbol{};

	bool build(const uint8_t *lengths, int n)
	{
		count.fill(0);
		for (int i = 0; i < n; i++)
			count[lengths[i]]++;
		const int used = n - count[0];
		count[0] = 0;
		int left = 1;
		for (int len = 1; len <= kMaxBits; len++) {
			left = (left << 1) - count[len];
			if (left < 0)
				return false; // more codes than there is room for
		}
		// Room that is left over is only allowed for one code of one bit, or none: a block with one distance or none.
		if (left > 0 && !(used == 0 || (used == 1 && count[1] == 1)))
			return false;

		std::array<uint16_t, kMaxBits + 2> offset{}, code{};
		for (int len = 1; len <= kMaxBits; len++) {
			offset[len + 1] = static_cast<uint16_t>(offset[len] + count[len]);
			code[len + 1] = static_cast<uint16_t>((code[len] + count[len]) << 1);
		}
		fast.fill(0);
		for (int s = 0; s < n; s++) {
			const int len = lengths[s];
			if (!len)
				continue;
			symbol[offset[len]++] = static_cast<uint16_t>(s);
			unsigned c = code[len]++;
			if (len > kFastBits)
				continue;
			unsigned reversed = 0;
			for (int i = 0; i < len; i++, c >>= 1)
				reversed = (reversed << 1) | (c & 1);
			for (unsigned i = reversed; i < fast.size(); i += 1u << len)
				fast[i] = static_cast<uint16_t>(s << 4 | len);
		}
		return true;
	}
};

struct Bits {
	const uint8_t *p, *end;
	uint64_t held = 0;
	int count = 0;
	int beyond = 0; // zero bits put in after the end

	// At least 56 bits are held afterwards. Past the end they are zeros, and exhausted() tells.
	void fill()
	{
		if (end - p >= 8) { // eight bytes at once; every computer that OBS runs on has the lowest byte first
			uint64_t next;
			std::memcpy(&next, p, 8);
			held |= next << count; // what does not fit is put in again next time, as the same bits
			p += (63 - count) >> 3;
			count |= 56;
			return;
		}
		while (count <= 56) {
			if (p < end)
				held |= static_cast<uint64_t>(*p++) << count;
			else
				beyond += 8;
			count += 8;
		}
	}
	bool exhausted() const { return beyond > count; }
	unsigned take(int n) // n below 32, and no more than what is held
	{
		const unsigned v = static_cast<unsigned>(held & ((uint64_t(1) << n) - 1));
		held >>= n;
		count -= n;
		return v;
	}
	// 15 bits at most. -1: no such code.
	int symbol(const Huffman &h)
	{
		if (const unsigned e = h.fast[held & ((1u << kFastBits) - 1)]) {
			take(e & 15);
			return static_cast<int>(e >> 4);
		}
		int code = 0, first = 0, index = 0;
		for (int len = 1; len <= kMaxBits; len++) {
			code |= static_cast<int>(take(1));
			const int n = h.count[len];
			if (code - n < first)
				return h.symbol[static_cast<size_t>(index + (code - first))];
			index += n;
			first = (first + n) << 1;
			code <<= 1;
		}
		return -1;
	}
};

constexpr uint16_t kLengthBase[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
				      31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr uint8_t kLengthExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
constexpr uint16_t kDistanceBase[30] = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
					193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
constexpr uint8_t kDistanceExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
					6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

bool read_codes(Bits &in, Huffman &literals, Huffman &distances)
{
	in.fill();
	const int n_lit = static_cast<int>(in.take(5)) + 257, n_dist = static_cast<int>(in.take(5)) + 1;
	const int n_len = static_cast<int>(in.take(4)) + 4;
	if (n_lit > 286 || n_dist > 30)
		return false;
	static constexpr uint8_t kOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
	uint8_t lengths[286 + 30] = {};
	for (int i = 0; i < n_len; i++) {
		in.fill();
		lengths[kOrder[i]] = static_cast<uint8_t>(in.take(3));
	}
	if (!literals.build(lengths, 19))
		return false;
	std::memset(lengths, 0, 19);
	for (int i = 0; i < n_lit + n_dist;) {
		in.fill();
		if (in.exhausted())
			return false;
		const int s = in.symbol(literals);
		if (s < 0)
			return false;
		if (s < 16) {
			lengths[i++] = static_cast<uint8_t>(s);
			continue;
		}
		if (s == 16 && i == 0)
			return false;
		const uint8_t value = s == 16 ? lengths[i - 1] : 0;
		int repeat = s == 16 ? 3 + static_cast<int>(in.take(2))
			   : s == 17 ? 3 + static_cast<int>(in.take(3))
				     : 11 + static_cast<int>(in.take(7));
		if (i + repeat > n_lit + n_dist)
			return false;
		while (repeat--)
			lengths[i++] = value;
	}
	return lengths[256] && literals.build(lengths, n_lit) && distances.build(lengths + n_lit, n_dist);
}

struct Codes {
	Huffman literals, distances;
};

// The codes of the blocks that bring none of their own.
const Codes &fixed_codes()
{
	static const Codes codes = [] {
		Codes c;
		uint8_t lengths[288];
		for (int i = 0; i < 288; i++)
			lengths[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
		c.literals.build(lengths, 288);
		// 30 and 31 are not used, but without them the code would not be complete.
		std::memset(lengths, 5, 32);
		c.distances.build(lengths, 32);
		return c;
	}();
	return codes;
}

// A block may be empty and only 10 bits long, but costs time to begin. So a small message could keep a processor busy
// for minutes. Packers put many KB into a block; there is room for one that ends four blocks with each row.
constexpr size_t kBlocks = 4 * 4096, kBytesPerBlock = 1024;

} // namespace

bool inflate_exact(const uint8_t *data, size_t size, uint8_t *out, size_t out_size, const std::function<bool()> &interrupted)
{
	// The zlib head: method 8, window of at most 32 KB, no dictionary. The check sum behind the data is not looked at:
	// the PNG chunks around it have their own.
	if (size < 2 || (data[0] & 15) != 8 || (data[0] >> 4) > 7 || (data[0] * 256 + data[1]) % 31 || (data[1] & 32))
		return false;
	Bits in{data + 2, data + size};
	uint8_t *at = out;
	uint8_t *const out_end = out + out_size;
	Codes own;
	size_t blocks_left = kBlocks + out_size / kBytesPerBlock;
	for (bool last = false; !last;) {
		if (!blocks_left-- || (interrupted && interrupted()))
			return false;
		in.fill();
		last = in.take(1);
		const unsigned type = in.take(2);
		if (type == 0) {
			in.take(in.count & 7);
			in.fill();
			const unsigned length = in.take(16), check = in.take(16);
			if (in.exhausted() || (length ^ check) != 0xFFFF || length > static_cast<size_t>(out_end - at))
				return false;
			unsigned left = length;
			for (; left && in.count >= 8; left--)
				*at++ = static_cast<uint8_t>(in.take(8));
			if (in.exhausted() || left > static_cast<size_t>(in.end - in.p))
				return false;
			if (left) {
				std::memcpy(at, in.p, left);
				at += left;
				in.p += left;
				in.held = 0; // fill() may have put bits of these bytes there
			}
			continue;
		}
		if (type == 3)
			return false;
		if (type == 2 && !read_codes(in, own.literals, own.distances))
			return false;
		const Codes &codes = type == 1 ? fixed_codes() : own;
		for (;;) {
			in.fill(); // enough for a length and a distance with all their extra bits: 48
			if (in.exhausted())
				return false;
			int s = in.symbol(codes.literals);
			if (s < 0)
				return false;
			if (s < 256) {
				if (at == out_end)
					return false;
				*at++ = static_cast<uint8_t>(s);
				continue;
			}
			if (s == 256)
				break;
			s -= 257;
			if (s >= 29)
				return false;
			size_t length = kLengthBase[s] + in.take(kLengthExtra[s]);
			const int d = in.symbol(codes.distances);
			if (d < 0 || d >= 30)
				return false;
			const size_t distance = kDistanceBase[d] + in.take(kDistanceExtra[d]);
			if (in.exhausted() || distance > static_cast<size_t>(at - out) || length > static_cast<size_t>(out_end - at))
				return false;
			// Copies from what is already there; each round doubles what there is.
			const uint8_t *const from = at - distance;
			while (length) {
				const size_t there = static_cast<size_t>(at - from), n = length < there ? length : there;
				std::memcpy(at, from, n);
				at += n;
				length -= n;
			}
		}
	}
	return !in.exhausted() && at == out_end;
}

uint32_t crc32(const uint8_t *data, size_t size)
{
	static const std::array<uint32_t, 256> table = [] {
		std::array<uint32_t, 256> t{};
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t c = i;
			for (int k = 0; k < 8; k++)
				c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
			t[i] = c;
		}
		return t;
	}();
	uint32_t c = 0xFFFFFFFFu;
	for (size_t i = 0; i < size; i++)
		c = table[(c ^ data[i]) & 255] ^ (c >> 8);
	return ~c;
}

// ------------------------------------------------------------------------------------------------- PNG

namespace {

uint32_t be32(const uint8_t *p)
{
	return static_cast<uint32_t>(p[0]) << 24 | static_cast<uint32_t>(p[1]) << 16 | static_cast<uint32_t>(p[2]) << 8 | p[3];
}

uint8_t paeth(int a, int b, int c)
{
	const int p = b - c, q = a - c;
	const int pa = p < 0 ? -p : p, pb = q < 0 ? -q : q, pc = p + q < 0 ? -(p + q) : p + q;
	return static_cast<uint8_t>(pa <= pb && pa <= pc ? a : pb <= pc ? b : c);
}

// Takes the filter off one row. `row` may lie before `in` in the same memory. `above` is nullptr for the first row.
bool unfilter(int filter, const uint8_t *in, uint8_t *row, const uint8_t *above, size_t stride, size_t bpp)
{
	// Reading ahead of the row is fine: a byte is written only after the ones at and after it were read.
	switch (filter) {
	case 0:
		std::memmove(row, in, stride);
		return true;
	case 1:
		for (size_t i = 0; i < stride; i++)
			row[i] = static_cast<uint8_t>(in[i] + (i >= bpp ? row[i - bpp] : 0));
		return true;
	case 2:
		for (size_t i = 0; i < stride; i++)
			row[i] = static_cast<uint8_t>(in[i] + (above ? above[i] : 0));
		return true;
	case 3:
		for (size_t i = 0; i < stride; i++)
			row[i] = static_cast<uint8_t>(in[i] + ((i >= bpp ? row[i - bpp] : 0) + (above ? above[i] : 0)) / 2);
		return true;
	case 4:
		for (size_t i = 0; i < stride; i++) {
			const int a = i >= bpp ? row[i - bpp] : 0, b = above ? above[i] : 0;
			const int c = i >= bpp && above ? above[i - bpp] : 0;
			row[i] = static_cast<uint8_t>(in[i] + paeth(a, b, c));
		}
		return true;
	default:
		return false;
	}
}

} // namespace

bool decode_png(uint8_t *data, size_t size, uint32_t width, uint32_t height, std::vector<uint8_t> &out,
		const std::function<bool()> &interrupted)
{
	static constexpr uint8_t kSignature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
	if (size < 8 || std::memcmp(data, kSignature, 8) != 0)
		return false;
	size_t pos = 8, packed = 0, packed_size = 0;
	int bpp = 0;
	enum { BeforeData, InData, AfterData } stage = BeforeData;
	for (bool ended = false; !ended;) {
		if (size - pos < 12)
			return false;
		const size_t length = be32(data + pos);
		if (length > size - pos - 12)
			return false;
		uint8_t *const type = data + pos + 4, *const body = data + pos + 8;
		if (crc32(type, length + 4) != be32(body + length))
			return false;
		pos += length + 12;
		const auto is = [&](const char *name) { return std::memcmp(type, name, 4) == 0; };
		if (bpp == 0) { // the head comes first
			if (!is("IHDR") || length != 13 || be32(body) != width || be32(body + 4) != height || body[8] != 8 ||
			    (body[9] != 6 && body[9] != 2) || body[10] || body[11] || body[12])
				return false;
			bpp = body[9] == 6 ? 4 : 3;
		} else if (is("IDAT")) {
			if (stage == AfterData)
				return false;
			// The parts are put together where the first one lies.
			if (stage == BeforeData)
				packed = static_cast<size_t>(body - data);
			else
				std::memmove(data + packed + packed_size, body, length);
			packed_size += length;
			stage = InData;
		} else {
			if (stage == InData)
				stage = AfterData;
			if (is("IEND"))
				ended = true;
			else if (is("IHDR") || (!is("PLTE") && !(type[0] & 32)))
				return false; // a second head, or something that must be understood
		}
	}
	if (stage == BeforeData)
		return false;

	const size_t in_stride = static_cast<size_t>(width) * bpp, stride = static_cast<size_t>(width) * 4;
	// One byte for the filter in front of each row. The rows then move to the front, over what is done with.
	out.resize((stride + 1) * height);
	// Three bytes a pixel are unpacked to the end of the memory, so that rows of four never reach the ones to come.
	uint8_t *const raw = out.data() + out.size() - (in_stride + 1) * height;
	if (!inflate_exact(data + packed, packed_size, raw, (in_stride + 1) * height, interrupted))
		return false;
	std::vector<uint8_t> above3;
	if (bpp == 3)
		above3.resize(in_stride);
	for (uint32_t y = 0; y < height; y++) {
		if (y % 64 == 0 && interrupted && interrupted())
			return false;
		const uint8_t *in = raw + (in_stride + 1) * y;
		uint8_t *const row = out.data() + stride * y;
		const int filter = *in++;
		if (bpp == 4) {
			if (!unfilter(filter, in, row, y ? row - stride : nullptr, stride, 4))
				return false;
			continue;
		}
		uint8_t *const straight = const_cast<uint8_t *>(in);
		if (!unfilter(filter, in, straight, y ? above3.data() : nullptr, in_stride, 3))
			return false;
		std::memcpy(above3.data(), straight, in_stride);
		for (uint32_t x = 0; x < width; x++) {
			std::memcpy(row + x * 4u, above3.data() + x * 3u, 3);
			row[x * 4u + 3] = 255;
		}
	}
	out.resize(stride * height);
	if (bpp == 4) {
		for (uint8_t *p = out.data(), *const end = p + out.size(); p != end; p += 4) {
			const unsigned a = p[3];
			if (a == 255)
				continue;
			for (int i = 0; i < 3; i++)
				p[i] = static_cast<uint8_t>((p[i] * a + 127) / 255);
		}
	}
	return true;
}

} // namespace ntj::net
