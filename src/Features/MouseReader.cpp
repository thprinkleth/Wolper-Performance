#include "MouseReader.h"

#define DIRECTINPUT_VERSION 0x0800
#include <array>
#include <atomic>
#include <cstdlib>
#include <dinput.h>
#include <optional>
#include <stop_token>
#include <thread>
#include <vector>
#include <wrl/client.h>

#include "src/Hooks/DetourTransaction.h"

namespace {
    using MouseReader::Status;
    using GetDeviceData_t = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8W*, DWORD, LPDIDEVICEOBJECTDATA, LPDWORD, DWORD);
    using Poll_t = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8W*);

    // IDirectInputDevice8W vtable slots.
    constexpr size_t kGetDeviceDataSlot = 10;
    constexpr size_t kPollSlot = 25;

    constexpr USHORT kGenericDesktopPage = 0x01;
    constexpr USHORT kMouseUsage = 0x02;
    constexpr UINT kArmMessage = WM_APP;
    constexpr UINT kDisarmMessage = WM_APP + 1;
    constexpr UINT kRegistrationCheckMilliseconds = 500;
    constexpr UINT kReaderReplyMilliseconds = 200;
    constexpr wchar_t kWindowClass[] = L"WolperMouseReader";

    struct Record {
        DWORD offset;
        LONG value;
    };

    // Written by the reader thread, read by the game thread.
    constexpr unsigned kRingSize = 4096;
    std::array<Record, kRingSize> g_ring;
    std::atomic<unsigned> g_written{0};
    std::atomic<unsigned> g_read{0};

    GetDeviceData_t g_originalGetDeviceData = nullptr;
    Poll_t g_originalPoll = nullptr;

    std::atomic<HWND> g_gameWindow{nullptr};
    std::atomic<HWND> g_readerWindow{nullptr};
    std::atomic<DWORD> g_gameThread{0};
    // The reader's raw input registration stands.
    std::atomic<bool> g_armed{false};
    std::atomic<bool> g_unsupported{false};
    std::atomic<Status> g_status{Status::Off};

    // Game thread.
    std::jthread g_reader;
    bool g_started = false;
    bool g_failed = false;
    bool g_serving = false;
    IDirectInputDevice8W* g_gameMouse = nullptr;
    IDirectInputDevice8W* g_otherDevice = nullptr;
    DWORD g_sequence = 0;

    struct Button {
        USHORT down;
        USHORT up;
        // The released and double-click messages follow the pressed one.
        UINT pressedMessage;
        WORD heldFlag;
        WORD extraButton;
    };
    constexpr Button kButtons[] = {
        {RI_MOUSE_LEFT_BUTTON_DOWN, RI_MOUSE_LEFT_BUTTON_UP, WM_LBUTTONDOWN, MK_LBUTTON, 0},   {RI_MOUSE_RIGHT_BUTTON_DOWN, RI_MOUSE_RIGHT_BUTTON_UP, WM_RBUTTONDOWN, MK_RBUTTON, 0}, {RI_MOUSE_MIDDLE_BUTTON_DOWN, RI_MOUSE_MIDDLE_BUTTON_UP, WM_MBUTTONDOWN, MK_MBUTTON, 0},
        {RI_MOUSE_BUTTON_4_DOWN, RI_MOUSE_BUTTON_4_UP, WM_XBUTTONDOWN, MK_XBUTTON1, XBUTTON1}, {RI_MOUSE_BUTTON_5_DOWN, RI_MOUSE_BUTTON_5_UP, WM_XBUTTONDOWN, MK_XBUTTON2, XBUTTON2},
    };

    // Reader thread.
    bool t_doubleClicks = false;
    bool t_swapButtons = false;
    WORD t_heldButtons = 0;
    const Button* t_lastPressed = nullptr;
    LONG t_lastPressedTime = 0;
    POINT t_lastPressedPoint{};

    void Push(const DWORD offset, const LONG value) {
        const unsigned written = g_written.load(std::memory_order_relaxed);
        // A full ring drops the report, as DirectInput's own buffer does.
        if (value == 0 || written - g_read.load(std::memory_order_acquire) == kRingSize) return;
        g_ring[written % kRingSize] = {offset, value};
        g_written.store(written + 1, std::memory_order_release);
    }

    bool Pop(Record* record) {
        const unsigned read = g_read.load(std::memory_order_relaxed);
        if (read == g_written.load(std::memory_order_acquire)) return false;
        *record = g_ring[read % kRingSize];
        g_read.store(read + 1, std::memory_order_release);
        return true;
    }

    std::optional<RAWINPUTDEVICE> RegisteredMouse() {
        UINT count = 0;
        GetRegisteredRawInputDevices(nullptr, &count, sizeof(RAWINPUTDEVICE));
        std::vector<RAWINPUTDEVICE> devices(count);
        if (count == 0 || GetRegisteredRawInputDevices(devices.data(), &count, sizeof(RAWINPUTDEVICE)) == static_cast<UINT>(-1)) return std::nullopt;
        for (const RAWINPUTDEVICE& device : devices) {
            if (device.usUsagePage == kGenericDesktopPage && device.usUsage == kMouseUsage) return device;
        }
        return std::nullopt;
    }

    void Disarm(const HWND window) {
        if (!g_armed.exchange(false, std::memory_order_acq_rel)) return;
        KillTimer(window, 1);
        RAWINPUTDEVICE device{kGenericDesktopPage, kMouseUsage, RIDEV_REMOVE, nullptr};
        RegisterRawInputDevices(&device, 1, sizeof(device));
    }

    bool Arm(const HWND window) {
        // A process has one raw mouse registration. DirectInput gave its own
        // up when the game's device was released; one that is still there
        // belongs to another reader of the mouse and stays.
        RAWINPUTDEVICE device{kGenericDesktopPage, kMouseUsage, RIDEV_INPUTSINK | RIDEV_NOLEGACY, window};
        if (RegisteredMouse() || !RegisterRawInputDevices(&device, 1, sizeof(device))) {
            g_unsupported.store(true, std::memory_order_relaxed);
            return false;
        }
        t_heldButtons = 0;
        t_lastPressed = nullptr;
        t_swapButtons = GetSystemMetrics(SM_SWAPBUTTON) != 0;
        t_doubleClicks = (GetClassLongPtrW(g_gameWindow.load(std::memory_order_acquire), GCL_STYLE) & CS_DBLCLKS) != 0;
        SetTimer(window, 1, kRegistrationCheckMilliseconds, nullptr);
        g_armed.store(true, std::memory_order_release);
        return true;
    }

    WORD HeldKeys() {
        WORD held = t_heldButtons;
        if (GetAsyncKeyState(VK_SHIFT) < 0) held |= MK_SHIFT;
        if (GetAsyncKeyState(VK_CONTROL) < 0) held |= MK_CONTROL;
        return held;
    }

    // Without legacy messages no window of the game hears of buttons or the
    // wheel, so the game's window is sent what Windows would have sent it.
    void PostButtons(const HWND game, const USHORT flags) {
        POINT client{};
        GetCursorPos(&client);
        ScreenToClient(game, &client);
        const LPARAM position = MAKELPARAM(client.x, client.y);

        for (size_t index = 0; index < std::size(kButtons); ++index) {
            const Button& physical = kButtons[index];
            const Button& button = t_swapButtons && index < 2 ? kButtons[1 - index] : physical;
            if (flags & physical.down) {
                UINT message = button.pressedMessage;
                const LONG time = GetMessageTime();
                const bool repeated = t_doubleClicks && t_lastPressed == &button && static_cast<DWORD>(time - t_lastPressedTime) <= GetDoubleClickTime() && std::abs(client.x - t_lastPressedPoint.x) <= GetSystemMetrics(SM_CXDOUBLECLK) / 2 && std::abs(client.y - t_lastPressedPoint.y) <= GetSystemMetrics(SM_CYDOUBLECLK) / 2;
                if (repeated) {
                    message += 2;
                    t_lastPressed = nullptr;
                } else {
                    t_lastPressed = &button;
                    t_lastPressedTime = time;
                    t_lastPressedPoint = client;
                }
                t_heldButtons |= button.heldFlag;
                PostMessageW(game, message, MAKEWPARAM(HeldKeys(), button.extraButton), position);
            }
            if (flags & physical.up) {
                t_heldButtons &= ~button.heldFlag;
                PostMessageW(game, button.pressedMessage + 1, MAKEWPARAM(HeldKeys(), button.extraButton), position);
            }
        }
    }

    void HandleMouse(const HWND window, const RAWMOUSE& mouse) {
        if (mouse.usFlags & MOUSE_MOVE_ABSOLUTE) {
            // Tablets and remote desktops report positions, which only
            // DirectInput turns into movement.
            g_unsupported.store(true, std::memory_order_relaxed);
            Disarm(window);
            return;
        }
        Push(DIMOFS_X, mouse.lLastX);
        Push(DIMOFS_Y, mouse.lLastY);

        const HWND game = g_gameWindow.load(std::memory_order_acquire);
        if (mouse.usButtonFlags & (RI_MOUSE_WHEEL | RI_MOUSE_HWHEEL)) {
            const SHORT turn = static_cast<SHORT>(mouse.usButtonData);
            const bool sideways = (mouse.usButtonFlags & RI_MOUSE_HWHEEL) != 0;
            if (!sideways) Push(DIMOFS_Z, turn);
            POINT screen{};
            GetCursorPos(&screen);
            PostMessageW(game, sideways ? WM_MOUSEHWHEEL : WM_MOUSEWHEEL, MAKEWPARAM(HeldKeys(), turn), MAKELPARAM(screen.x, screen.y));
        }
        if (mouse.usButtonFlags & ~(RI_MOUSE_WHEEL | RI_MOUSE_HWHEEL)) PostButtons(game, mouse.usButtonFlags);
    }

    LRESULT CALLBACK ReaderProc(const HWND window, const UINT message, const WPARAM wParam, const LPARAM lParam) {
        switch (message) {
            case kArmMessage:
                return Arm(window);
            case kDisarmMessage:
                Disarm(window);
                return 0;
            case WM_TIMER: {
                // Another reader that registers takes the mouse away without
                // a word, and its registration is not this one's to remove.
                const std::optional<RAWINPUTDEVICE> registered = RegisteredMouse();
                if ((!registered || registered->hwndTarget != window) && g_armed.exchange(false, std::memory_order_acq_rel)) KillTimer(window, 1);
                return 0;
            }
            case WM_INPUT: {
                RAWINPUT input;
                UINT size = sizeof(input);
                // Reports count whether or not Windows marks them as arriving
                // in front: the reader is only armed while the game is.
                if (g_armed.load(std::memory_order_relaxed) && GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, &input, &size, sizeof(RAWINPUTHEADER)) != static_cast<UINT>(-1) && input.header.dwType == RIM_TYPEMOUSE) {
                    HandleMouse(window, input.data.mouse);
                }
                // Foreground raw input is released by the default procedure.
                break;
            }
            case WM_DESTROY:
                Disarm(window);
                PostQuitMessage(0);
                return 0;
            default:
                break;
        }
        return DefWindowProcW(window, message, wParam, lParam);
    }

    void ReaderThread(const std::stop_token stop) {
        HMODULE instance = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&ReaderProc), &instance);
        WNDCLASSW windowClass{};
        windowClass.lpfnWndProc = ReaderProc;
        windowClass.hInstance = instance;
        windowClass.lpszClassName = kWindowClass;
        RegisterClassW(&windowClass);
        const HWND window = CreateWindowExW(0, kWindowClass, nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, nullptr);
        if (!window) {
            g_unsupported.store(true, std::memory_order_relaxed);
            UnregisterClassW(kWindowClass, instance);
            return;
        }
        g_readerWindow.store(window, std::memory_order_release);
        {
            const std::stop_callback close(stop, [window] { PostMessageW(window, WM_CLOSE, 0, 0); });
            MSG message;
            while (GetMessageW(&message, nullptr, 0, 0) > 0)
                DispatchMessageW(&message);
        }
        g_readerWindow.store(nullptr, std::memory_order_release);
        UnregisterClassW(kWindowClass, instance);
    }

    // Blocks without running the game's window procedure meanwhile.
    bool AskReader(const UINT message) {
        const HWND reader = g_readerWindow.load(std::memory_order_acquire);
        DWORD_PTR answer = 0;
        return reader && SendMessageTimeoutW(reader, message, 0, 0, SMTO_BLOCK | SMTO_ABORTIFHUNG, kReaderReplyMilliseconds, &answer) && answer != 0;
    }

    // Game thread: the game reads its mouse there.
    void NoteGameMouse(IDirectInputDevice8W* const device) {
        if (GetCurrentThreadId() != g_gameThread.load(std::memory_order_relaxed) || device == g_gameMouse || device == g_otherDevice) return;
        DIDEVICEINSTANCEW instance{};
        instance.dwSize = sizeof(instance);
        if (SUCCEEDED(device->GetDeviceInfo(&instance)) && instance.guidInstance == GUID_SysMouse) {
            g_gameMouse = device;
        } else {
            g_otherDevice = device;
        }
    }

    bool Serves(IDirectInputDevice8W* const device) {
        return GetCurrentThreadId() == g_gameThread.load(std::memory_order_relaxed) && g_serving && device == g_gameMouse;
    }

    HRESULT STDMETHODCALLTYPE ServedGetDeviceData(IDirectInputDevice8W* const device, const DWORD recordSize, const LPDIDEVICEOBJECTDATA records, const LPDWORD inOut, const DWORD flags) {
        if (recordSize != sizeof(DIDEVICEOBJECTDATA) || !inOut || flags != 0 || !Serves(device)) return g_originalGetDeviceData(device, recordSize, records, inOut, flags);

        // A null buffer discards the records it would have returned.
        DWORD served = 0;
        Record record;
        for (; served < *inOut && Pop(&record); ++served) {
            if (records) records[served] = {record.offset, static_cast<DWORD>(record.value), GetTickCount(), g_sequence++, 0};
        }
        *inOut = served;
        return DI_OK;
    }

    HRESULT STDMETHODCALLTYPE ServedPoll(IDirectInputDevice8W* const device) {
        if (Serves(device)) return DI_NOEFFECT;
        NoteGameMouse(device);
        return g_originalPoll(device);
    }

    void BeginServing() {
        if (!g_gameMouse || !g_readerWindow.load(std::memory_order_acquire)) return;
        // Releasing the game's device makes DirectInput give up its raw
        // input registration and stop its own reading. The game acquires the
        // device again by itself once its polls fail.
        g_gameMouse->Unacquire();
        if (!AskReader(kArmMessage)) {
            g_unsupported.store(true, std::memory_order_relaxed);
            return;
        }
        g_read.store(g_written.load(std::memory_order_acquire), std::memory_order_release);
        g_serving = true;
    }

    void EndServing() {
        g_serving = false;
        AskReader(kDisarmMessage);
    }

    bool FindDeviceFunctions() {
        Microsoft::WRL::ComPtr<IDirectInput8W> directInput;
        Microsoft::WRL::ComPtr<IDirectInputDevice8W> mouse;
        HRESULT result = DirectInput8Create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, IID_IDirectInput8W, reinterpret_cast<void**>(directInput.GetAddressOf()), nullptr);
        if (SUCCEEDED(result)) result = directInput->CreateDevice(GUID_SysMouse, mouse.GetAddressOf(), nullptr);
        if (FAILED(result)) return false;

        // The game's mouse is the same kind of device, so its calls reach the
        // same implementations.
        void** const vtable = *reinterpret_cast<void***>(mouse.Get());
        g_originalGetDeviceData = reinterpret_cast<GetDeviceData_t>(vtable[kGetDeviceDataSlot]);
        g_originalPoll = reinterpret_cast<Poll_t>(vtable[kPollSlot]);
        return true;
    }

    void Start() {
        if (g_failed) return;
        if (!FindDeviceFunctions()) {
            g_failed = true;
            return;
        }
        DetourTransaction transaction("Performance mouse reader", DetourTransaction::Threads::All);
        transaction.Attach(&g_originalGetDeviceData, ServedGetDeviceData, "GetDeviceData");
        transaction.Attach(&g_originalPoll, ServedPoll, "Poll");
        if (!transaction.Commit()) {
            g_failed = true;
            return;
        }
        g_unsupported.store(false, std::memory_order_relaxed);
        g_reader = std::jthread(ReaderThread);
        g_started = true;
    }

    void Stop() {
        if (g_serving) EndServing();
        g_reader = {};
        DetourTransaction transaction("Performance mouse reader", DetourTransaction::Threads::All);
        transaction.Detach(&g_originalGetDeviceData, ServedGetDeviceData, "GetDeviceData");
        transaction.Detach(&g_originalPoll, ServedPoll, "Poll");
        if (!transaction.Commit()) g_failed = true;
        g_gameMouse = nullptr;
        g_otherDevice = nullptr;
        g_started = false;
    }
} // namespace

namespace MouseReader {
    void Update(const bool enabled, const HWND gameWindow, const bool aiming) {
        if (enabled && !g_started) Start();
        if (!enabled && g_started) Stop();
        if (!g_started) {
            g_status.store(enabled ? Status::Unsupported : Status::Off, std::memory_order_relaxed);
            return;
        }

        g_gameThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
        g_gameWindow.store(gameWindow, std::memory_order_release);
        const bool unsupported = g_unsupported.load(std::memory_order_relaxed);
        const bool want = aiming && gameWindow && !unsupported;
        if (g_serving && (!want || !g_armed.load(std::memory_order_acquire))) EndServing();
        if (want && !g_serving) BeginServing();
        g_status.store(g_serving ? Status::Active : unsupported ? Status::Unsupported : Status::Waiting, std::memory_order_relaxed);
    }

    Status CurrentStatus() {
        return g_status.load(std::memory_order_relaxed);
    }
} // namespace MouseReader
