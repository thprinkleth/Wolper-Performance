#include "ScriptVariables.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <windows.h>

#include "SDK.hpp"
#include "src/Hooks/DetourTransaction.h"
#include "src/Platform/ModuleScanner.h"

namespace {
    using ScriptVariables::Status;

    // UObject::execLocalVariable (0x14015e740) and execInstanceVariable
    // (0x14015ead0), the interpreter's most frequent opcodes, take the property
    // the bytecode names, publish it in GProperty, GPropAddr and GPropObject,
    // and copy its value through the virtual UProperty::CopyCompleteValue,
    // which for object properties is a generic loop over CopySingleValue.
    constexpr char kLocalVariablePattern[] = "48 83 EC 38 48 8B 42 24 4D 8B D0 48 8B 08 48 83 C0 08 48 89 42 24 48 89 0D ? ? ? ? 4C 63 41 7C 4C 03 42 2C 33 D2 4C 89 05 ? ? ? ? 48 89 15 ? ? ? ? 4D 85 D2 74 19 48 8B 01 48 89 54 24 28 48 89 54 24 20 45 33 C9 49 8B D2 FF 90 F0 02 00 00 48 83 C4 38 C3";
    constexpr char kInstanceVariablePattern[] = "48 83 EC 38 48 8B 42 24 4D 8B D8 4C 8B 10 48 83 C0 08 48 89 42 24 4C 89 15 ? ? ? ? 4D 63 42 7C 4C 03 C1 48 89 0D ? ? ? ? 4C 89 05 ? ? ? ? 4D 85 DB 74 1E 49 8B 02 33 C9 45 33 C9 48 89 4C 24 28 48 89 4C 24 20 49 8B CA 49 8B D3 FF 90 F0 02 00 00 48 83 C4 38 C3";
    // Ends of the instructions that store the three globals.
    constexpr std::size_t kLocalPropertyStoreEnd = 0x1D;
    constexpr std::size_t kLocalAddressStoreEnd = 0x2E;
    constexpr std::size_t kLocalObjectStoreEnd = 0x35;
    constexpr std::size_t kInstancePropertyStoreEnd = 0x1D;
    constexpr std::size_t kInstanceObjectStoreEnd = 0x2B;
    constexpr std::size_t kInstanceAddressStoreEnd = 0x32;

    // FFrame is packed to four bytes.
    constexpr std::size_t kFrameCode = 0x24;
    constexpr std::size_t kFrameLocals = 0x2C;
    constexpr std::size_t kArrayDim = 0x68;
    constexpr std::size_t kElementSize = 0x6C;
    constexpr std::size_t kPropertyOffset = 0x7C;
    constexpr std::size_t kCopyCompleteValueSlot = 0x2F0 / sizeof(void*);
    constexpr std::size_t kClassCastFlags = 0x128;
    // Byte, int, float, component, class, interface, name, object and
    // delegate properties, whose bytes are their whole value: an object
    // property only instances subobjects for an owner, which these opcodes
    // never pass.
    constexpr std::uint32_t kPlainCastFlags = 0x008137C0;
    static_assert(offsetof(UObject, Class) == 0x50);

    using Opcode = void (*)(void* object, std::byte* frame, void* result);
    using CopyCompleteValue = void (*)(void* property, void* destination, void* source, void* subobjectRoot, void* destinationOwner, void* instanceGraph);

    Opcode g_localVariable = nullptr;
    Opcode g_instanceVariable = nullptr;
    void** g_property = nullptr;
    std::byte** g_propertyAddress = nullptr;
    void** g_propertyObject = nullptr;
    std::atomic<bool> g_enabled{false};
    std::atomic<Status> g_status{Status::Off};

    // Game thread.
    bool g_installAttempted = false;
    bool g_installed = false;

    template<typename T>
    T Read(const void* base, const std::size_t offset) {
        T value;
        std::memcpy(&value, static_cast<const std::byte*>(base) + offset, sizeof(T));
        return value;
    }

    template<typename T>
    T* RipTarget(BYTE* instructionEnd) {
        return reinterpret_cast<T*>(instructionEnd + *reinterpret_cast<const std::int32_t*>(instructionEnd - 4));
    }

    void CopyValue(void* property, void* destination, std::byte* source) {
        if (Read<std::int32_t>(property, kArrayDim) == 1 && (Read<std::uint32_t>(Read<const void*>(property, offsetof(UObject, Class)), kClassCastFlags) & kPlainCastFlags)) {
            switch (Read<std::int32_t>(property, kElementSize)) {
                case 1:
                    std::memcpy(destination, source, 1);
                    return;
                case 4:
                    std::memcpy(destination, source, 4);
                    return;
                case 8:
                    std::memcpy(destination, source, 8);
                    return;
                case 16:
                    std::memcpy(destination, source, 16);
                    return;
                default:
                    break;
            }
        }
        const auto copy = reinterpret_cast<CopyCompleteValue>((*static_cast<void***>(property))[kCopyCompleteValueSlot]);
        copy(property, destination, source, nullptr, nullptr, nullptr);
    }

    void* NextProperty(std::byte* frame) {
        std::byte* code = Read<std::byte*>(frame, kFrameCode);
        std::byte* next = code + sizeof(void*);
        std::memcpy(frame + kFrameCode, &next, sizeof(next));
        return Read<void*>(code, 0);
    }

    void LocalVariable(void* object, std::byte* frame, void* result) {
        if (!g_enabled.load(std::memory_order_relaxed)) return g_localVariable(object, frame, result);
        void* property = NextProperty(frame);
        std::byte* address = Read<std::byte*>(frame, kFrameLocals) + Read<std::int32_t>(property, kPropertyOffset);
        *g_property = property;
        *g_propertyAddress = address;
        *g_propertyObject = nullptr;
        if (result) CopyValue(property, result, address);
    }

    void InstanceVariable(void* object, std::byte* frame, void* result) {
        if (!g_enabled.load(std::memory_order_relaxed)) return g_instanceVariable(object, frame, result);
        void* property = NextProperty(frame);
        std::byte* address = static_cast<std::byte*>(object) + Read<std::int32_t>(property, kPropertyOffset);
        *g_property = property;
        *g_propertyAddress = address;
        *g_propertyObject = object;
        if (result) CopyValue(property, result, address);
    }

    bool Install() {
        BYTE* localVariable = ModuleScanner::FindPattern(kLocalVariablePattern, L"Paladins.exe");
        BYTE* instanceVariable = ModuleScanner::FindPattern(kInstanceVariablePattern, L"Paladins.exe");
        if (!localVariable || !instanceVariable) return false;
        g_property = RipTarget<void*>(localVariable + kLocalPropertyStoreEnd);
        g_propertyAddress = RipTarget<std::byte*>(localVariable + kLocalAddressStoreEnd);
        g_propertyObject = RipTarget<void*>(localVariable + kLocalObjectStoreEnd);
        // Both opcodes publish to the same three globals, or the patterns found
        // something else.
        if (RipTarget<void*>(instanceVariable + kInstancePropertyStoreEnd) != g_property || RipTarget<std::byte*>(instanceVariable + kInstanceAddressStoreEnd) != g_propertyAddress || RipTarget<void*>(instanceVariable + kInstanceObjectStoreEnd) != g_propertyObject) return false;
        g_localVariable = reinterpret_cast<Opcode>(localVariable);
        g_instanceVariable = reinterpret_cast<Opcode>(instanceVariable);
        DetourTransaction transaction("Performance script variables", DetourTransaction::Threads::All);
        transaction.Attach(&g_localVariable, LocalVariable);
        transaction.Attach(&g_instanceVariable, InstanceVariable);
        return transaction.Commit();
    }
} // namespace

namespace ScriptVariables {
    void Update(const bool enabled) {
        if (enabled && !g_installAttempted) {
            g_installAttempted = true;
            g_installed = Install();
        }
        const bool active = enabled && g_installed;
        g_enabled.store(active, std::memory_order_relaxed);
        g_status.store(!enabled ? Status::Off : active ? Status::Active : Status::Unsupported, std::memory_order_relaxed);
    }

    Status CurrentStatus() {
        return g_status.load(std::memory_order_relaxed);
    }
} // namespace ScriptVariables
