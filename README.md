# mARScom Network

L3 network control and L4 message delivery for the [mARScom appliance](https://github.com/Alex-Pennington/mARScom). The network selects a service and next hop, schedules queued traffic, and reconciles what the link and the receiving station report.

## Build and test

On Linux with a C++17 compiler, CMake 3.20+, threads and SQLite development files, run from this checkout.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
ctest --test-dir build --output-on-failure
```

Link the CMake target `network` to inherit the public include directory and standalone definitions. [test_network.cpp](tests/test_network.cpp) shows how to provide address-book and channel lookups to `resolve_route`, query the queue at a specific time, recover interrupted sends and reassemble SIS pieces. [test_frame.cpp](tests/test_frame.cpp) exercises framing.

For the assembled appliance, use the [Phase 9 verifier](https://github.com/Alex-Pennington/mARScom/blob/main/verify-phase9.sh) with a fresh destination. Set `PHASE9_FULL=1` to rebuild and run the live checks.

Only the zero-airtime practice pair enables `CoreConfig::instant_loopback`. Queue changes and pending ACKs wake the existing scheduler. It still checks precedence, radio silence and turnaround gaps. Timed work retains a 100 ms idle check. Controller and rate-limited links retain their original cadence.

## Ownership and test map

| Question | Implementation | Checks |
|---|---|---|
| Can this destination use the selected service, route and channel? | [Router](src/route.cpp), service tables, channels, [admission](host/admission.inc) | network, import, no_service_names, services_s2, channels_record, send_payload_mode |
| Who is on the net and which hop follows a refusal or missed ACK? | [Addresses](host/addresses.inc), [net control](host/nets.inc), [forwarding](host/forwarding.inc) | ops, sched, route_next, bbs, bbs_worlds |
| What can leave the queue now? | [SQLite queue](src/store.cpp), [dispatch](host/dispatch.inc), [EMCON](host/emcon.inc), [expiry](host/expiry.inc) | network, core, cp_link, badday, link, greybeard |
| What did the controller or far station confirm? | [SIS clients](src/s5066_client.cpp), [codec](src/s5066.cpp), [controller outcomes](host/controller.inc) | s5066, sis_controller, gale_key, tuner |
| Should we retry, suppress a duplicate or record a receipt? | [Delivery](host/delivery.inc), [receive](host/receive.inc), [receipts](host/receipt.inc), [parts](src/parts.cpp) | parts, rx_service_link, qsl_any, receipt_address, receipt_back |

The standalone library includes the adapters and persistent queue. The dispatch loop, application commands, forwarding and receipt matching still need the Phoenix host. [Assembly](verification/assemble.py) places the [child sources and test fixtures](verification/files.txt) and [14 sections of shared files](host/regions.json) into a remote-free, pinned host. Line ranges refer to the original Phase 4 tree, inclusive and one-based. The verifier checks the input tree before replacement, processes ranges in reverse order and checks the final tree in the index. This keeps existing class declarations and the Phase 2 include registry intact. Edit the child sources here and review both pins on a rebase.

The compatibility Store still contains application persistence. A single host owns the database and its state transitions. Keep that owner until Apps supplies the transactional storage interface. Do not run an independent network writer against the same station database.

## Delivery semantics

* Direct TCP SIS normally binds SAP 3. A node confirmation alone leaves the message awaiting the far engine's frame ACK where required.
* The station controller uses per-service Unix sockets, SAP 13 for operator traffic and 14 for automatic traffic. A local keying result and an ARQ delivery confirmation have different meanings. Unanswered requests go through status reconciliation and late-answer matching before an operator can safely decide on a resend.
* Modem failure uses the configured attempt limit and doubling delay. Missing frame ACKs use a separate retry budget. A send requiring operator approval must not automatically issue itself another approval. A QSL is a separate receipt.
* The station retains authorization and physical transmit control. Link owns the 5066 server, ARQ and ALE. The network clients never acquire a second radio authority.

## Evidence and provenance

[Replay code](verification/replay.py) uses the pinned audit runner. It compares trial order, outcomes, payload sizes and seeded loss/retransmission counts, validates observation schemas and recomputes medians and p95 where sample counts permit. [First run](verification/concurrent/comparison.csv) overlapped test compilation. [Repeat](verification/results/comparison.csv) followed the test suite. Both directories retain the binary digests and raw observations. These are local simulator results.

Source and fixtures derive from [Phoenix f1e2d40](https://github.com/Alex-Pennington/phoenix_nest_mars/tree/f1e2d4024907cf46389875acc77d6846b5e70cc2/src/appliance-core) under [GPLv3](LICENSE). Source and test names mirror the appliance tree. The standalone service samples come from tests/fixtures/services. The route adapter preserves the Ops entry point and adds callback lookups for independent builds. Three imported tests, test_import, test_badday and test_services_s2, explicitly include the algorithm header. The build, test_network, region map and verification tools are specific to this extraction.
