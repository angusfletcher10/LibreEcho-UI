#include "wake_mel.h"
#include <array>
#include <cassert>

int main()
{
    // A loud onset in a discarded overlap frame must not lift quiet bins.
    std::array<float, 8 * 32> db, out;
    for (int peak : {0, 32, 95}) {
        db.fill(-100.0f);
        db[peak] = 80.0f;
        db[96] = 10.0f;
        db.back() = 20.0f;
        out.fill(99.0f);
        assert(wake_scale_mel(db.data(), true, out.data()) == 5);
        assert(out[0] == 3.0f && out[159] == 4.0f);
        for (int i = 1; i < 159; ++i)
            assert(out[i] == -4.0f); // (20 - 80) / 10 + 2
        for (int i = 160; i < 256; ++i)
            assert(out[i] == 99.0f);
        assert(wake_scale_mel(db.data(), false, out.data()) == 8);
        assert(out[peak] == 10.0f && out[96] == 3.0f && out[255] == 4.0f);
        assert(out[97] == 2.0f);
    }
    db.fill(-100.0f);
    assert(wake_scale_mel(db.data(), true, out.data()) == 5);
    assert(out[0] == -8.0f && out[159] == -8.0f);
}
