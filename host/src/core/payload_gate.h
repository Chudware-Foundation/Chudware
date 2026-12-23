#pragma once

#include <filesystem>

// The window opens before the installed payload has been hashed: the Startup verification
// runs on its own thread instead of in front of the first frame. It checks the same
// manifest rows and refuses the same way; only the moment of the verdict moves.
namespace core::payload_gate {

// Names the install to verify. Nothing is hashed until start() or require(). `tellUser`:
// a failure also explains itself in a window (Windows, Linux), for a launch a person is
// watching. Call it on the main thread: only that one can open the window on Linux.
void arm(const std::filesystem::path& executable, bool tellUser);

// Starts the Startup-mode verification on its own thread, once. A failure prints the
// refusal and ends the process with kIntegrityFailureExitCode from that thread.
void start();

// For a launch whose GUI just started the daemon itself: that daemon is built from this
// install (its rendezvous key is its own executable path) and verified the same Startup rows
// before it listened, so hashing them again here only doubles the disk reads. Passes the gate
// without hashing unless a verification has already started.
void passVerifiedByDaemon();

// Starts the verification if it has not started, then returns once it has passed; after a
// failure it never returns. Everything that runs or loads another payload file without
// verifying that file itself calls this first, and so does every exit path, so a launch
// reports no status before its verdict. Returns at once when arm() was never called.
void require();

// The frame loop calls this every frame. After a failure of a `tellUser` launch it shows the
// reason on Linux and ends the process; otherwise it returns at once.
void showRefusal();

}  // namespace core::payload_gate
