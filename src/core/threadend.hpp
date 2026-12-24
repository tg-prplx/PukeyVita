#pragma once
// Threads of the console that come and go (R093). The C library keeps a record for every thread
// that calls it, 256 in all, and takes one back only when it is told so. When they ran out,
// __getreent() returned null once and the next fopen() of a voice stopped the game, after about
// twenty minutes. Declared first in a thread function, this gives the record back last.
#ifdef __vita__
#include <vitasdk/utils.h>
namespace pv {
struct ThreadEnd {
    ThreadEnd() = default;
    ThreadEnd(const ThreadEnd&) = delete;
    ThreadEnd& operator=(const ThreadEnd&) = delete;
    ~ThreadEnd() { vitasdk_delete_thread_reent(0); }
};
}
#endif