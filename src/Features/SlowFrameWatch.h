#pragma once

#include "MatchHistory.h"

// Notes what the game thread was doing during frames that ran long. A frame
// of usual length costs the game thread one clock read; a watcher thread
// looks at the game thread's stack only once a frame is overdue.
namespace SlowFrameWatch {
    // Game thread, once per frame. Frames are watched while `record` holds.
    void Update(bool record);
    // Any thread. Drops what was noted so far.
    void Restart();
    // Any thread. What was noted since the last Restart.
    MatchHistory::SlowFrames Collect();
} // namespace SlowFrameWatch
