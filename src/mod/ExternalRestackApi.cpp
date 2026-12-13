#include "PackPriorityMod.h"

#include <string>

// The result reports scheduling only; execution can still be refused by the
// client-thread safety checks after the configuration is refreshed.
extern "C" __declspec(dllexport) bool ppo_request_full_restack() noexcept {
    try {
        std::string message;
        return ppo::PackPriorityMod::getInstance().commandTrialFullRestack(message, false, true);
    } catch (...) {
        return false;
    }
}
