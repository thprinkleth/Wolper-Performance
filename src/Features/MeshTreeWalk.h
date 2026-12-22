#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <emmintrin.h>
#include <vector>

// The engine's search of a static mesh's triangle tree for the triangles
// inside a set of planes, as a decal's box is. Each node of the tree is six
// bytes that place its two children's boxes inside its own, and the
// triangles of a node are split in half between its children. The engine
// walks it with one function call per node and tests the planes one at a
// time, each step waiting for the one before. This takes the tree a level at
// a time, so that the processor works on several nodes at once, and tests
// eight planes together. The arithmetic and the triangle runs it reports are
// the engine's, to the bit and in its order.
namespace MeshTreeWalk {
    // The engine's own layouts.
#pragma pack(push, 4)
    struct Node {
        // Lowest corner, then highest.
        float box[6];
        float unused[2];
        std::int32_t index;
        std::int32_t firstTriangle;
        std::int32_t triangles;
    };

    struct NodeBytes {
        const std::uint8_t* data;
        std::int32_t count;
    };

    struct Runs {
        std::uint32_t* data;
        std::int32_t count;
        std::int32_t capacity;
    };

    struct Query {
        std::uint8_t unused[0x10];
        const NodeBytes* nodes;
        std::uint8_t unused2[8];
        const float* planes;
        std::int32_t planeCount;
        std::uint8_t unused3[4];
        Runs* runs;
        std::int32_t triangles;
    };
#pragma pack(pop)
    static_assert(offsetof(Node, index) == 0x20 && offsetof(Node, triangles) == 0x28);
    static_assert(offsetof(Query, nodes) == 0x10 && offsetof(Query, planes) == 0x20 && offsetof(Query, planeCount) == 0x28);
    static_assert(offsetof(Query, runs) == 0x30 && offsetof(Query, triangles) == 0x38);

    // The engine's array growth, which the runs are added with.
    struct Memory {
        std::int32_t (*grow)(std::int32_t count, std::int32_t capacity, std::int32_t itemBytes);
        void* (*reallocate)(void* memory, unsigned long bytes, unsigned long alignment);
    };

    constexpr std::int32_t kMostPlanes = 8;
    constexpr std::int32_t kBytesPerNode = 6;

    namespace Detail {
        struct Planes {
            __m128 x[2], y[2], z[2], w[2];
            // Without their signs.
            __m128 sizeX[2], sizeY[2], sizeZ[2];
        };

        inline __m128 Float(const std::uint32_t bits) {
            return _mm_castsi128_ps(_mm_set1_epi32(static_cast<int>(bits)));
        }

        inline bool Inside(const __m128 low, const __m128 high, const Planes& planes) {
            const __m128 extent = _mm_mul_ps(_mm_sub_ps(high, low), _mm_set1_ps(0.5f));
            const __m128 centre = _mm_add_ps(low, extent);
            const __m128 size = _mm_and_ps(extent, Float(0x7FFFFFFF));
            const __m128 sizeX = _mm_shuffle_ps(size, size, _MM_SHUFFLE(0, 0, 0, 0));
            const __m128 sizeY = _mm_shuffle_ps(size, size, _MM_SHUFFLE(1, 1, 1, 1));
            const __m128 sizeZ = _mm_shuffle_ps(size, size, _MM_SHUFFLE(2, 2, 2, 2));
            const __m128 centreX = _mm_shuffle_ps(centre, centre, _MM_SHUFFLE(0, 0, 0, 0));
            const __m128 centreY = _mm_shuffle_ps(centre, centre, _MM_SHUFFLE(1, 1, 1, 1));
            const __m128 centreZ = _mm_shuffle_ps(centre, centre, _MM_SHUFFLE(2, 2, 2, 2));
            __m128 outside = _mm_setzero_ps();
            for (int group = 0; group < 2; ++group) {
                // Added in the engine's order, so both round alike. The
                // engine drops the sign of each product; the product of two
                // sizes is the same number.
                const __m128 reach = _mm_add_ps(_mm_add_ps(_mm_mul_ps(sizeY, planes.sizeY[group]), _mm_mul_ps(sizeX, planes.sizeX[group])), _mm_mul_ps(sizeZ, planes.sizeZ[group]));
                const __m128 distance = _mm_sub_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(centreY, planes.y[group]), _mm_mul_ps(centreX, planes.x[group])), _mm_mul_ps(centreZ, planes.z[group])), planes.w[group]);
                outside = _mm_or_ps(outside, _mm_cmpgt_ps(distance, reach));
            }
            return _mm_movemask_ps(outside) == 0;
        }

        inline __m128 Corner(const float* corner) {
            return _mm_setr_ps(corner[0], corner[1], corner[2], 0.f);
        }
    } // namespace Detail

    // A node inside the planes.
    struct Found {
        __m128 low;
        __m128 high;
        std::int32_t index;
        std::int32_t firstTriangle;
        std::int32_t triangles;
    };

    // Room for the nodes of two levels, kept from one walk to the next.
    struct Levels {
        std::vector<Found> current;
        std::vector<Found> next;
    };

    // Whether Walk can stand in for the engine's walk of this query.
    inline bool Supports(const std::uint8_t* bytes, const Node& root, const Query& query) {
        return query.planeCount <= kMostPlanes && root.index >= 0 && bytes == query.nodes->data + static_cast<std::ptrdiff_t>(root.index) * kBytesPerNode;
    }

    // Adds the triangle runs of the tree under `root` that reach inside the
    // query's planes. Returns whether the root's box does.
    inline int Walk(const Node& root, Query& query, const Memory& memory, Levels& levels) {
        using namespace Detail;
        Planes planes;
        {
            // A plane that no box is outside of fills the unused places.
            const __m128 none = _mm_setr_ps(0.f, 0.f, 0.f, 3.4e38f);
            __m128 plane[kMostPlanes];
            for (std::int32_t place = 0; place < kMostPlanes; ++place)
                plane[place] = place < query.planeCount ? _mm_loadu_ps(query.planes + place * 4) : none;
            const __m128 magnitude = Float(0x7FFFFFFF);
            for (int group = 0; group < 2; ++group) {
                planes.x[group] = plane[group * 4];
                planes.y[group] = plane[group * 4 + 1];
                planes.z[group] = plane[group * 4 + 2];
                planes.w[group] = plane[group * 4 + 3];
                _MM_TRANSPOSE4_PS(planes.x[group], planes.y[group], planes.z[group], planes.w[group]);
                planes.sizeX[group] = _mm_and_ps(planes.x[group], magnitude);
                planes.sizeY[group] = _mm_and_ps(planes.y[group], magnitude);
                planes.sizeZ[group] = _mm_and_ps(planes.z[group], magnitude);
            }
        }
        const __m128 rootLow = Corner(root.box);
        const __m128 rootHigh = Corner(root.box + 3);
        if (!Inside(rootLow, rootHigh, planes)) return 0;

        const std::uint8_t* const nodes = query.nodes->data;
        // A node from here on has no children.
        const std::int32_t last = query.nodes->count - 1;
        // The engine's constants, to the bit: a byte above 127 moves the
        // first child's corner in by (byte - 128) / 127 of the box, one
        // below 128 the second child's by (127 - byte) / 127.
        const __m128 middle = _mm_set1_ps(127.5f);
        const __m128 half = _mm_set1_ps(0.5f);
        const __m128 minusHalf = _mm_set1_ps(-0.5f);
        const __m128 step = Float(0x3C010204);
        const __m128 minusStep = Float(0xBC010204);
        const __m128 minusHalfStep = Float(0xBB810204);
        const __m128i zero = _mm_setzero_si128();

        // Each pass puts the children that are inside the planes in the place
        // of their parent, so the nodes stay in the order the engine reaches
        // them in. Where a child goes depends on the tests before it, but
        // working it out does not, which is what lets the processor overlap
        // them.
        if (levels.current.empty()) levels.current.resize(64);
        Found& top = levels.current[0];
        top.low = rootLow;
        top.high = rootHigh;
        top.index = root.index;
        top.firstTriangle = root.firstTriangle;
        top.triangles = root.triangles;
        std::size_t count = 1;
        std::size_t withChildren = root.index < last;
        while (withChildren) {
            if (levels.next.size() < count * 2 + 1) levels.next.resize(count * 4 + 1);
            const Found* from = levels.current.data();
            Found* to = levels.next.data();
            std::size_t made = 0;
            withChildren = 0;
            // Each field is read as it was written: a read that spans
            // several earlier writes has to wait for them, one node after
            // the other.
            const auto put = [](Found& out, const __m128 low, const __m128 high, const std::int32_t index, const std::int32_t firstTriangle, const std::int32_t triangles) {
                _mm_store_ps(reinterpret_cast<float*>(&out.low), low);
                _mm_store_ps(reinterpret_cast<float*>(&out.high), high);
                out.index = index;
                out.firstTriangle = firstTriangle;
                out.triangles = triangles;
            };
            for (std::size_t place = 0; place < count; ++place) {
                const Found& node = from[place];
                if (node.index >= last) {
                    put(to[made++], node.low, node.high, node.index, node.firstTriangle, node.triangles);
                    continue;
                }
                // Eight bytes in one read, the node's six and two of the next
                // node's that go unused: a node with children is never the
                // last.
                const __m128i packed = _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(nodes + static_cast<std::ptrdiff_t>(node.index) * kBytesPerNode)), zero);
                const __m128 lowBytes = _mm_sub_ps(_mm_cvtepi32_ps(_mm_unpacklo_epi16(packed, zero)), middle);
                const __m128 highBytes = _mm_sub_ps(_mm_cvtepi32_ps(_mm_unpacklo_epi16(_mm_srli_si128(packed, 6), zero)), middle);
                const __m128 extent = _mm_sub_ps(node.high, node.low);
                const __m128 back = _mm_sub_ps(node.low, node.high);
                const auto first = [&](const __m128 value) { return _mm_add_ps(_mm_mul_ps(_mm_max_ps(value, half), step), minusHalfStep); };
                const auto second = [&](const __m128 value) { return _mm_add_ps(_mm_mul_ps(_mm_min_ps(value, minusHalf), minusStep), minusHalfStep); };
                const std::int32_t firstIndex = node.index * 2 + 1 <= last ? node.index * 2 + 1 : last;
                const std::int32_t secondIndex = firstIndex + 1 <= last ? firstIndex + 1 : last;
                const std::int32_t secondTriangles = node.triangles / 2;
                const std::int32_t firstTriangles = node.triangles - secondTriangles;
                const __m128 firstLow = _mm_add_ps(_mm_mul_ps(first(lowBytes), extent), node.low);
                const __m128 firstHigh = _mm_add_ps(_mm_mul_ps(first(highBytes), back), node.high);
                const __m128 secondLow = _mm_add_ps(_mm_mul_ps(second(lowBytes), extent), node.low);
                const __m128 secondHigh = _mm_add_ps(_mm_mul_ps(second(highBytes), back), node.high);
                const std::int32_t nodeFirstTriangle = node.firstTriangle;
                const std::size_t firstInside = Inside(firstLow, firstHigh, planes);
                const std::size_t secondInside = Inside(secondLow, secondHigh, planes);
                put(to[made], firstLow, firstHigh, firstIndex, nodeFirstTriangle, firstTriangles);
                made += firstInside;
                put(to[made], secondLow, secondHigh, secondIndex, nodeFirstTriangle + firstTriangles, secondTriangles);
                made += secondInside;
                withChildren += (firstInside & static_cast<std::size_t>(firstIndex < last)) + (secondInside & static_cast<std::size_t>(secondIndex < last));
            }
            levels.current.swap(levels.next);
            count = made;
        }

        Runs& runs = *query.runs;
        const Found* found = levels.current.data();
        for (std::size_t place = 0; place < count; ++place) {
            const auto triangles = static_cast<std::uint16_t>(found[place].triangles);
            if (!triangles) continue;
            const std::int32_t at = runs.count++;
            if (runs.count > runs.capacity) {
                runs.capacity = memory.grow(runs.count, runs.capacity, sizeof(std::uint32_t));
                if (runs.data || runs.capacity) runs.data = static_cast<std::uint32_t*>(memory.reallocate(runs.data, runs.capacity * sizeof(std::uint32_t), 8));
            }
            runs.data[at] = static_cast<std::uint16_t>(found[place].firstTriangle) | static_cast<std::uint32_t>(triangles) << 16;
            query.triangles += triangles;
        }
        return 1;
    }
} // namespace MeshTreeWalk
