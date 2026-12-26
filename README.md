# FART

**Forward-error-correcting Adaptive Reliable Transport**

FART is an experimental C++17 library for carrying TCP/IP packets over an
authenticated datagram channel. It depends only on the C++ standard library.
It combines interleaved Reed–Solomon coding (L0–L6), fast NACK and periodic
repair, bounded per-flow ordering, deficit round robin and a BBR-style pacer
with a 500 Mbps ceiling. Recovery is best effort. TCP still handles residual loss.

## Build and test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

With CMake, use `add_subdirectory(FART)` and link `FART::fart`.
Include `<fart/Transport.hpp>`. See [the paired endpoint tests](tests/transport.cpp)
for packet exchange, loss recovery and timer handling.

## Integration

Use one `fart::Transport` per authenticated peer session, accessed serially.
Create a fresh object for a new session. Use monotonic milliseconds for all times
and nonnegative milliseconds for the path RTT.

1. Call `restart(outerIPv6, budget)` before sending. The budget is the available
   UDP payload after subtracting any caller framing and authentication, up to
   1399 bytes. Allow at least 258 bytes for control traffic. With the default
   budget use an inner MTU of 1364 for FEC. Packets up to 1381 can use ARQ.
2. Pass a raw IP packet (no link header) to `enqueue(data, size, now, out)`.
   Handle false in the caller. UDP, fragmented IPv4, IPv6 extension headers
   and oversized packets need a separate path. A true result consumes the input.
   Check `pacerStats().overflowDrops` for queue drops.
3. Call `receive(data, size, now, pathRtt)` only on authenticated FART payloads.
   Call `tick(now, pathRtt)` when `deadline()` is due. Recheck the absolute
   deadline after each call. INT64_MAX means no pending timer.
4. Process both lists in every output, including responses from receive and tick.
   Protect and send each `send` element as one datagram. Validate and inject
   each `deliver` element as a raw IP packet. Use fresh outputs for enqueue.

The caller supplies sockets, peer authentication, encryption, replay protection,
routing and packet admission. Do not expose the decoder directly to untrusted UDP.
Pacing counts outer IP/UDP and FART bytes, excluding caller-added overhead.
The raw IP format is incompatible with the original Space session framing.

## License

Apache-2.0. See [LICENSE](LICENSE) and [NOTICE](NOTICE) for provenance.
