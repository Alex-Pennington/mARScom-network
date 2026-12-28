// The operator's y to the question a release of EMCON asks. Each core starts
// in EMCON, so a test that sends starts its core with start_released. There
// is no way past the question: this answers it as a screen does.
#pragma once

#include "../src/ale_host.h"

inline void release_emcon(pna::AleHost& host) {
    // Asked again when what waits changed between the question and the y.
    while (host.emcon()) host.release_emcon(host.emcon_ask().prepare_id, nullptr);
}

template <class C>
void start_released(C& core) {
    core.start();
    release_emcon(core);
}
