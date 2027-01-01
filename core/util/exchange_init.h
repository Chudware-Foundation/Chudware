#pragma once
// One-time setup of OCCT's STEP and IGES translators. Constructing a STEPControl_ or
// IGESControl_ reader or writer registers process-wide tables with no lock, so two documents
// saving for the first time at once corrupted the heap. Call this before constructing one.

#include <mutex>

#include <IGESControl_Controller.hxx>
#include <STEPControl_Controller.hxx>

#include "util/thread_pool.h"

namespace chudware {

inline void init_exchange_translators() {
    static std::once_flag once;
    std::call_once(once, [] {
        STEPControl_Controller::Init();
        IGESControl_Controller::Init();
    });
}

// Hold this while a STEP reader or writer is made, and while a STEP file is written out. Making one
// resets a table of the process in which the kernel looks up how to write each entity, and a file
// that another thread was writing at that moment crashed.
inline std::unique_lock<std::mutex> lock_step_tables() {
    static std::mutex mutex;
    // The thread that held the lock does not exist in a forked child.
    if (pool::in_forked_child()) return {};
    return std::unique_lock<std::mutex>(mutex);
}

}  // namespace chudware
