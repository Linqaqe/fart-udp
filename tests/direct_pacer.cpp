// SPDX-License-Identifier: Apache-2.0
// Adapted for FART from Space. See NOTICE.
#include "fart/DirectPacer.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

using namespace fart;
using Bytes = DirectPacer::Bytes;

static void check(bool ok, const char* what)
{
	if (! ok) {
		std::fprintf(stderr, "FAIL: %s\n", what);
		std::exit(1);
	}
}

static void pacing()
{
	DirectPacer p;
	std::string flow;
	Bytes packet;
	for (int i = 0; i < 4; ++i)
		p.enqueue("a", Bytes(1364), 0);
	for (int i = 0; i < 3; ++i) {
		check(p.next(0, flow, packet) && flow == "a", "three-packet initial burst");
		p.charge(1416);
	}
	p.extra({ 2, 3 });
	check(p.stats().queuedFrames == 1 && p.stats().extraPackets == 1 && p.stats().peakQueuedFrames == 4, "originals and extras counted separately");
	check(! p.next(0, flow, packet) && p.deadline() == 1, "all packet types share the pacing budget");
	check(p.next(1, flow, packet) && flow.empty(), "send queued control after refill");
	p.charge(128);
	check(p.next(1, flow, packet) && flow == "a", "resume data");
	p.charge(1416);
	check(p.deadline() == INT64_MAX, "no wakeup for empty queue");
	const auto s = p.stats();
	check(! s.queuedFrames && ! s.extraPackets && s.totalQueueDelayMs == 1 && s.maxQueueDelayMs == 1 && s.lastQueueDelayMs == 1,
		  "delay measured for transmitted originals only");
}

static void bounds()
{
	DirectPacer p;
	std::string flow;
	Bytes packet;
	auto send = [&](int64_t now) {
		check(p.next(now, flow, packet), "expected queued packet");
		p.charge(packet.size() + 46);
		return packet[0];
	};
	for (uint8_t i = 0; i < 16; ++i)
		p.enqueue("bulk", Bytes(1364, i), 0);
	check(send(7) == 0 && send(10) == 1 && send(110) == 2 && send(280) == 3, "delay alone never discards an original");
	p.feedback(280, 100, 30, 12, 100);
	const auto stats = p.stats();
	check(stats.rateMbps == 500 && stats.receivedMbps == 12 && stats.rawLossPct == 30 && stats.rttMs == 100, "feedback is observational");
	check(stats.busy && stats.backlogMs == 280 && stats.maxQueueDelayMs == 280 && ! stats.codelDrops, "queue telemetry without CoDel");
	for (int i = 0; i < 4200; ++i)
		p.enqueue("bulk", Bytes(1364), 300);
	p.enqueue("small", Bytes(64, 42), 300);
	check(p.stats().peakQueuedFrames == 4096 && p.stats().overflowDrops == 117, "bounded queue");
	check(send(300) == 42 && send(300) == 4, "new stream survives overflow and oldest bulk packet is retained");
	p.extra({ 1 });
	check(p.drain().size() == 4094 && p.deadline() == INT64_MAX, "original-only drain");
}

static void fairness()
{
	DirectPacer p;
	for (int i = 0; i < 400; ++i) {
		p.enqueue("a", Bytes(1250, static_cast<uint8_t>(i)), 0);
		p.enqueue("b", Bytes(190, static_cast<uint8_t>(i)), 0);
	}
	int bytes[2] = {}, count[2] = {};
	for (int i = 0; i < 300; ++i) {
		std::string flow;
		Bytes packet;
		check(p.next(p.deadline(), flow, packet), "no early or idle wakeups");
		const int index = flow == "a" ? 0 : 1;
		check(packet[0] == count[index]++, "FIFO within each flow");
		bytes[index] += static_cast<int>(packet.size()) + 46;
		p.charge(packet.size() + 46);
	}
	check(std::abs(bytes[0] - bytes[1]) < 2 * 1427, "deficit round robin shares bytes");

	DirectPacer busy;
	for (int i = 0; i < 20; ++i)
		busy.enqueue("bulk", Bytes(1364), 0);
	int bulk = 0;
	for (int i = 0; i < 40; ++i) {
		if (i >= 3)
			busy.enqueue("echo", Bytes(60), i);
		std::string flow;
		Bytes packet;
		check(busy.next(i, flow, packet), "busy path");
		busy.charge(packet.size() + 46);
		if (flow == "bulk")
			++bulk;
	}
	check(bulk > 3, "repeated fresh arrivals cannot starve an old flow");
}

static void sustainedBudget()
{
	DirectPacer p;
	Bytes packet;
	std::string flow;
	int64_t charged = 0;
	for (int ms = 0; ms <= 1000; ++ms) {
		while (p.stats().queuedFrames < 120)
			p.enqueue("a", Bytes(1364), ms);
		p.extra(Bytes(1392));
		while (p.next(ms, flow, packet)) {
			const auto bytes = packet.size() + (flow.empty() ? 28 : 52);
			charged += bytes;
			p.charge(bytes);
		}
		check(charged <= 62500LL * ms + 4341 && charged >= 62500LL * ms, "500 Mbps including extras, even with feedback missing");
		check(p.deadline() == ms + 1, "full-rate pacing deadline");
	}
	check(p.stats().rateMbps == 500 && ! p.stats().overflowDrops, "no fallback to a lower rate");
	int burst = 0;
	while (p.next(5000, flow, packet)) {
		p.charge(1416);
		burst += 1416;
	}
	check(burst <= 93750 && burst >= 90000, "idle credit capped at 1.5 ms");
}

int main()
{
	DirectPacer bbr;
	for (int i = 1; i <= 8; ++i) {
		bbr.enqueue("bulk", Bytes(1280), i * 40);
		bbr.charge(1000000);
		bbr.mark(i * 40);
		bbr.echo(i * 40 + 36, i * 40, i * 40 + 18, i * 1000000);
	}
	check(bbr.stats().rateMbps == 200, "delivery model reaches cruise");
	check(bbr.stats().windowBytes == 2250000, "2.5 BDP at 200 Mbps and 36 ms");
	{
		auto busy = bbr;
		busy.mark(11000);
		busy.echo(11050, 11000, 11025, 8100000);
		check(busy.stats().windowBytes == 2250000, "expired minimum never shrinks a busy window");
	}
	bbr.mark(360);
	bbr.echo(420, 360, 402, 8500000);
	check(bbr.stats().rateMbps >= 180, "one spike cannot trigger drain");
	bbr.mark(365);
	bbr.echo(430, 365, 407, 8500100);
	check(bbr.stats().rateMbps >= 180, "two marks in one RTT are not two rounds");
	bbr.mark(400);
	bbr.echo(444, 400, 442, 9300000);
	check(bbr.stats().rateMbps == 190, "mild drain");
	bbr.mark(440);
	bbr.echo(500, 440, 482, 10100000);
	check(bbr.stats().rateMbps == 170, "moderate drain");
	bbr.mark(480);
	bbr.echo(545, 480, 522, 10350000);
	check(bbr.stats().rateMbps == 170, "one slow delivery interval does not collapse pacing");
	bbr.mark(520);
	bbr.echo(590, 520, 562, 10600000);
	check(bbr.stats().rateMbps == 45 && bbr.stats().deliveryMbps == 50, "sustained 200 to 50 Mbps drop");
	bbr.mark(560);
	bbr.echo(615, 560, 602, 10825000);
	check(bbr.stats().rateMbps == 45, "falling RTT avoids recursive cuts");
	bbr.mark(600);
	bbr.echo(655, 600, 642, 11050000);
	check(bbr.stats().rateMbps == 45, "flat RTT at own pacing limit cannot ratchet down");
	bbr.mark(640);
	bbr.echo(680, 640, 682, 11950000);
	check(bbr.stats().rateMbps == 200 && bbr.stats().pacingGain == 1, "recover on delivery and RTT trend");
	bbr.resetModel();
	check(bbr.stats().rateMbps == 500, "path restart clears delivery history");
	bbr.mark(10);
	bbr.echo(46, 10, 28, 0);
	bbr.charge(125000);
	bbr.mark(12);
	bbr.echo(51, 12, 33, 125000);
	bbr.mark(60);
	bbr.echo(96, 60, 78, 125100);
	check(bbr.stats().rateMbps == 200, "startup train and sparse ACKs");
	DirectPacer idle;
	idle.mark(10);
	idle.echo(46, 10, 28, 0);
	idle.charge(1000000);
	idle.mark(50);
	idle.echo(86, 50, 68, 1000000);
	idle.mark(11000);
	idle.echo(11050, 11000, 11025, 1000100);
	check(idle.stats().windowBytes == 3125000, "refresh expired minimum on an idle path");
	DirectPacer low;
	low.mark(1);
	low.charge(500000);
	low.mark(41);
	low.echo(36, 1, 18, 0);
	low.echo(76, 41, 58, 500000);
	check(low.stats().windowBytes == 2097152, "2 MiB floor at 100 Mbps and 35 ms");
	low.charge(2097152);
	low.enqueue("bulk", Bytes(1280), 79);
	low.mark(80);
	std::string key;
	Bytes bytes;
	check(!low.next(81, key, bytes), "window blocks at the floor");
	low.echo(115, 80, 97, 950000);
	check(low.next(115, key, bytes), "feedback opens window");
	pacing();
	bounds();
	fairness();
	sustainedBudget();
	return 0;
}
