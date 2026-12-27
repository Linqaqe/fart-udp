// SPDX-License-Identifier: Apache-2.0
// Adapted for FART from Space. See NOTICE.
#ifndef FART_DIRECTFEC_HPP
#define FART_DIRECTFEC_HPP

#include <array>
#include <cstdint>
#include <deque>
#include <map>
#include <vector>

namespace fart {

/** One per authenticated Session. The receiver recommends a plan for the remote sender. */
class DirectFec {
  public:
	static constexpr unsigned MaxK = 64, MaxR = MaxK / 2;
	using Bytes = std::vector<uint8_t>;
	struct Plan {
		uint8_t k = 32, r = 3, d = 2;
	};
	static bool valid(Plan plan);
	void encode(Bytes& data, Plan plan, int64_t now, std::vector<Bytes>& parity);
	void flush(int64_t now, std::vector<Bytes>& parity);
	int64_t deadline() const;
	void receive(const Bytes& packet, int64_t now, std::vector<Bytes>& restored);
	static int choose(int64_t rtt, uint64_t lost, uint64_t count);
	static int level(Plan p);
	void sample(int64_t now, int64_t rtt, uint32_t count, uint32_t lost);
	void resetSelection();
	int64_t selectionRtt() const { return _minRtt; }
	Plan plan() const
	{ return _plan; }

  private:
	struct Lane {
		std::array<Bytes, MaxK + MaxR> shards;
		int64_t expires = 0;
		std::size_t width = 0;
		unsigned k = 0, r = 0, received = 0;
		bool complete = false;
		void recover(std::vector<Bytes>& restored);
	};
	void finish(std::vector<Bytes>& parity);
	void expire(int64_t now);
	struct Sample {
		int64_t at, rtt;
		uint32_t count, lost;
	};

	uint32_t _group = 0;
	int64_t _ready = INT64_MAX;
	Plan _batch, _plan;
	std::vector<Bytes> _parts;
	std::map<uint64_t, Lane> _lanes;
	std::deque<uint64_t> _age;
	std::deque<Sample> _samples;
	int64_t _minRtt = -1, _lowerAt = -1, _cleanAt = -1, _lastDownAt = -1;
	int _raise = -1;
};

}	// namespace fart
#endif
