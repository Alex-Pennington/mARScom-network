// True when text holds something shaped like a radio frequency. Used to keep
// frequencies out of anything the appliance shows or sends. It stands alone
// so the ALE side (pna_ale) and the messaging core (compose.h) share one copy.
#pragma once

#include <string>

namespace pna {

bool looks_like_frequency(const std::string& s);

}  // namespace pna
