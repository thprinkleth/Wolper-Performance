#include "MouseMessages.h"

#include <atomic>

#include "src/Hooks/DetourTransaction.h"

namespace {
    using MouseMessages::Status;
    using PeekMessageFn = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT, UINT);

    // For every pointer movement the game's message loop takes from its
    // queue, Windows first sends the window a hit test and a set-cursor
    // message, and the game's window procedure reads six key states for each
    // message it keeps: about fifteen calls that take the desktop's input
    // lock, which a fast mouse keeps busy. The shared message pump hook lets
    // one movement through every 4 ms, for the pointer and the menus. While
    // the mouse aims nothing shows the pointer's position, so this lets one
    // through every 50 ms. Keys, buttons, raw input and every other message
    // are taken as before.
    constexpr LONGLONG kMoveIntervalMicroseconds = 50000;
    constexpr UINT kQueueTypeFlags = PM_QS_INPUT | PM_QS_POSTMESSAGE | PM_QS_PAINT | PM_QS_SENDMESSAGE;
    // Leaving PM_QS_INPUT out stops Windows from scanning input, so it makes
    // no movement message and none of the messages that come with one.
    constexpr UINT kSkipInputFlags = PM_QS_POSTMESSAGE | PM_QS_PAINT | PM_QS_SENDMESSAGE;
    constexpr UINT kUndeferredInput = QS_KEY | QS_MOUSEBUTTON | QS_RAWINPUT;
    constexpr UINT kAllButMouseMoves = kUndeferredInput | QS_POSTMESSAGE | QS_ALLPOSTMESSAGE | QS_TIMER | QS_PAINT | QS_HOTKEY | QS_SENDMESSAGE;

    PeekMessageFn g_originalPeekMessage = ::PeekMessageW;
    // The game window's thread while the mouse aims, otherwise zero.
    std::atomic<DWORD> g_aimingThread{0};
    std::atomic<Status> g_status{Status::Off};

    // Game thread.
    bool g_attached = false;
    bool g_failed = false;
    HWND g_window = nullptr;
    DWORD g_windowThread = 0;

    // The game window's thread.
    LONGLONG g_nextMoveTicks = 0;

    LONGLONG Ticks() {
        LARGE_INTEGER ticks;
        QueryPerformanceCounter(&ticks);
        return ticks.QuadPart;
    }

    LONGLONG MoveIntervalTicks() {
        static const LONGLONG interval = [] {
            LARGE_INTEGER frequency;
            QueryPerformanceFrequency(&frequency);
            return frequency.QuadPart * kMoveIntervalMicroseconds / 1000000;
        }();
        return interval;
    }

    BOOL WINAPI AimingPeekMessage(const LPMSG message, const HWND filterWindow, const UINT filterMin, const UINT filterMax, UINT removeFlags) {
        const bool queueDrain = !filterWindow && !filterMin && !filterMax && (removeFlags & PM_REMOVE) && !(removeFlags & kQueueTypeFlags);
        if (!queueDrain || GetCurrentThreadId() != g_aimingThread.load(std::memory_order_relaxed)) return g_originalPeekMessage(message, filterWindow, filterMin, filterMax, removeFlags);

        if (Ticks() < g_nextMoveTicks) {
            // The high word is what the queue holds now; the low word only
            // what arrived since the last check.
            const UINT queued = HIWORD(GetQueueStatus(kAllButMouseMoves));
            if (queued == 0) return FALSE;
            if ((queued & kUndeferredInput) == 0) removeFlags |= kSkipInputFlags;
        }

        const BOOL found = g_originalPeekMessage(message, filterWindow, filterMin, filterMax, removeFlags);
        if (found && message->message == WM_MOUSEMOVE) g_nextMoveTicks = Ticks() + MoveIntervalTicks();
        return found;
    }

    void Attach(const bool attach) {
        DetourTransaction transaction("Performance mouse messages", DetourTransaction::Threads::All);
        if (attach) {
            transaction.Attach(&g_originalPeekMessage, AimingPeekMessage);
        } else {
            transaction.Detach(&g_originalPeekMessage, AimingPeekMessage);
        }
        if (transaction.Commit()) {
            g_attached = attach;
        } else {
            g_failed = true;
        }
    }
} // namespace

namespace MouseMessages {
    void Update(const bool enabled, const HWND gameWindow, const bool aiming) {
        if (enabled != g_attached && !g_failed) {
            g_aimingThread.store(0, std::memory_order_relaxed);
            Attach(enabled);
        }
        if (!enabled || !g_attached) {
            g_aimingThread.store(0, std::memory_order_relaxed);
            g_status.store(enabled ? Status::Unsupported : Status::Off, std::memory_order_relaxed);
            return;
        }
        if (gameWindow != g_window) {
            g_window = gameWindow;
            g_windowThread = gameWindow ? GetWindowThreadProcessId(gameWindow, nullptr) : 0;
        }
        const DWORD thread = aiming ? g_windowThread : 0;
        g_aimingThread.store(thread, std::memory_order_relaxed);
        g_status.store(thread ? Status::Active : Status::Waiting, std::memory_order_relaxed);
    }

    Status CurrentStatus() {
        return g_status.load(std::memory_order_relaxed);
    }
} // namespace MouseMessages
