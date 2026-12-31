// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
// One-finger drag filter: a resting finger does not turn the model.
#include "touch_drag.h"

#include <cmath>
#include <cstdio>

using modelviewer::TouchDrag;

static int g_fail = 0;
static void Check(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++g_fail;
}
static bool Near(float a, float b) { return std::fabs(a - b) < 1e-2f; }

int main() {
    float dx, dy;
    const float jx[4] = {2.f, -2.f, 1.f, -1.f}, jy[4] = {-1.f, 2.f, 2.f, -2.f};
    {
        TouchDrag d(12.f, 4.f);
        d.press(100.f, 100.f);
        bool moved = false;
        for (int i = 0; i < 500; ++i) moved |= d.move(100.f + jx[i % 4], 100.f + jy[i % 4], &dx, &dy);
        Check(!moved && !d.started(), "a resting finger never becomes a drag, however long it rests");
    }
    {
        TouchDrag d(12.f, 4.f);
        d.press(0.f, 0.f);
        Check(d.move(13.f, 0.f, &dx, &dy) && Near(dx, 1.f) && Near(dy, 0.f), "the drag starts without a jump");
        float sum = 0.f;
        for (int i = 14; i <= 113; ++i) if (d.move((float)i, 0.f, &dx, &dy)) sum += dx;
        Check(Near(sum, 100.f), "a moving finger is followed one to one");
        bool moved = false;
        float turned = 0.f;
        for (int i = 0; i < 500; ++i)
            if (d.move(113.f + jx[i % 4], jy[i % 4], &dx, &dy)) { moved = i > 8; turned += std::fabs(dx) + std::fabs(dy); }
        Check(!moved && turned < 5.f, "a finger that pauses mid-swipe settles and holds");
        d.resume(500.f, 0.f);
        Check(!d.move(500.f, 0.f, &dx, &dy) && d.started(), "resuming after a phantom contact does not jump");
        Check(d.move(510.f, 0.f, &dx, &dy) && Near(dx, 6.f), "and the drag goes on without a new press radius");
        d.press(0.f, 0.f);
        Check(!d.started() && !d.move(8.f, 0.f, &dx, &dy), "a new press starts over");
    }
    return g_fail ? 1 : 0;
}
