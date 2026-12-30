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

## 2026-12-30: emcon-held-c9, a confirmation from before EMCON never keys (#26)

**Changed**

- `GaleKey::drop_for_emcon` drops every held confirmation that can lead to a transmission: message, standing permission, ALE call, and the steps `bench`, `first_on_air` and `ale_answer`. A later yes is refused: "EMCON was switched on after this question; ask again".
- A question that is still being prepared when EMCON is ordered is not held. A confirmed request that is going out holds off the release of EMCON.
- `Core::emcon_on` and the start call the drop. The same branch name in mARScom-apps carries the API paths.

**Verified** (Munin, candidate 8 tree with both branches in place of its pins, `/scratch/marscom-c5/emcon-held-c9`)

- `ctest --test-dir core-build -j 4 --output-on-failure`: 82 of 82 passed, exit 0.
- `ctest -R "^(test_gale_key|test_steps|test_ale_call|test_ale_only)$" --repeat until-fail:5`: passed, exit 0.
- `python3 -I tests/test_setup_never_keys.py -v Practice` (mARScom-station test file of branch `fix/no-key-c9`): 7 of 7 passed.
- Candidate 8 sources with the new tests: `test_gale_key`, `test_sis_controller`, `test_steps`, `test_ale_call`, `test_ale_only` and the named station test fail.

**Next** (no issue is filed: the brief forbids issue changes; reported to the coordinator)

- A burst or ALE call that the controller already has is not recalled by EMCON.
- `roundtrip_start` and retransmit take `confirm=Y` with no question held in the core.
- An ALE host with no message core does not revoke standing permissions on EMCON.
- gale-web can list the new refusal text with its lost-question texts.


## 2026-12-30: a database lock loses nothing (#27), worker `store-lock-c9`

- Changed, here and in mARScom-apps branch `fix/store-lock-c9`, on top of `fix/emcon-held-c9`:
  - EMCON on sends gale-key its revoke without a wait for the database, also on a repeated order.
  - A capture counts as taken only once the store has it.
  - No thread waits for another connection's lock while it holds the core's lock. Received and sent
    traffic waits until the core stops. An operator's command gives up after 3 s with nothing done.
    A key order and the loop try once. Log lines are kept and written later.
  - `station_health` names traffic that waits, and a failed write, under `health.problems`.
  - A release of EMCON that the store does not take leaves the station in EMCON.
  - A capture listing with a payload the store does not take is tried again, from 5 s doubled to
    10 min, has one health line, and sends no ACK again. A restart tries it at once.
  - One lock order: the core's lock, the station book's lock, the store's write lock. A turn
    takes all three or none. Before, a turn that held the write lock read the book, a book write
    that held the book's lock waited for the write lock, and the write was refused after 2 s.
    What a turn defers (book entries, clear bytes) runs with no core lock held.
  - A received piece that completes nothing takes the core's lock only, no transaction. A link
    that gives bytes in pieces made about 4 million transactions in one `test_parts` run, and
    the rally drain took 28 s where candidate 8 takes 16 s.
- Verified on Munin: candidate 8 assembled with these branches, `ctest --test-dir core-build -j 4`,
  83 of 83 passed.
- Not covered:
  - A commit on a disk that stands still is still made under the core's lock.
  - A live burst that still waits when the core stops is lost.
  - Loose text held for its quiet time is in memory only.
  - A command of several writes can end part done, as before.
  - gale-term waits 1 s for a reply, less than the 3 s of an operator's command.
- Next: merge `fix/emcon-held-c9` first or with this branch. No issue filed.

## 2026-12-30

Session `slow-tests-c9`, a worker of `tyr-marscom-orchestrator-1228-1336`.

**What changed.** The core's tests pass on a slow computer. In `tests/`, every wait has a long
upper limit (300 s, `test_parts` 600 s) and still ends as soon as the event happens.
`test_gale_key` holds a fake key result until the checks of the handed-down state are done, and
waits for the crossing refusal of the ACK it tests. `test_sis_controller` waits for the trace of
a transient state and for the count that follows a send, and its restart sections do not let the
test's short SIS limits run out. In `mARScom-apps`, on a branch of the same name,
`test_emcon` takes two free ports and fails a check, not the process, on a reply without a count;
`appliance/src/main.cpp` `log_line` uses `gmtime_r`.

**Verified** on Munin in an isolated user unit, Release build of the candidate 8 pins with the two
branches. Slowness: `CPUQuota=30%` (10% for `test_gale_key`), or `SLOW_MS=200` through an
`LD_PRELOAD` delay of `fsync` and `fdatasync`.

- `ctest --output-on-failure`, normal speed: 82 of 82, 459 s.
- The same under `CPUQuota=30%`: 82 of 82, 1257 s.
- Both full runs precede the last two commits of `tests/test_sis_controller.cpp`. That test on the
  final tree: normal speed, pass; `CPUQuota=30%`, pass; `SLOW_MS=200`, 5 of 5.
- Old code fails and new code passes, five runs each: `test_parts`, `test_gale_key`,
  `test_rx_service_link`, `test_sis_controller`.

**What is next.**

- mARScom-network #27: a database lock longer than 2 s loses data. `test_core` fails under an
  `fsync` spike of 4.6 s on every seventh call for this reason only, and stays as it is.
- `std::gmtime` in `src/greybeard_modem.cpp` and `std::strerror` in several files of the core
  return shared buffers. Not changed, not filed: the coordinator has the list.

## 2026-12-30: a database lock loses nothing (#27), worker `store-lock-c9`

- Changed, here and in mARScom-apps branch `fix/store-lock-c9`, on top of `fix/emcon-held-c9`:
  - EMCON on sends gale-key its revoke without a wait for the database, also on a repeated order.
  - A capture counts as taken only once the store has it.
  - No thread waits for another connection's lock while it holds the core's lock. Received and sent
    traffic waits until the core stops. An operator's command gives up after 3 s with nothing done.
    A key order and the loop try once. Log lines are kept and written later.
  - `station_health` names traffic that waits, and a failed write, under `health.problems`.
  - A release of EMCON that the store does not take leaves the station in EMCON.
  - A capture listing with a payload the store does not take is tried again, from 5 s doubled to
    10 min, has one health line, and sends no ACK again. A restart tries it at once.
  - One lock order: the core's lock, the station book's lock, the store's write lock. A turn
    takes all three or none. Before, a turn that held the write lock read the book, a book write
    that held the book's lock waited for the write lock, and the write was refused after 2 s.
    What a turn defers (book entries, clear bytes) runs with no core lock held.
- Verified on Munin: candidate 8 assembled with these branches, `ctest --test-dir core-build -j 4`,
  83 of 83 passed.
- Not covered:
  - A commit on a disk that stands still is still made under the core's lock.
  - A live burst that still waits when the core stops is lost.
  - Loose text held for its quiet time is in memory only.
  - A command of several writes can end part done, as before.
  - gale-term waits 1 s for a reply, less than the 3 s of an operator's command.
- Next: merge `fix/emcon-held-c9` first or with this branch. No issue filed.

