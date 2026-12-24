#include <cstdint>
// Test-only substitutes for the memory primitives normally provided by the OS.
// This file never links into the distributed application.
extern "C" void* __wrap_memset(void* d, int c, unsigned n) {
    auto* out = static_cast<volatile unsigned char*>(d);
    for (unsigned i=0;i<n;++i) out[i] = static_cast<unsigned char>(c);
    return d;
}
extern "C" void* __wrap_memcpy(void* d, const void* s, unsigned n) {
    auto* out = static_cast<volatile unsigned char*>(d);
    auto* in = static_cast<const unsigned char*>(s);
    for (unsigned i=0;i<n;++i) out[i] = in[i];
    return d;
}
extern "C" void* __wrap_memmove(void* d, const void* s, unsigned n) {
    if (reinterpret_cast<std::uintptr_t>(d) <= reinterpret_cast<std::uintptr_t>(s))
        return __wrap_memcpy(d,s,n);
    auto* out = static_cast<volatile unsigned char*>(d);
    auto* in = static_cast<const unsigned char*>(s);
    while (n) { --n; out[n] = in[n]; }
    return d;
}

int main() { return 0; }
