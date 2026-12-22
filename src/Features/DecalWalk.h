#pragma once

// A decal on a static mesh, a bullet mark on a wall, is built from the
// mesh's triangles inside the decal's box, which the engine finds by walking
// the mesh's triangle tree. This does that walk in place of the engine's,
// with the same triangles in less time.
namespace DecalWalk {
    enum class Status {
        Off,
        Active,
        // This game build's walk is not the one this was written against.
        Unsupported,
    };

    // Game thread.
    void Update(bool enabled);
    Status CurrentStatus();
} // namespace DecalWalk
