#pragma once
// Diagnostics files on ux0:data/PukeyVita written by one low-priority thread (R078). Opening,
// appending and closing a file on the memory card takes milliseconds: doing it in the audio
// output thread starved the sound and doing it in the main thread lengthened slow frames.
// post() only copies the line into a fixed queue and may be called from any thread.
#ifdef __vita__
#include <atomic>
#include <string>
#include <psp2/kernel/threadmgr.h>

namespace pv {
// libstdc++ sees no pthreads in the static Vita link (weak symbols): std::mutex does nothing
// and shared_ptr counters are not atomic. Shared state uses this lock, and objects owned by a
// shared_ptr are created, copied and released only in the main thread.
struct SpinLock {
    std::atomic_flag flag = ATOMIC_FLAG_INIT;
    void lock() { while (flag.test_and_set(std::memory_order_acquire)) sceKernelDelayThread(50); }
    void unlock() { flag.clear(std::memory_order_release); }
};
struct SpinGuard {
    SpinLock& l;
    explicit SpinGuard(SpinLock& m) : l(m) { l.lock(); }
    ~SpinGuard() { l.unlock(); }
    SpinGuard(const SpinGuard&) = delete;
    SpinGuard& operator=(const SpinGuard&) = delete;
};
}

namespace pv::vlog {
// `file` is a string literal ("audio.log"); the first line of a session truncates the file.
void post(const char* file, const std::string& line);
// Writes everything queued so far; called at exit (the writer thread does it otherwise).
void flush();
}
#endif
