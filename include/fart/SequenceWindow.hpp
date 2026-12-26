// SPDX-License-Identifier: Apache-2.0
// Adapted for FART from Space. See NOTICE.
#ifndef FART_REPLAYWINDOW_HPP
#define FART_REPLAYWINDOW_HPP

#include "Protocol.hpp"

#include <array>
#include <cstdint>

namespace fart {

/**
 * Sliding anti-replay window over message counters. Accepts a
 * counter once if it is newer than the highest seen or within Size of it.
 * check() is cheap and runs before decryption; update() runs only after the packet
 * authenticated.
 */
template <std::size_t Size> class SequenceWindow {
	static_assert(Size > 0 && Size % 64 == 0);

  public:
	bool check(uint64_t n) const
	{
		if (! _any || n > _top)
			return true;
		if (_top - n >= Size)
			return false;
		return ! test(n);
	}

	/** Marks n as seen; returns false if it was not acceptable. */
	bool update(uint64_t n)
	{
		if (! check(n))
			return false;
		if (! _any) {
			_bits.fill(0);
			_top = n;
			_any = true;
		}
		else if (n > _top) {
			const uint64_t advance = n - _top;
			if (advance >= Size)
				_bits.fill(0);
			else
				for (uint64_t i = 1; i <= advance; ++i)
					clear(_top + i);
			_top = n;
		}
		set(n);
		return true;
	}

  private:
	static constexpr std::size_t WORDS = Size / 64;
	bool test(uint64_t n) const
	{
		const uint64_t bit = n % Size;
		return (_bits[bit / 64] >> (bit % 64)) & 1u;
	}
	void set(uint64_t n)
	{
		const uint64_t bit = n % Size;
		_bits[bit / 64] |= 1ull << (bit % 64);
	}
	void clear(uint64_t n)
	{
		const uint64_t bit = n % Size;
		_bits[bit / 64] &= ~(1ull << (bit % 64));
	}

	std::array<uint64_t, WORDS> _bits {};
	uint64_t _top = 0;
	bool _any = false;
};



}	// namespace fart

#endif
