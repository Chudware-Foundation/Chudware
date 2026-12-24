// hardware_fault.h — keeps a crash in the geometry kernel from ending the process.
//
// A hardware fault (an access violation, a stack overflow, ...) nobody handles ends the process.
// The threads that run engine calls and document builds handle their own. The kernel and the
// engine also spread work over helper threads: there a fault becomes an exception that the helper
// hands to whoever waits for the work, as it does for one the work throws. Windows
// (hardware_fault.cpp) and Linux on x86-64 (hardware_fault_posix.cpp) do this. Elsewhere only a
// fault inside one of the kernel's own guards is caught, by the kernel's signal handler.
#pragma once

#include <functional>
#include <string>

#if defined(_WIN32) || (defined(__linux__) && defined(__x86_64__))
#define CHUDWARE_CRASH_RESCUE
#endif

struct _EXCEPTION_POINTERS;

namespace chudware::util {

// Runs `work`; a hardware fault in it is thrown as a std::runtime_error. Where the kernel
// faulted, the caller's own objects are destroyed as for any exception. Where the engine did,
// those `work` had alive are left as they are.
void guarded(const std::function<void()>& work);

#ifdef _WIN32
// For the __except of a thread that handles its own faults: takes hardware faults, and nothing
// else (a C++ exception unwinds normally). A fault inside work shared with the kernel's helper
// threads continues as an exception there: they still use this thread's stack.
int crash_filter(_EXCEPTION_POINTERS* info);

// Looks after the threads without a handler of their own, such as the kernel's helpers. Call it
// before the kernel is used: a later filter of the process would replace this one.
void install_crash_rescue();

// "fault 0xc0000005 in TKBO.dll+0x1234"
std::string describe_fault(unsigned code, const void* address);
#else
// For a thread that handles its own faults and then ends: runs `work` and returns true, or, once
// a fault ended it, false and in `fault` "signal 11 in libTKBO.so.7.9+0x1234". What `work` had
// alive is then left as it is. A fault inside work shared with the kernel's helper threads
// continues as an exception there: they still use this thread's stack.
bool ran_to_end(const std::function<void()>& work, std::string& fault);

// Takes over the signals of a hardware fault, on every thread. Cheap when they still are taken.
// A fault while `kernel_catches` says so goes to the handler that was there before, the kernel's.
void install_crash_rescue(bool (*kernel_catches)());
#endif

}  // namespace chudware::util
