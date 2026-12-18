// The channel plan's calls beside the station controller's channel table of
// record (docs/api.md, "The channel table of record"; Network management):
// channels_list, channels_get_full, channel_put, channel_remove and
// channels_reload. `plan` is the host whose plan is answered (the practice
// station's in training); `controller` is the station controller to ask (the
// real station's in training; nullptr for none). nullopt when `cmd` isn't one
// of them.
#pragma once

#include <map>
#include <optional>
#include <string>

namespace pna {

class AleHost;
class GaleKey;

std::optional<std::string> handle_channels(AleHost& plan, GaleKey* controller, const std::string& cmd,
                                           std::map<std::string, std::string>& req);

// Training's refusal of channels_reload: nothing is sent to the controller.
constexpr const char* kChannelsReloadTraining = "training: the station's channels are not reloaded in practice";

}  // namespace pna
