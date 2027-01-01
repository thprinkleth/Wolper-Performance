#pragma once

namespace DedicatedCore {
    enum class Status {
        Off,
        Choosing,
        Active,
        Failed,
    };

    struct Request {
        bool enabled = false;
        // Logical processor for the game thread; negative picks the quietest
        // full-speed core.
        int gameCpu = -1;
        // A second reserved core for the thread that presents frames.
        bool renderCore = false;
        int renderCpu = -1;
        // Keeps every thread on the cores with extra cache and, with
        // `clearOtherPrograms`, other programs off all of them.
        bool cacheCores = false;
        // Automatic picks count interrupt time several times over.
        bool avoidInterrupts = true;
        // Keeps the user's other programs off the reserved cores.
        bool clearOtherPrograms = false;

        bool operator==(const Request&) const = default;
    };

    // Game thread, once per frame. Automatic picks measure CPU load for a
    // moment the first time; later changes reuse that measurement, so turning
    // the feature off and on is what picks again.
    void Update(const Request& request);
    // Render thread, once per presented frame. Moves the calling thread to
    // its reserved core.
    void OnPresent();

    Status CurrentStatus();
    // Off unless a render core is requested and the game core is Active;
    // Choosing until the render thread has moved.
    Status RenderStatus();
    // Logical processors while Active, as Task Manager numbers them.
    int ReservedCpu();
    int RenderCpu();
    // Whether the game keeps to the cores with extra cache while Active.
    bool OnCacheCores();
    // Thread ids of the last Update and OnPresent callers.
    unsigned long GameThread();
    unsigned long RenderThread();
    // Records the game or render thread id without altering CPU sets or
    // affinity (used under Proton so thread priority and processor hold
    // know which threads to target).
    void NoteGameThread();
    void NoteRenderThread();
} // namespace DedicatedCore
