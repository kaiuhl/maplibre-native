#include <mln/test/util.hpp>
#include <mln/test/stub_file_source.hpp>
#include <mln/test/map_adapter.hpp>

#include <mln/gfx/headless_frontend.hpp>
#include <mln/layermanager/custom_layer_factory.hpp>
#include <mln/layermanager/layer_manager.hpp>
#include <mln/map/camera.hpp>
#include <mln/map/map_options.hpp>
#include <mln/renderer/renderer.hpp>
#include <mln/renderer/terrain_drape_split.hpp>
#include <mln/style/layers/custom_layer.hpp>
#include <mln/style/layers/fill_layer.hpp>
#include <mln/style/style.hpp>
#include <mln/style/terrain.hpp>
#include <mln/util/image.hpp>
#include <mln/util/projection.hpp>
#include <mln/util/run_loop.hpp>

#if MLN_RENDER_BACKEND_METAL
#include <mln/style/layers/mtl/custom_layer_render_parameters.hpp>
#include <Metal/Metal.hpp>
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace mln;

namespace {

struct TestLayer {
    bool custom = false;
    bool splits = false;
};

std::optional<terrain::DrapeSplit> split(const std::vector<TestLayer>& layers) {
    return terrain::findDrapeSplit(
        layers.size(),
        [&](std::size_t i) { return layers[i].splits; },
        [&](std::size_t i) { return layers[i].custom; });
}

constexpr TestLayer draped{};
constexpr TestLayer custom{.custom = true};
constexpr TestLayer splitting{.custom = true, .splits = true};

} // namespace

TEST(TerrainDrapeSplit, NothingSplitsWithoutASplittingLayer) {
    EXPECT_EQ(split({}), std::nullopt);
    EXPECT_EQ(split({draped, custom, draped}), std::nullopt);
}

TEST(TerrainDrapeSplit, SplitsAtTheLayerAndDrawsTheOverlayOverIt) {
    const auto found = split({draped, splitting, draped, draped});
    ASSERT_TRUE(found);
    EXPECT_EQ(found->layerIndex, 1);
    EXPECT_EQ(found->overlayIndex, 2);
    EXPECT_FALSE(found->isAbove(0));
    EXPECT_FALSE(found->isAbove(1));
    EXPECT_TRUE(found->isAbove(2));
}

TEST(TerrainDrapeSplit, CustomLayersOnTheSplittingOneStayUnderTheOverlay) {
    const auto found = split({draped, custom, splitting, custom, custom, draped, custom});
    ASSERT_TRUE(found);
    EXPECT_EQ(found->layerIndex, 2);
    EXPECT_EQ(found->overlayIndex, 5);
}

TEST(TerrainDrapeSplit, TheLowestSplittingLayerWins) {
    const auto found = split({draped, splitting, draped, splitting, draped});
    ASSERT_TRUE(found);
    EXPECT_EQ(found->layerIndex, 1);
    EXPECT_EQ(found->overlayIndex, 2);
}

TEST(TerrainDrapeSplit, NothingToDrapeAboveIsNoSplit) {
    EXPECT_EQ(split({draped, splitting}), std::nullopt);
    EXPECT_EQ(split({draped, splitting, custom}), std::nullopt);
}

#if MLN_RENDER_BACKEND_METAL

namespace {

constexpr uint32_t demTileSize = 256;

// Terrain-RGB ground running up and down in waves, or flat at sea level
std::string makeDEMTile(const CanonicalTileID& id, bool hills) {
    PremultipliedImage image({demTileSize, demTileSize});
    const double tiles = std::ldexp(1.0, id.z);
    for (uint32_t y = 0; y < demTileSize; ++y) {
        for (uint32_t x = 0; x < demTileSize; ++x) {
            const double worldX = (id.x + (x + 0.5) / demTileSize) / tiles;
            const double worldY = (id.y + (y + 0.5) / demTileSize) / tiles;
            const double height = hills ? 700 + 350 * std::sin(worldX * 90000) + 350 * std::sin(worldY * 90000) : 0;
            const auto value = static_cast<uint32_t>(std::lround((height + 10000.0) * 10.0));
            uint8_t* px = image.data.get() + (y * demTileSize + x) * 4;
            px[0] = static_cast<uint8_t>(value >> 16);
            px[1] = static_cast<uint8_t>(value >> 8);
            px[2] = static_cast<uint8_t>(value);
            px[3] = 255;
        }
    }
    return encodePNG(image);
}

// Fills the view with a colour, as a layer drawn over all of the terrain would, or draws nothing.
class FloodLayer final : public style::CustomLayerHost {
public:
    explicit FloodLayer(std::string colour_)
        : colour(std::move(colour_)) {}

    void initialize(const style::CustomLayerInitParameters&) override {}
    void contextLost() override {}
    void deinitialize() override {}

    void render(const style::CustomLayerRenderParameters& base) override {
        if (colour.empty()) {
            return;
        }
        const auto& parameters = static_cast<const style::mtl::CustomLayerRenderParameters&>(base);
        auto* encoder = parameters.encoder.get();
        if (!pipeline) {
            auto* device = encoder->device();
            const std::string source = R"(
                #include <metal_stdlib>
                using namespace metal;
                vertex float4 floodVertex(uint i [[vertex_id]]) {
                    return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1);
                }
                fragment half4 floodFragment() { return half4()" + colour +
                                       "); }";
            NS::Error* error = nullptr;
            auto library = NS::TransferPtr(
                device->newLibrary(NS::String::string(source.c_str(), NS::UTF8StringEncoding), nullptr, &error));
            auto descriptor = NS::TransferPtr(MTL::RenderPipelineDescriptor::alloc()->init());
            const auto function = [&](const char* name) {
                return NS::TransferPtr(library->newFunction(NS::String::string(name, NS::UTF8StringEncoding)));
            };
            auto vertexFunction = function("floodVertex");
            auto fragmentFunction = function("floodFragment");
            descriptor->setVertexFunction(vertexFunction.get());
            descriptor->setFragmentFunction(fragmentFunction.get());
            auto* pass = parameters.renderPassDesc.get();
            descriptor->colorAttachments()->object(0)->setPixelFormat(
                pass->colorAttachments()->object(0)->texture()->pixelFormat());
            if (auto* depth = pass->depthAttachment()->texture()) {
                descriptor->setDepthAttachmentPixelFormat(depth->pixelFormat());
            }
            if (auto* stencil = pass->stencilAttachment()->texture()) {
                descriptor->setStencilAttachmentPixelFormat(stencil->pixelFormat());
            }
            pipeline = NS::TransferPtr(device->newRenderPipelineState(descriptor.get(), &error));
            auto depthDescriptor = NS::TransferPtr(MTL::DepthStencilDescriptor::alloc()->init());
            depthDescriptor->setDepthCompareFunction(MTL::CompareFunctionAlways);
            depthDescriptor->setDepthWriteEnabled(false);
            depthState = NS::TransferPtr(device->newDepthStencilState(depthDescriptor.get()));
        }
        encoder->setRenderPipelineState(pipeline.get());
        encoder->setDepthStencilState(depthState.get());
        encoder->setCullMode(MTL::CullModeNone);
        encoder->drawPrimitives(MTL::PrimitiveTypeTriangle, NS::UInteger(0), NS::UInteger(3));
    }

private:
    const std::string colour;
    NS::SharedPtr<MTL::RenderPipelineState> pipeline;
    NS::SharedPtr<MTL::DepthStencilState> depthState;
};

const std::string green = "0, 1, 0, 1";
const std::string white = "1, 1, 1, 1";
const std::string nothing;

// Red land everywhere, and over it a trail: a fill east of 11.0, or only in a small box in one of
// the tiles, which has no buffer to draw it into those beside it.
std::string makeStyle(const std::string& trailColour, bool smallTrail = false) {
    const std::string trail = smallTrail ? "[[[11.02, 46.01], [11.021, 46.01], [11.021, 46.011],"
                                           " [11.02, 46.011], [11.02, 46.01]]]"
                                         : "[[[11, 40], [20, 40], [20, 50], [11, 50], [11, 40]]]";
    return R"({
      "version": 8,
      "sources": {
        "dem": {"type": "raster-dem", "tiles": ["http://example.com/{z}/{x}/{y}.png"], "encoding": "mapbox",
                "tileSize": 256, "maxzoom": 12},
        "land": {"type": "geojson", "data": {"type": "Polygon", "coordinates":
            [[[-179, -80], [179, -80], [179, 80], [-179, 80], [-179, -80]]]}},
        "trail": {"type": "geojson", "buffer": 0, "data": {"type": "Polygon", "coordinates": )" +
           trail + R"(}}
      },
      "terrain": {"source": "dem"},
      "layers": [
        {"id": "land", "type": "fill", "source": "land", "paint": {"fill-color": "#ff0000"}},
        {"id": "trail", "type": "fill", "source": "trail",
         "paint": {"fill-antialias": false, "fill-color": ")" +
           trailColour + R"("}}
      ]
    })";
}

struct SplitTest {
    util::RunLoop loop;
    std::shared_ptr<StubFileSource> fileSource = std::make_shared<StubFileSource>(ResourceOptions::Default(),
                                                                                  ClientOptions());
    HeadlessFrontend frontend{{256, 256}, 1};
    MapAdapter map;
    gfx::RenderingStats last;

    struct Frame {
        PremultipliedImage image;
        int drawCalls = 0, targets = 0, overlays = 0;
    };

    explicit SplitTest(const std::string& style, bool hills = false, double pitch = 0)
        : map(frontend,
              MapObserver::nullObserver(),
              fileSource,
              MapOptions().withMapMode(MapMode::Static).withSize(frontend.getSize())) {
        fileSource->tileResponse = [hills](const Resource& resource) -> std::optional<Response> {
            Response res;
            const auto& tile = resource.tileData;
            res.data = std::make_shared<std::string>(makeDEMTile(CanonicalTileID(tile->z, tile->x, tile->y), hills));
            return res;
        };
        map.getStyle().loadJSON(style);
        map.setBounds(BoundOptions().withMaxPitch(85.0));
        map.jumpTo(CameraOptions().withCenter(LatLng{46.0, 11.0}).withZoom(12.0).withPitch(pitch));
    }

    style::CustomLayer* add(const std::string& id,
                            const std::string& colour,
                            bool splits,
                            const std::optional<std::string>& below = "trail") {
        // The default layer manager registers custom layers on OpenGL only (darwin registers its own)
        [[maybe_unused]] static const bool registered = [] {
            LayerManager::get()->addLayerTypeCoreOnly(std::make_unique<CustomLayerFactory>());
            return true;
        }();
        auto layer = std::make_unique<style::CustomLayer>(id, std::make_unique<FloodLayer>(colour));
        layer->setSplitsTerrainDrape(splits);
        auto* raw = layer.get();
        map.getStyle().addLayer(std::move(layer), below);
        return raw;
    }

    Frame renderOnce() {
        auto result = frontend.render(map);
        Frame frame{.image = std::move(result.image),
                    .drawCalls = result.stats.totalDrawCalls - last.totalDrawCalls,
                    .targets = result.stats.numDrapeTargetsRendered - last.numDrapeTargetsRendered,
                    .overlays = result.stats.numDrapeOverlaysRendered - last.numDrapeOverlaysRendered};
        last = result.stats;
        return frame;
    }

    // The picture once the map has settled, with all the targets and overlays baked on the way.
    Frame render() {
        int targets = 0, overlays = 0;
        Frame frame;
        for (int i = 0; i < 4; ++i) {
            frame = renderOnce();
            targets += frame.targets;
            overlays += frame.overlays;
        }
        frame.targets = targets;
        frame.overlays = overlays;
        return frame;
    }
};

std::array<int, 3> at(const PremultipliedImage& image, uint32_t x, uint32_t y) {
    const uint8_t* px = image.data.get() + (y * image.size.width + x) * 4;
    return {px[0], px[1], px[2]};
}

testing::AssertionResult isNear(const std::array<int, 3>& actual, const std::array<int, 3>& expected) {
    for (int i = 0; i < 3; ++i) {
        if (std::abs(actual[i] - expected[i]) > 3) {
            return testing::AssertionFailure() << "(" << actual[0] << ", " << actual[1] << ", " << actual[2] << ")";
        }
    }
    return testing::AssertionSuccess();
}

constexpr std::array<int, 3> redInk{255, 0, 0}, greenInk{0, 255, 0}, blueInk{0, 0, 255}, whiteInk{255, 255, 255};

// The middle of the view's west and east halves: the trail is the east one.
const auto west = [](const SplitTest::Frame& frame) { return at(frame.image, 64, 128); };
const auto east = [](const SplitTest::Frame& frame) { return at(frame.image, 192, 128); };

} // namespace

// The control, and the bug: a custom layer covers the trail styled over it, baked into the ground.
TEST(TerrainDrapeSplit, WithoutASplitACustomLayerCoversTheLayersAboveIt) {
    SplitTest test(makeStyle("#0000ff"));
    test.add("flood", green, false);
    const auto frame = test.render();
    EXPECT_TRUE(isNear(west(frame), greenInk));
    EXPECT_TRUE(isNear(east(frame), greenInk));
    EXPECT_GT(frame.targets, 0);
    EXPECT_EQ(frame.overlays, 0);
}

TEST(TerrainDrapeSplit, LayersAboveTheSplitDrawOverIt) {
    SplitTest test(makeStyle("#0000ff"));
    test.add("flood", green, true);
    const auto frame = test.render();
    EXPECT_TRUE(isNear(west(frame), greenInk));
    EXPECT_TRUE(isNear(east(frame), blueInk));
    EXPECT_GT(frame.overlays, 0);
}

// The overlay is premultiplied: a half-transparent trail lets half of the layer under it through,
// and none of the land the base texture holds.
TEST(TerrainDrapeSplit, AHalfTransparentLayerBlendsOverTheSplit) {
    SplitTest test(makeStyle("rgba(0, 0, 255, 0.5)"));
    test.add("flood", green, true);
    const auto frame = test.render();
    EXPECT_TRUE(isNear(west(frame), greenInk));
    EXPECT_TRUE(isNear(east(frame), {0, 127, 128}));
}

TEST(TerrainDrapeSplit, ACustomLayerOnTheSplittingOneIsUnderTheOverlayToo) {
    SplitTest test(makeStyle("#0000ff"));
    test.add("flood", green, true);
    test.add("shade", white, false);
    const auto frame = test.render();
    EXPECT_TRUE(isNear(west(frame), whiteInk));
    EXPECT_TRUE(isNear(east(frame), blueInk));
}

TEST(TerrainDrapeSplit, ACustomLayerAboveTheDrapedOnesIsOverTheOverlay) {
    SplitTest test(makeStyle("#0000ff"));
    test.add("flood", green, true);
    test.add("top", white, false, std::nullopt);
    const auto frame = test.render();
    EXPECT_TRUE(isNear(west(frame), whiteInk));
    EXPECT_TRUE(isNear(east(frame), whiteInk));
}

// Splitting the drape changes what can be drawn between its halves, not the picture: base and
// overlay add up to the drape, on the same surface, hidden behind the same hills.
TEST(TerrainDrapeSplit, SplittingWithNothingDrawnBetweenKeepsThePicture) {
    for (const std::string colour : {"#0000ff", "rgba(0, 0, 255, 0.5)"}) {
        SplitTest test(makeStyle(colour), /*hills=*/true, /*pitch=*/75);
        auto* layer = test.add("nothing", nothing, false);
        const auto whole = test.render();
        layer->setSplitsTerrainDrape(true);
        const auto halves = test.render();
        ASSERT_GT(halves.overlays, 0);
        ASSERT_EQ(test.renderOnce().targets, 0) << "still baking";
        std::size_t blue = 0, differing = 0;
        for (uint32_t y = 0; y < 256; ++y) {
            for (uint32_t x = 0; x < 256; ++x) {
                blue += at(whole.image, x, y)[2] > 100;
                differing += !isNear(at(halves.image, x, y), at(whole.image, x, y));
            }
        }
        ASSERT_GT(blue, 5000u) << "the trail is not in view";
        // The trail's edge may differ where it is blended once over the land and once over nothing
        EXPECT_LT(differing, 100u) << colour;
    }
}

// Nothing above the split here: a target whose tile the trail does not reach holds no overlay.
TEST(TerrainDrapeSplit, ATileWithNothingAboveTheSplitTakesNoOverlay) {
    SplitTest test(makeStyle("#0000ff", /*smallTrail=*/true), /*hills=*/false, /*pitch=*/60);
    test.add("flood", green, true);
    const auto frame = test.render();
    EXPECT_GT(frame.overlays, 0);
    EXPECT_LT(frame.overlays, frame.targets);
}

// The split is paid for only while it is on: turned off, the map is drawn with the calls it was
// drawn with before, the targets baked whole, and the overlays are gone.
TEST(TerrainDrapeSplit, TurningTheSplitOffGoesBackToOneDrape) {
    SplitTest test(makeStyle("#0000ff"));
    auto* layer = test.add("flood", green, false);
    const auto before = test.render();

    layer->setSplitsTerrainDrape(true);
    const auto on = test.render();
    EXPECT_TRUE(isNear(east(on), blueInk));
    EXPECT_GT(on.overlays, 0);
    EXPECT_GT(on.drawCalls, before.drawCalls);

    layer->setSplitsTerrainDrape(false);
    const auto after = test.render();
    EXPECT_TRUE(isNear(east(after), greenInk));
    EXPECT_GT(after.targets, 0);
    EXPECT_EQ(after.overlays, 0);
    EXPECT_EQ(after.drawCalls, before.drawCalls);
}

// A settled split costs no bakes.
TEST(TerrainDrapeSplit, ASettledSplitBakesNothing) {
    SplitTest test(makeStyle("#0000ff"));
    test.add("flood", green, true);
    test.render();
    const auto settled = test.render();
    EXPECT_EQ(settled.targets, 0);
    EXPECT_EQ(settled.overlays, 0);
}

// A hidden layer splits nothing, whatever it asks.
TEST(TerrainDrapeSplit, AHiddenLayerDoesNotSplit) {
    SplitTest test(makeStyle("#0000ff"));
    auto* layer = test.add("flood", green, true);
    layer->setVisibility(style::VisibilityType::None);
    const auto frame = test.render();
    EXPECT_TRUE(isNear(west(frame), redInk));
    EXPECT_TRUE(isNear(east(frame), blueInk));
    EXPECT_EQ(frame.overlays, 0);
}

// Memory given back makes every target again, and a tile in view draws the new ones' textures, not
// the half or the whole it had baked before.
TEST(TerrainDrapeSplit, TargetsMadeAgainAreTheOnesDrawn) {
    SplitTest test(makeStyle("rgba(0, 0, 255, 0.5)"));
    auto* layer = test.add("nothing", nothing, true);
    const std::array<int, 3> purple{127, 0, 128};
    EXPECT_TRUE(isNear(east(test.render()), purple));
    for (const bool splits : {false, true, false}) {
        test.frontend.getRenderer()->reduceMemoryUse();
        layer->setSplitsTerrainDrape(splits);
        const auto frame = test.render();
        EXPECT_TRUE(isNear(west(frame), redInk)) << splits;
        EXPECT_TRUE(isNear(east(frame), purple)) << splits;
    }
}

// A budget that bakes a few targets a frame turns the split on and off over several, and in every
// one of them a tile is whole: baked one way, or the other.
TEST(TerrainDrapeSplit, NoTileShowsHalfASplitWhileBakesAreDeferred) {
    SplitTest test(makeStyle("rgba(0, 0, 255, 0.5)"), /*hills=*/false, /*pitch=*/75);
    test.map.setTerrainLoadMode(TerrainLoadMode::Performance);
    auto* layer = test.add("nothing", nothing, false);
    const auto whole = test.render();
    bool deferred = false;
    for (const bool splits : {true, false}) {
        layer->setSplitsTerrainDrape(splits);
        int targets = 0;
        for (int i = 0; i < 6; ++i) {
            const auto frame = test.renderOnce();
            deferred = deferred || (targets > 0 && frame.targets > 0);
            targets += frame.targets;
            std::size_t differing = 0;
            for (uint32_t y = 0; y < 256; ++y) {
                for (uint32_t x = 0; x < 256; ++x) {
                    differing += !isNear(at(frame.image, x, y), at(whole.image, x, y));
                }
            }
            EXPECT_LT(differing, 100u) << splits << " frame " << i;
        }
    }
    EXPECT_TRUE(deferred) << "every target was baked in one frame, of " << whole.targets;
}

// Removing the splitting layer, the trail's data, or the terrain itself with overlays baked.
TEST(TerrainDrapeSplit, WhatTheOverlayStandsOnMayGoAway) {
    SplitTest test(makeStyle("#0000ff"));
    test.add("flood", green, true);
    EXPECT_TRUE(isNear(east(test.render()), blueInk));

    auto flood = test.map.getStyle().removeLayer("flood");
    EXPECT_TRUE(isNear(west(test.render()), redInk));
    test.map.getStyle().addLayer(std::move(flood), std::string("trail"));
    EXPECT_TRUE(isNear(west(test.render()), greenInk));

    auto trail = test.map.getStyle().removeLayer("trail");
    EXPECT_TRUE(isNear(east(test.render()), greenInk));
    test.map.getStyle().addLayer(std::move(trail));
    EXPECT_TRUE(isNear(east(test.render()), blueInk));

    test.map.getStyle().setTerrain(nullptr);
    const auto flat = test.render();
    EXPECT_TRUE(isNear(west(flat), greenInk));
    EXPECT_TRUE(isNear(east(flat), blueInk));
    EXPECT_EQ(flat.overlays, 0);
}

#endif
