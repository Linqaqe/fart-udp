// SPDX-License-Identifier: Apache-2.0
// Adapted for FART from Space. See NOTICE.
#pragma once
#include <cstddef>
#include <cstdint>

namespace fart {
inline constexpr std::size_t DATAGRAM_BUDGET = 1399;
inline constexpr std::size_t REPLAY_WINDOW = 8192;
inline constexpr uint64_t REJECT_AFTER_MESSAGES = (1ull << 60) + (1ull << 32);

inline void putU16(uint8_t* p, uint16_t v)
{
	p[0] = static_cast<uint8_t>(v >> 8);
	p[1] = static_cast<uint8_t>(v);
}
inline void putU32(uint8_t* p, uint32_t v)
{
	for (int i = 3; i >= 0; --i, v >>= 8)
		p[i] = static_cast<uint8_t>(v);
}
inline void putU64(uint8_t* p, uint64_t v)
{
	for (int i = 7; i >= 0; --i, v >>= 8)
		p[i] = static_cast<uint8_t>(v);
}
inline uint16_t getU16(const uint8_t* p)
{
	return static_cast<uint16_t>((p[0] << 8) | p[1]);
}
inline uint32_t getU32(const uint8_t* p)
{
	return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}
inline uint64_t getU64(const uint8_t* p)
{
	return (uint64_t(getU32(p)) << 32) | getU32(p + 4);
}
} // namespace fart
