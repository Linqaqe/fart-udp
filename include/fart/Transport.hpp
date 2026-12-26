// SPDX-License-Identifier: Apache-2.0
// Adapted for FART from Space. See NOTICE.
#ifndef FART_TRANSPORT_HPP
#define FART_TRANSPORT_HPP

#include "DirectFec.hpp"
#include "DirectPacer.hpp"
#include "SequenceWindow.hpp"

#include <deque>
#include <map>
#include <string>
#include <vector>

namespace fart {

/** One per authenticated peer. Input and output frames are raw IP packets. */
class Transport {
  public:
	using Bytes = std::vector<uint8_t>;
	struct Output {
		std::vector<Bytes> send, deliver;
	};
	static constexpr std::size_t HEADER = 18;
	static constexpr uint8_t VERSION_ID = 2;
	static bool isTcp(const uint8_t* frame, std::size_t len);

	void restart(bool ipv6, std::size_t budget = DATAGRAM_BUDGET);
	uint64_t protectedFrames() const
	{ return _sent; }
	DirectPacer::Stats pacerStats() const
	{
		auto s = _pacer.stats();
		s.txLevel = DirectFec::level(_plan);
		s.rxLevel = DirectFec::level(_fec.plan());
		s.selectionRttMs = _fec.selectionRtt();
		s.txOriginals = _txOriginals;
		s.txLost = _txLost;
		s.rxOriginals = _rxOriginals;
		s.rxLost = _rxLost;
		return s;
	}
	std::vector<Bytes> drain()
	{ return _pacer.drain(); }
	bool enqueue(const uint8_t* frame, std::size_t len, int64_t now, Output& out);
	Output receive(const uint8_t* body, std::size_t len, int64_t now, int64_t pathRtt);
	Output tick(int64_t now, int64_t pathRtt);
	int64_t deadline() const;

  private:
	struct Sent {
		Bytes body;
		int64_t at, retryAt;
		unsigned retries;
	};
	struct Gap {
		int64_t since, requestAt;
	};
	struct Waiting {
		uint64_t seq;
		int64_t deadline;
		Bytes frame;
	};
	struct Flow {
		uint64_t previous = 0;
		int64_t last = 0;
	};

	void pump(int64_t now, Output& out);
	void report(int64_t now, int64_t rtt);
	void observe(uint64_t high, int64_t now);
	void accept(const uint8_t* data, std::size_t len, int64_t now, int64_t rtt, bool original, Output& out);
	void release(uint64_t seq, Bytes frame, Output& out);
	void activity(int64_t now);
	uint64_t _sent = 0, _high = 0, _checked = 0, _previousHigh = 0, _rxBytes = 0;
	int64_t _reportAt = INT64_MAX, _measureAt = 0, _activeUntil = 0;
	int64_t _flowExpiry = INT64_MAX, _waitAt = INT64_MAX, _echoAt = -1, _rtt = -1, _expiry = INT64_MAX;
	uint32_t _reportId = 0, _lastFeedback = 0, _echo = 0;
	std::size_t _ipUdp = 28, _budget = DATAGRAM_BUDGET;
	std::deque<Sent> _cache;
	std::map<std::string, Flow> _flows;
	std::map<uint64_t, Gap> _gaps;
	std::map<uint64_t, Waiting> _waiting;
	// Two 100 ms intervals at 500 Mbps exceed the transport replay window.
	static constexpr std::size_t MAX_CACHE = 16384;
	SequenceWindow<MAX_CACHE> _raw, _received, _delivered;
	DirectPacer _pacer;
	int64_t _markAt = 0;
	uint64_t _deliveredBytes = 0;
	std::size_t _sinceMark = 0;
	bool _trained = false;
	int64_t _lastBulk = -1;
	uint64_t _txOriginals = 0, _txLost = 0, _rxOriginals = 0, _rxLost = 0;
	DirectFec _fec;
	DirectFec::Plan _plan;
};

}	// namespace fart
#endif
