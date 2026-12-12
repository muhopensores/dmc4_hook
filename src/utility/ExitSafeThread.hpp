#pragma once

#include <thread>
#include <utility>

// A std::thread kept in a global / static that may still be running when the DLL's statics are destroyed at process
// exit. ExitProcess has ended every other thread by then, and a joinable std::thread's destructor calls std::terminate:
// abort (FAST_FAIL_FATAL_APP_EXIT, code C0000409) on every normal exit while the debug server listened (2026-12-12).
// This one detaches instead; stopping it properly (join) before exit is still the owner's job.
struct ExitSafeThread : std::thread {
    using std::thread::thread;
    ExitSafeThread() noexcept = default;
    ExitSafeThread& operator=(std::thread&& other) noexcept {
        std::thread::operator=(std::move(other));
        return *this;
    }
    ~ExitSafeThread() {
        if (joinable()) detach();
    }
};
