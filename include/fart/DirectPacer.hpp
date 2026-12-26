// SPDX-License-Identifier: Apache-2.0
// Adapted for FART from Space. See NOTICE.
#ifndef FART_DIRECTPACER_HPP
#define FART_DIRECTPACER_HPP

#include <cstddef>
#include <array>
#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <vector>

namespace fart {

/** Byte-based deficit round robin on original frames. Originals, repairs, parity and reports share the outer byte budget. */
class DirectPacer {
  public:
	using Bytes = std::vector<uint8_t>;
	struct Stats {
		int txLevel = -1, rxLevel = -1;
		int64_t selectionRttMs = -1;
		uint64_t txOriginals = 0, txLost = 0, rxOriginals = 0, rxLost = 0;
		double bandwidthMbps = 0, deliveryMbps = 0, pacingGain = 0;
		uint64_t inflightBytes = 0, windowBytes = 0;
		double rateMbps = 0, receivedMbps = 0, rawLossPct = 0;
		int64_t rttMs = -1, minRttMs = -1;
		const char* lastAdjustment = "start";
		std::size_t queuedFrames = 0, peakQueuedFrames = 0, extraPackets = 0;
		int64_t lastQueueDelayMs = 0, maxQueueDelayMs = 0, backlogMs = 0;
		uint64_t totalQueueDelayMs = 0, codelDrops = 0, overflowDrops = 0;
		bool busy = false;
	};
	Stats stats() const;
	static constexpr int RATE_MBPS = 500;
	void enqueue(const std::string& flow, Bytes frame, int64_t now);
	bool queued(const std::string& flow) const
	{ return _queues.count(flow) != 0; }
	void extra(Bytes packet);
	/** Empty flow denotes an already encoded packet. Charge the final outer size before calling next again. */
	bool next(int64_t now, std::string& flow, Bytes& packet);
	void charge(std::size_t outerBytes);
	void mark(int64_t now);
	bool echoed(int64_t now) const { return _b.lastEcho == now; }
	void echo(int64_t now, int64_t tx, int64_t rx, uint64_t delivered);
	void resetModel();
	int64_t deadline() const;
	std::vector<Bytes> drain();
	void feedback(int64_t now, uint32_t n, uint32_t lost, double receivedMbps, int64_t rttMs);

  private:
	struct Pending {
		Bytes frame;
		int64_t at;
	};
	struct Queue {
		std::deque<Pending> packets;
		int deficit = 0;
	};
	void accountBacklog(int64_t now);
	std::map<std::string, Queue> _queues;
	std::deque<std::string> _active;
	std::deque<Bytes> _extra;
	std::size_t _queued = 0;
	Stats _stats;
	int64_t _queueAt = -1, _queuedMs = 0;
	int64_t _at = -1, _credit = 0;
	unsigned _fresh = 0;
	bool _serveOld = false;
	struct Sample {
		int64_t tx = -1, rx = 0;
		uint64_t sent = 0, delivered = 0;
	};
	struct Model {
		std::deque<Sample> marks;
		Sample base, last;
		std::array<double, 10> peaks{};
		unsigned rounds = 0, phase = 0, flat = 0;
		int64_t minRtt = 0, minAt = 0, phaseAt = 0, lastEcho = -1, probeEnd = 0;
		double bw = 0, full = 0, rate = RATE_MBPS, drain = 0;
		uint64_t sent = 0, window = 0;
		double delivery = 0;
		int64_t roundRtt = 0;
		bool pressure = false;
		enum State { Startup, Drain, Cruise, ProbeRTT } state = Startup;
	} _b;
	void updateDrain(int64_t now, int64_t rtt, double sample, bool active);
};

}	// namespace fart
#endif
