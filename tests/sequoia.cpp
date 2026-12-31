// clang++ -std=c++17 -Wall -Wextra -Werror tests/sequoia.cpp -o /tmp/test-hwp && /tmp/test-hwp
#include "../src/SequoiaHwp.hpp"
#include <cassert>

int main() {
    constexpr uint64_t package = 1ULL << 42, reserved = 1ULL << 36;
    constexpr uint64_t original = package | reserved | 0x20003608;
    uint64_t cur = original, caps = 0x08183055, pm = 1;
    unsigned writes = 0, missing = 0;
    bool ignore = false;
    auto read = [&](unsigned msr, bool *ok) {
        *ok = msr != missing;
        assert(msr == 0x770 || msr == 0x771 || msr == 0x774);
        return msr == 0x770 ? pm : msr == 0x771 ? caps : cur;
    };
    auto write = [&](unsigned msr, uint64_t val) {
        assert(msr == 0x774);
        ++writes;
        if (!ignore) cur = val;
    };
    SequoiaHwp core{};
    auto apply = [&](bool enabled, unsigned epp = 128) { return core.update(enabled, epp, read, write); };
    assert(apply(false) && writes == 0);
    assert(apply(true) && cur == (reserved | 0x80005508));
    assert(apply(true) && writes == 1);
    assert(apply(true, 0) && cur == (reserved | 0x5508));
    assert(apply(false) && cur == original && writes == 3);

    // A newer OS request wins over a stale snapshot on release.
    assert(apply(true));
    cur = original + 1;
    assert(apply(false) && cur == original + 1 && writes == 4);
    assert(!apply(true, 256));
    for (missing = 0x770; missing <= 0x774; ++missing)
        if (missing != 0x772 && missing != 0x773) assert(!apply(true));
    missing = 0;
    pm = 0;
    assert(!apply(true));
    pm = 1;
    caps = 0x08183010;
    assert(!apply(true) && writes == 4);
    caps = 0x08183055;
    ignore = true;
    assert(!apply(true) && apply(false) && cur == original + 1);
    ignore = false;
    assert(apply(true));
    ignore = true;
    assert(!apply(false));
    ignore = false;
    assert(apply(false) && cur == original + 1);
}
