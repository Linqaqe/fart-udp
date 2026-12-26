# FART

**FART — We give a shit about packet loss.**

English · [简体中文](README.zh-CN.md)

*Forward-error-correcting Adaptive Reliable Transport*

FART is an experimental C++17 library for UDP tunnels. It helps **a single TCP connection sustain throughput on lossy links**. FART takes raw IP packets and handles loss recovery, retransmission and pacing. Your application handles UDP sockets, encryption and authentication.

On a simulated 200 Mbps link with 60 ms RTT and 1% random loss, a single TCP flow delivered 1.52 Mbps with direct encapsulation and **150.73 Mbps** with FART. For every 1 GB delivered to the application, the two endpoints sent about 1.37 GB in total, including headers, ACKs, parity and retries.

[Quick start](#quick-start) · [Performance](#single-flow-performance) · [Integration](#integration) · [FEC profiles](#adaptive-fec-profiles) · [MTU](#mtu-and-packet-sizes)

## How it works

- **Repair loss locally.** The receiver recommends a profile based on RTT and loss before recovery. It uses Reed–Solomon parity to reconstruct missing packets and requests any remaining gaps with a NACK.
- **Share parity, keep ordering per flow.** Packets from several connections can fill one coding group. A missing packet holds up only its own flow.
- **Share the send budget.** Deficit round robin schedules flows. A BBR-style pacer shares a 500 Mbps ceiling across originals, parity and retries.

## Quick start

FART depends only on the C++ standard library. With CMake 3.16+ and a C++17 compiler, run these commands from the repository root.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
cd build
ctest -C Release --output-on-failure
```

To use FART as a subdirectory, replace `my_app` with your existing CMake target.

```cmake
add_subdirectory(FART)
target_link_libraries(my_app PRIVATE FART::fart)
```

Include `<fart/Transport.hpp>`. The [paired endpoint tests](tests/transport.cpp) show how to exchange packets, recover gaps and drive timers.

## Single-flow performance

Tables show **TCP payload received over one connection in Mbps**. The simulated link carries 200 Mbps each way with a 1280-byte inner MTU. Column headings give independent random loss on forward datagrams. No loss was injected on the return path. TCP over UDP headers consume some of the link capacity.

**FART**

| RTT | 0% | 1% | 3% | 5% | 10% | 20% |
|---|---:|---:|---:|---:|---:|---:|
| 20 ms | 177.56 | 162.81 | 144.88 | 116.97 | 11.74† | 4.53† |
| 60 ms | 177.26 | 150.73 | 144.32 | 118.62 | 68.27† | 0.97† |
| 120 ms | 136.44 | 135.20 | 123.02 | 118.34 | 29.59† | 0.48† |
| 200 ms | 82.86 | 82.36 | 67.78† | 51.86† | 37.55† | 0.59† |

**Direct IP encapsulation** with the same TCP stack and no FART protection

| RTT | 0% | 1% | 3% | 5% | 10% | 20% |
|---|---:|---:|---:|---:|---:|---:|
| 20 ms | 181.00 | 4.01† | 1.87† | 1.53† | 0.82† | 0.19† |
| 60 ms | 181.02 | 1.52† | 0.80† | 0.54† | 0.27† | 0.14† |
| 120 ms | 134.99 | 0.84† | 0.38† | 0.24† | 0.15† | 0.08† |
| 200 ms | 82.52 | 0.55† | 0.28† | 0.14† | 0.09† | 0.07† |

Each cell is the median of three 30-second trials. We use the median of the last ten one-second samples for a stable trial and their arithmetic mean otherwise. **†** marks cells where at least one trial used the mean.

The L0–L9 results cover the 10% and 20% loss columns for FART and the 200 ms row in both tables. The remaining cells come from the L0–L6 baseline (`4cfcd6a`).

**Even L9 can struggle under heavy loss.** At 200 ms RTT, both the 15% and 20% loss tests reached L9. Throughput fell from 7.86 Mbps to 0.59 Mbps. At 20% loss, overhead reached 112.5%, or about 2.13 GB sent per GB delivered.

<details>
<summary>Test setup and stability rule</summary>

- Windows x64, user-space CUBIC/SACK. Each trial has one bulk flow and a separate 32-byte echo probe.
- Independent forward loss, no burst model, 50 ms FIFO threshold each way. The emulator advances at 1 ms intervals, counts 58 outer bytes per datagram and supplies a 30 ms RTT hint until feedback arrives.
- For a stable trial, the flow must stay connected during the last ten seconds. At least eight samples must fall within 20% of the median. The medians of the two five-second halves must differ by at most 15% of that median.
- Seeds 7, 19 and 37, up to eight independent trials in parallel. Host scheduling, short transfers and burst loss can change the results.

</details>

### What protection costs

FART trades traffic and CPU time for single-stream throughput under loss. Direct encapsulation usually costs less on clean links.

Each cell shows **extra traffic / CPU milliseconds per delivered MB**. We measure both over the last ten seconds and take the median of three trials.

| RTT | 0% | 1% | 3% | 5% | 10% | 20% |
|---|---:|---:|---:|---:|---:|---:|
| 20 ms | 17.7% / 8.2 | 25.6% / 11.2 | 37.8% / 10.8 | 63.4% / 14.4 | 81.0% / 34.6 | 96.6% / 79.9 |
| 60 ms | 17.3% / 9.6 | 37.0% / 11.6 | 38.1% / 12.1 | 63.1% / 14.8 | 75.8% / 18.5 | 109.2% / 294.1 |
| 120 ms | 16.4% / 10.6 | 36.9% / 12.9 | 61.8% / 13.2 | 63.0% / 15.0 | 80.5% / 28.4 | 114.7% / 427.0 |
| 200 ms | 15.7% / 9.8 | 36.4% / 12.6 | 62.4% / 16.4 | 68.3% / 16.4 | 82.9% / 20.3 | 112.5% / 298.5 |

- **Traffic** includes headers, ACKs, probes, parity and retries in both directions. At 30% overhead, delivering 1 GB of application data sends about 1.3 GB in total.
- **CPU** covers both endpoints and the emulator, excluding socket I/O and encryption.
- **Latency and memory** matter too. When a packet goes missing, the receiver buffers later packets from the same flow. A low ping can hide a stalled transfer.

### Public IPv4 UDP test

This earlier test connected a Windows host on China Unicom in Shaanxi (200 Mbps upload) to a Linux host on China Telecom in Jiangsu (30 Mbps upload). The table shows measured loss before recovery in each direction. We have tested L7–L9 only in local simulations.

| Single flow | Measured loss | Extra traffic | CPU ms/MB | Loaded echo P95 |
|---|---:|---:|---:|---:|
| Windows → Linux | 0.00% | 22.1% | 101.3 | 43.63 ms |
| Linux → Windows | 1.41% | 64.3% | 153.5 | 26.75 ms |

This separate test used direct IPv4 UDP with AES-GCM. Each row gives the medians of three 10-second samples. CPU includes network I/O and encryption on both hosts.

## Integration

Create one `fart::Transport` per authenticated peer session. Serialize calls and create a new instance for each new session. Use monotonic timestamps and nonnegative RTTs in milliseconds.

1. **Initialize.** Call `restart(outerIPv6, budget)`. Choose the budget from your [path MTU](#mtu-and-packet-sizes).
2. **Send.** Pass a raw IP packet without a link header to `enqueue(data, size, now, out)` with a fresh output object. Handle `false` separately for UDP, IPv4 fragments, IPv6 extension headers and oversized packets. Check `pacerStats().overflowDrops` for queue drops.
3. **Receive and drive timers.** Authenticate each datagram before calling `receive(data, size, now, pathRtt)`. Recheck `deadline()` after every call. Call `tick(now, pathRtt)` when due. `INT64_MAX` means no pending timer.
4. **Process both output lists** after enqueue, receive and tick. Protect and send each `send` element as one datagram. Validate each `deliver` element before injecting it as a raw IP packet.

**Never feed unauthenticated UDP traffic to the decoder.** The caller handles sockets, authentication, encryption, replay protection, routing and packet admission. TCP retains end-to-end reliability.

## Adaptive FEC profiles

Each receiver recommends a profile independently. Pick the column using the lowest RTT over the last 10 seconds. Read down to the first row whose limit covers the **loss rate before recovery**. Limits are inclusive. Skip rows marked —.

| Profile | RTT ≤ 36 ms | 36 < RTT ≤ 50 ms | 50 < RTT ≤ 100 ms | 100 < RTT ≤ 150 ms | 150 < RTT ≤ 200 ms |
|---|---:|---:|---:|---:|---:|
| L0 | 0.01% | 0.005% | 0% | 0% | 0% |
| L1 | 0.3% | 0.1% | 0.05% | 0.01% | 0.01% |
| L2 | 1.5% | 1.5% | 0.3% | 0.3% | 0.3% |
| L3 | 2% | — | 1% | 0.8% | 0.8% |
| L4 | 5% | 4% | 4% | 2% | 2% |
| L5 | — | — | — | 3% | 3% |
| L6 | 8% | 7.5% | 7% | 6% | 5% |
| L7 | 12% | 11% | 10% | 8.5% | 7.5% |
| L8 | 16% | 15% | 14% | 12% | 11% |
| L9 | 20% | 20% | 20% | 20% | 20% |

L7–L9 are experimental high-loss profiles. Paths above 200 ms use the last column. Above 20% loss, the matrix still recommends L9. The 20% threshold does not guarantee recovery.

At 200 ms RTT, the matrix recommends L7 at 7% loss, L8 at 10% and L9 above 11%. The sampling and switching rules below determine when the sender changes profiles.

<details>
<summary>Profile parameters and switching rules</summary>

K is the number of originals per group, R the number of parity packets and D the interleaving depth. R/K counts parity packets for a full group, excluding headers and retries.

| Profile | K | R | D | R/K |
|---|---:|---:|---:|---:|
| L0 | 32 | 0 | 1 | 0% |
| L1 | 32 | 1 | 3 | 3.125% |
| L2 | 32 | 2 | 2 | 6.25% |
| L3 | 32 | 3 | 2 | 9.375% |
| L4 | 30 | 5 | 2 | 16.67% |
| L5 | 30 | 7 | 2 | 23.33% |
| L6 | 32 | 12 | 2 | 37.5% |
| L7 | 32 | 13 | 2 | 40.625% |
| L8 | 32 | 14 | 2 | 43.75% |
| L9 | 32 | 16 | 2 | 50% |

- **Start** at L3. L0 disables parity and keeps retransmissions.
- **Step up** after two consecutive higher recommendations based on at least 200 originals in the last 500 ms. If that window has fewer than 200 originals, try the last 5 seconds with the same minimum. Use the lower of the two recommendations.
- **Step down** one available level after both the 500 ms and 5 s windows have recommended less protection for 5 seconds. The longer window needs at least 200 originals.

See [DirectFec.cpp](src/DirectFec.cpp).

</details>

## MTU and packet sizes

The tests use a **1280-byte inner IP MTU**. With 20-byte IPv4 and TCP headers, a full packet carries 1240 bytes of application data. The test adds 58 bytes for IPv4/UDP (28), a test ID (2) and AES-GCM (28).

| Encapsulation | Outer IPv4 size |
|---|---:|
| Direct including test overhead | 1338 B |
| FART uncoded original or repair | 1356 B |
| FART coded original | 1362 B |
| FART full-size parity | 1366 B |

Subtract outer IP/UDP headers and caller framing and authentication from the path MTU to get `budget`. IPv4/UDP uses 28 bytes and IPv6/UDP uses 48 without options or extensions. Allow at least 258 bytes for control traffic.

The default maximum budget is 1399 bytes. FEC supports inner packets up to 1364 bytes. Packets from 1365 to 1381 bytes get retransmission only. For smaller budgets the limits are `min(1364, budget - 28)` and `budget - 18`. The pacer excludes caller-added overhead.

## License

[MIT + No Capture (MITNC-1.1)](LICENSE) covers new original FART contributions by Lin Asama after `4cfcd6a`. This is a source-available license. Section 2 defines excluded parties and uses.

The baseline and upstream code retain their [Apache-2.0 license](LICENSE-APACHE-2.0). See [NOTICE](NOTICE) for scope and attribution.
