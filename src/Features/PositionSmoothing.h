#pragma once

// How long other players' drawn bodies take to reach each position the
// server sends for them.
namespace PositionSmoothing {
    // The game's own time, TgPawn's default for every champion.
    inline constexpr float GameSeconds = 0.125f;

    // Game thread, once per frame. GameSeconds leaves the game alone, and
    // puts its time back after a shorter one.
    void Update(float seconds, bool inMatch);
} // namespace PositionSmoothing
