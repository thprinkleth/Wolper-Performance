#pragma once

#include "src/Overlay/OverlayPlacement.h"

namespace PerformanceProduct {
    enum class Position : int {
        TopLeft = 0,
        TopRight = 1,
        BottomLeft = 2,
        BottomRight = 3,
        TopMiddle = 4,
        BottomMiddle = 5,
        LeftMiddle = 6,
        RightMiddle = 7,
        // Wherever the player dragged the panel to.
        Custom = 8,
    };

    enum class Layout : int {
        Compact = 0,
        Expanded = 1,
    };

    // How often something updates: every frame, or at the monitor's refresh
    // rate, half of it, or a quarter.
    enum class UpdateRate : int {
        EveryFrame = 0,
        Monitor = 1,
        Half = 2,
        Quarter = 3,
    };

    // An engine switch the game reads from its launch options or settings
    // file: the game's own value, or forced on or off.
    enum class EngineSwitch : int {
        GameDefault = 0,
        On = 1,
        Off = 2,
    };

    // Which threads spin briefly before sleeping in engine event waits.
    enum class FastEvents : int {
        Off = 0,
        GameThread = 1,
        AllThreads = 2,
    };

    // Priority of the thread that runs the game.
    enum class GamePriority : int {
        Default = 0,
        AboveNormal = 1,
        High = 2,
    };

    // When the game frees the memory of objects it no longer needs.
    enum class MemoryCleanup : int {
        GameDefault = 0,
        Rarely = 1,
        // Retired: no clean-up until the match ended. Only matches saved
        // before Smart replaced it still name it.
        AfterMatch = 2,
        // While the player is out of the fight, at least every two minutes.
        Smart = 3,
    };

    // How long other players' drawn bodies take to reach each position the
    // server sends for them: the game's eighth of a second, or less.
    enum class Smoothing : int {
        Game = 0,
        Half = 1,
        Quarter = 2,
        None = 3,
    };

    // Every option a boost profile sets.
    struct BoostSettings {
        bool dedicatedCore = false;
        // Logical processor for the game thread; -1 picks the quietest core.
        int dedicatedCpu = -1;
        // A second reserved core for the thread that draws; -1 picks it.
        bool dedicatedRenderCore = false;
        int dedicatedRenderCpu = -1;
        // Keeps the whole game on the cores with extra cache (the die with 3D
        // V-Cache on a two-die Ryzen X3D) and, with clearReservedCores, other
        // programs off all of them.
        bool cacheCores = false;
        // Keeps the user's other programs off the game's cores.
        bool clearReservedCores = false;
        // The automatic pick stays away from cores that service devices.
        bool avoidInterruptCores = true;
        // How often the in-match HUD updates its values.
        UpdateRate hudRefresh = UpdateRate::EveryFrame;
        // In a match the HUD goes to the graphics thread once per refresh of
        // the monitor instead of every frame.
        bool hudAtScreenRate = false;
        // Hands the HUD to the graphics thread only when it changed.
        bool reuseUnchangedHud = false;
        // With reuseUnchangedHud, the graphics thread reuses its last drawing
        // of the HUD until the HUD changes.
        bool reuseHudPicture = false;
        // How often characters and objects other than the player's own
        // animate and the lighting on them updates.
        UpdateRate animationRate = UpdateRate::EveryFrame;
        UpdateRate lightingRate = UpdateRate::EveryFrame;
        // Animation, lighting, and effects of other actors nobody can see
        // update 30 times a second.
        bool outOfSight = false;
        // The player's own third-person body, which the game hides in first
        // person, animates once per refresh of the monitor.
        bool ownHiddenBody = false;
        // A character whose animation was held this frame keeps its bounds,
        // moved along with it, instead of having them worked out again.
        bool reuseBounds = false;
        // Decorative map particle emitters (AEmitter) update 15 times a second.
        bool ambientMapEffects = false;
        // Disables camera effects and extra lighting still left on at Low
        // settings (depth of field, blurs, bloom, ragdolls, foliage sway,
        // shadows, and dynamic lights). Nothing that can hide a player, such
        // as fog, foliage, props, or distortion, is touched.
        bool stripVisualClutter = false;
        // Skips the Early-Z depth-only pre-pass (GEarlyZPassMode = 0) so opaque
        // meshes are submitted once in the base pass instead of twice.
        bool skipDepthPrePass = false;
        MemoryCleanup memoryCleanup = MemoryCleanup::GameDefault;
        // A clean-up finds the objects still in use with this module's walk
        // in place of the engine's, on several threads.
        bool fasterCleanup = false;
        // Decals find the triangles they cover with this module's walk of
        // the mesh in place of the engine's.
        bool fasterDecals = false;
        // Serves the game's memory requests from mimalloc.
        bool fastAllocator = false;
        // No texture memory budget, and textures seen in the last five minutes
        // stay at full detail; only on graphics cards with 4 GB or more. Match
        // records show it doubling the game's memory (about 2.7 to 5.7 GB).
        bool keepTexturesLoaded = false;
        GamePriority gamePriority = GamePriority::Default;
        // Opts the game out of Windows power throttling (EcoQoS).
        bool fullSpeedInBackground = false;
        // Registers the game and graphics threads with Windows MMCSS ("Games").
        bool gameScheduling = false;
        // The game and render threads no longer step aside for other
        // programs' threads with Sleep(0).
        bool holdProcessor = false;
        // Reads the counters behind the game's CPU usage checks on another
        // thread.
        bool backgroundUsageChecks = false;
        // Hides typing pop-ups on keyboard messages and at most every 100 ms
        // instead of for every window message.
        bool fewerPopupChecks = false;
        // While the mouse aims, the pointer's position is taken from Windows
        // 20 times a second instead of 250. In no profile until it has been
        // played with: it changes how the game takes input messages.
        bool fewerMouseMessages = false;
        // Texture streaming, navigation, and sound positions update at fixed
        // rates instead of every frame in a match.
        bool fewerBackgroundUpdates = false;
        // Animation and effect updates go to helper threads in a few bigger
        // jobs instead of one job each.
        bool fewerHelperJobs = false;
        // Script calls reuse earlier function lookups instead of searching
        // every parent class each time.
        bool scriptCallCache = false;
        // Script variable reads copy plain values themselves instead of
        // through the engine's virtual property copy.
        bool scriptVariables = false;
        // DirectInput controllers stay acquired between frames instead of
        // being released and acquired again every frame.
        bool fasterControllerPolling = false;
        // The game looks up its servers every 10 minutes outside matches and
        // never during a match.
        bool fewerServerLookups = false;
        // Stops D3D11 query wait loops from flushing commands on every spin.
        bool fasterGpuSync = false;
        // Caches Direct3D 11 state lookups and immediate-context bindings.
        bool d3d11StateCache = false;
        // Upgrades zero/low-spin critical sections to spin briefly before sleeping.
        bool spinLocks = false;
        // The render thread watches for new commands for a moment before it
        // sleeps, and the game thread wakes it only when it may be asleep.
        bool renderHandOff = false;
        // The game's flip swap chain gets a frame queue of one; takes effect
        // on next start.
        bool flipPresentation = false;
        // Waits before input sampling for as long as the frame would
        // otherwise wait for the render thread and the GPU at its end.
        bool lowLatency = false;
        // Parallel actor tick, as the -ASYNCTICK= launch option sets it.
        EngineSwitch asyncTick = EngineSwitch::GameDefault;
        // OneFrameThreadLag: the game thread starts the next frame while the
        // render thread still draws the last one.
        EngineSwitch threadLag = EngineSwitch::GameDefault;
        FastEvents fastEvents = FastEvents::Off;
        // How long a spinning thread keeps checking for work before it sleeps.
        int fastEventsAwakeMicroseconds = 40;

        bool operator==(const BoostSettings&) const = default;
    };

    // Every profile but Custom sets all boost options; Custom leaves them to
    // the user. The values are saved in settings and match history: 1 and 2
    // were the retired Light and Medium, and Maximum keeps High's value and
    // options.
    enum class BoostProfile : int {
        Off = 0,
        Maximum = 3,
        Custom = 4,
        Recommended = 5,
        Minimal = 6,
    };

    // The options a profile sets. Off and Custom return the defaults.
    BoostSettings BoostPreset(BoostProfile profile);
    // Updates a second for a rate on a monitor that refreshes `monitorHertz`
    // times a second, or zero for every frame. An unknown monitor rate counts
    // as 60.
    float UpdatesPerSecond(UpdateRate rate, unsigned monitorHertz);
    // Updates a second of the player's own hidden body: the monitor's refresh
    // rate, and never fewer than 120.
    float HiddenBodyUpdatesPerSecond(unsigned monitorHertz);
    // A saved profile value; Light and Medium read as `retired`, unknown
    // values as Off.
    BoostProfile SavedBoostProfile(int value, BoostProfile retired);

    // The time a smoothing choice gives the game, in seconds.
    float SmoothingSeconds(Smoothing smoothing);

    inline constexpr float MinFrameRateLimit = 60.0f;
    inline constexpr float MaxFrameRateLimit = 1500.0f;

    // Lines of the History view's graph.
    struct HistorySeries {
        bool averageFps = true;
        bool onePercentLow = true;
        bool pointOnePercentLow = true;
        bool worstFrame = false;
        bool hitches = true;
        bool stability = false;
        bool ping = false;
        bool memory = false;
        // The strip of Boost profiles under the lines.
        bool boost = true;
    };

    struct State {
        bool enabled = true;
        Position position = Position::BottomMiddle;
        OverlayPlacement::Spot customSpot;
        Layout layout = Layout::Compact;
        float opacity = 0.94f;
        int targetFps = 144;
        int updateIntervalMs = 250;

        // A new install shows the simple panel: FPS and ping.
        bool showFps = true;
        bool showRollingTenSecondAverageFps = false;
        bool showFrameTime = false;
        bool showGpuTime = false;
        bool showGameTime = false;
        bool showAverageFps = false;
        bool showHighestFps = false;
        bool showOnePercentLow = false;
        bool showPointOnePercentLow = false;
        bool showWorstFrame = false;
        bool showGraph = false;
        bool showHitches = false;
        bool showStability = false;

        bool showPing = true;
        bool showPingStats = false;
        // Position updates a second the server sends for other players, and
        // on the expanded panel the slowest player, jitter, and corrections.
        bool showPlayerUpdates = false;
        bool showPlayerUpdateStats = false;
        bool showMatchTime = false;

        bool showCpu = false;
        bool showMemory = false;
        bool showVram = false;
        bool showGpu = false;
        bool showDisplay = false;

        // A new install starts on Recommended.
        BoostProfile boostProfile = BoostProfile::Recommended;
        // What the game runs with: the profile's preset, or the user's own
        // choices under Custom.
        BoostSettings boost = BoostPreset(BoostProfile::Recommended);
        // The setup sheet was answered; until then it opens over the page
        // the first time the page shows.
        bool setupDone = false;
        // Frame rate limits of our own, outside matches, in them, and while
        // another window is in front, kept apart from the profiles; 0 is no
        // limit.
        float menuFrameRateLimit = 320.0f;
        float matchFrameRateLimit = 0.0f;
        float backgroundFrameRateLimit = 60.0f;
        // Apart from the profiles: it changes where players are drawn, not
        // how fast the game runs.
        Smoothing positionSmoothing = Smoothing::Half;

        // Each finished match is saved for the History view.
        bool saveMatches = true;
        // A saved match also says what its slow frames were spent on.
        bool slowFrameCauses = true;
        HistorySeries history;
    };

    extern State state;
} // namespace PerformanceProduct
