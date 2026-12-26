// SPDX-License-Identifier: Apache-2.0 AND LicenseRef-MITNC-1.1
// MIT + No Capture (MITNC-1.1) - Copyright (c) 2026 Lin Asama.
// Applies only to original contributions by Lin Asama after 4cfcd6a.
// Section 2 of LICENSE defines excluded parties and uses.
// Keep the full license and attribution as required by Section 1.
// See NOTICE for scope. The baseline remains under Apache-2.0.
// Adapted for FART from Space. See NOTICE.
#include "fart/DirectFec.hpp"

#include "fart/Protocol.hpp"

#include <algorithm>

namespace fart {
namespace {
using Bytes = DirectFec::Bytes;
constexpr uint8_t VERSION_ID = 2, DATA = 1, CODED = 5, PARITY = 6;
constexpr std::size_t MIN_DATA = 18, MAX_DATA = 1382, SUFFIX = 6, HEADER = 10;
static_assert(MAX_DATA + HEADER <= DATAGRAM_BUDGET);

// Systematic Cauchy RS over GF(256), primitive polynomial x^8+x^4+x^3+x^2+1.
struct Field {
	uint8_t mul[256][256] {}, inv[256] {};
	Field()
	{
		for (unsigned i = 1; i < 256; ++i) {
			unsigned x = i;
			for (unsigned bit = 1; bit < 256; bit <<= 1) {
				for (unsigned j = 0; j < bit; ++j) {
					mul[i][bit + j] = static_cast<uint8_t>(mul[i][j] ^ x);
					if (mul[i][bit + j] == 1)
						inv[i] = static_cast<uint8_t>(bit + j);
				}
				x = (x << 1) ^ ((x & 128) ? 0x11d : 0);
			}
		}
	}
	uint8_t coefficient(unsigned row, unsigned col) const
	{ return inv[(32 + row) ^ col]; }
	void add(uint8_t* dest, const Bytes& src, uint8_t factor) const
	{
		const auto& table = mul[factor];
		for (std::size_t i = 0; i < src.size(); ++i)
			dest[i] ^= table[src[i]];
	}
};
const Field gf;

// Replace the common version and kind with the unpadded original length.
Bytes shard(const Bytes& data, std::size_t n)
{
	Bytes out(data.begin(), data.begin() + n);
	putU16(out.data(), static_cast<uint16_t>(n));
	return out;
}
}	// namespace

bool DirectFec::valid(Plan p)
{ return p.k >= 4 && p.k <= 32 && p.r <= p.k / 2 && p.d >= 1 && p.d <= 4; }

void DirectFec::encode(Bytes& data, Plan plan, int64_t now, std::vector<Bytes>& parity)
{
	if (now >= _ready)
		finish(parity);
	if (data.size() < MIN_DATA || data.size() > MAX_DATA || data[0] != VERSION_ID || data[1] != DATA || ! valid(plan))
		return;
	if (_parts.empty()) {
		if (! plan.r)
			return;
		_batch = plan;
		_ready = now + 20;
		if (! ++_group)
			++_group;
	}
	const auto n = data.size(), pos = _parts.size();
	_parts.push_back(shard(data, n));
	data[1] = CODED;
	data.resize(n + SUFFIX);
	putU32(data.data() + n, _group);
	data[n + 4] = static_cast<uint8_t>(pos % _batch.d);
	data[n + 5] = static_cast<uint8_t>(pos / _batch.d);
	if (_parts.size() == static_cast<unsigned>(_batch.k * _batch.d))
		finish(parity);
}

void DirectFec::finish(std::vector<Bytes>& parity)
{
	// Parity is interleaved in the same order as the data, including partial batches.
	for (unsigned row = 0; row < _batch.r; ++row) {
		for (unsigned lane = 0; lane < _batch.d && lane < _parts.size(); ++lane) {
			const unsigned k = static_cast<unsigned>((_parts.size() - lane + _batch.d - 1) / _batch.d);
			const unsigned r = std::min(k / 2, (k * _batch.r + _batch.k - 1) / _batch.k);
			if (row >= r)
				continue;
			Bytes p { VERSION_ID, PARITY, 0, 0, 0, 0, static_cast<uint8_t>(lane), static_cast<uint8_t>(k), static_cast<uint8_t>(r), static_cast<uint8_t>(row) };
			putU32(p.data() + 2, _group);
			for (unsigned i = 0; i < k; ++i) {
				const auto& sym = _parts[lane + i * _batch.d];
				if (p.size() < HEADER + sym.size())
					p.resize(HEADER + sym.size());
				gf.add(p.data() + HEADER, sym, gf.coefficient(row, i));
			}
			parity.push_back(std::move(p));
		}
	}
	_parts.clear();
	_ready = INT64_MAX;
}

int64_t DirectFec::deadline() const
{ return _age.empty() ? _ready : std::min(_ready, _lanes.at(_age.front()).expires); }

void DirectFec::expire(int64_t now)
{
	while (! _age.empty() && now >= _lanes.at(_age.front()).expires) {
		_lanes.erase(_age.front());
		_age.pop_front();
	}
}

void DirectFec::flush(int64_t now, std::vector<Bytes>& parity)
{
	if (now >= _ready)
		finish(parity);
	expire(now);
}

void DirectFec::receive(const Bytes& p, int64_t now, std::vector<Bytes>& restored)
{
	if (p.size() < MIN_DATA + SUFFIX || p[0] != VERSION_ID || (p[1] != CODED && p[1] != PARITY))
		return;
	const bool coded = p[1] == CODED;
	const std::size_t n = p.size() - (coded ? SUFFIX : HEADER);
	const auto* meta = p.data() + (coded ? n : 2);
	const uint32_t group = getU32(meta);
	const unsigned index = coded ? meta[5] : 32 + meta[7];
	if (! group || meta[4] >= 4 || n < MIN_DATA || n > MAX_DATA)
		return;
	// A 20 ms timeout may close a lane with only two or three originals.
	if (coded ? index >= 32 : (meta[5] < 2 || meta[5] > 32 || meta[6] > meta[5] / 2 || meta[7] >= meta[6]))
		return;
	expire(now);
	const uint64_t key = uint64_t(group) * 4 + meta[4];
	auto result = _lanes.try_emplace(key);
	Lane& g = result.first->second;
	if (result.second) {
		if (_age.size() == 64) {
			_lanes.erase(_age.front());
			_age.pop_front();
		}
		_age.push_back(key);
		g.expires = now + 220;
	}
	if (g.complete || ! g.shards[index].empty())
		return;
	if (coded) {
		if (g.k && (index >= g.k || n > g.width))
			return;
		g.shards[index] = shard(p, n);
	}
	else {
		if (g.k && (g.k != meta[5] || g.r != meta[6] || g.width != n))
			return;
		if (! g.k) {
			for (unsigned i = 0; i < 32; ++i)
				if (g.shards[i].size() > n || (i >= meta[5] && ! g.shards[i].empty()))
					return;
			g.k = meta[5];
			g.r = meta[6];
			g.width = n;
		}
		g.shards[index].assign(p.begin() + HEADER, p.end());
	}
	++g.received;
	if (g.k && g.received >= g.k) {
		g.recover(restored);
		g.complete = true;
		g.shards = {};
	}
}

void DirectFec::Lane::recover(std::vector<Bytes>& restored)
{
	unsigned missing[16], count = 0;
	for (unsigned i = 0; i < k; ++i)
		if (shards[i].empty())
			missing[count++] = i;
	if (! count)
		return;
	// Cancel known symbols. Only the missing columns need elimination.
	uint8_t matrix[16][16];
	Bytes* rhs[16];
	unsigned rows = 0;
	for (unsigned i = 0; i < r && rows < count; ++i) {
		auto& p = shards[32 + i];
		if (p.empty())
			continue;
		rhs[rows] = &p;
		for (unsigned j = 0; j < k; ++j)
			if (! shards[j].empty())
				gf.add(p.data(), shards[j], gf.coefficient(i, j));
		for (unsigned j = 0; j < count; ++j)
			matrix[rows][j] = gf.coefficient(i, missing[j]);
		++rows;
	}
	// Every square submatrix of a Cauchy matrix is nonsingular, including each leading minor.
	for (unsigned i = 0; i < count; ++i) {
		const auto& scale = gf.mul[gf.inv[matrix[i][i]]];
		for (unsigned j = i; j < count; ++j)
			matrix[i][j] = scale[matrix[i][j]];
		for (auto& b : *rhs[i])
			b = scale[b];
		for (unsigned row = 0; row < count; ++row) {
			if (row == i)
				continue;
			const uint8_t factor = matrix[row][i];
			for (unsigned j = i; j < count; ++j)
				matrix[row][j] ^= gf.mul[factor][matrix[i][j]];
			gf.add(rhs[row]->data(), *rhs[i], factor);
		}
	}
	for (unsigned i = 0; i < count; ++i) {
		auto& data = *rhs[i];
		const auto n = getU16(data.data());
		if (n < MIN_DATA || n > width || std::any_of(data.begin() + n, data.end(), [](uint8_t b) { return b != 0; }))
			continue;
		data.resize(n);
		data[0] = VERSION_ID;
		data[1] = DATA;
		restored.push_back(std::move(data));
	}
}

namespace {
constexpr DirectFec::Plan profiles[] = {
	{32,0,1}, {32,1,3}, {32,2,2}, {32,3,2}, {30,5,2}, {30,7,2},
	{32,12,2}, {32,13,2}, {32,14,2}, {32,16,2}
};
constexpr int lastLevel = sizeof(profiles) / sizeof(profiles[0]) - 1;
// Inclusive loss ceilings in ppm. -1 skips a level. Clamp longer paths to 200 ms.
constexpr int limits[][5] = {
	// <=36    <=50    <=100   <=150   <=200 ms
	{   100,     50,      0,      0,      0},
	{  3000,   1000,    500,    100,    100},
	{ 15000,  15000,   3000,   3000,   3000},
	{ 20000,     -1,  10000,   8000,   8000},
	{ 50000,  40000,  40000,  20000,  20000},
	{    -1,     -1,     -1,  30000,  30000},
	{ 80000,  75000,  70000,  60000,  50000},
	{120000, 110000, 100000,  85000,  75000},
	{160000, 150000, 140000, 120000, 110000},
	{200000, 200000, 200000, 200000, 200000}
};
static_assert(sizeof(limits) / sizeof(limits[0]) == lastLevel + 1);
int column(int64_t ms)
{ return ms <= 36 ? 0 : ms <= 50 ? 1 : ms <= 100 ? 2 : ms <= 150 ? 3 : 4; }
}

int DirectFec::level(Plan p)
{
	for (int i = 0; i <= lastLevel; ++i)
		if (p.k == profiles[i].k && p.r == profiles[i].r && p.d == profiles[i].d)
			return i;
	return -1; // Legacy peer with a custom KRD plan.
}

int DirectFec::choose(int64_t rtt, uint64_t lost, uint64_t count)
{
	const auto col = column(rtt);
	for (int i = 0; i < lastLevel; ++i) {
		const auto limit = limits[i][col];
		if (limit >= 0 && lost * 1000000 <= count * static_cast<uint64_t>(limit))
			return i;
	}
	return lastLevel;
}

void DirectFec::resetSelection()
{
	_samples.clear();
	_plan = {};
	_minRtt = _lowerAt = _raise = -1;
}

void DirectFec::sample(int64_t now, int64_t rtt, uint32_t count, uint32_t lost)
{
	if (count == 0 || rtt < 0 || lost > count || (!_samples.empty() && now - _samples.back().at > 250)) {
		_lowerAt = _raise = -1;
		if (!count || rtt < 0 || lost > count)
			return;
	}
	while (!_samples.empty() && now - _samples.front().at >= 10000)
		_samples.pop_front();
	_samples.push_back({now, rtt, count, lost});
	_minRtt = rtt;
	uint64_t fast = 0, slow = 0, fastLost = 0, slowLost = 0;
	for (const auto& s : _samples) {
		_minRtt = std::min(_minRtt, s.rtt);
		if (now - s.at < 5000) {
			slow += s.count;
			slowLost += s.lost;
		}
		if (now - s.at < 500) {
			fast += s.count;
			fastLost += s.lost;
		}
	}
	const int current = level(_plan);
	const int longLevel = slow >= 200 ? choose(_minRtt, slowLost, slow) : current;
	const int up = fast >= 200 ? choose(_minRtt, fastLost, fast) : longLevel;
	if (up > current) {
		_lowerAt = -1;
		if (_raise >= 0) {
			_plan = profiles[std::min(_raise, up)];
			_raise = -1;
		}
		else
			_raise = up;
		return;
	}
	_raise = -1;
	if (longLevel >= current || choose(_minRtt, fastLost, fast) >= current) {
		_lowerAt = -1;
		return;
	}
	if (_lowerAt < 0)
		_lowerAt = now;
	if (now - _lowerAt >= 5000) {
		int next = current - 1;
		while (next > 0 && limits[next][column(_minRtt)] < 0)
			--next;
		_plan = profiles[next];
		_lowerAt = now;
	}
}
}	// namespace fart
