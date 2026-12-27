// SPDX-License-Identifier: Apache-2.0
// Adapted for FART from Space. See NOTICE.
#include "fart/Transport.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

using namespace fart;
using Bytes = Transport::Bytes;

static void check(bool ok, const char* what)
{
	if (! ok) {
		std::fprintf(stderr, "FAIL: %s\n", what);
		std::exit(1);
	}
}
static Bytes tcpFrame(uint16_t port, std::size_t size = 1360)
{
	Bytes frame(size);
	auto* ip = frame.data();
	ip[0] = 0x45;
	ip[9] = 6;
	putU16(ip + 2, static_cast<uint16_t>(size));
	putU16(ip + 20, port);
	ip[32] = 0x50;
	return frame;
}
static void testRecoveryTimers()
{
	Transport tx, rx;
	const Bytes frame = tcpFrame(1);
	auto receive = [](Transport& side, const Bytes& body, int64_t now) { return side.receive(body.data(), body.size(), now, 40); };
	Transport::Output packets;
	tx.enqueue(frame.data(), frame.size(), 0, packets);
	tx.enqueue(frame.data(), frame.size(), 1, packets);
	check(packets.send.size() == 2, "small burst does not queue");
	if (packets.send.size() != 2)
		return;
	const Bytes& first = packets.send[0];
	const Bytes& second = packets.send[1];
	check(receive(rx, second, 20).deliver.empty(), "later packet waits");
	check(rx.deadline() == 21, "fast NACK is the first deadline");
	check(rx.tick(20, 40).send.empty() && rx.tick(21, 40).send.size() == 1, "fast NACK after reorder tolerance");
	check(rx.tick(75, 40).deliver.empty(), "keep waiting when first NACK is lost");
	rx.tick(120, 40);	// periodic feedback
	auto retry = rx.tick(121, 40);
	check(retry.send.size() == 1, "periodic retry for unresolved gap");
	if (retry.send.empty())
		return;
	auto repair = receive(tx, retry.send[0], 141);
	check(repair.send.size() == 1 && receive(tx, retry.send[0], 142).send.empty(), "suppress repeated repair within one RTT");
	if (repair.send.empty())
		return;
	check(receive(rx, repair.send[0], 161).deliver == std::vector<Bytes>{frame, frame}, "second NACK repairs the gap before release");
	auto stats = rx.tick(220, 40);
	check(stats.send.size() == 1 && stats.send[0].size() == 39 && getU32(stats.send[0].data() + 14) == 2 && getU32(stats.send[0].data() + 18) == 1, "repairs do not hide raw loss in the report");
	check(receive(rx, first, 221).deliver.empty(), "late original after repair suppressed");
	check(receive(tx, retry.send[0], 261).send.empty(), "expired cached symbol not resent");
}

static void testSharedRecovery()
{
	Transport sender, receiver;
	Transport::Output batch;
	for (int i = 1; i <= 4; ++i) {
		auto frame = tcpFrame(i, 200 + i);
		sender.enqueue(frame.data(), frame.size(), i, batch);
	}
	check(batch.send.size() == 4 && batch.send[0][1] == 5, "even sparse flows enter the shared coding window immediately");
	auto ingest = [&](const Bytes& p) { return receiver.receive(p.data(), p.size(), 22, 40).deliver; };
	for (std::size_t i = 1; i < batch.send.size(); ++i)
		check(ingest(batch.send[i]).size() == 1, "loss in one flow does not block other flows");
	auto parity = sender.tick(21, 40);
	check(parity.send.size() == 2 && parity.send[0][7] == 2, "one parity packet per two-original lane on timeout");
	if (! parity.send.empty())
		check(ingest(parity.send.front()) == std::vector<Bytes>{ tcpFrame(1, 201) }, "cross-flow short group repairs first frame without ACK feedback");
	sender.tick(35000, 40);
	check(sender.deadline() == INT64_MAX, "no persistent polling after idle expiry");

	const auto frame = tcpFrame(7);
	Transport narrow;
	narrow.restart(false, 1378);
	Transport::Output arq;
	narrow.enqueue(frame.data(), frame.size(), 0, arq);
	check(arq.send.size() == 1 && arq.send.front()[1] == 1, "when parity would exceed MTU, keep ARQ");
	const struct { int64_t rtt, wait; } cases[] = {{4, 129}, {80, 205}, {200, 420}, {450, 650}};
	for (auto [rtt, wait] : cases) {
		Transport tx, rx;
		Transport::Output batch;
		tx.enqueue(frame.data(), frame.size(), 0, batch);
		tx.enqueue(frame.data(), frame.size(), 1, batch);
		const auto& late = batch.send.back();
		rx.receive(late.data(), late.size(), 10, rtt);
		const auto until = 10 + wait;
		check(rx.tick(until - 1, rtt).deliver.empty() && rx.tick(until, rtt).deliver.size() == 1, "reorder wait tracks measured RTT");
	}
}

static void testReorderAtCapacity()
{
	// About 40 ms of data at the ceiling can follow a single missing packet.
	Transport rx;
	auto packet = tcpFrame(42);
	packet.insert(packet.begin(), Transport::HEADER, 0);
	packet[0] = Transport::VERSION_ID;
	packet[1] = 1;
	auto send = [&](uint64_t seq, int64_t now) {
		putU64(packet.data() + 2, seq);
		putU64(packet.data() + 10, seq - 1);
		putU64(packet.data() + packet.size() - 8, seq);
		return rx.receive(packet.data(), packet.size(), now, 40);
	};
	for (unsigned i = 2; i <= 1700; ++i)
		check(send(i, i / 43).deliver.empty(), "one RTT of later packets stays ordered");
	packet[1] = 2;
	const auto repaired = send(1, 41);
	check(repaired.deliver.size() == 1700, "one repair releases the full queue");
	for (std::size_t i = 0; i < repaired.deliver.size(); ++i) {
		const auto& frame = repaired.deliver[i];
		check(getU64(frame.data() + frame.size() - 8) == i + 1, "ordered after the gap closes");
	}
	check(rx.deadline() == 100, "closing the gap cancels NACK and ordering timers");
}

static void testRecoveryDeliverySampling()
{
	Transport tx, rx;
	auto ackFrame = tcpFrame(1, 40);
	ackFrame[33] = 0x10;
	const auto bulk = tcpFrame(2, 1200);
	Transport::Output batch;
	for (int i = 0; i < 120; ++i)
		tx.enqueue(ackFrame.data(), ackFrame.size(), i, batch);
	for (const auto& p : batch.send)
		check(p[1] != 7 && p[1] != 9, "ACK-only traffic does not train the delivery model");
	batch = {};
	for (int i = 0; i < 10; ++i)
		tx.enqueue(bulk.data(), bulk.size(), 130 + i, batch);
	Bytes echo;
	for (const auto& p : batch.send) {
		const auto result = rx.receive(p.data(), p.size(), 160, 40);
		for (const auto& response : result.send)
			if (response[1] == 8)
				echo = response;
	}
	check(echo.size() == 26, "bulk transfer produces an outer delivery echo");
	if (echo.empty())
		return;
	auto probes = tx.receive(echo.data(), echo.size(), 180, 40);
	int padding = 0;
	for (int i = 0; i < 6; ++i) {
		for (const auto& p : probes.send)
			if (p[1] == 9)
				++padding;
		probes = tx.tick(181 + i, 40);
	}
	check(padding == 96, "one paced probe train for returning bulk traffic");
}

static void testFullRateRepair()
{
	Transport tx, rx;
	const auto first = tcpFrame(1, 1200), bulk = tcpFrame(2, 1200);
	uint64_t total = 0;
	Bytes nack, repair;
	bool reported = false;
	for (int ms = 0; ms <= 205; ++ms) {
		auto batch = tx.tick(ms, 40);
		if (! ms)
			tx.enqueue(first.data(), first.size(), ms, batch);
		for (auto queued = tx.pacerStats().queuedFrames; queued < 100; ++queued)
			check(tx.enqueue(bulk.data(), bulk.size(), ms, batch), "bulk input accepted");
		for (const auto& p : batch.send) {
			total += p.size() + 28;
			if (p[1] == 2)
				repair = p;   // Hold it until more than 8192 later originals have arrived.
			if (p[1] == 5 && getU64(p.data() + 2) > 1)
				rx.receive(p.data(), p.size(), ms, 40);   // Drop the first original and all parity.
		}
		for (const auto& p : rx.tick(ms, 40).send) {
			if (p[1] == 4 && ms >= 100)
				nack = p;   // Lose the initial fast NACK.
			if (p[1] == 3 && getU32(p.data() + 18) == 1)
				reported = true;
		}
		if (ms == 120 && ! nack.empty()) {
			check(tx.protectedFrames() > 4096, "retry arrives after the old cache would evict the packet");
			auto extra = tx.receive(nack.data(), nack.size(), ms, 40);
			check(extra.send.empty(), "repair waits behind the same exhausted outer budget");
		}
		check(total >= uint64_t(ms) * 62500 && total <= uint64_t(ms) * 62500 + 4341, "actual coded data, feedback and repairs share 500 Mbps");
	}
	check(tx.protectedFrames() > REPLAY_WINDOW && reported && ! repair.empty(), "periodic ARQ and raw loss report survive a full-rate transfer");
	if (! repair.empty())
		check(rx.receive(repair.data(), repair.size(), 206, 40).deliver == std::vector<Bytes>{ first }, "late repair inside the recovery window delivered");
}
static void testRawIP()
{
	Transport tx, rx;
	Transport::Output out;
	auto ip = tcpFrame(80, 40);
	ip[9] = 17;
	check(!tx.enqueue(ip.data(), ip.size(), 0, out), "UDP bypass");
	ip[9] = 6;
	ip[6] = 0x20;
	check(!Transport::isTcp(ip.data(), ip.size()), "fragment bypass");
	Bytes v6(60);
	v6[0] = 0x60;
	putU16(v6.data() + 4, 20);
	v6[6] = 6;
	v6[52] = 0x50;
	check(tx.enqueue(v6.data(), v6.size(), 0, out) && out.send.size() == 1, "raw IPv6 TCP");
	const auto& b = out.send.front();
	check(rx.receive(b.data(), b.size(), 1, 21).deliver == std::vector<Bytes>{v6}, "IPv6 round trip");
	check(!Transport::isTcp(v6.data(), 59) && !Transport::isTcp(nullptr, 60), "invalid input");
}

int main()
{
	testRawIP();
	testRecoveryTimers();
	testSharedRecovery();
	testReorderAtCapacity();
	testRecoveryDeliverySampling();
	testFullRateRepair();
}
