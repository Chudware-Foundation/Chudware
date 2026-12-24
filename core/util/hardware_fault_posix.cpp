// hardware_fault_posix.cpp — see hardware_fault.h. Windows: hardware_fault.cpp.
#include "util/hardware_fault.h"

#ifndef _WIN32

#ifdef CHUDWARE_CRASH_RESCUE
#include <dlfcn.h>
#include <link.h>
#include <setjmp.h>
#include <signal.h>
#include <ucontext.h>
#include <unwind.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <vector>
#endif

namespace chudware::util {

#ifdef CHUDWARE_CRASH_RESCUE
namespace {

constexpr int kSignals[] = {SIGSEGV, SIGBUS, SIGFPE, SIGILL};

struct Image {
    std::uintptr_t begin = 0, end = 0;
    bool holds(std::uintptr_t address) const { return address >= begin && address < end; }
};
struct Images {
    Image engine;
    Image scheduler;            // TBB, which runs the kernel's parallel work
    std::vector<Image> kernel;  // OpenCASCADE's libTK*.so
};
std::atomic<const Images*> g_images{nullptr};
std::atomic<bool (*)()> g_kernel_catches{nullptr};
struct sigaction g_previous[std::size(kSignals)];

struct Fault {
    int signal = 0;
    void* at = nullptr;
};
thread_local Fault t_fault;

// Where a thread goes on after a fault that cannot continue as an exception.
struct Guard {
    sigjmp_buf out;
    bool engine_callers;
};
thread_local Guard* t_guard = nullptr;
thread_local sigjmp_buf* t_walk = nullptr;  // set while the stack of a fault is looked at

// "signal 11 in libTKBO.so.7.9+0x1234"
std::string describe(const Fault& fault) {
    char text[512];
    Dl_info where{};
    if (dladdr(fault.at, &where) && where.dli_fname) {
        const char* file = std::strrchr(where.dli_fname, '/');
        std::snprintf(text, sizeof text, "signal %d in %s+0x%llx", fault.signal,
                      file ? file + 1 : where.dli_fname,
                      static_cast<unsigned long long>(static_cast<const char*>(fault.at) -
                                                      static_cast<const char*>(where.dli_fbase)));
    } else {
        std::snprintf(text, sizeof text, "signal %d", fault.signal);
    }
    return text;
}

[[noreturn]] void raise_fault(const Fault& fault) {
    const std::string what =
        "the geometry kernel crashed on this step (" + describe(fault) + ")";
    std::fprintf(stderr, "%s; the engine goes on\n", what.c_str());
    throw std::runtime_error(what);
}

[[noreturn]] void raise_rescued() { raise_fault(t_fault); }

// The registers a function has to give back to its caller, as they were in one of the callers.
struct Caller {
    const Images& images;
    const std::uintptr_t fault;
    const bool engine_callers;
    std::uintptr_t callee = 0;  // 0: still in the signal handler's own frames
    bool found = false;
    greg_t rbx = 0, rbp = 0, r12 = 0, r13 = 0, r14 = 0, r15 = 0, rsp = 0;
};

// From the faulting frame out to the first call an exception can be thrown from: TBB calling a
// task, which it expects to throw, or with `engine_callers` the engine calling the kernel.
_Unwind_Reason_Code visit(_Unwind_Context* frame, void* raw) {
    Caller& caller = *static_cast<Caller*>(raw);
    const std::uintptr_t ip = _Unwind_GetIP(frame);
    if (!caller.callee) {
        if (ip == caller.fault) caller.callee = ip;
        return _URC_NO_REASON;
    }
    const Images& images = caller.images;
    const auto kernel = [&](std::uintptr_t address) {
        return std::any_of(images.kernel.begin(), images.kernel.end(),
                           [&](const Image& image) { return image.holds(address); });
    };
    if ((images.scheduler.holds(ip) && !images.scheduler.holds(caller.callee)) ||
        (caller.engine_callers && images.engine.holds(ip) && kernel(caller.callee))) {
        // The call's return address is still there.
        const std::uintptr_t stack = _Unwind_GetCFA(frame) - sizeof ip;
        if (*reinterpret_cast<const std::uintptr_t*>(stack) != ip) return _URC_END_OF_STACK;
        const auto reg = [&](int dwarf) {
            return static_cast<greg_t>(_Unwind_GetGR(frame, dwarf));
        };
        caller.rbx = reg(3);
        caller.rbp = reg(6);
        caller.r12 = reg(12);
        caller.r13 = reg(13);
        caller.r14 = reg(14);
        caller.r15 = reg(15);
        caller.rsp = static_cast<greg_t>(stack);
        caller.found = true;
        return _URC_END_OF_STACK;
    }
    caller.callee = ip;
    return _URC_NO_REASON;
}

// Work that also crashes while it is being cancelled would come back here for ever, thousands of
// times a second.
bool too_often() {
    thread_local std::chrono::steady_clock::time_point since;
    thread_local int rescues = 0;
    const auto now = std::chrono::steady_clock::now();
    if (now - since > std::chrono::seconds(1)) {
        since = now;
        rescues = 0;
    }
    return ++rescues > 1000;
}

// Makes the faulting thread go on as if the call `visit` found had been one of raise_rescued.
// False when nothing could catch it.
bool rescue(greg_t* registers) {
    const Images* images = g_images.load(std::memory_order_acquire);
    if (!images || too_often()) return false;
    Caller caller{*images, static_cast<std::uintptr_t>(registers[REG_RIP]),
                  !t_guard || t_guard->engine_callers};
    sigjmp_buf damaged;
    if (sigsetjmp(damaged, 0)) {  // the stack itself is damaged
        t_walk = nullptr;
        return false;
    }
    t_walk = &damaged;
    _Unwind_Backtrace(&visit, &caller);
    t_walk = nullptr;
    if (!caller.found) return false;
    registers[REG_RBX] = caller.rbx;
    registers[REG_RBP] = caller.rbp;
    registers[REG_R12] = caller.r12;
    registers[REG_R13] = caller.r13;
    registers[REG_R14] = caller.r14;
    registers[REG_R15] = caller.r15;
    registers[REG_RSP] = caller.rsp;
    registers[REG_RIP] = reinterpret_cast<greg_t>(&raise_rescued);
    registers[REG_EFL] &= ~0x400L;  // string instructions count up, as every function expects
    return true;
}

// To the handler that was there before, which ends the process unless the kernel catches this.
void pass_on(int signal, siginfo_t* info, void* context) {
    const auto at = std::find(std::begin(kSignals), std::end(kSignals), signal);
    const struct sigaction& previous = g_previous[at - std::begin(kSignals)];
    if (previous.sa_flags & SA_SIGINFO) {
        previous.sa_sigaction(signal, info, context);
    } else if (previous.sa_handler != SIG_DFL && previous.sa_handler != SIG_IGN) {
        previous.sa_handler(signal);
    } else {
        struct sigaction fatal{};
        fatal.sa_handler = SIG_DFL;
        ::sigaction(signal, &fatal, nullptr);
        if (info->si_code <= 0) ::raise(signal);  // a fault happens again by itself
    }
}

void on_fault(int signal, siginfo_t* info, void* context) {
    if (t_walk) siglongjmp(*t_walk, 1);
    const auto kernel_catches = g_kernel_catches.load();
    // A signal someone sent is not a fault, and the kernel's own guards go first: most of its
    // algorithms can go on without the part that failed.
    if (info->si_code > 0 && !(kernel_catches && kernel_catches())) {
        greg_t* registers = static_cast<ucontext_t*>(context)->uc_mcontext.gregs;
        t_fault = {signal, reinterpret_cast<void*>(registers[REG_RIP])};
        if (rescue(registers)) return;
        if (t_guard) siglongjmp(t_guard->out, 1);
    }
    pass_on(signal, info, context);
}

int note_image(dl_phdr_info* info, std::size_t, void* raw) {
    Images& images = *static_cast<Images*>(raw);
    Image image{UINTPTR_MAX, 0};
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const auto& segment = info->dlpi_phdr[i];
        if (segment.p_type != PT_LOAD) continue;
        const std::uintptr_t begin = info->dlpi_addr + segment.p_vaddr;
        image.begin = std::min(image.begin, begin);
        image.end = std::max<std::uintptr_t>(image.end, begin + segment.p_memsz);
    }
    const char* slash = std::strrchr(info->dlpi_name, '/');
    const char* name = slash ? slash + 1 : info->dlpi_name;
    if (image.holds(reinterpret_cast<std::uintptr_t>(&note_image))) images.engine = image;
    else if (std::strncmp(name, "libtbb.so", 9) == 0) images.scheduler = image;
    else if (std::strncmp(name, "libTK", 5) == 0) images.kernel.push_back(image);
    return 0;
}

const Images* find_images() {
    // The handler stays set for good, so this library stays loaded for good.
    Dl_info self{};
    if (dladdr(reinterpret_cast<void*>(&note_image), &self) && self.dli_fname)
        dlopen(self.dli_fname, RTLD_LAZY | RTLD_NOLOAD | RTLD_NODELETE);
    auto* images = new Images;
    dl_iterate_phdr(&note_image, images);
    return images;
}

bool finished(const std::function<void()>& work, bool engine_callers) {
    // Running out of stack leaves no room to handle that on the stack itself.
    constexpr std::size_t kSpare = 64u << 10;
    const std::unique_ptr<char[]> spare(new char[kSpare]);
    struct Scope {
        Guard* const outer = t_guard;
        stack_t before{};
        ~Scope() {
            t_guard = outer;
            ::sigaltstack(&before, nullptr);
        }
    } scope;
    stack_t alternate{};
    alternate.ss_sp = spare.get();
    alternate.ss_size = kSpare;
    ::sigaltstack(&alternate, &scope.before);
    Guard guard;
    guard.engine_callers = engine_callers;
    if (sigsetjmp(guard.out, 0)) return false;
    t_guard = &guard;
    work();
    return true;
}

}  // namespace

void guarded(const std::function<void()>& work) {
    if (!finished(work, true)) raise_fault(t_fault);
}

bool ran_to_end(const std::function<void()>& work, std::string& fault) {
    if (finished(work, false)) return true;
    fault = describe(t_fault);
    return false;
}

void install_crash_rescue(bool (*kernel_catches)()) {
    static const Images* const images = find_images();
    g_images.store(images, std::memory_order_release);
    g_kernel_catches.store(kernel_catches);
    static std::mutex installing;
    const std::lock_guard<std::mutex> lock(installing);
    struct sigaction ours{};
    ours.sa_sigaction = &on_fault;
    ours.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;  // looking at a stack can fault too
    sigemptyset(&ours.sa_mask);
    for (std::size_t i = 0; i < std::size(kSignals); ++i) {
        struct sigaction current{};
        if (::sigaction(kSignals[i], nullptr, &current) != 0 ||
            ((current.sa_flags & SA_SIGINFO) && current.sa_sigaction == &on_fault)) continue;
        g_previous[i] = current;
        ::sigaction(kSignals[i], &ours, nullptr);
    }
}
#else
void guarded(const std::function<void()>& work) { work(); }
bool ran_to_end(const std::function<void()>& work, std::string&) {
    work();
    return true;
}
void install_crash_rescue(bool (*)()) {}
#endif

}  // namespace chudware::util

#endif
