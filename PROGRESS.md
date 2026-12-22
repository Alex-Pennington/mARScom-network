# Progress

## 2026-12-22 · network-4-sis-sender

Refs #4. Verification is incomplete: read "Not run" before merging.

**Changed**

- `src/modem.h`: `ModemDecode::sender`, the 5066 node a live indication came from ("0.0.1.2"), empty when none is named.
- `host/receive.inc`: `Core::sis_in` sets the sender from the indication's source address and adds `sender: 5066 node A.B.C.D, over SIS` to the decode row's events, one line per indication. Address 0 (unknown, a bare burst) records nothing. No automatic action reads the sender; live SIS keeps sole response authority.
- `tests/test_sis_sender.cpp`, `CMakeLists.txt`: the real link, `Core::sis_in` and store, with a stand-in for the rest of `Core`.
- `README.md`: the sender record.

**Verified**

- `ctest --test-dir build --output-on-failure`: exit 0, 4 of 4 pass (frame, network, read_cursor, sis_sender). The sis_sender test fails when the fix is removed.
- `network` fails 3 checks, with or without the change, when `tests/services/*.json` are group-writable (umask 0002). `chmod g-w tests/services/*.json` clears it.
- `prepare-suite.sh` on index candidates `cand/1222-a4` (fix) and `cand/1222-base` (Network main, Apps main): exit 0 for both.
- The suite harness compiled and linked `appliance-core` from the fix candidate, so `host/receive.inc` builds in the real `core.cpp`.

**Not run**

- No fix against base comparison exists. The run of `unit:5066`, `unit:controller-layers` and `unit:core-services` was stopped by order while the load guard held it. None finished on the fix tree and none started on the base tree.
- The core's C++ tests in `verification/integration.sh`, including `test_sis_controller`: queued, never started.
- T0: preflight refuses it without `~/phoenix_nest_mars`. T1: not allowed on Gangleri, a live station. Whole T1 and `t1:station-tables` also read both stations over ssh, which the harness plan does not show.

**Next**

- Run the three unit targets and `verification/integration.sh` on both candidates, on a host that is not a live station, before merge.
- A structured sender field in the API needs `Core::decode_in` in mARScom-apps to store `ModemDecode::sender`, a `Store` column (Network and Apps hold matching copies), the API to return it, and `docs/api.md` to describe it. Until then the sender is in the decode row's events.
- No issue is filed for these: the job's brief forbids issue changes. They are reported to the coordinator.
