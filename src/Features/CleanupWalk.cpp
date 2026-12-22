#include "CleanupWalk.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <intrin.h>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#include <windows.h>

#include "EngineCode.h"
#include "SDK.hpp"
#include "src/Hooks/DetourTransaction.h"
#include "src/Platform/ModuleScanner.h"
#include "src/Platform/RelativeAddress.h"

namespace {
    using CleanupWalk::Status;

    // UObject::CollectGarbage starts with a reachability analysis: it marks
    // every object unreachable, then follows each reference out of the
    // objects it must keep and clears the mark on whatever it finds. In a
    // match that is 17 to 20 of the 22 ms a clean-up holds the game thread,
    // for 200,000 objects and 2 million references, all on that thread.
    //
    // This does the same on several threads. Marking an object touches that
    // object alone. Where an object's references are is listed by its
    // class's token stream, and following that list only reads the object
    // and clears the mark on what it finds, which threads can do side by
    // side. One class in eight also adds references through a function of
    // its own (AddReferencedObjects), which may do anything; its objects,
    // about one in twenty, are set aside, and the game thread calls their
    // functions while the other threads rest, as the engine calls them.

    // What the engine's walk works on: the objects found in use so far and
    // the one being walked. Functions that add references append to it.
    struct Collector {
        UObject** objects;
        std::int32_t count;
        std::int32_t capacity;
        UObject* current;
    };

    using WalkFunction = void (*)(Collector*, std::uint64_t);
    using PendingKillFunction = std::int32_t (*)(UObject*);
    using ReferencesFunction = void (*)(UObject*, Collector*);

    constexpr char kWalkPattern[] = "48 89 4C 24 08 53 56 57 41 54 41 55 41 56 41 57 48 81 EC 30 01 00 00 48 C7 84 24 18 01 00 00 FE FF FF FF 4C 8B E2 48 8B D9 48 C7 41 10 00 00 00 00 C7 05 ? ? ? ? 00 00 00 00 8B 15 ? ? ? ? 2B 15";
    constexpr std::size_t kWalkBytes = 0x1919;
    constexpr std::uint64_t kWalkHash = 0x6E73DEB9975A66CBull;
    // UObject::IsPendingKill: the flag alone.
    constexpr char kFlagPendingKillPattern[] = "48 8B 41 10 48 C1 E8 3D 83 E0 01 C3";

    // Where the engine's walk names what it works with, from its first byte.
    constexpr std::size_t kObjectsSeenAt = 0x31;
    constexpr std::size_t kObjectCountAt = 0x3B;
    constexpr std::size_t kFirstCollectedAt = 0x41;
    constexpr std::size_t kReallocateAt = 0x72;
    constexpr std::size_t kClassOfClassesAt = 0x7A;
    constexpr std::size_t kNoReferencesAt = 0xBF;
    constexpr std::size_t kKeyTableAt = 0x109;
    constexpr std::size_t kObjectSlotsAt = 0x12B;
    constexpr std::size_t kAssembleTokensAt = 0x265;
    constexpr std::size_t kExtraRootCountAt = 0x2A6;
    constexpr std::size_t kExtraRootsAt = 0x2D5;
    constexpr std::size_t kAddExtraRootsAt = 0x2E3;
    constexpr std::size_t kPermanentBeginAt = 0x604;
    constexpr std::size_t kPermanentEndAt = 0x60D;
    constexpr std::size_t kRandomAt = 0xCD5;

    constexpr std::uint64_t kTokensAssembled = 0x1000;
    constexpr std::uint64_t kRootSet = 0x4000;
    constexpr int kUnreachableBit = 33;
    constexpr std::uint64_t kUnreachable = 1ull << kUnreachableBit;
    constexpr std::uint64_t kPendingKill = 0x2000000000000000ull;
    static_assert(offsetof(UObject, ObjectFlags) == 0x10);
    static_assert(offsetof(UObject, StateFrame) == 0x20);
    static_assert(offsetof(UObject, Class) == 0x50);
    // UClass::ClassCastFlags, its bit for classes, and ReferenceTokenStream.
    constexpr std::size_t kCastFlagsOffset = 0x128;
    constexpr BYTE kCastsToClass = 0x20;
    constexpr std::size_t kTokensOffset = 0x1F4;
    // FStateFrame::Locals.
    constexpr std::size_t kStateLocalsOffset = 0x2C;
    constexpr std::size_t kPendingKillSlot = 0x80 / sizeof(void*);
    constexpr std::size_t kReferencesSlot = 0x230 / sizeof(void*);
    // The table of keys the engine hides some pointers with, in its
    // thread-local block.
    constexpr std::size_t kKeyTableOffset = 0x30;
    constexpr std::uint32_t kKeyMask = 0x3FF;

    // A token: what it stands for, where in the object, and how many nested
    // arrays end with it.
    constexpr std::uint32_t kTokenKind = 0xF00;
    constexpr std::uint32_t kTokenReturns = 0xFF;
    constexpr int kTokenOffsetShift = 12;
    constexpr std::uint32_t kObject = 0x100;
    constexpr std::uint32_t kPersistentObject = 0x200;
    constexpr std::uint32_t kObjectArray = 0x300;
    constexpr std::uint32_t kStructArray = 0x400;
    constexpr std::uint32_t kFixedArray = 0x500;
    constexpr std::uint32_t kDelegate = 0x700;
    constexpr std::uint32_t kStateLocals = 0x800;
    constexpr std::uint32_t kHiddenObject = 0x900;
    constexpr std::uint32_t kHiddenObjectArray = 0xA00;
    constexpr std::uint32_t kKeyedObjectArray = 0xB00;
    // The engine's own limit on arrays within arrays.
    constexpr std::size_t kFrames = 128;

    // References whose object's memory has been asked for and not yet read:
    // the flags of nearly every object referenced are a wait for memory, and
    // this many of those waits overlap.
    constexpr std::uint32_t kWaiting = 16;
    // How far ahead of the object being marked its memory is asked for.
    constexpr std::int32_t kMarkAhead = 16;
    // Objects a thread marks before it asks for more.
    constexpr std::int32_t kMarkedAtOnce = 4096;
    // The same for the objects a thread holds.
    constexpr std::size_t kBodyAhead = 4;
    constexpr std::size_t kCacheLine = 64;
    // Objects a thread holds before it gives some to the others, and how
    // many change hands at a time.
    constexpr std::size_t kHeld = 256;
    constexpr std::size_t kHandful = 64;
    // Fewer objects than this are walked by the game thread alone.
    constexpr std::size_t kWorthSharing = 1024;
    // On a held object's address: its own function for adding references has
    // been called, and its token stream is left to walk. Objects are aligned
    // to more than a byte.
    constexpr std::uintptr_t kOwnReferencesAdded = 1;
    constexpr unsigned kMostHelpers = 7;

    struct Engine {
        std::int32_t* objectsSeen;
        const std::int32_t* objectCount;
        const std::int32_t* firstCollected;
        // Where the pointer to the object table is.
        const BYTE* objectSlots;
        const std::uint32_t* keyTableIndex;
        BYTE* const* classOfClasses;
        const std::int32_t* extraRootCount;
        void* const* const* extraRoots;
        const std::uintptr_t* permanentBegin;
        const std::uintptr_t* permanentEnd;
        void* (*reallocate)(void*, DWORD, DWORD);
        void (*assembleTokens)(UObject*);
        void (*addExtraRoots)(void*, Collector*);
        int (*const* random)();
        ReferencesFunction noReferences;
        // Null if the game has no such function.
        PendingKillFunction flagPendingKill;
    };

    // Game thread.
    Engine g_engine{};
    WalkFunction g_originalWalk = nullptr;
    bool g_lookupDone = false;
    bool g_found = false;
    bool g_attached = false;
    bool g_failed = false;
    std::atomic<Status> g_status{Status::Off};

    template<typename Value>
    Value Load(const void* address) {
        Value value;
        std::memcpy(&value, address, sizeof(value));
        return value;
    }

    template<typename Value>
    void Store(void* address, const Value value) {
        std::memcpy(address, &value, sizeof(value));
    }

    std::uint64_t& Flags(UObject* object) {
        return *reinterpret_cast<std::uint64_t*>(&object->ObjectFlags);
    }

    template<typename Function>
    Function Virtual(UObject* object, const std::size_t slot) {
        return reinterpret_cast<Function>((*reinterpret_cast<void***>(object))[slot]);
    }

    void Prefetch(const void* address, const std::size_t offset = 0) {
        _mm_prefetch(static_cast<const char*>(address) + offset, _MM_HINT_T0);
    }

    const std::uint64_t* KeyTable() {
        const BYTE* threadBlocks = reinterpret_cast<const BYTE*>(__readgsqword(0x58));
        return reinterpret_cast<const std::uint64_t*>(Load<const BYTE*>(threadBlocks + *g_engine.keyTableIndex * sizeof(void*)) + kKeyTableOffset);
    }

    bool PendingKill(UObject* object) {
        const PendingKillFunction pendingKill = Virtual<PendingKillFunction>(object, kPendingKillSlot);
        if (pendingKill == g_engine.flagPendingKill) return (Flags(object) & kPendingKill) != 0;
        return pendingKill(object) != 0;
    }

    // What marking works from, the same for every thread.
    struct MarkJob {
        const std::uint64_t* keys;
        const std::uint64_t* slots;
        BYTE* classOfClasses;
        std::uint64_t keepFlags;
        std::int32_t count;
    };

    // What one thread's marking found.
    struct Marked {
        std::vector<UObject*> kept;
        // Classes whose token streams the engine has yet to assemble.
        std::vector<UObject*> classes;
        std::int32_t seen = 0;
    };

    // Marks the objects from `begin` up to `end` unreachable, apart from the
    // ones the clean-up must keep whatever refers to them.
    void MarkObjects(const MarkJob& job, const std::int32_t begin, const std::int32_t end, Marked& marked) {
        const auto objectAt = [&](const std::int32_t index) { return reinterpret_cast<UObject*>(job.slots[index] ^ job.keys[index & kKeyMask]); };
        for (std::int32_t index = begin; index < end; ++index) {
            if (index + kMarkAhead < job.count) {
                const UObject* ahead = objectAt(index + kMarkAhead);
                Prefetch(ahead);
                Prefetch(ahead, kCacheLine);
            }
            UObject* object = objectAt(index);
            if (!object) continue;
            ++marked.seen;
            std::uint64_t& flags = Flags(object);
            bool keep = (flags & kRootSet) != 0;
            if (!keep) {
                if (PendingKill(object)) flags |= kPendingKill;
                keep = ((flags & job.keepFlags) || job.keepFlags == ~0ull) && !(flags & kPendingKill);
            }
            if (keep) {
                marked.kept.push_back(object);
            } else {
                flags |= kUnreachable;
            }
            BYTE* type = reinterpret_cast<BYTE*>(object->Class);
            if (type == job.classOfClasses && !(flags & kTokensAssembled) && (type[kCastFlagsOffset] & kCastsToClass)) marked.classes.push_back(object);
        }
    }

    // How a reference is cleared when its object is about to be destroyed.
    enum class Reference : std::uint32_t {
        Plain,
        // Kept alive whatever its state.
        Persistent,
        // An object and a function name; the name goes with the object.
        Delegate,
        // A pointer hidden by a key, with the key's number after it.
        Hidden,
        // The same in an array; the engine leaves these as they are.
        HiddenElement,
        // A pointer hidden by the key of its place in an array.
        KeyedElement,
    };

    struct Frame {
        BYTE* data;
        std::int32_t stride;
        std::int32_t count;
        std::uint32_t loopStart;
    };

    // Calls found(slot, object, kind, index) for every reference in the
    // object, as its class's token stream lists them.
    template<typename Found>
    void WalkTokens(UObject* object, const std::uint64_t* keys, Found&& found) {
        const std::uint32_t* tokens = Load<const std::uint32_t*>(reinterpret_cast<const BYTE*>(object->Class) + kTokensOffset);
        Frame frames[kFrames];
        Frame* frame = frames;
        BYTE* data = reinterpret_cast<BYTE*>(object);
        *frame = {data, 0, -1, ~0u};
        std::uint32_t next = 0;
        std::int32_t returns = 0;
        for (;;) {
            std::uint32_t at = next;
            for (std::int32_t returned = 0; returned < returns; ++returned) {
                if (--frame->count > 0) {
                    data = frame->data + frame->stride;
                    frame->data = data;
                    at = frame->loopStart;
                    break;
                }
                --frame;
                data = frame->data;
            }
            next = at + 1;
            const std::uint32_t token = tokens[at];
            BYTE* const field = data + (token >> kTokenOffsetShift);
            returns = token & kTokenReturns;
            // The place a nested array's tokens end, and how many arrays its
            // last token closes.
            const auto readSkip = [&] {
                const std::uint32_t skip = tokens[next];
                const std::uint32_t resolved = ((skip & ~kTokenReturns) + (next << 8)) ^ (skip & kTokenReturns);
                ++next;
                return resolved;
            };
            switch (token & kTokenKind) {
                case kObject:
                    found(field, Load<UObject*>(field), Reference::Plain, 0u);
                    break;
                case kPersistentObject:
                    found(field, Load<UObject*>(field), Reference::Persistent, 0u);
                    break;
                case kObjectArray: {
                    BYTE* item = Load<BYTE*>(field);
                    const std::int32_t count = Load<std::int32_t>(field + sizeof(void*));
                    for (std::int32_t index = 0; index < count; ++index, item += sizeof(UObject*))
                        found(item, Load<UObject*>(item), Reference::Plain, 0u);
                    break;
                }
                case kKeyedObjectArray: {
                    BYTE* item = Load<BYTE*>(field + 0xC);
                    const std::int32_t count = Load<std::int32_t>(field + 0x18);
                    for (std::int32_t index = 0; index < count; ++index, item += sizeof(std::uint64_t))
                        found(item, reinterpret_cast<UObject*>(Load<std::uint64_t>(item) ^ keys[index & kKeyMask]), Reference::KeyedElement, static_cast<std::uint32_t>(index));
                    break;
                }
                case kHiddenObject: {
                    const std::uint32_t key = Load<std::uint32_t>(field + sizeof(std::uint64_t));
                    found(field, reinterpret_cast<UObject*>(Load<std::uint64_t>(field) ^ keys[key & kKeyMask]), Reference::Hidden, key);
                    break;
                }
                case kHiddenObjectArray: {
                    constexpr std::size_t kItemBytes = sizeof(std::uint64_t) + sizeof(std::uint32_t);
                    BYTE* item = Load<BYTE*>(field);
                    const std::int32_t count = Load<std::int32_t>(field + sizeof(void*));
                    for (std::int32_t index = 0; index < count; ++index, item += kItemBytes) {
                        const std::uint32_t key = Load<std::uint32_t>(item + sizeof(std::uint64_t));
                        found(item, reinterpret_cast<UObject*>(Load<std::uint64_t>(item) ^ keys[key & kKeyMask]), Reference::HiddenElement, key);
                    }
                    break;
                }
                case kDelegate:
                    found(field, Load<UObject*>(field), Reference::Delegate, 0u);
                    break;
                case kStructArray: {
                    ++frame;
                    data = Load<BYTE*>(field);
                    frame->data = data;
                    frame->stride = static_cast<std::int32_t>(tokens[next++]);
                    frame->count = Load<std::int32_t>(field + sizeof(void*));
                    const std::uint32_t skip = readSkip();
                    frame->loopStart = next;
                    returns = 0;
                    if (frame->count == 0) {
                        next = skip >> 8;
                        returns = static_cast<std::int32_t>(tokens[next - 1] & kTokenReturns) - static_cast<std::int32_t>(skip & kTokenReturns);
                    }
                    break;
                }
                case kFixedArray:
                    ++frame;
                    frame->data = data;
                    frame->stride = static_cast<std::int32_t>(tokens[next++]);
                    frame->count = static_cast<std::int32_t>(tokens[next++]);
                    frame->loopStart = next;
                    returns = 0;
                    break;
                case kStateLocals: {
                    const std::uint32_t skip = readSkip();
                    const BYTE* state = Load<const BYTE*>(&object->StateFrame);
                    BYTE* locals = state ? Load<BYTE*>(state + kStateLocalsOffset) : nullptr;
                    returns = 0;
                    if (!locals) {
                        next = skip >> 8;
                        break;
                    }
                    ++frame;
                    data = locals;
                    *frame = {locals, 0, 0, ~0u};
                    break;
                }
                default:
                    return;
            }
        }
    }

    class SpinLock {
    public:
        void lock() {
            while (busy_.test_and_set(std::memory_order_acquire))
                _mm_pause();
        }
        void unlock() {
            busy_.clear(std::memory_order_release);
        }

    private:
        std::atomic_flag busy_;
    };

    // The objects found in use that no thread has taken up yet, and who is
    // working. While `open`, helpers take objects from it.
    struct Pile {
        SpinLock lock;
        std::vector<UObject*> objects;
        std::size_t count = 0;
        // Helpers that hold objects.
        unsigned busy = 0;
        // Changed with the lock held.
        std::atomic<bool> open{false};
        // `count`, to look at without the lock.
        std::atomic<std::size_t> waiting{0};

        void Add(UObject* const* added, const std::size_t addedCount) {
            if (!addedCount) return;
            const std::lock_guard guard(lock);
            if (count + addedCount > objects.size()) objects.resize(count + addedCount);
            std::memcpy(objects.data() + count, added, addedCount * sizeof(UObject*));
            count += addedCount;
            waiting.store(count, std::memory_order_relaxed);
        }

        // With the lock held.
        std::size_t Take(UObject** taken) {
            const std::size_t takenCount = (std::min)(count, kHandful);
            count -= takenCount;
            std::memcpy(taken, objects.data() + count, takenCount * sizeof(UObject*));
            waiting.store(count, std::memory_order_relaxed);
            return takenCount;
        }
    };

    // One thread's part of a walk.
    class alignas(kCacheLine) Walker {
    public:
        // `collector` is for the game thread's walker alone.
        void Begin(Pile* pile, const std::uint64_t* keys, Collector* collector, const bool hasHelpers) {
            pile_ = pile;
            keys_ = keys;
            collector_ = collector;
            hasHelpers_ = hasHelpers;
            permanentBegin_ = *g_engine.permanentBegin;
            permanentEnd_ = *g_engine.permanentEnd;
            held_ = 0;
            first_ = last_ = 0;
            aside.clear();
            marked.kept.clear();
            marked.classes.clear();
            marked.seen = 0;
        }

        std::size_t Held() const {
            return held_;
        }

        // Takes objects from the pile when it holds none, as a helper if the
        // pile is open to them. Returns whether it got any.
        bool Take(const bool asHelper) {
            if (pile_->waiting.load(std::memory_order_relaxed) == 0) return false;
            if (asHelper && !pile_->open.load(std::memory_order_relaxed)) return false;
            const std::lock_guard guard(pile_->lock);
            if (asHelper && !pile_->open.load(std::memory_order_relaxed)) return false;
            held_ = pile_->Take(objects_);
            if (asHelper && held_) ++pile_->busy;
            return held_ != 0;
        }

        // Walks the objects held and all that is found from them. With
        // `together`, other threads are walking too: objects whose class adds
        // references through a function of its own are set aside, and the
        // pile is kept from running dry. Without, it returns early once the
        // pile holds enough for the helpers.
        void Walk(const bool together) {
            for (;;) {
                while (held_) {
                    const std::size_t waiting = pile_->waiting.load(std::memory_order_relaxed);
                    if (together) {
                        if (waiting == 0 && held_ >= 2 * kHandful) Share(kHandful);
                    } else if (hasHelpers_ && waiting >= kWorthSharing) {
                        return;
                    }
                    if (held_ > kBodyAhead) {
                        const UObject* ahead = objects_[held_ - 1 - kBodyAhead];
                        Prefetch(ahead);
                        Prefetch(ahead, kCacheLine);
                    }
                    WalkObject(objects_[--held_], together);
                }
                SettleAll();
                if (!held_) return;
            }
        }

        // Game thread, while no other thread walks: calls the object's own
        // function for adding references, if its class has one, and holds
        // what it adds.
        void AddOwnReferences(UObject* object) {
            const ReferencesFunction references = Virtual<ReferencesFunction>(object, kReferencesSlot);
            if (references == g_engine.noReferences) return;
            // The function may read references that wait to be cleared.
            SettleAll();
            collector_->current = object;
            collector_->count = 0;
            references(object, collector_);
            for (std::int32_t index = 0; index < collector_->count; ++index)
                Hold(collector_->objects[index]);
        }

        // Holds an object whose own function has been called, for its token
        // stream to be walked by any thread.
        void HoldForTokens(UObject* object) {
            Hold(reinterpret_cast<UObject*>(reinterpret_cast<std::uintptr_t>(object) | kOwnReferencesAdded));
        }

        void SettleAll() {
            while (first_ != last_)
                Settle(waiting_[first_++ % kWaiting]);
        }

        // Objects with a function that adds references, left for the game
        // thread.
        std::vector<UObject*> aside;
        Marked marked;

    private:
        struct Waiting {
            BYTE* slot;
            UObject* object;
            Reference kind;
            std::uint32_t index;
        };

        void WalkObject(UObject* held, const bool together) {
            const auto address = reinterpret_cast<std::uintptr_t>(held);
            UObject* object = reinterpret_cast<UObject*>(address & ~kOwnReferencesAdded);
            if (!(address & kOwnReferencesAdded)) {
                if (together) {
                    if (Virtual<ReferencesFunction>(object, kReferencesSlot) != g_engine.noReferences) {
                        aside.push_back(object);
                        return;
                    }
                } else {
                    AddOwnReferences(object);
                }
            }
            WalkTokens(object, keys_, [this](BYTE* slot, UObject* found, const Reference kind, const std::uint32_t index) { Found(slot, found, kind, index); });
        }

        void Found(BYTE* slot, UObject* object, const Reference kind, const std::uint32_t index) {
            const auto address = reinterpret_cast<std::uintptr_t>(object);
            // Objects in the permanent pool are never collected.
            if (!object || (address >= permanentBegin_ && address < permanentEnd_)) return;
            Prefetch(&object->ObjectFlags);
            if (last_ - first_ == kWaiting) Settle(waiting_[first_++ % kWaiting]);
            waiting_[last_++ % kWaiting] = {slot, object, kind, index};
        }

        void Settle(const Waiting& reference) {
            std::uint64_t& flags = Flags(reference.object);
            if ((flags & kPendingKill) && reference.kind != Reference::Persistent) {
                Clear(reference);
                return;
            }
            // Whoever clears the mark walks the object.
            if (!(flags & kUnreachable) || !_interlockedbittestandreset64(reinterpret_cast<long long*>(&flags), kUnreachableBit)) return;
            Prefetch(&reference.object->Class);
            Prefetch(reference.object, 2 * kCacheLine);
            Hold(reference.object);
        }

        void Hold(UObject* object) {
            if (held_ == kHeld) Share(kHeld / 2);
            objects_[held_++] = object;
        }

        void Share(const std::size_t count) {
            held_ -= count;
            pile_->Add(objects_ + held_, count);
        }

        void Clear(const Waiting& reference) {
            BYTE* slot = reference.slot;
            switch (reference.kind) {
                case Reference::Plain:
                    Store<UObject*>(slot, nullptr);
                    break;
                case Reference::Delegate:
                    Store<UObject*>(slot, nullptr);
                    Store<std::uint64_t>(slot + sizeof(UObject*), 0);
                    break;
                case Reference::Hidden: {
                    BYTE* key = slot + sizeof(std::uint64_t);
                    // A pointer without a key gets one before it is cleared.
                    if (Load<std::uint32_t>(key) == 0) Store<std::uint32_t>(key, (std::min)((static_cast<std::uint32_t>((*g_engine.random)()) & kKeyMask) + 1, kKeyMask));
                    Store<std::uint64_t>(slot, keys_[Load<std::uint32_t>(key) & kKeyMask]);
                    break;
                }
                case Reference::KeyedElement:
                    Store<std::uint64_t>(slot, keys_[reference.index & kKeyMask]);
                    break;
                case Reference::HiddenElement:
                    // The engine draws a number here and clears nothing.
                    if (reference.index == ~0u) (*g_engine.random)();
                    break;
                case Reference::Persistent:
                    break;
            }
        }

        Pile* pile_ = nullptr;
        const std::uint64_t* keys_ = nullptr;
        Collector* collector_ = nullptr;
        bool hasHelpers_ = false;
        std::uintptr_t permanentBegin_ = 0;
        std::uintptr_t permanentEnd_ = 0;
        std::size_t held_ = 0;
        std::uint32_t first_ = 0;
        std::uint32_t last_ = 0;
        Waiting waiting_[kWaiting];
        UObject* objects_[kHeld];
    };

    // The game thread and its helpers. Helpers sleep between clean-ups.
    class Crew {
    public:
        ~Crew() {
            Stop();
        }

        // Game thread, before the first clean-up it is to do: starts the
        // helpers.
        void Start() {
            const unsigned processors = std::thread::hardware_concurrency();
            // Half the logical processors at most, and the game thread is one.
            const unsigned helpers = (std::min)(processors / 2, kMostHelpers + 1);
            walkers_ = std::make_unique<Walker[]>(helpers > 1 ? helpers : 1);
            const std::uint32_t round = round_.load(std::memory_order_acquire);
            for (unsigned helper = 1; helper < helpers; ++helper)
                helpers_.emplace_back([this, helper, round](const std::stop_token stop) { Help(walkers_[helper], round, stop); });
        }

        // Game thread.
        void Stop() {
            for (std::jthread& helper : helpers_)
                helper.request_stop();
            round_.fetch_add(1, std::memory_order_release);
            round_.notify_all();
            helpers_.clear();
        }

        // Game thread: marks the objects the clean-up may collect, then
        // clears the mark on every one that an object in use refers to.
        void FindObjectsInUse(Collector* collector, const std::uint64_t keepFlags, const std::uint64_t* keys) {
            const bool hasHelpers = !helpers_.empty();
            const std::size_t walkers = helpers_.size() + 1;
            Walker& own = walkers_[0];
            for (std::size_t walker = 0; walker < walkers; ++walker)
                walkers_[walker].Begin(&pile_, keys, walker == 0 ? collector : nullptr, hasHelpers);

            mark_ = {keys, Load<const std::uint64_t*>(g_engine.objectSlots), *g_engine.classOfClasses, keepFlags, *g_engine.objectCount};
            // The end last: it is what lets a helper in.
            markNext_.store(*g_engine.firstCollected, std::memory_order_release);
            markEnd_.store(mark_.count, std::memory_order_release);
            if (hasHelpers) {
                collecting_.store(true, std::memory_order_release);
                round_.fetch_add(1, std::memory_order_release);
                round_.notify_all();
            }
            Mark(own);
            while (marking_.load(std::memory_order_acquire) != 0)
                _mm_pause();
            markEnd_.store(0, std::memory_order_release);
            std::int32_t seen = 0;
            for (std::size_t walker = 0; walker < walkers; ++walker) {
                const Marked& marked = walkers_[walker].marked;
                seen += marked.seen;
                pile_.Add(marked.kept.data(), marked.kept.size());
                for (UObject* type : marked.classes)
                    g_engine.assembleTokens(type);
            }
            *g_engine.objectsSeen = seen;

            for (std::int32_t index = 0; index < *g_engine.extraRootCount; ++index)
                g_engine.addExtraRoots((*g_engine.extraRoots)[index], collector);
            pile_.Add(collector->objects, static_cast<std::size_t>(collector->count));

            for (;;) {
                if (hasHelpers && pile_.waiting.load(std::memory_order_relaxed) + own.Held() >= kWorthSharing) WalkTogether(own);
                own.SettleAll();
                if (!own.Held() && !own.Take(false)) break;
                own.Walk(false);
            }
            collecting_.store(false, std::memory_order_release);
        }

    private:
        // Any thread: marks objects, a stretch at a time, until none are
        // left.
        void Mark(Walker& walker) {
            marking_.fetch_add(1, std::memory_order_acq_rel);
            for (;;) {
                const std::int32_t begin = markNext_.fetch_add(kMarkedAtOnce, std::memory_order_acq_rel);
                const std::int32_t end = markEnd_.load(std::memory_order_acquire);
                if (begin >= end) break;
                MarkObjects(mark_, begin, (std::min)(begin + kMarkedAtOnce, end), walker.marked);
            }
            marking_.fetch_sub(1, std::memory_order_release);
        }

        // Every thread walks until nothing is left but the objects set
        // aside, which the game thread then does alone.
        void WalkTogether(Walker& own) {
            {
                const std::lock_guard guard(pile_.lock);
                pile_.open.store(true, std::memory_order_relaxed);
            }
            for (;;) {
                own.Walk(true);
                if (own.Take(false)) continue;
                {
                    const std::lock_guard guard(pile_.lock);
                    if (pile_.count == 0 && pile_.busy == 0) {
                        pile_.open.store(false, std::memory_order_relaxed);
                        break;
                    }
                }
                _mm_pause();
            }
            for (std::size_t walker = 0; walker <= helpers_.size(); ++walker) {
                std::vector<UObject*>& aside = walkers_[walker].aside;
                for (std::size_t place = 0; place < aside.size(); ++place) {
                    if (place + kBodyAhead < aside.size()) {
                        Prefetch(aside[place + kBodyAhead]);
                        Prefetch(aside[place + kBodyAhead], kCacheLine);
                    }
                    own.AddOwnReferences(aside[place]);
                    own.HoldForTokens(aside[place]);
                }
                aside.clear();
            }
        }

        void Help(Walker& walker, std::uint32_t seen, const std::stop_token stop) {
            // The game thread waits for whatever a helper has taken, so a
            // helper must not be the one left waiting for a processor.
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
            for (;;) {
                round_.wait(seen, std::memory_order_acquire);
                seen = round_.load(std::memory_order_acquire);
                if (stop.stop_requested()) return;
                while (collecting_.load(std::memory_order_acquire)) {
                    if (markNext_.load(std::memory_order_acquire) < markEnd_.load(std::memory_order_acquire)) {
                        Mark(walker);
                        continue;
                    }
                    if (!walker.Take(true)) {
                        _mm_pause();
                        continue;
                    }
                    walker.Walk(true);
                    const std::lock_guard guard(pile_.lock);
                    --pile_.busy;
                }
            }
        }

        Pile pile_;
        std::unique_ptr<Walker[]> walkers_;
        MarkJob mark_{};
        // The next object to mark and the end of them; no end, nothing to
        // mark.
        std::atomic<std::int32_t> markNext_{0};
        std::atomic<std::int32_t> markEnd_{0};
        // Threads that may be marking.
        std::atomic<unsigned> marking_{0};
        std::atomic<std::uint32_t> round_{0};
        std::atomic<bool> collecting_{false};
        std::vector<std::jthread> helpers_; // Last: joins before the state above is destroyed.
    };

    Crew g_crew;

    void FindObjectsInUse(Collector* collector, const std::uint64_t keepFlags) {
        collector->current = nullptr;
        collector->count = 0;
        const std::int32_t capacity = *g_engine.objectCount - *g_engine.firstCollected + 2;
        if (collector->capacity != capacity) {
            collector->capacity = capacity;
            if (collector->objects || capacity) collector->objects = static_cast<UObject**>(g_engine.reallocate(collector->objects, capacity * sizeof(UObject*), sizeof(UObject*)));
        }
        g_crew.FindObjectsInUse(collector, keepFlags, KeyTable());
    }

    void HookedWalk(Collector* collector, const std::uint64_t keepFlags) {
        // The engine makes the class of classes during its first clean-up.
        if (!*g_engine.classOfClasses) {
            g_originalWalk(collector, keepFlags);
            return;
        }
        FindObjectsInUse(collector, keepFlags);
    }

    // The address an instruction names relative to the one after it.
    template<typename Target>
    Target Named(const BYTE* instruction, const std::size_t displacementAt, const std::size_t length) {
        return reinterpret_cast<Target>(const_cast<BYTE*>(instruction) + length + Load<std::int32_t>(instruction + displacementAt));
    }

    bool FindEngine() {
        if (g_lookupDone) return g_found;
        g_lookupDone = true;
        const BYTE* walk = ModuleScanner::FindPattern(kWalkPattern, L"Paladins.exe");
        if (!walk || EngineCode::Hash(walk, kWalkBytes) != kWalkHash) return false;
        Engine& engine = g_engine;
        engine.objectsSeen = Named<std::int32_t*>(walk + kObjectsSeenAt, 2, 10);
        engine.objectCount = Named<const std::int32_t*>(walk + kObjectCountAt, 2, 6);
        engine.firstCollected = Named<const std::int32_t*>(walk + kFirstCollectedAt, 2, 6);
        engine.reallocate = RelativeAddress::ResolveCallTarget<decltype(engine.reallocate)>(walk + kReallocateAt);
        engine.classOfClasses = RelativeAddress::ResolveRipRelativeTarget<BYTE* const*>(walk + kClassOfClassesAt);
        engine.noReferences = RelativeAddress::ResolveCallTarget<ReferencesFunction>(walk + kNoReferencesAt);
        engine.keyTableIndex = Named<const std::uint32_t*>(walk + kKeyTableAt, 2, 6);
        engine.objectSlots = RelativeAddress::ResolveRipRelativeTarget<const BYTE*>(walk + kObjectSlotsAt);
        engine.assembleTokens = RelativeAddress::ResolveCallTarget<decltype(engine.assembleTokens)>(walk + kAssembleTokensAt);
        engine.extraRootCount = Named<const std::int32_t*>(walk + kExtraRootCountAt, 2, 6);
        engine.extraRoots = RelativeAddress::ResolveRipRelativeTarget<void* const* const*>(walk + kExtraRootsAt);
        engine.addExtraRoots = RelativeAddress::ResolveCallTarget<decltype(engine.addExtraRoots)>(walk + kAddExtraRootsAt);
        engine.permanentBegin = RelativeAddress::ResolveRipRelativeTarget<const std::uintptr_t*>(walk + kPermanentBeginAt);
        engine.permanentEnd = RelativeAddress::ResolveRipRelativeTarget<const std::uintptr_t*>(walk + kPermanentEndAt);
        engine.random = Named<decltype(engine.random)>(walk + kRandomAt, 2, 6);
        engine.flagPendingKill = reinterpret_cast<PendingKillFunction>(ModuleScanner::FindPattern(kFlagPendingKillPattern, L"Paladins.exe"));
        // A class without references of its own shares one empty function.
        constexpr BYTE kReturn = 0xC2;
        if (*reinterpret_cast<const BYTE*>(engine.noReferences) != kReturn) return false;
        g_originalWalk = reinterpret_cast<WalkFunction>(const_cast<BYTE*>(walk));
        g_found = true;
        return true;
    }
} // namespace

namespace CleanupWalk {
    void Update(const bool enabled) {
        if (enabled == g_attached || g_failed) return;
        if (enabled && !FindEngine()) {
            g_failed = true;
            g_status.store(Status::Unsupported, std::memory_order_relaxed);
            return;
        }
        if (enabled) g_crew.Start();
        DetourTransaction transaction("Performance clean-up walk", DetourTransaction::Threads::All);
        if (enabled) {
            transaction.Attach(&g_originalWalk, HookedWalk);
        } else {
            transaction.Detach(&g_originalWalk, HookedWalk);
        }
        if (!transaction.Commit()) {
            g_failed = true;
            if (enabled) g_crew.Stop();
            g_status.store(g_attached ? Status::Active : Status::Unsupported, std::memory_order_relaxed);
            return;
        }
        g_attached = enabled;
        if (!enabled) g_crew.Stop();
        g_status.store(enabled ? Status::Active : Status::Off, std::memory_order_relaxed);
    }

    Status CurrentStatus() {
        return g_status.load(std::memory_order_relaxed);
    }
} // namespace CleanupWalk
