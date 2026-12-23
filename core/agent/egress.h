// core/agent/egress.h — network lockdown: while it is on, native code contacts this computer
// only. The native twin of services/net/egress.py, which documents what turns it on (the
// user's Offline setting, or an administrator's machine policy that users cannot undo).
#pragma once

#include <string>

namespace chudware {
namespace agent {

#ifdef __EMSCRIPTEN__
// The browser app: its gateway decides what it may reach.
inline bool machine_network_locked() { return false; }
inline bool network_locked() { return false; }
#else
// The administrator's policy: HKLM\Software\Policies\Chudware NetworkLockdown, or
// /etc/chudware/policy.json. One that exists but cannot be read counts as on.
bool machine_network_locked();

// The policy or the user's setting, rechecked at most every two seconds. Thread-safe.
bool network_locked();

// Whether `url` may be contacted now: always, unless locked and its host is not loopback.
bool egress_allowed(const std::string& url);

// The error every native request reports when egress_allowed() is false.
extern const char* const kEgressBlocked;

// Under lockdown, gives the child programs of this process a proxy nobody listens on and a
// git that accepts local repositories only. Changes the environment: call it first in main().
void lock_down_child_environment();
#endif

}  // namespace agent
}  // namespace chudware
