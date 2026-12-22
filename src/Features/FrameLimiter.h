#pragma once

// Paces frames before the game thread samples input (after the frame-end
// sync, ahead of the message pump and the next tick), holding to the user's
// frame rate limit and optionally moving the frame's end-of-frame wait there
// (Reflex-style pre-simulation pacing). The limit falls back to pacing on
// Present if the frame-end sync is unavailable.
namespace FrameLimiter {
    enum class LowLatencyStatus {
        Off,
        Active,
        Unsupported,
    };

    // Game thread, once per frame.
    // `framesPerSecond`: target limit, or 0 for unlimited.
    // `lowLatency`: the time the game thread would spend waiting for the
    // render thread and the GPU at the end of a frame is waited before input
    // sampling instead.
    // While the GPU is far enough behind, the game thread also gives up its
    // one-frame lead on the render thread.
    // `measureGameTime`: records active game-thread tick time for the overlay.
    void Update(unsigned framesPerSecond, bool lowLatency, bool measureGameTime, bool foreground);
    // Presentation thread, before the frame is presented (fallback path only).
    void OnPresent();
    // Latest smoothed active game-thread tick duration in ms, or 0 if unused.
    double GameTimeMs();
    // Smoothed time in ms that low latency mode currently waits before input
    // sampling, or 0 while there is no spare time to move.
    double InputWaitMs();
    // Whether low latency mode currently has the game thread wait for the
    // frame it just sent although the game asked for the one-frame lag.
    bool RunsInStep();
    LowLatencyStatus CurrentLowLatencyStatus();
} // namespace FrameLimiter
