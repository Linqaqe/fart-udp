// SPDX-License-Identifier: Apache-2.0
// Adapted for FART from Space. See NOTICE.
#include "fart/DirectPacer.hpp"

#include "fart/Protocol.hpp"

#include <algorithm>
#include <utility>

namespace fart {
namespace {
constexpr int OVERHEAD = 18 + 28;	 // DRR estimates an IPv4 DATA envelope. charge() uses the actual size.
constexpr int QUANTUM = DATAGRAM_BUDGET + 28;
constexpr std::size_t MAX_QUEUED = 4096, MAX_EXTRA = 128;
constexpr int64_t MAX_PACKET = DATAGRAM_BUDGET + 48;
}	// namespace

void DirectPacer::resetModel()
{
	_b = Model{};
	_at = -1;
	_credit = 0;
}

void DirectPacer::mark(int64_t now)
{
	if (_b.marks.size() >= 128)
		_b.marks.pop_front();
	_b.marks.push_back({now, 0, _b.sent, 0});
}

// Called once per completed delivery interval, never per individual marker.
void DirectPacer::updateDrain(int64_t now, int64_t rtt, double sample, bool active)
{
	auto& b = _b;
	const auto previous = b.delivery;
	const auto previousRtt = b.roundRtt;
	b.delivery = sample;
	b.roundRtt = rtt;
	const auto delay = rtt - b.minRtt;
	const bool pressure = active && delay > 6 && (sample < .85 * b.bw || delay > 12);
	if (b.state == Model::Cruise && pressure && b.pressure) {
		b.state = Model::Drain;
		b.phaseAt = now;
		b.drain = .95 * b.bw;
	}
	b.pressure = b.state == Model::Cruise && pressure;
	// A zero drain target is the separate startup train drain.
	if (b.state != Model::Drain || !b.drain)
		return;
	if (!active || delay <= 2 || (delay <= 6 && rtt < previousRtt && sample >= .85 * b.bw)) {
		b.state = Model::Cruise;
		b.phaseAt = now;
		b.phase = 2;
		b.drain = 0;
		return;
	}
	const auto sustained = std::max(sample, previous);
	if (delay > 12 && sustained < .75 * b.bw && rtt >= previousRtt) {
		// Back off on sustained capacity drops, without chasing our own lower
		// pacing rate down when the queue is already draining.
		if (b.drain >= .85 * b.bw || sustained < .85 * b.drain || sustained > 1.15 * b.drain)
			b.drain = std::max(4., .90 * sustained);
	}
	else if (rtt >= previousRtt || b.drain >= .85 * b.bw)
		b.drain = b.bw * (delay > 12 || sample < .75 * b.bw ? .85 : .95);
}

// The two clocks need no synchronization. Use the slower of the send and receive intervals.
void DirectPacer::echo(int64_t now, int64_t tx, int64_t rx, uint64_t delivered)
{
	auto& b = _b;
	if (tx <= b.last.tx || now <= tx || rx <= b.last.rx || delivered < b.last.delivered)
		return;
	while (!b.marks.empty() && b.marks.front().tx < tx && tx <= now)
		b.marks.pop_front();
	if (b.marks.empty() || b.marks.front().tx != tx)
		return;
	const Sample m{tx, rx, b.marks.front().sent, delivered};
	b.last = m;
	b.lastEcho = now;
	const auto rtt = now - tx;
	if (!b.minRtt || rtt <= b.minRtt) {
		b.minRtt = rtt;
		b.minAt = now;
	}
	if (b.base.tx < 0) {
		b.base = m;
		return;
	}
	const bool train = b.state == Model::Startup && tx - b.base.tx < 10 && delivered - b.base.delivered >= 64000;
	if (train || tx - b.base.tx >= b.minRtt) {
		const auto interval = std::max(tx - b.base.tx, rx - b.base.rx);
		const double sample = std::min(500., .008 * (delivered - b.base.delivered) / interval);
		// A sparse ACK stream is application limited. Never age out the path estimate with it.
		const double sentRate = .008 * (m.sent - b.base.sent) / (tx - b.base.tx);
		const bool active = (tx - b.base.tx <= std::max<int64_t>(100, 3 * b.minRtt)) &&
			(_queued || sentRate >= .75 * b.rate);
		const bool busy = sentRate >= .95 * b.bw && (_queued || rtt > b.minRtt + 5);
		b.base = m;
		updateDrain(now, rtt, sample, active);
		if (sample > 0 && b.state != Model::ProbeRTT && (train || busy || sample >= b.bw)) {
			b.peaks[b.rounds++ % b.peaks.size()] = sample;
			b.bw = *std::max_element(b.peaks.begin(), b.peaks.end());
			if (train) {
				b.state = Model::Drain;
				b.phaseAt = now;
			}
			else if (b.state == Model::Startup) {
				if (b.bw >= b.full * 1.25) {
					b.full = b.bw;
					b.flat = 0;
				}
				else if (busy && ++b.flat >= 3) {
					b.state = Model::Drain;
					b.phaseAt = now;
				}
			}
		}
	}
	if (!b.bw)
		return;
	if (now - b.minAt >= 10000 && b.state != Model::ProbeRTT) {
		b.state = Model::ProbeRTT;
		b.pressure = false;
		b.drain = 0;
		b.probeEnd = now + std::max<int64_t>(200, b.minRtt);
	}
	if (b.state == Model::ProbeRTT) {
		if (now < b.probeEnd) {
			b.window = 16 * MAX_PACKET;
			b.rate = std::max(4., b.bw);
			return;
		}
		b.minRtt = rtt;
		b.minAt = now;
		b.state = Model::Cruise;
		b.phaseAt = now;
		b.phase = 2;
	}
	if (b.state == Model::Drain && !b.drain && now > b.phaseAt && (rtt <= b.minRtt + 2 || now - b.phaseAt > 4 * b.minRtt)) {
		b.state = Model::Cruise;
		b.phaseAt = now;
		b.phase = 2;
		b.drain = 0;
	}
	if (b.state == Model::Cruise && now - b.phaseAt >= b.minRtt) {
		b.phase = (b.phase + 1) % 8;
		b.phaseAt = now;
	}
	double rate = b.bw * (b.phase == 0 ? 1.10 : b.phase == 1 ? .90 : 1.);
	if (b.state == Model::Startup)
		rate = std::max(b.rate, b.bw * 2.885);
	if (b.state == Model::Drain)
		rate = b.drain ? b.drain : b.bw / 2.885;
	b.rate = std::clamp(rate, 4., 500.);
	b.window = std::max<uint64_t>(65536, static_cast<uint64_t>(b.bw * 125 * (1.25 * b.minRtt + 15)));
	if (b.state == Model::Startup)
		b.window = std::max<uint64_t>(1048576, b.window);
}

DirectPacer::Stats DirectPacer::stats() const
{
	auto s = _stats;
	s.rateMbps = _b.rate;
	s.bandwidthMbps = _b.bw;
	s.deliveryMbps = _b.delivery;
	s.pacingGain = _b.bw ? _b.rate / _b.bw : 0;
	s.inflightBytes = _b.sent - _b.last.sent;
	s.windowBytes = _b.window;
	constexpr const char* states[] = {"bbr-startup", "bbr-drain", "bbr-probe-bw", "bbr-probe-rtt"};
	s.lastAdjustment = states[_b.state];
	s.queuedFrames = _queued;
	s.extraPackets = _extra.size();
	return s;
}

// Count time with at least one original waiting, once even when many flows overlap.
void DirectPacer::accountBacklog(int64_t now)
{
	if (_queued && _queueAt >= 0 && now > _queueAt)
		_queuedMs += now - _queueAt;
	_queueAt = now;
}

void DirectPacer::enqueue(const std::string& flow, Bytes frame, int64_t now)
{
	if (flow.empty() || frame.empty() || frame.size() > DATAGRAM_BUDGET)
		return;
	if (_at < 0) {
		_at = now;
		_credit = 3 * MAX_PACKET;
	}
	if (! _queued)
		_queueAt = now;
	auto [it, added] = _queues.try_emplace(flow);
	Queue& q = it->second;
	if (added) {
		_active.insert(_active.begin() + _fresh, flow);
		++_fresh;
		q.deficit = QUANTUM;
	}
	q.packets.push_back({ std::move(frame), now });
	if (++_queued > MAX_QUEUED) {
		// Tail-drop only at the hard memory limit, before assigning recovery sequence numbers.
		auto largest = std::max_element(_queues.begin(), _queues.end(), [](const auto& a, const auto& b) { return a.second.packets.size() < b.second.packets.size(); });
		if (largest->second.packets.size() == 1) {
			_active.erase(_active.begin() + --_fresh);
			_queues.erase(it);
		}
		else
			largest->second.packets.pop_back();
		++_stats.overflowDrops;
		--_queued;
	}
	_stats.peakQueuedFrames = std::max(_stats.peakQueuedFrames, _queued);
}

void DirectPacer::extra(Bytes packet)
{
	if (packet.empty() || packet.size() > DATAGRAM_BUDGET)
		return;
	if (_extra.size() >= MAX_EXTRA)
		_extra.pop_front();
	_extra.push_back(std::move(packet));
}

bool DirectPacer::next(int64_t now, std::string& flow, Bytes& packet)
{
	if (! _queued && _extra.empty())
		return false;
	accountBacklog(now);
	const auto speed = static_cast<int64_t>(_b.rate * 125);
	if (_at < 0)
		_credit = 3 * MAX_PACKET;
	else if (now > _at)
		_credit = std::min(std::max(2 * MAX_PACKET, speed * 3 / 2), _credit + std::min<int64_t>(now - _at, 4) * speed);
	_at = now;
	// Reserve room for the largest possible datagram, then charge the actual encoded size.
	if (_credit < MAX_PACKET)
		return false;
	if (! _extra.empty()) {
		flow.clear();
		packet = std::move(_extra.front());
		_extra.pop_front();
		return true;
	}
	if (_b.window && _b.sent - _b.last.sent >= _b.window && now - _b.lastEcho < std::max<int64_t>(200, 3 * _b.minRtt))
		return false;
	while (_queued) {
		if (_serveOld && _fresh && _fresh < _active.size()) {
			std::rotate(_active.begin(), _active.begin() + _fresh, _active.end());
			_fresh = 0;
		}
		_serveOld = false;
		auto it = _queues.find(_active.front());
		Queue& q = it->second;
		const auto cost = static_cast<int>(q.packets.front().frame.size()) + OVERHEAD;
		if (q.deficit < cost) {
			if (_fresh)
				--_fresh;
			q.deficit += QUANTUM;
			_active.push_back(std::move(_active.front()));
			_active.pop_front();
			continue;
		}
		q.deficit -= cost;
		Pending p = std::move(q.packets.front());
		q.packets.pop_front();
		--_queued;
		const auto delay = std::max<int64_t>(0, now - p.at);
		_stats.lastQueueDelayMs = delay;
		_stats.maxQueueDelayMs = std::max(_stats.maxQueueDelayMs, delay);
		_stats.totalQueueDelayMs += delay;
		flow = it->first;
		packet = std::move(p.frame);
		if (q.packets.empty()) {
			_serveOld = _fresh > 0;
			if (_fresh)
				--_fresh;
			_active.pop_front();
			_queues.erase(it);
		}
		return true;
	}
	return false;
}

void DirectPacer::charge(std::size_t outerBytes)
{
	_credit -= static_cast<int64_t>(outerBytes);
	_b.sent += outerBytes;
}

int64_t DirectPacer::deadline() const
{
	if (! _queued && _extra.empty())
		return INT64_MAX;
	const bool blocked = _extra.empty() && _b.window && _b.sent - _b.last.sent >= _b.window;
	return _at < 0 ? 0 : _at + (_credit < MAX_PACKET || blocked ? 1 : 0);
}

std::vector<DirectPacer::Bytes> DirectPacer::drain()
{
	std::vector<Bytes> frames;
	frames.reserve(_queued);
	for (auto& entry : _queues)
		for (auto& p : entry.second.packets)
			frames.push_back(std::move(p.frame));
	_queued = 0;
	_fresh = 0;
	resetModel();
	_queuedMs = _stats.backlogMs = 0;
	_stats.busy = false;
	_queues.clear();
	_active.clear();
	_extra.clear();
	return frames;
}

void DirectPacer::feedback(int64_t now, uint32_t n, uint32_t lost, double receivedMbps, int64_t rttMs)
{
	// Reports drive FEC and diagnostics only. A missing report cannot throttle the sender.
	accountBacklog(now);
	_stats.backlogMs = std::exchange(_queuedMs, 0);
	_stats.busy = _stats.backlogMs >= 5;
	_stats.receivedMbps = receivedMbps;
	_stats.rawLossPct = n ? 100.0 * lost / n : 0;
	_stats.rttMs = rttMs;
	if (_stats.minRttMs < 0 || rttMs < _stats.minRttMs)
		_stats.minRttMs = rttMs;
}

}	// namespace fart
