// A helper program that reads its input from this process while it runs (the video encoder).
// No window, no shell. core/util/subprocess.h runs a program that needs no input.
#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace chudware::platform {

class PipeProcess {
public:
    PipeProcess();
    ~PipeProcess();  // ends the program when it still runs
    PipeProcess(const PipeProcess&) = delete;
    PipeProcess& operator=(const PipeProcess&) = delete;

    // What the program prints goes to the file at `log`.
    bool start(const std::vector<std::string>& argv, const std::string& log, std::string& error);
    // Waits until the program has read enough. False once it has ended.
    bool write(const void* data, std::size_t size);
    // Close its input and wait for it to end. The exit code, or -1.
    int finish();
    // From any thread: end it now. A waiting write() or finish() returns.
    void kill();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// The full path of a program on PATH, or "".
std::string programOnPath(const std::string& name);

}  // namespace chudware::platform
