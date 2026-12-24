// hardware_fault.cpp — see hardware_fault.h.
#include "util/hardware_fault.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <malloc.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <stdexcept>
#include <vector>

extern "C" IMAGE_DOS_HEADER __ImageBase;
#endif

namespace chudware::util {

#ifdef _WIN32
namespace {

bool hardware_fault(unsigned code) {
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION:
        case EXCEPTION_DATATYPE_MISALIGNMENT:
        case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
        case EXCEPTION_STACK_OVERFLOW:
        case EXCEPTION_IN_PAGE_ERROR:
        case EXCEPTION_ILLEGAL_INSTRUCTION:
        case EXCEPTION_PRIV_INSTRUCTION:
        case EXCEPTION_INT_DIVIDE_BY_ZERO:
        case EXCEPTION_FLT_DIVIDE_BY_ZERO:
            return true;
        default:
            return false;
    }
}

struct Images {
    DWORD64 engine = reinterpret_cast<DWORD64>(&__ImageBase);
    DWORD64 scheduler = 0;        // TBB, which runs the kernel's parallel work
    std::vector<DWORD64> kernel;  // OpenCASCADE's TK*.dll
};
std::atomic<const Images*> g_images{nullptr};
std::atomic<LPTOP_LEVEL_EXCEPTION_FILTER> g_previous{nullptr};

struct Fault {
    unsigned code = 0;
    void* at = nullptr;
};
thread_local Fault t_fault;

[[noreturn]] void raise(const Fault& fault) {
    if (fault.code == EXCEPTION_STACK_OVERFLOW) _resetstkoflw();
    const std::string what =
        "the geometry kernel crashed on this step (" + describe_fault(fault.code, fault.at) + ")";
    std::fprintf(stderr, "%s; the engine goes on\n", what.c_str());
    throw std::runtime_error(what);
}

[[noreturn]] void raise_rescued() { raise(t_fault); }

// From the faulting frame out to the first call an exception can be thrown from: TBB calling a
// task, which it expects to throw, or with `engine_callers` the engine calling the kernel. `at`
// is then as if that call had been one of raise_rescued.
bool find_caller(CONTEXT& at, const Images& images, bool engine_callers) {
    const auto stack_end = reinterpret_cast<DWORD64>(
        reinterpret_cast<const NT_TIB*>(NtCurrentTeb())->StackBase);
    DWORD64 callee = 0;
    for (bool faulting = true; at.Rsp < stack_end; faulting = false) {
        void* found = nullptr;
        RtlPcToFileHeader(reinterpret_cast<void*>(at.Rip), &found);
        const auto image = reinterpret_cast<DWORD64>(found);
        if (!faulting && image &&
            ((image == images.scheduler && callee != image) ||
             (engine_callers && image == images.engine &&
              std::find(images.kernel.begin(), images.kernel.end(), callee) !=
                  images.kernel.end()))) {
            at.Rsp -= sizeof(DWORD64);  // the call's return address is still there
            at.Rip = reinterpret_cast<DWORD64>(&raise_rescued);
            at.EFlags &= ~0x400u;  // string instructions count up, as every function expects
            return true;
        }
        callee = image;
        const DWORD64 frame = at.Rsp;
        DWORD64 base = 0, establisher = 0;
        void* handler_data = nullptr;
        if (auto* function = RtlLookupFunctionEntry(at.Rip, &base, nullptr)) {
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, at.Rip, function, &at, &handler_data,
                             &establisher, nullptr);
        } else {  // a leaf function, or a call to nowhere
            at.Rip = *reinterpret_cast<const DWORD64*>(at.Rsp);
            at.Rsp += sizeof(DWORD64);
        }
        if (at.Rsp <= frame) return false;
    }
    return false;
}

// Makes the faulting thread go on as if the work had thrown. False when nothing could catch it.
bool rescue(EXCEPTION_POINTERS* info, bool engine_callers) {
    const Images* images = g_images.load(std::memory_order_acquire);
    if (!images || !hardware_fault(info->ExceptionRecord->ExceptionCode)) return false;
    // Work that also crashes while it is being cancelled would come back here for ever, thousands
    // of times a second.
    thread_local ULONGLONG since = 0;
    thread_local int rescues = 0;
    const ULONGLONG now = GetTickCount64();
    if (now - since > 1000) {
        since = now;
        rescues = 0;
    }
    if (++rescues > 1000) return false;
    CONTEXT at = *info->ContextRecord;
    __try {
        if (!find_caller(at, *images, engine_callers)) return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {  // the stack itself is damaged
        return false;
    }
    t_fault.code = info->ExceptionRecord->ExceptionCode;
    t_fault.at = info->ExceptionRecord->ExceptionAddress;
    *info->ContextRecord = at;
    return true;
}

LONG WINAPI unhandled(EXCEPTION_POINTERS* info) {
    if (rescue(info, true)) return EXCEPTION_CONTINUE_EXECUTION;
    const auto previous = g_previous.load();
    return previous ? previous(info) : EXCEPTION_CONTINUE_SEARCH;
}

const Images* find_images() {
    // The filter stays set for good, so this module stays loaded for good.
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(&unhandled), &self);
    auto* images = new Images;
    HMODULE modules[2048];
    DWORD bytes = 0;
    if (!EnumProcessModules(GetCurrentProcess(), modules, sizeof modules, &bytes)) return images;
    const std::size_t count = std::min<std::size_t>(bytes / sizeof(HMODULE), std::size(modules));
    for (std::size_t i = 0; i < count; ++i) {
        wchar_t path[MAX_PATH] = L"";
        GetModuleFileNameW(modules[i], path, MAX_PATH);
        const wchar_t* slash = std::wcsrchr(path, L'\\');
        const wchar_t* name = slash ? slash + 1 : path;
        const auto base = reinterpret_cast<DWORD64>(modules[i]);
        if (_wcsicmp(name, L"tbb12.dll") == 0) images->scheduler = base;
        else if (std::wcsncmp(name, L"TK", 2) == 0) images->kernel.push_back(base);
    }
    return images;
}

int note_fault(EXCEPTION_POINTERS* info, Fault* fault) {
    if (rescue(info, true)) return EXCEPTION_CONTINUE_EXECUTION;
    fault->code = info->ExceptionRecord->ExceptionCode;
    fault->at = info->ExceptionRecord->ExceptionAddress;
    return hardware_fault(fault->code) ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH;
}

bool finished(const std::function<void()>& work, Fault* fault) {
    __try {
        work();
        return true;
    } __except (note_fault(GetExceptionInformation(), fault)) {
        return false;
    }
}

}  // namespace

void guarded(const std::function<void()>& work) {
    Fault fault;
    if (!finished(work, &fault)) raise(fault);
}

int crash_filter(EXCEPTION_POINTERS* info) {
    if (rescue(info, false)) return EXCEPTION_CONTINUE_EXECUTION;
    return hardware_fault(info->ExceptionRecord->ExceptionCode) ? EXCEPTION_EXECUTE_HANDLER
                                                                : EXCEPTION_CONTINUE_SEARCH;
}

void install_crash_rescue() {
    static const Images* const images = find_images();
    g_images.store(images, std::memory_order_release);
    const auto previous = SetUnhandledExceptionFilter(&unhandled);
    if (previous != &unhandled) g_previous.store(previous);
}

std::string describe_fault(unsigned code, const void* address) {
    char at[MAX_PATH + 32] = "";
    HMODULE module = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<const char*>(address), &module)) {
        char path[MAX_PATH] = "";
        GetModuleFileNameA(module, path, MAX_PATH);
        const char* file = std::strrchr(path, '\\');
        std::snprintf(at, sizeof at, " in %s+0x%llx", file ? file + 1 : path,
                      static_cast<unsigned long long>(static_cast<const char*>(address) -
                                                      reinterpret_cast<const char*>(module)));
    }
    char text[MAX_PATH + 64];
    std::snprintf(text, sizeof text, "fault 0x%08x%s", code, at);
    return text;
}
#else
void guarded(const std::function<void()>& work) { work(); }
#endif

}  // namespace chudware::util
