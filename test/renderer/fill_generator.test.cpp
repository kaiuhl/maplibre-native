#include <mln/test/util.hpp>

#include <mln/gfx/fill_generator.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <numeric>

using namespace mln;

namespace {

constexpr std::size_t maxSegmentVertices = std::numeric_limits<uint16_t>::max();

struct Buffers {
    gfx::VertexVector<FillLayoutVertex> vertices;
    gfx::IndexVector<gfx::Triangles> triangles;
    SegmentVector triangleSegments;
    gfx::VertexVector<LineLayoutVertex> lineVertices;
    gfx::IndexVector<gfx::Triangles> lineTriangles;
    SegmentVector lineTriangleSegments;
    gfx::IndexVector<gfx::Lines> lines;
    SegmentVector lineSegments;

    void add(const GeometryCollection& geometry) {
        gfx::generateFillAndOutineBuffers(geometry,
                                          vertices,
                                          triangles,
                                          triangleSegments,
                                          lineVertices,
                                          lineTriangles,
                                          lineTriangleSegments,
                                          lines,
                                          lineSegments);
    }
};

/// A comb of `teeth`, `pointsPerSide` up each side of a tooth, no three in a row on a line.
GeometryCoordinates comb(const int teeth, const int pointsPerSide) {
    GeometryCoordinates ring;
    const int width = 8000 / teeth;
    const int step = 7000 / pointsPerSide;
    for (int tooth = 0; tooth < teeth; ++tooth) {
        const int x = tooth * width;
        for (int i = 0; i < pointsPerSide; ++i) {
            ring.emplace_back(static_cast<int16_t>(x + i % 2), static_cast<int16_t>(7000 - i * step));
        }
        for (int i = pointsPerSide - 1; i >= 0; --i) {
            ring.emplace_back(static_cast<int16_t>(x + width / 2 + i % 2), static_cast<int16_t>(7000 - i * step));
        }
    }
    ring.emplace_back(static_cast<int16_t>(8000), static_cast<int16_t>(8000));
    ring.emplace_back(static_cast<int16_t>(0), static_cast<int16_t>(8000));
    ring.push_back(ring.front());
    return ring;
}

/// Wound against `comb`.
GeometryCoordinates square(const int x, const int y, const int side, const bool hole) {
    const auto at = [&](int dx, int dy) {
        return GeometryCoordinate(static_cast<int16_t>(x + dx * side), static_cast<int16_t>(y + dy * side));
    };
    return hole ? GeometryCoordinates{at(0, 0), at(0, 1), at(1, 1), at(1, 0), at(0, 0)}
                : GeometryCoordinates{at(0, 0), at(1, 0), at(1, 1), at(0, 1), at(0, 0)};
}

double area(const GeometryCoordinates& ring) {
    double sum = 0;
    for (std::size_t i = 1; i < ring.size(); ++i) {
        sum += static_cast<double>(ring[i - 1].x) * ring[i].y - static_cast<double>(ring[i].x) * ring[i - 1].y;
    }
    return std::abs(sum / 2);
}

template <class Vertex>
GeometryCoordinate position(const Vertex& vertex) {
    return {vertex.a1[0], vertex.a1[1]};
}

/// What the triangles cover, drawn the way a drawable draws them: a segment at a time, from its vertex offset.
double drawnArea(const Buffers& buffers) {
    double sum = 0;
    for (const auto& segment : buffers.triangleSegments) {
        EXPECT_LE(segment.vertexLength, maxSegmentVertices);
        EXPECT_LE(segment.vertexOffset + segment.vertexLength, buffers.vertices.elements());
        for (std::size_t i = segment.indexOffset; i < segment.indexOffset + segment.indexLength; i += 3) {
            GeometryCoordinates triangle;
            for (std::size_t corner = 0; corner < 3; ++corner) {
                const auto index = buffers.triangles.vector()[i + corner];
                EXPECT_LT(index, segment.vertexLength);
                triangle.push_back(position(buffers.vertices.at(segment.vertexOffset + index)));
            }
            triangle.push_back(triangle.front());
            sum += area(triangle);
        }
    }
    return sum;
}

std::size_t indexCount(const SegmentVector& segments) {
    return std::accumulate(segments.begin(), segments.end(), std::size_t{0}, [](std::size_t sum, const auto& segment) {
        return sum + segment.indexLength;
    });
}

/// The length of the outline's lines. One that wrapped would join points far apart.
double drawnOutline(const Buffers& buffers) {
    double sum = 0;
    for (const auto& segment : buffers.lineSegments) {
        for (std::size_t i = segment.indexOffset; i < segment.indexOffset + segment.indexLength; i += 2) {
            const auto a = buffers.lines.vector()[i];
            const auto b = buffers.lines.vector()[i + 1];
            EXPECT_LT(std::max(a, b), segment.vertexLength);
            sum += util::dist<double>(position(buffers.vertices.at(segment.vertexOffset + a)),
                                      position(buffers.vertices.at(segment.vertexOffset + b)));
        }
    }
    return sum;
}

double perimeter(const GeometryCoordinates& ring) {
    double sum = 0;
    for (std::size_t i = 1; i < ring.size(); ++i) {
        sum += util::dist<double>(ring[i - 1], ring[i]);
    }
    return sum;
}

/// Every triangle of the outline is on vertices next to each other along the ring.
void expectLocalOutlineTriangles(const Buffers& buffers) {
    std::size_t expectedOffset = 0;
    for (const auto& segment : buffers.lineTriangleSegments) {
        EXPECT_EQ(expectedOffset, segment.indexOffset);
        expectedOffset += segment.indexLength;
        EXPECT_LE(segment.vertexOffset + segment.vertexLength, buffers.lineVertices.elements());
        for (std::size_t i = segment.indexOffset; i < segment.indexOffset + segment.indexLength; i += 3) {
            const auto* index = &buffers.lineTriangles.vector()[i];
            const auto [lowest, highest] = std::minmax({index[0], index[1], index[2]});
            ASSERT_LT(highest, segment.vertexLength);
            ASSERT_LE(highest - lowest, 8);
        }
    }
    EXPECT_EQ(expectedOffset, buffers.lineTriangles.elements());
}

} // namespace

TEST(FillGenerator, SmallPolygonsShareASegment) {
    Buffers buffers;
    buffers.add({square(0, 0, 100, false)});
    buffers.add({square(200, 0, 100, false), square(220, 20, 10, true)});

    ASSERT_EQ(1u, buffers.triangleSegments.size());
    EXPECT_EQ(15u, buffers.triangleSegments[0].vertexLength);
    EXPECT_EQ(15u, buffers.vertices.elements());
    EXPECT_EQ(1u, buffers.lineSegments.size());
    EXPECT_EQ(1u, buffers.lineTriangleSegments.size());
    EXPECT_DOUBLE_EQ(100 * 100 * 2 - 10 * 10, drawnArea(buffers));
}

TEST(FillGenerator, SplitsAPolygonPastSixteenBits) {
    const auto outer = comb(100, 400);
    ASSERT_GT(outer.size(), maxSegmentVertices);
    GeometryCollection polygon{outer};
    double expectedArea = area(outer);
    double expectedOutline = perimeter(outer);
    for (int i = 0; i < 100; ++i) {
        polygon.push_back(square(50 + i * 70, 7400, 30, true));
        expectedArea -= 30 * 30;
        expectedOutline += 30 * 4;
    }

    Buffers buffers;
    buffers.add({square(0, 0, 100, false)});
    buffers.add(polygon);
    buffers.add({square(200, 0, 100, false)});
    expectedArea += 2 * 100 * 100;
    expectedOutline += 2 * 400;

    EXPECT_GE(buffers.triangleSegments.size(), 3u);
    EXPECT_EQ(buffers.triangles.elements(), indexCount(buffers.triangleSegments));
    EXPECT_DOUBLE_EQ(expectedArea, drawnArea(buffers));
    EXPECT_EQ(buffers.lines.elements(), indexCount(buffers.lineSegments));
    EXPECT_NEAR(expectedOutline, drawnOutline(buffers), 0.01);
    expectLocalOutlineTriangles(buffers);

    // A vertex on triangles of two segments is copied into both, but most are copied once: the rings' own, a copy of
    // each, and no more than half as many again.
    EXPECT_LT(buffers.vertices.elements(), outer.size() * 5 / 2);
}

TEST(FillGenerator, SplitsTheOutlineOfARingThatFillsOneSegment) {
    // Two outline vertices to a point: the fill fits in 16 bits and its outline doesn't.
    const auto outer = comb(100, 200);
    ASSERT_LT(outer.size(), maxSegmentVertices);
    ASSERT_GT(outer.size() * 2, maxSegmentVertices);

    Buffers buffers;
    buffers.add({outer});
    buffers.add({square(200, 0, 100, false)});

    EXPECT_EQ(1u, buffers.triangleSegments.size());
    EXPECT_DOUBLE_EQ(area(outer) + 100 * 100, drawnArea(buffers));
    EXPECT_GE(buffers.lineTriangleSegments.size(), 2u);
    expectLocalOutlineTriangles(buffers);
}

TEST(FillGenerator, SplitsWithoutAnOutline) {
    const auto outer = comb(100, 400);
    Buffers buffers;
    gfx::generateFillBuffers({outer}, buffers.vertices, buffers.triangles, buffers.triangleSegments);

    EXPECT_GE(buffers.triangleSegments.size(), 2u);
    EXPECT_DOUBLE_EQ(area(outer), drawnArea(buffers));
}
