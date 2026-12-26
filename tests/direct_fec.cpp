// SPDX-License-Identifier: Apache-2.0
// Adapted for FART from Space. See NOTICE.
#include "fart/DirectFec.hpp"
#include "fart/Protocol.hpp"

#include <algorithm>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>

using namespace fart;
using Bytes = DirectFec::Bytes;
using Packets = std::vector<Bytes>;

static Bytes data(unsigned seq)
{
	Bytes p(seq == 1 ? 1382 : 62 + 17 * (seq % 71));
	p[0] = 2;
	p[1] = 1;
	putU64(p.data() + 2, seq);
	putU64(p.data() + 10, seq - 1);
	for (std::size_t i = 18; i < p.size(); ++i)
		p[i] = static_cast<uint8_t>(seq * i + 31);
	return p;
}

static Packets batch(DirectFec::Plan plan)
{
	DirectFec tx;
	Packets out, parity;
	for (unsigned i = 0; i < unsigned(plan.k * plan.d); ++i) {
		out.push_back(data(i + 1));
		tx.encode(out.back(), plan, 0, parity);
		assert(out.back()[1] == 5 && out.back().size() <= 1388);
	}
	assert(tx.deadline() == INT64_MAX && parity.size() == unsigned(plan.r * plan.d));
	assert(parity.front().size() == 1392);
	for (std::size_t i = 0; i < parity.size(); ++i)
		assert(parity[i][6] == i % plan.d && parity[i][9] == i / plan.d);
	out.insert(out.end(), parity.begin(), parity.end());
	return out;
}

static void erasures()
{
	const auto packets = batch({ 4, 2, 1 });
	for (unsigned a = 0; a < 5; ++a) {
		for (unsigned b = a + 1; b < 6; ++b) {
			DirectFec rx;
			Packets recovered, expected;
			for (unsigned i = 6; i--;) {
				if (i == a || i == b)
					continue;
				rx.receive(packets[i], 0, recovered);
				rx.receive(packets[i], 0, recovered);
			}
			for (auto i : { a, b })
				if (i < 4)
					expected.push_back(data(i + 1));
			assert(recovered == expected);
			assert(rx.deadline() == 220);
			rx.flush(220, recovered);
			assert(rx.deadline() == INT64_MAX);
		}
	}
	// Four lanes each lose the first sixteen originals to a single 64-packet burst.
	const auto large = batch({ 32, 16, 4 });
	DirectFec rx;
	Packets recovered;
	for (std::size_t i = 64; i < large.size(); ++i)
		rx.receive(large[i], 0, recovered);
	std::sort(recovered.begin(), recovered.end());
	assert(recovered.size() == 64);
	for (unsigned i = 0; i < 64; ++i)
		assert(recovered[i] == data(i + 1));
}

static void timeout()
{
	DirectFec tx, rx;
	Packets parity, recovered;
	for (unsigned i = 0; i < 9; ++i) {
		auto p = data(i + 1);
		tx.encode(p, i ? DirectFec::Plan { 4, 0, 1 } : DirectFec::Plan { 12, 2, 2 }, 80 + i, parity);
		assert(p[1] == 5);
		if (i > 1)
			rx.receive(p, 100, recovered);
	}
	assert(tx.deadline() == 100);
	tx.flush(99, parity);
	assert(parity.empty());
	tx.flush(100, parity);
	assert(parity.size() == 2 && parity[0][7] == 5 && parity[1][7] == 4);
	for (const auto& p : parity)
		rx.receive(p, 110, recovered);
	assert(recovered == Packets({ data(1), data(2) }));
	auto p = data(10);
	tx.encode(p, { 4, 0, 1 }, 120, parity);
	assert(p == data(10) && tx.deadline() == INT64_MAX);
	tx.encode(p, { 4, 1, 1 }, 130, parity);
	tx.flush(150, parity);
	assert(parity.size() == 2);
}

static void malformed()
{
	const auto packets = batch({ 4, 2, 1 });
	DirectFec rx;
	Packets out;
	for (auto i : { 0, 1, 6, 7, 8, 9 }) {
		auto bad = packets[4];
		bad[i] = 255;
		rx.receive(bad, 0, out);
	}
	for (std::size_t n = 0; n < 28; ++n)
		rx.receive(Bytes(packets[4].begin(), packets[4].begin() + n), 0, out);
	auto bad = packets[0];
	bad.back() = 32;
	rx.receive(bad, 0, out);
	assert(rx.deadline() == INT64_MAX && out.empty());
	rx.receive(packets[0], 1, out);
	rx.receive(packets[1], 1, out);
	auto small = packets[4];
	small.resize(99);
	rx.receive(small, 1, out);
	rx.receive(packets[5], 1, out);
	assert(out.empty());
	rx.receive(packets[4], 1, out);
	assert(out == Packets({ data(3), data(4) }));
}

static void selection()
{
	assert(DirectFec::choose(36, 1, 10000) == 0);
	assert(DirectFec::choose(37, 1, 10000) == 1);
	assert(DirectFec::choose(50, 16, 1000) == 4);
	assert(DirectFec::choose(100, 1, 100) == 3);
	assert(DirectFec::choose(101, 3, 100) == 5);
	DirectFec rx;
	auto current = [&] { return DirectFec::level(rx.plan()); };
	assert(current() == 3);
	rx.sample(0, 36, 10, 5);
	rx.sample(100, 36, 10, 5);
	assert(current() == 3);
	rx.sample(1000, 36, 1000, 60);
	assert(current() == 3);
	rx.sample(1100, 36, 1000, 60);
	assert(current() == 6);
	for (int i = 1200; i <= 6100; i += 100)
		rx.sample(i, 36, 1000, 0);
	assert(current() == 6);
	rx.sample(6200, 36, 1000, 0);
	assert(current() == 4);
	rx.sample(30000, 150, 1000, 0);
	assert(current() == 4 && rx.selectionRtt() == 150);
	rx.resetSelection();
	assert(current() == 3 && rx.selectionRtt() < 0);
}

int main()
{
	erasures();
	timeout();
	malformed();
	selection();
}
