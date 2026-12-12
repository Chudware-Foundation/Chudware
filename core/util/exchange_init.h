#pragma once
// One-time setup of OCCT's STEP and IGES translators. Constructing a STEPControl_ or
// IGESControl_ reader or writer registers process-wide tables with no lock, so two documents
// saving for the first time at once corrupted the heap. Call this before constructing one.

#include <mutex>

#include <IGESControl_Controller.hxx>
#include <STEPControl_Controller.hxx>

namespace chudware {

inline void init_exchange_translators() {
    static std::once_flag once;
    std::call_once(once, [] {
        STEPControl_Controller::Init();
        IGESControl_Controller::Init();
    });
}

}  // namespace chudware
