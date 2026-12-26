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

## Controller reception and recovery

[Receiver audit #12](https://github.com/Alex-Pennington/mARScom/issues/12) reproduced six failed checks when scanner files and live indications met in the same core. Retries, delayed files and restarts can present identical bytes. A hash cannot tell a scanner retry from a genuine retransmission that needs another ACK.

| Input | Admission and effects |
|---|---|
| [Live SIS](host/receive.inc) | The socket supplies the service. An exact live copy can release a recovery. Finish processing ACKs and receipts in a burst before a peer hearing requeues unacknowledged traffic. Each genuine live repeat can receive its own frame or CP response. |
| [Capture listing](src/greybeard_modem.cpp) with SIS | Keep a missing message, decode and reception evidence. Hold replies, remote ACK or receipt settlement, peer retries, routing and BBS actions. Replaying the listing after live delivery cannot demote the message or reset the air-gap timer. |
| Standalone link | Keep its existing authority, including ACKs on a link without a configured receive service. |
| Historical work | Keep outside watched capture folders. Explicit archive/recording markers are refused. A legacy files-only listing without a marker cannot establish provenance. |

[Message matching](host/delivery.inc) uses the ID, direction, source, destination, precedence, stored body, state and service. A live indication can fill a missing service. It cannot reassign a named service. For identical addressed receipt text heard on two services, only the live service can match its own outbound traffic. A conflicting body cannot authorize the saved row. The application [store](src/store.cpp) persists `scanner_only` at insert and commits its release with the event that wakes the [BBS](host/forwarding.inc). The BBS checks eligibility before its durable claim, so restart and event replay cannot turn a recovery into a command. Old rows retain their prior eligibility because a decode digest cannot establish origin.

A live indication's source node goes into the decode record (`ModemDecode::sender`) and a `sender: 5066 node A.B.C.D, over SIS` line in the decode row's events, one per indication. Source address 0 names no node, so a bare burst records none. The node is provenance only: it is not a call, and no automatic action reads it. [test_sis_sender](tests/test_sis_sender.cpp) checks this with the real link, `Core::sis_in` and store.

The [Link server](https://github.com/Alex-Pennington/mARScom-link) and [Station](https://github.com/Alex-Pennington/mARScom-station/pull/45) handle radio-to-SIS admission. The supported A.2.2.21 modes use 13 bytes in a 65535-byte primitive. The resulting 65522-byte limit is an encoding boundary. Legacy servers still restrict indications to 2048 bytes. No partial indication is substituted.

### STANAG 5066 boundary

These are the public v1.2 annexes used by the SIS adapter.

* [A.2.1.3(4–7)](http://www.n2ckh.com/MARS_ALE_FORUM/S5066AnnexA_v1_2.pdf#page=7) sets 2048 bytes for a general-purpose request MTU. Radio U_PDUs must “be delivered to clients regardless of size”. [A.2.1.9(1,3)](http://www.n2ckh.com/MARS_ALE_FORUM/S5066AnnexA_v1_2.pdf#page=13) uses `S_UNIDATA_INDICATION` “to deliver a received U_PDU to the client” on the destination SAP. See also [A.3.2.4(23)](http://www.n2ckh.com/MARS_ALE_FORUM/S5066AnnexA_v1_2.pdf#page=72). [A.2.1.7(2)](http://www.n2ckh.com/MARS_ALE_FORUM/S5066AnnexA_v1_2.pdf#page=10) specifies request confirmation “only if the client has requested Data Delivery Confirmation”.
* [B.2(4)](http://www.n2ckh.com/MARS_ALE_FORUM/S5066AnnexB_v1_2.pdf#page=2) and [B.3, Protocol for Exchanging Data C_PDUs (2)](http://www.n2ckh.com/MARS_ALE_FORUM/S5066AnnexB_v1_2.pdf#page=17) assign validity checks and removal of the C_PCI to CAS, which must “deliver the enveloped S_PDU” to SIS.
* [C.4.1(9,14)](http://www.n2ckh.com/MARS_ALE_FORUM/S5066AnnexC_v1_2.pdf#page=43) uses sequence and boundary fields for ARQ reassembly. [C.4.2(9,10)](http://www.n2ckh.com/MARS_ALE_FORUM/S5066AnnexC_v1_2.pdf#page=45) uses the non-ARQ C_PDU ID, offsets and sizes, requiring intact segments for error-free delivery. [C.6.2(l,n)](http://www.n2ckh.com/MARS_ALE_FORUM/S5066AnnexC_v1_2.pdf#page=70) handles retransmitted copies and says D_PDUs with TX FSN outside the 128-frame maximum window shall “not be accepted or acknowledged”. [C.3.4(5–7)](http://www.n2ckh.com/MARS_ALE_FORUM/S5066AnnexC_v1_2.pdf#page=20) relates selective ACKs to sequence numbers and segment CRC, with a DROP exception.

No cited clause creates another SIS delivery from a scanner listing or specifies application PNA1, CP, BBS or QSL behavior. Live-only authority is the mARScom engineering decision. The controller's bare-burst indication is a local convention. Link acknowledgements remain with the node.

### Regression coverage

Build with the matching [Apps template](https://github.com/Alex-Pennington/mARScom-apps/pull/14) and Contracts. [Controller tests](tests/test_sis_controller.cpp) exercise delivery order, fallback/retry behavior alongside [listing tests](tests/test_greybeard.cpp), restart, machine and QSL effects, contested service or body, held text, damaged copies and true live repeats. [Standalone tests](tests/test_network.cpp) force a release-event failure and verify rollback through a second SQLite connection. The original scanner-only machine bypass made one SAP 14 request for each of ACP 127, bare VER and framed VER. Each recovery must now generate zero, followed by a single automatic BBS action after an eligible live indication.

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

## Checks on a pull request

Every pull request and push to main starts the `suite` workflow. It assembles the suite from the index pins with your commit in place of this repository's pin, and runs what `tools/harness.py select` picks for the changed paths. Network changes always run the contracts gate, the core ctest, the core-services and 5066 units and the browser pair run. A check that fails runs again on the base commit: only a failure the base does not have turns the run red, and the others are listed by name as KNOWN. A change that needs a second repository names it in the pull request body, for example `Suite-With: mARScom-contracts@pull/12`. To run one part by hand, see [Pull requests in the harness guide](https://github.com/Alex-Pennington/mARScom-station/blob/main/docs/harness.md#pull-requests).
