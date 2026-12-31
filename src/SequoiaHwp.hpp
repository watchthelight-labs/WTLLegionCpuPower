#pragma once
#include <stdint.h>

// One record per logical CPU. XCPM remains active on Darwin 24 and can
// replace the request between the apply and release passes.
struct SequoiaHwp {
    uint64_t previous, written;
    bool owned;

    static bool valid(uint64_t caps) {
        unsigned hi = caps & 255, guaranteed = (caps >> 8) & 255;
        unsigned efficient = (caps >> 16) & 255, lo = (caps >> 24) & 255;
        return lo && lo < hi && lo <= efficient && efficient <= guaranteed && guaranteed <= hi;
    }

    // read/write are also used with fake registers in tests/sequoia.cpp.
    template <class Read, class Write>
    bool update(bool enable, unsigned epp, Read read, Write write) {
        if (!enable && !owned) return true;
        bool ok = false;
        if (!(read(0x770, &ok) & 1) || !ok) return false; // IA32_PM_ENABLE
        uint64_t cur = read(0x774, &ok);
        if (!ok || cur == ~0ULL) return false;
        if (owned && cur != written) owned = false;
        if (enable) {
            uint64_t caps = read(0x771, &ok);
            if (!ok || !valid(caps) || epp > 255) return false;
            // Per-core limits, autonomous desired performance, no package control.
            uint64_t want = (cur & ~(0xffffffffULL | (1ULL << 42))) |
                            ((caps >> 24) & 255) | ((caps & 255) << 8) | (uint64_t(epp) << 24);
            if (cur == want) return true;
            if (!owned) previous = cur;
            written = want;
            owned = true;
            write(0x774, want);
            return read(0x774, &ok) == want && ok;
        }
        if (!owned) return true;
        write(0x774, previous);
        if (read(0x774, &ok) != previous || !ok) return false;
        owned = false;
        return true;
    }
};
