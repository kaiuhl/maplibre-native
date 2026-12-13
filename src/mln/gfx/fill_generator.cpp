#include <mln/gfx/fill_generator.hpp>
#include <mln/gfx/polyline_generator.hpp>

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4244)
#endif

#include <mapbox/earcut.hpp>

#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <algorithm>
#include <cassert>
#include <limits>
#include <span>
#include <vector>

namespace mapbox {
namespace util {
template <>
struct nth<0, mln::GeometryCoordinate> {
    static int64_t get(const mln::GeometryCoordinate& t) { return t.x; };
};

template <>
struct nth<1, mln::GeometryCoordinate> {
    static int64_t get(const mln::GeometryCoordinate& t) { return t.y; };
};
} // namespace util
} // namespace mapbox

namespace mln {
namespace gfx {

namespace {

/// The most vertices one segment holds: its indices are 16 bits.
constexpr std::size_t maxSegmentVertices = std::numeric_limits<uint16_t>::max();

std::size_t addRingVertices(gfx::VertexVector<FillLayoutVertex>& vertices, const GeometryCoordinates& ring) {
    for (auto& point : ring) {
        vertices.emplace_back(FillBucket::layoutVertex(point));
    }
    return ring.size();
}

std::size_t countVertices(const GeometryCollection& polygon) {
    std::size_t totalVertices = 0;
    for (const auto& ring : polygon) {
        totalVertices += ring.size();
    }
    return totalVertices;
}

/// The last segment, or a new one if `[startVertices, startVertices + nVertices)` is out of its reach. Covers those
/// vertices on return. An oversized polygon leaves vertices between the last segment and the next one's own, so reach
/// is measured from the segment's offset rather than from its length.
SegmentBase& segmentReaching(SegmentVector& segments,
                             const std::size_t startVertices,
                             const std::size_t nVertices,
                             const std::size_t indexOffset) {
    const std::size_t endVertices = startVertices + nVertices;
    if (segments.empty() || endVertices - segments.back().vertexOffset > maxSegmentVertices) {
        segments.emplace_back(startVertices, indexOffset);
    }
    auto& segment = segments.back();
    segment.vertexLength = endVertices - segment.vertexOffset;
    return segment;
}

/// Splits a tessellation of more vertices than 16-bit indices reach into several segments, as MapLibre GL JS does
/// (fill_large_mesh_arrays.ts). Each segment takes triangles until it is full and gets its own copies of the vertices
/// they use, at the end of `vertices`. Earcut emits neighboring triangles together, so few vertices are copied twice.
void addSplitFillIndices(gfx::VertexVector<FillLayoutVertex>& vertices,
                         SegmentVector& fillSegments,
                         gfx::IndexVector<gfx::Triangles>& fillIndexes,
                         const std::span<const uint32_t>& indices,
                         const std::size_t startVertices,
                         const std::size_t totalVertices) {
    // Where the newest copy of each vertex is. One from before the current segment is out of its reach.
    constexpr std::size_t none = 0;
    std::vector<std::size_t> copies(totalVertices, none);

    for (std::size_t i = 0; i < indices.size(); i += 3) {
        const auto missing = [&](const std::size_t segmentStart) {
            return std::count_if(indices.begin() + i, indices.begin() + i + 3, [&](const uint32_t index) {
                return copies[index] == none || copies[index] < segmentStart;
            });
        };
        if (i == 0 ||
            fillSegments.back().vertexLength + missing(fillSegments.back().vertexOffset) > maxSegmentVertices) {
            fillSegments.emplace_back(vertices.elements(), fillIndexes.elements());
        }

        auto& segment = fillSegments.back();
        const auto reuseOrCopy = [&](const uint32_t index) {
            auto& copy = copies[index];
            if (copy == none || copy < segment.vertexOffset) {
                copy = vertices.elements();
                const auto vertex = vertices.at(startVertices + index);
                vertices.emplace_back(vertex);
                segment.vertexLength++;
            }
            return static_cast<uint16_t>(copy - segment.vertexOffset);
        };
        const uint16_t a = reuseOrCopy(indices[i]);
        const uint16_t b = reuseOrCopy(indices[i + 1]);
        const uint16_t c = reuseOrCopy(indices[i + 2]);
        fillIndexes.emplace_back(a, b, c);
        segment.indexLength += 3;
    }
}

/// Adds the triangles of the polygon whose vertices are the last `totalVertices` of `vertices`.
void addFillIndices(gfx::VertexVector<FillLayoutVertex>& vertices,
                    SegmentVector& fillSegments,
                    gfx::IndexVector<gfx::Triangles>& fillIndexes,
                    const std::span<const uint32_t>& indices,
                    const std::size_t startVertices,
                    const std::size_t totalVertices) {
    const std::size_t nIndices = indices.size();
    assert(nIndices % 3 == 0);
    assert(startVertices + totalVertices == vertices.elements());

    if (totalVertices > maxSegmentVertices) {
        addSplitFillIndices(vertices, fillSegments, fillIndexes, indices, startVertices, totalVertices);
        return;
    }

    auto& triangleSegment = segmentReaching(fillSegments, startVertices, totalVertices, fillIndexes.elements());
    const auto triangleIndex = static_cast<uint16_t>(startVertices - triangleSegment.vertexOffset);

    for (std::size_t i = 0; i < nIndices; i += 3) {
        assert(std::max({indices[i], indices[i + 1], indices[i + 2]}) < totalVertices);
        fillIndexes.emplace_back(
            triangleIndex + indices[i], triangleIndex + indices[i + 1], triangleIndex + indices[i + 2]);
    }

    triangleSegment.indexLength += nIndices;
}

void addOutlineIndices(const std::size_t base,
                       const std::size_t nVertices,
                       SegmentVector& lineSegments,
                       gfx::IndexVector<gfx::Lines>& lineIndexes) {
    if (nVertices == 0) return;

    // A ring longer than a segment goes in runs, each starting on the vertex the last one ended on. Nothing joins its
    // two ends, which no segment reaches both of: a ring's last point is its first.
    if (nVertices > maxSegmentVertices) {
        for (std::size_t start = 0; start + 1 < nVertices; start += maxSegmentVertices - 1) {
            const std::size_t length = std::min(nVertices - start, maxSegmentVertices);
            lineSegments.emplace_back(base + start, lineIndexes.elements(), length, (length - 1) * 2);
            for (std::size_t i = 1; i < length; i++) {
                lineIndexes.emplace_back(static_cast<uint16_t>(i - 1), static_cast<uint16_t>(i));
            }
        }
        return;
    }

    auto& lineSegment = segmentReaching(lineSegments, base, nVertices, lineIndexes.elements());
    const auto lineIndex = static_cast<uint16_t>(base - lineSegment.vertexOffset);

    lineIndexes.emplace_back(static_cast<uint16_t>(lineIndex + nVertices - 1), lineIndex);
    for (std::size_t i = 1; i < nVertices; i++) {
        lineIndexes.emplace_back(static_cast<uint16_t>(lineIndex + i - 1), static_cast<uint16_t>(lineIndex + i));
    }

    lineSegment.indexLength += nVertices * 2;
}

} // namespace

void generateFillBuffers(const GeometryCollection& geometry,
                         gfx::VertexVector<FillLayoutVertex>& fillVertices,
                         gfx::IndexVector<Triangles>& fillIndexes,
                         SegmentVector& fillSegments) {
    for (auto& polygon : classifyRings(geometry)) {
        // Optimize polygons with many interior rings for earcut tessellation.
        limitHoles(polygon, 500);

        std::size_t totalVertices = countVertices(polygon);
        std::size_t startVertices = fillVertices.elements();

        for (const auto& ring : polygon) {
            addRingVertices(fillVertices, ring);
        }

        std::vector<uint32_t> indices = mapbox::earcut(polygon);
        addFillIndices(fillVertices, fillSegments, fillIndexes, indices, startVertices, totalVertices);
    }
}

void generateFillAndOutineBuffers(const GeometryCollection& geometry,
                                  gfx::VertexVector<FillLayoutVertex>& vertices,
                                  gfx::IndexVector<gfx::Triangles>& fillIndexes,
                                  SegmentVector& fillSegments,
                                  gfx::IndexVector<gfx::Lines>& lineIndexes,
                                  SegmentVector& lineSegments) {
    for (auto& polygon : classifyRings(geometry)) {
        // Optimize polygons with many interior rings for earcut tessellation.
        limitHoles(polygon, 500);

        std::size_t totalVertices = countVertices(polygon);
        std::size_t startVertices = vertices.elements();

        for (const auto& ring : polygon) {
            std::size_t base = vertices.elements();
            std::size_t nVertices = addRingVertices(vertices, ring);
            addOutlineIndices(base, nVertices, lineSegments, lineIndexes);
        }

        std::vector<uint32_t> indices = mapbox::earcut(polygon);
        addFillIndices(vertices, fillSegments, fillIndexes, indices, startVertices, totalVertices);
    }
}

void generateFillAndOutineBuffers(const GeometryCollection& geometry,
                                  gfx::VertexVector<FillLayoutVertex>& fillVertices,
                                  gfx::IndexVector<gfx::Triangles>& fillIndexes,
                                  SegmentVector& fillSegments,
                                  gfx::VertexVector<LineLayoutVertex>& lineVertices,
                                  gfx::IndexVector<gfx::Triangles>& lineIndexes,
                                  SegmentVector& lineSegments) {
    gfx::PolylineGenerator<LineLayoutVertex, SegmentBase> lineGenerator(
        lineVertices,
        LineBucket::layoutVertex,
        lineSegments,
        [](std::size_t vertexOffset, std::size_t indexOffset) -> SegmentBase {
            return SegmentBase(vertexOffset, indexOffset);
        },
        [](auto& seg) -> SegmentBase& { return seg; },
        lineIndexes);

    gfx::PolylineGeneratorOptions lineOptions;
    lineOptions.type = FeatureType::Polygon;

    for (auto& polygon : classifyRings(geometry)) {
        // Optimize polygons with many interior rings for earcut tessellation.
        limitHoles(polygon, 500);

        std::size_t totalVertices = countVertices(polygon);
        std::size_t startVertices = fillVertices.elements();

        for (const auto& ring : polygon) {
            addRingVertices(fillVertices, ring);
            lineGenerator.generate(ring, lineOptions);
        }

        std::vector<uint32_t> indices = mapbox::earcut(polygon);
        addFillIndices(fillVertices, fillSegments, fillIndexes, indices, startVertices, totalVertices);
    }
}

void generateFillAndOutineBuffers(const GeometryCollection& geometry,
                                  gfx::VertexVector<FillLayoutVertex>& fillVertices,
                                  gfx::IndexVector<gfx::Triangles>& fillIndexes,
                                  SegmentVector& fillSegments,
                                  gfx::VertexVector<LineLayoutVertex>& lineVertices,
                                  gfx::IndexVector<gfx::Triangles>& lineIndexes,
                                  SegmentVector& lineSegments,
                                  gfx::IndexVector<gfx::Lines>& basicLineIndexes,
                                  SegmentVector& basicLineSegments) {
    gfx::PolylineGenerator<LineLayoutVertex, SegmentBase> lineGenerator(
        lineVertices,
        LineBucket::layoutVertex,
        lineSegments,
        [](std::size_t vertexOffset, std::size_t indexOffset) -> SegmentBase {
            return SegmentBase(vertexOffset, indexOffset);
        },
        [](auto& seg) -> SegmentBase& { return seg; },
        lineIndexes);

    gfx::PolylineGeneratorOptions lineOptions;
    lineOptions.type = FeatureType::Polygon;

    // If we have pre-tessellated geometry, multi-polygons are tessellated
    // together, so we need to add them to the fill segment all at once.
    if (!geometry.getTriangles().empty()) {
        const std::size_t startVertices = fillVertices.elements();
        std::size_t totalVertices = 0;
        for (const auto& polygon : geometry) {
            totalVertices += polygon.size();
            addRingVertices(fillVertices, polygon);
        }
        addFillIndices(fillVertices, fillSegments, fillIndexes, geometry.getTriangles(), startVertices, totalVertices);
        return;
    }

    for (auto& polygon : classifyRings(geometry)) {
        // Optimize polygons with many interior rings for earcut tessellation.
        limitHoles(polygon, 500);

        const std::size_t totalVertices = countVertices(polygon);
        const std::size_t startVertices = fillVertices.elements();

        for (const auto& ring : polygon) {
            const std::size_t base = fillVertices.elements();
            const std::size_t nVertices = addRingVertices(fillVertices, ring);
            addOutlineIndices(base, nVertices, basicLineSegments, basicLineIndexes);
            lineGenerator.generate(ring, lineOptions);
        }

        // tessellate, if no triangles are provided
        std::vector<uint32_t> indices = mapbox::earcut(polygon);

        addFillIndices(fillVertices, fillSegments, fillIndexes, indices, startVertices, totalVertices);
    }
}

} // namespace gfx

} // namespace mln
