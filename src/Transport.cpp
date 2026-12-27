// SPDX-License-Identifier: Apache-2.0
// Adapted for FART from Space. See NOTICE.
#include "fart/Transport.hpp"

#include <algorithm>

namespace fart {
namespace {
constexpr uint8_t DATA = 1, REPAIR = 2, REPORT = 3, NACK = 4, CODED = 5, PARITY = 6;
constexpr std::size_t MAX_FLOWS = 1024, MAX_GAPS = 256, MAX_WAITING = 4096, MAX_REQUEST = 32;
constexpr std::size_t REPORT_LEN = 39;
constexpr uint8_t MARK = 7, ECHO = 8, PADDING = 9;
constexpr int64_t FLOW_IDLE = 30000;

std::string flowKey(const uint8_t* frame, std::size_t len)
{
	std::size_t tcp;
	if (!frame || len < 40)
		return {};
	const uint8_t* ip = frame;
	const std::size_t n = len;
	if ((ip[0] >> 4) == 4 && ip[9] == 6 && ! (getU16(ip + 6) & 0x3fff) && getU16(ip + 2) == n)
		tcp = (ip[0] & 15) * 4;
	else if (n >= 60 && (ip[0] >> 4) == 6 && ip[6] == 6 && getU16(ip + 4) == n - 40)
		tcp = 40;
	else
		return {};
	if (tcp < 20 || tcp + 20 > n || (ip[tcp + 12] >> 4) < 5 || tcp + (ip[tcp + 12] >> 4) * 4 > n)
		return {};
	std::string key(1, static_cast<char>(ip[0] >> 4));
	const std::size_t addr = (ip[0] >> 4) == 4 ? 4 : 16;
	const uint8_t* src = ip + (addr == 4 ? 12 : 8);
	key.append(reinterpret_cast<const char*>(src), addr * 2);
	key.append(reinterpret_cast<const char*>(ip + tcp), 4);
	return key;
}

int64_t retryInterval(int64_t rtt)
{ return std::max<int64_t>(100, rtt); }

int64_t ttl(int64_t rtt)
{ return std::min<int64_t>(650, 220 + rtt); }
}	// namespace

bool Transport::isTcp(const uint8_t* frame, std::size_t len)
{
	return ! flowKey(frame, len).empty();
}

void Transport::restart(bool ipv6, std::size_t budget)
{
	_ipUdp = ipv6 ? 48 : 28;
	_budget = std::min(budget, DATAGRAM_BUDGET);
	_rtt = _echoAt = -1;
	_plan = {};
	_fec.resetSelection();
	_pacer.resetModel();
	_trained = false;
	_lastBulk = -1;
	_markAt = _sinceMark = _deliveredBytes = 0;
}

bool Transport::enqueue(const uint8_t* frame, std::size_t len, int64_t now, Output& out)
{
	if (len > DATAGRAM_BUDGET - HEADER || len + HEADER > _budget)
		return false;
	const auto key = flowKey(frame, len);
	if (key.empty() || (_flows.size() >= MAX_FLOWS && ! _flows.count(key)))
		return false;
	_flows[key].last = now;
	// Demand returning after an ACK-only interval needs a fresh delivery sample.
	if (len >= 800) {
		if (_lastBulk < 0 || now - _lastBulk >= 1500) {
			_pacer.resetModel();
			_sinceMark = 0;
			_markAt = 0;
			_trained = false;
		}
		_lastBulk = now;
	}
	_flowExpiry = std::min(_flowExpiry, now + FLOW_IDLE);
	_pacer.enqueue(key, Bytes(frame, frame + len), now);
	pump(now, out);
	return true;
}

void Transport::activity(int64_t now)
{
	if (_reportAt == INT64_MAX) {
		_measureAt = now;
		_reportAt = now + 100;
	}
	_activeUntil = now + 300;
}

void Transport::pump(int64_t now, Output& out)
{
	std::string key;
	Bytes b;
	for (unsigned i = 0; i < 96 && _pacer.next(now, key, b); ++i) {
		if (! key.empty()) {
			auto& f = _flows.at(key);
			b.insert(b.begin(), HEADER, 0);
			b[0] = VERSION_ID;
			b[1] = DATA;
			putU64(b.data() + 2, ++_sent);
			putU64(b.data() + 10, f.previous);
			f.previous = _sent;
			if (_cache.size() == MAX_CACHE)
				_cache.pop_front();
			_cache.push_back({ b, now, now, 0 });
			_expiry = std::min(_expiry, now + 220);
			activity(now);
			// The parity header adds ten bytes. A larger frame still gets ARQ.
			if (b.size() <= 1382 && b.size() + 10 <= _budget) {
				std::vector<Bytes> parity;
				_fec.encode(b, _plan, now, parity);
				for (auto& p : parity)
					_pacer.extra(std::move(p));
			}
		}
		const auto bytes = b.size() + _ipUdp;
		if (b[1] == MARK) {
			putU64(b.data() + 2, now);
			_pacer.mark(now);
		}
		if (b[1] == DATA || b[1] == CODED || b[1] == PARITY || b[1] == REPAIR) {
			_sinceMark += bytes;
			if (_lastBulk >= 0 && now - _lastBulk < 500 && now >= _markAt && (_sinceMark >= 8192 || (_sinceMark >= 1024 && _markAt && now - _markAt < 100))) {
				Bytes mark(10);
				mark[0] = VERSION_ID;
				mark[1] = MARK;
				_pacer.extra(std::move(mark));
				_markAt = now + 10;
				_sinceMark = 0;
			}
		}
		_pacer.charge(bytes);
		out.send.push_back(std::move(b));
	}
}

void Transport::report(int64_t now, int64_t rtt)
{
	// Leave one interval for reordering. Only raw originals count as successes here.
	uint32_t lost = 0;
	// Keep the version 2 REPORT count within the limit accepted by older peers.
	const auto first = std::max({ _checked, _high > MAX_CACHE ? _high - MAX_CACHE : 0, _previousHigh > REPLAY_WINDOW ? _previousHigh - REPLAY_WINDOW : 0 });
	for (uint64_t s = first + 1; s <= _previousHigh; ++s)
		if (_raw.check(s))
			++lost;
	const uint32_t n = _previousHigh > first ? static_cast<uint32_t>(_previousHigh - first) : 0;
	_checked = _previousHigh;
	_previousHigh = _high;
	_rxOriginals += n;
	_rxLost += lost;
	_fec.sample(now, rtt, n, lost);
	const auto plan = _fec.plan();
	Bytes b(REPORT_LEN);
	b[0] = VERSION_ID;
	b[1] = REPORT;
	putU64(b.data() + 2, _sent);
	putU32(b.data() + 10, ++_reportId);
	putU32(b.data() + 14, n);
	putU32(b.data() + 18, lost);
	putU32(b.data() + 22, static_cast<uint32_t>(std::min<uint64_t>(UINT32_MAX, _rxBytes * 8 / std::max<int64_t>(1, now - _measureAt))));
	b[26] = plan.k;
	b[27] = plan.r;
	b[28] = plan.d;
	putU32(b.data() + 29, static_cast<uint32_t>(now));
	// The sender subtracts our wait for the next report from the measured round trip.
	if (_echoAt >= 0 && now - _echoAt < 1000) {
		putU32(b.data() + 33, _echo);
		putU16(b.data() + 37, static_cast<uint16_t>(now - _echoAt));
	}
	else
		putU16(b.data() + 37, UINT16_MAX);
	_pacer.extra(std::move(b));
	_rxBytes = 0;
	_measureAt = now;
	_reportAt = now < _activeUntil ? now + 100 : INT64_MAX;
}

void Transport::observe(uint64_t high, int64_t now)
{
	if (high <= _high)
		return;
	// A jump must never cause unbounded work or an unbounded list of requests.
	const uint64_t count = std::min<uint64_t>(high - _high, MAX_GAPS - _gaps.size());
	for (uint64_t i = 0; i < count; ++i)
		if (_received.check(high - i))
			_gaps.emplace(high - i, Gap { now, now + 1 });
	_high = high;
}

void Transport::release(uint64_t seq, Bytes frame, Output& out)
{
	for (;;) {
		_delivered.update(seq);
		out.deliver.push_back(std::move(frame));
		auto it = _waiting.find(seq);
		if (it == _waiting.end())
			break;
		seq = it->second.seq;
		frame = std::move(it->second.frame);
		_waiting.erase(it);
	}
	if (_waiting.empty())
		_waitAt = INT64_MAX;
}

void Transport::accept(const uint8_t* body, std::size_t len, int64_t now, int64_t rtt, bool original, Output& out)
{
	if (len < HEADER || ! isTcp(body + HEADER, len - HEADER))
		return;
	const uint64_t seq = getU64(body + 2), prev = getU64(body + 10);
	if (! seq || seq > REJECT_AFTER_MESSAGES || prev >= seq)
		return;
	if (original && _raw.update(seq))
		activity(now);
	if (! _received.update(seq))
		return;
	observe(seq, now);
	_gaps.erase(seq);
	Bytes frame(body + HEADER, body + len);
	if (prev && _delivered.check(prev) && _waiting.size() < MAX_WAITING && ! _waiting.count(prev)) {
		// Leave time for a second NACK and its reply before releasing a gap.
		const auto slack = std::max<int64_t>(25, rtt / 4);
		const auto at = now + std::min(ttl(rtt), retryInterval(rtt) + rtt + slack);
		_waiting.emplace(prev, Waiting { seq, at, std::move(frame) });
		_waitAt = std::min(_waitAt, at);
	}
	else
		release(seq, std::move(frame), out);
}

Transport::Output Transport::receive(const uint8_t* body, std::size_t len, int64_t now, int64_t pathRtt)
{
	Output out;
	if (!body || len < 10 || len > DATAGRAM_BUDGET || body[0] != VERSION_ID)
		return out;
	const int64_t rtt = _rtt < 0 ? pathRtt : _rtt;
	if (body[1] == MARK && len == 10) {
		Bytes echo(26);
		echo[0] = VERSION_ID;
		echo[1] = ECHO;
		putU64(echo.data() + 2, getU64(body + 2));
		putU64(echo.data() + 10, now);
		putU64(echo.data() + 18, _deliveredBytes);
		_pacer.extra(std::move(echo));
		pump(now, out);
	}
	else if (body[1] == ECHO && len == 26) {
		_pacer.echo(now, getU64(body + 2), getU64(body + 10), getU64(body + 18));
		// Probe once, only after a peer has echoed our own marker. All probes consume pacing credit.
		if (!_trained && _sent && _pacer.echoed(now) && _pacer.stats().extraPackets < 24 && _budget > 64) {
			_trained = true;
			Bytes mark(10);
			mark[0] = VERSION_ID;
			mark[1] = MARK;
			_pacer.extra(Bytes(mark));
			Bytes pad(std::min<std::size_t>(1300, _budget));
			pad[0] = VERSION_ID;
			pad[1] = PADDING;
			for (int i = 0; i < 96; ++i)
				_pacer.extra(Bytes(pad));
			_pacer.extra(std::move(mark));
			_markAt = now + 10;
		}
		pump(now, out);
	}
	else if (body[1] == PADDING)
		_deliveredBytes += len + _ipUdp;
	else if (body[1] == NACK) {
		if ((len - 2) % 8 || len > 2 + MAX_REQUEST * 8)
			return out;
		for (std::size_t i = 2; i < len; i += 8) {
			const uint64_t id = getU64(body + i);
			if (! id || id > _sent || _sent - id >= _cache.size())
				continue;
			Sent& entry = _cache[_cache.size() - 1 - static_cast<std::size_t>(_sent - id)];
			if (now - entry.at > ttl(rtt) || now < entry.retryAt || entry.retries >= 3)
				continue;
			entry.retryAt = now + std::max<int64_t>(10, rtt);
			++entry.retries;
			Bytes repair = entry.body;
			repair[1] = REPAIR;
			_pacer.extra(std::move(repair));
		}
		pump(now, out);
	}
	else if (body[1] == REPORT && len == REPORT_LEN) {
		const uint64_t high = getU64(body + 2);
		const uint32_t id = getU32(body + 10), n = getU32(body + 14), lost = getU32(body + 18);
		const DirectFec::Plan plan { body[26], body[27], body[28] };
		if (high > REJECT_AFTER_MESSAGES || id <= _lastFeedback || lost > n || n > REPLAY_WINDOW || ! DirectFec::valid(plan))
			return out;
		_lastFeedback = id;
		_echo = getU32(body + 29);
		_echoAt = now;
		const uint16_t delay = getU16(body + 37);
		const uint32_t elapsed = static_cast<uint32_t>(now) - getU32(body + 33);
		if (delay < 1000 && elapsed >= delay && elapsed - delay <= 500) {
			const int64_t sample = elapsed - delay;
			_rtt = _rtt < 0 ? sample : (3 * _rtt + sample + 2) / 4;
		}
		if (high > _high) {
			observe(high, now);
			activity(now);
		}
		_txOriginals += n;
		_txLost += lost;
		_plan = plan;
		_pacer.feedback(now, n, lost, getU32(body + 22) / 1000.0, _rtt < 0 ? pathRtt : _rtt);
	}
	else if (body[1] == DATA || body[1] == REPAIR || body[1] == CODED || body[1] == PARITY) {
		_rxBytes += len + _ipUdp;
		_deliveredBytes += len + _ipUdp;
		if (body[1] != PARITY)
			accept(body, len - (body[1] == CODED ? 6 : 0), now, rtt, body[1] != REPAIR, out);
		if (body[1] == PARITY || body[1] == CODED) {
			std::vector<Bytes> restored;
			_fec.receive(Bytes(body, body + len), now, restored);
			for (const auto& b : restored)
				accept(b.data(), b.size(), now, rtt, false, out);
		}
	}
	return out;
}

int64_t Transport::deadline() const
{
	auto at = std::min({ _pacer.deadline(), _fec.deadline(), _reportAt, _expiry, _flowExpiry, _waitAt });
	for (const auto& p : _gaps)
		at = std::min(at, p.second.requestAt);
	return at;
}

Transport::Output Transport::tick(int64_t now, int64_t pathRtt)
{
	Output out;
	const int64_t rtt = _rtt < 0 ? pathRtt : _rtt;
	while (! _cache.empty() && now - _cache.front().at > ttl(rtt))
		_cache.pop_front();
	_expiry = _cache.empty() ? INT64_MAX : _cache.front().at + ttl(rtt) + 1;
	if (now >= _flowExpiry) {
		_flowExpiry = INT64_MAX;
		for (auto it = _flows.begin(); it != _flows.end();) {
			auto at = it->second.last + FLOW_IDLE;
			if (now >= at) {
				if (! _pacer.queued(it->first)) {
					it = _flows.erase(it);
					continue;
				}
				at = now + FLOW_IDLE;
			}
			_flowExpiry = std::min(_flowExpiry, at);
			++it;
		}
	}
	if (now >= _reportAt)
		report(now, rtt);
	if (now >= _fec.deadline()) {
		std::vector<Bytes> parity;
		_fec.flush(now, parity);
		for (auto& p : parity)
			_pacer.extra(std::move(p));
	}
	Bytes req;
	for (auto it = _gaps.begin(); it != _gaps.end();) {
		Gap& gap = it->second;
		if (now - gap.since > ttl(rtt)) {
			it = _gaps.erase(it);
			continue;
		}
		if (now >= gap.requestAt && req.size() < 2 + 8 * MAX_REQUEST) {
			if (req.empty())
				req = { VERSION_ID, NACK };
			req.resize(req.size() + 8);
			putU64(req.data() + req.size() - 8, it->first);
			gap.requestAt = now + retryInterval(rtt);
		}
		++it;
	}
	if (! req.empty())
		_pacer.extra(std::move(req));
	pump(now, out);
	if (now < _waitAt)
		return out;
	_waitAt = INT64_MAX;
	// release() may erase later entries in the same chain.
	for (auto it = _waiting.begin(); it != _waiting.end();) {
		if (now < it->second.deadline) {
			_waitAt = std::min(_waitAt, it->second.deadline);
			++it;
			continue;
		}
		const uint64_t key = it->first;
		Waiting w = std::move(it->second);
		_waiting.erase(it);
		release(w.seq, std::move(w.frame), out);
		it = _waiting.upper_bound(key);
	}
	return out;
}

}	// namespace fart
