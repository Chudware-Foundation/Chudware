#pragma once

#include <filesystem>

// The window opens before the installed payload has been hashed: the Startup verification
// runs on its own thread instead of in front of the first frame. It checks the same
// manifest rows and refuses the same way; only the moment of the verdict moves.
namespace core::payload_gate {

// Names the install to verify. Nothing is hashed until start() or require(). `tellUser`:
// a failure also explains itself in a dialog (Windows), for a launch a person is watching.
void arm(const std::filesystem::path& executable, bool tellUser);

// Starts the Startup-mode verification on its own thread, once. A failure prints the
// refusal and ends the process with kIntegrityFailureExitCode from that thread.
void start();

// Starts the verification if it has not started, then returns once it has passed; after a
// failure it never returns. Everything that runs or loads another payload file without
// verifying that file itself calls this first, and so does every exit path, so a launch
// reports no status before its verdict. Returns at once when arm() was never called.
void require();

}  // namespace core::payload_gate
