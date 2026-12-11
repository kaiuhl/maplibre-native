#include <mln/renderer/render_terrain.hpp>
#include <mln/renderer/sources/render_tile_source.hpp>
#include <mln/renderer/tile_pyramid.hpp>
#include <mln/util/projection.hpp>
#include <mln/renderer/update_parameters.hpp>
#include <mln/renderer/render_source.hpp>
#include <mln/renderer/render_tile.hpp>
#include <mln/renderer/render_pass.hpp>
#include <mln/renderer/render_tree.hpp>
#include <mln/renderer/render_static_data.hpp>
#include <mln/renderer/render_orchestrator.hpp>
#include <mln/renderer/render_target.hpp>
#include <mln/renderer/dem_elevation_provider.hpp>
#include <mln/renderer/paint_parameters.hpp>
#include <mln/renderer/change_request.hpp>
#include <mln/renderer/layer_group.hpp>
#include <mln/renderer/layers/terrain_layer_tweaker.hpp>
#include <mln/renderer/buckets/hillshade_bucket.hpp>
#include <mln/geometry/dem_data.hpp>
#include <mln/util/tile_cover.hpp>
#include <mln/tile/raster_dem_tile.hpp>
#include <mln/tile/tile.hpp>
#if MLN_RENDER_BACKEND_OPENGL
#include <mln/gl/context.hpp>
#include <mln/gl/texture_2d_array.hpp>
#include <mln/gl/drawable_gl.hpp> // gl::DrawableGL::setArrayTexture for the instanced depth DEM
#endif
#include <mln/gfx/context.hpp>
#include <mln/gfx/renderable.hpp>
#include <mln/gfx/renderer_backend.hpp>
#include <mln/gfx/drawable.hpp>
#include <mln/gfx/drawable_impl.hpp>
#include <mln/gfx/drawable_builder.hpp>
#include <mln/gfx/shader_registry.hpp>
#include <mln/gfx/color_mode.hpp>
#include <mln/gfx/texture2d.hpp>
#include <mln/shaders/shader_source.hpp>
#include <mln/shaders/terrain_layer_ubo.hpp>
#include <mln/shaders/shader_defines.hpp>
#include <mln/shaders/segment.hpp>
#include <mln/util/constants.hpp>
#include <mln/util/geo.hpp>
#include <mln/util/projection.hpp>
#include <mln/math/angles.hpp>
#include <mln/util/logging.hpp>
#include <mln/util/image.hpp>
#include <mln/util/mat4.hpp>
#include <mln/util/monotonic_timer.hpp>
#include <mln/map/transform_state.hpp>
#include <mln/map/camera.hpp>
#include <mln/util/convert.hpp>         // util::cast for the instanced depth UBO matrix
#include <mln/util/hash.hpp>            // util::hash_combine for the depth-instance set signature
#include <mln/gfx/vertex_attribute.hpp> // VertexAttributeArray for the a_instance attribute

#include <algorithm>
#include <numbers>
#include <cmath>
#include <cstring>
#include <functional>
#include <iomanip>
#include <sstream>
#include <unordered_set>

namespace mln {

namespace {

// Scale and x/y offset mapping a child tile's local space into the (possibly
// ancestor) DEM tile that covers it: a child dz levels deeper occupies the
// 1/scale sub-square at (dx, dy) of the ancestor.
struct DEMSubTileOffset {
    float scale;
    float dx;
    float dy;
};

DEMSubTileOffset demSubTileOffset(const CanonicalTileID& child, const CanonicalTileID& ancestor) {
    const int dz = child.z - ancestor.z;
    return {static_cast<float>(1u << dz),
            static_cast<float>(child.x - (ancestor.x << dz)),
            static_cast<float>(child.y - (ancestor.y << dz))};
}

/// Bilinear interpolation of a DEM tile's texels at a point given in a (possibly descendant) tile's
/// local space, as maplibre-gl-js Terrain.getDEMElevation. Unexaggerated metres.
float sampleDEM(const DEMData& demData, const DEMSubTileOffset& off, float x, float y) {
    const float xInDem = (off.dx * util::EXTENT + x) / off.scale;
    const float yInDem = (off.dy * util::EXTENT + y) / off.scale;
    const auto dim = static_cast<float>(demData.dim);
    const float px = util::clamp(xInDem / util::EXTENT * dim, 0.0f, dim - 1.0f);
    const float py = util::clamp(yInDem / util::EXTENT * dim, 0.0f, dim - 1.0f);
    const auto x0 = static_cast<int32_t>(std::floor(px));
    const auto y0 = static_cast<int32_t>(std::floor(py));
    const float fx = px - static_cast<float>(x0);
    const float fy = py - static_cast<float>(y0);
    const auto tl = static_cast<float>(demData.get(x0, y0));
    const auto tr = static_cast<float>(demData.get(x0 + 1, y0));
    const auto bl = static_cast<float>(demData.get(x0, y0 + 1));
    const auto br = static_cast<float>(demData.get(x0 + 1, y0 + 1));
    const float top = tl + (tr - tl) * fx;
    const float bottom = bl + (br - bl) * fx;
    return top + (bottom - top) * fy;
}

/// Every DEM tile the source currently holds with decoded data - rendered ones and the
/// ancestors retained for elevation lookups - keyed by unwrapped tile. With `cached`, the tiles in
/// the source's tile cache instead: ones the cover no longer holds but whose data is still there.
struct LoadedDEMTile {
    UnwrappedTileID id;
    const DEMData* data;
};

std::vector<LoadedDEMTile> loadedDEMTiles(const RenderSource* demSource, bool cached = false) {
    std::vector<LoadedDEMTile> out;
    std::unordered_set<UnwrappedTileID> seen;
    // Core builds without RTTI; a raster-dem render source is always a RenderTileSource.
    if (!demSource || demSource->baseImpl->type != style::SourceType::RasterDEM) {
        return out;
    }
    const auto& pyramid = static_cast<const RenderTileSource*>(demSource)->getTilePyramid();
    for (const auto& [id, tile] : cached ? pyramid.getCache().getTiles() : pyramid.getTiles()) {
        if (!tile || tile->kind != Tile::Kind::RasterDEM) {
            continue;
        }
        auto* demTile = static_cast<RasterDEMTile*>(tile.get());
        auto* bucket = demTile->getBucket();
        if (!bucket) {
            continue;
        }
        const auto& demData = bucket->getDEMData();
        if (!demData.getImagePtr() || demData.getImagePtr()->size.isEmpty() || demData.dim <= 0) {
            continue;
        }
        // Overscaled ids can share an unwrapped tile; the first one wins
        const UnwrappedTileID unwrapped = id.toUnwrapped();
        if (!seen.insert(unwrapped).second) {
            continue;
        }
        out.push_back({unwrapped, &demData});
    }
    return out;
}

// The tile size the mesh cover is chosen with past the DEM's maxzoom: the drape target's base
// tile size (Renderer::Impl::drapeTileSize, the standard 512 px tile), whatever the DEM's own.
constexpr uint16_t overzoomCoverTileSize = util::tileSize_I;

} // namespace

RenderTerrain::RenderTerrain(Immutable<style::Terrain::Impl> impl_)
    : impl(std::move(impl_)) {}

RenderTerrain::~RenderTerrain() = default;

std::set<UnwrappedTileID> RenderTerrain::dilateMeshCover(const std::set<UnwrappedTileID>& cover) {
    // Every 8-neighbour of every cover tile, at that tile's zoom
    std::vector<UnwrappedTileID> ring;
    for (const auto& id : cover) {
        const int32_t numTiles = 1 << id.canonical.z;
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                if (dx == 0 && dy == 0) continue;
                const int ny = static_cast<int>(id.canonical.y) + dy;
                if (ny < 0 || ny >= numTiles) continue; // nothing past the poles
                int nx = static_cast<int>(id.canonical.x) + dx;
                int nwrap = id.wrap;
                if (nx < 0) {
                    nx += numTiles;
                    --nwrap;
                } else if (nx >= numTiles) {
                    nx -= numTiles;
                    ++nwrap;
                }
                ring.emplace_back(
                    static_cast<int16_t>(nwrap),
                    CanonicalTileID(id.canonical.z, static_cast<uint32_t>(nx), static_cast<uint32_t>(ny)));
            }
        }
    }
    // A cover with an LOD is mixed-zoom, so a neighbour can lie inside a shallower cover tile or
    // over deeper ones. The terrain draws every mesh tile whole, so two that overlap draw two
    // surfaces in one place, the coarser poking through the finer wherever it stands higher. Only
    // neighbours that overlap nothing already kept join; deeper ones first, so where neighbours
    // of two zooms overlap, the finer is kept.
    std::sort(ring.begin(), ring.end(), [](const UnwrappedTileID& a, const UnwrappedTileID& b) {
        return a.canonical.z != b.canonical.z ? a.canonical.z > b.canonical.z : a < b;
    });
    std::set<UnwrappedTileID> out = cover;
    for (const auto& id : ring) {
        const bool overlaps = std::any_of(out.begin(), out.end(), [&](const UnwrappedTileID& kept) {
            return kept == id || id.isChildOf(kept) || kept.isChildOf(id);
        });
        if (!overlaps) {
            out.insert(id);
        }
    }
    return out;
}

DEMElevationProvider RenderTerrain::elevationProvider(const RenderSource* dem) const {
    return DEMElevationProvider{dem, getExaggeration(), impl->wave};
}

std::set<UnwrappedTileID> RenderTerrain::computeMeshCover(
    const TransformState& state, const std::shared_ptr<UpdateParameters>& updateParameters) const {
    if (!demSource) {
        return {};
    }

    // Elevation-aware visibility: terrain leaning towards the camera occupies
    // screen space its flat footprint does not, so the cover is tested against the
    // DEM height rather than the z=0 plane (as util::tileCover / gl-js do).
    const DEMElevationProvider elevationProvider = this->elevationProvider(demSource);

    // Cover at the tile size the DEM source selects tiles with, so the mesh lands on the zoom its
    // DEM tiles are on. Meshing shallower than the DEM leaves its tiles descendants, which the
    // per-tile lookup cannot match, so the mesh renders flat off the placeholder; it also
    // undersamples the DEM, aliasing the relief into waves on the fixed 128x128 mesh. Still the
    // elevation-aware ideal cover from the view, not the DEM's loaded tile set.
    const uint16_t terrainCoverTileSize = demSource->getTileSize();

    // LOD parameters from the frame drive the near-high/far-low zoom selection (meshCover takes
    // the terrain's own LOD from the map's, coverLodMode), so the near field drapes at a higher
    // zoom (smaller ground area per 1024 target = sharper draped content).
    util::TileCoverParameters coverParams{.transformState = state, .elevationProvider = &elevationProvider};
    double zoomShift = 0.0;
    size_t maxTiles = 0;
    if (updateParameters) {
        coverParams.tileLodMinRadius = updateParameters->tileLodMinRadius;
        coverParams.tileLodScale = updateParameters->tileLodScale;
        coverParams.tileLodPitchThreshold = updateParameters->tileLodPitchThreshold;
        coverParams.tileLodMode = updateParameters->tileLodMode;
        zoomShift = updateParameters->tileLodZoomShift;
        maxTiles = terrainLoadBudget(updateParameters->terrainLoadMode).maxMeshTiles;
    }

    const double zoom = util::clamp<double>(state.getZoom() + zoomShift, state.getMinZoom(), state.getMaxZoom());
    return meshCover(coverParams, zoom, terrainCoverTileSize, demSource->getMaxZoom(), maxTiles);
}

std::set<UnwrappedTileID> RenderTerrain::meshCover(util::TileCoverParameters coverParams,
                                                   double zoom,
                                                   uint16_t tileSize,
                                                   uint8_t demMaxZoom,
                                                   size_t maxTiles) {
    coverParams.tileLodMode = coverLodMode(coverParams.tileLodMode);
    std::set<UnwrappedTileID> out = idealMeshCover(coverParams, zoom, tileSize, demMaxZoom);
    if (out.empty()) {
        return out;
    }

    // One-ring cover dilation. tileCover is a top-down DFS that only descends into tiles
    // whose (sea-level) ancestor intersects the frustum, so a frontier tile whose terrain
    // rises into view but whose flat ancestor was culled is never even visited - it stays
    // out of the cover, and the terrain draws a skirt with nothing behind it, until a
    // camera nudge shifts the frustum and pulls it in. Add every 8-neighbour of the cover
    // that overlaps none of it (dilateMeshCover),
    // then keep only those whose elevation-extended bounds still intersect the frustum
    // (frustumCull, using the DEM provider's conservative fallback range for the
    // not-yet-loaded neighbours). The elevation sign decides which neighbours survive, so
    // this is correct for terrain above OR below sea level (bathymetry) without hardcoding
    // a direction; the frustum trim stops it from tripling the cover like a blind ring
    // would. Drop the frustumCull line to fall back to a pure uniform 1-ring dilation.
    std::set<UnwrappedTileID> dilated = dilateMeshCover(out);
    if (dilated.size() != out.size()) {
        out = util::frustumCull(coverParams, dilated);
    }

    // Cap the tile count (TerrainLoadBudget::maxMeshTiles) by coarsening the tiles farthest from
    // the camera, for their size, into their parents: the far ground is drawn coarser, never
    // left out. Dropping the farthest tiles left their ground as bare background: at z17 on Mt
    // Hood tilted to the app's cap, everything past the 64 z17 tiles nearest the camera, the
    // upper part of the screen. Measured from the camera, not the map centre: at a steep tilt
    // the centre is far ahead, and the tiles right under the camera - the bottom corners of the
    // screen, the biggest on it - would rank as far. It caps the cover, not just the mesh: the
    // drape-target pool allocates a 1024 px target per cover tile.
    return capMeshCover(std::move(out), maxTiles, meshTileCapOrigin(coverParams.transformState));
}

std::set<UnwrappedTileID> RenderTerrain::idealMeshCover(const util::TileCoverParameters& coverParams,
                                                        double zoom,
                                                        uint16_t tileSize,
                                                        uint8_t demMaxZoom) {
    std::set<UnwrappedTileID> out;
    const int32_t overscaledZoom = util::coveringZoomLevel(zoom, style::SourceType::RasterDEM, tileSize);
    if (overscaledZoom < 0) {
        return out;
    }
    // Once the view itself is past the DEM's maxzoom, cover at the view's zoom, as maplibre-gl-js
    // does: its TerrainTileManager covers up to z22 whatever the DEM source's maxzoom, and
    // getSourceTile clamps only the DEM zoom to source.maxzoom. Clamping the cover to the DEM's
    // maxzoom there kept one 1024 px drape per maxzoom tile, magnified 2^dz times on screen.
    //
    // How deep to go there is set by the drape, not the DEM: past the maxzoom the DEM adds no
    // detail, so a 256 px DEM's extra zoom only doubles the drapes. Choose that zoom from the
    // drape's 512 px tile, round(zoom): a 512 pt tile then shows ~1.5x magnified at pixel ratio 3
    // (1536 px from a 1024 px target), as within the DEM's zooms. Covering from the 256 px DEM
    // tile, round(zoom + 1), made a z14.5-15 view cover at z16 over a z14 DEM, ~40% more tiles
    // and 1.5-2x the drape renders. tileCover still gets the DEM's covering zoom as overscaledZ,
    // so the tilted LOD steps the far field down as the DEM's own cover does; only the near
    // field's deepest zoom is capped.
    //
    // Up to the DEM's maxzoom the cover stays clamped to it, as before. The covering zoom runs
    // ahead of the view's own: a 256 px DEM covers one zoom deeper (z16 at a z15 view, rounded
    // from z14.5), and a tileLodZoomShift or a tilted near field deeper still. Letting those
    // past the maxzoom at a view within it nearly tripled the cover at z14.5-15 at the tilt cap
    // (16 -> 43 tiles on a phone), each a 1024 px drape target to fill, for drapes that were
    // only ~1.5x magnified.
    const bool viewPastDEM = coverParams.transformState.getZoom() > static_cast<double>(demMaxZoom);
    const int32_t overzoomLevel = util::coveringZoomLevel(zoom, style::SourceType::RasterDEM, overzoomCoverTileSize);
    const int32_t maxCoverZoom = viewPastDEM ? std::max<int32_t>(demMaxZoom, overzoomLevel) : demMaxZoom;
    const Range<uint8_t> zoomRange{0, static_cast<uint8_t>(maxCoverZoom)};
    const int32_t idealZoom = std::min(maxCoverZoom, overscaledZoom);
    for (const auto& id : util::tileCover(
             coverParams, static_cast<uint8_t>(idealZoom), zoomRange, static_cast<uint8_t>(overscaledZoom))) {
        out.insert(id.toUnwrapped());
    }
    return out;
}

UnwrappedTileID RenderTerrain::demTileFor(const UnwrappedTileID& meshTile, uint8_t demMaxZoom) {
    if (meshTile.canonical.z <= demMaxZoom) {
        return meshTile;
    }
    return {meshTile.wrap, meshTile.canonical.scaledTo(demMaxZoom)};
}

std::array<double, 2> RenderTerrain::meshTileCapOrigin(const TransformState& state) {
    // The ground under the camera in normalized web-mercator [0,1] (standard projection): the
    // map centre, moved back along the view by the camera's horizontal distance from it.
    const LatLng center = state.getLatLng();
    const double latRad = util::deg2rad(center.latitude());
    const double back = state.getCameraToCenterDistance() * std::sin(state.getPitch()) /
                        Projection::worldSize(state.getScale());
    const double compass = -state.getBearing(); // radians, clockwise from north
    return {center.longitude() / 360.0 + 0.5 - back * std::sin(compass),
            0.5 - std::log(std::tan(M_PI / 4.0 + latRad / 2.0)) / (2.0 * M_PI) + back * std::cos(compass)};
}

std::set<UnwrappedTileID> RenderTerrain::capMeshCover(std::set<UnwrappedTileID> tiles,
                                                      size_t maxTiles,
                                                      const std::array<double, 2>& origin) {
    if (maxTiles == 0) {
        return tiles;
    }
    // How many of its own widths the tile's centre is from the origin: the larger, the smaller
    // the tile shows on screen for the detail it holds
    const auto widthsAway = [&](const UnwrappedTileID& id) {
        const double scale = std::exp2(static_cast<double>(id.canonical.z));
        const double dx = (static_cast<double>(id.canonical.x) + 0.5) / scale + id.wrap - origin[0];
        const double dy = (static_cast<double>(id.canonical.y) + 0.5) / scale - origin[1];
        return std::hypot(dx, dy) * scale;
    };
    while (tiles.size() > maxTiles) {
        // Ties go by tile ID, so the same view keeps the same tiles from one call to the next.
        const auto coarsest = std::max_element(
            tiles.begin(), tiles.end(), [&](const UnwrappedTileID& a, const UnwrappedTileID& b) {
                const double wa = widthsAway(a);
                const double wb = widthsAway(b);
                return wa < wb || (wa == wb && b < a);
            });
        if (coarsest->canonical.z == 0) {
            tiles.erase(coarsest); // a whole world copy has no parent
            continue;
        }
        // The parent replaces every tile inside it (none of the cover's tiles overlap, so none
        // holds it). Each step takes a tile up a zoom or the count down, so this ends.
        const UnwrappedTileID parent(coarsest->wrap, coarsest->canonical.scaledTo(coarsest->canonical.z - 1));
        std::erase_if(tiles, [&](const UnwrappedTileID& id) { return id.isChildOf(parent); });
        tiles.insert(parent);
    }
    return tiles;
}

std::vector<OverscaledTileID> RenderTerrain::coarseMeshDEMTiles(const std::set<UnwrappedTileID>& cover,
                                                                 uint8_t demMaxZoom) {
    std::vector<OverscaledTileID> out;
    for (const auto& id : cover) {
        if (id.canonical.z < demMaxZoom) {
            out.emplace_back(id.canonical.z, id.wrap, id.canonical);
        }
    }
    return out;
}

std::vector<OverscaledTileID> RenderTerrain::meshDEMTiles(const std::set<UnwrappedTileID>& cover) const {
    return demSource ? coarseMeshDEMTiles(cover, demSource->getMaxZoom()) : std::vector<OverscaledTileID>{};
}

bool RenderTerrain::coverHolds(const std::set<UnwrappedTileID>& cover,
                               uint32_t zooms,
                               const UnwrappedTileID& tileID,
                               const Point<float>& point) {
    // The point in world widths (wrap included)
    const double scale = std::exp2(static_cast<double>(tileID.canonical.z));
    const double wx = (tileID.canonical.x + static_cast<double>(point.x) / util::EXTENT) / scale + tileID.wrap;
    const double wy = (tileID.canonical.y + static_cast<double>(point.y) / util::EXTENT) / scale;
    if (wy < 0.0 || wy >= 1.0) {
        return false;
    }
    for (uint8_t z = 0; z < 32; ++z) {
        if (!(zooms & (1u << z))) {
            continue;
        }
        const double tiles = std::exp2(static_cast<double>(z));
        const double x = std::floor(wx * tiles);
        const double wrap = std::floor(x / tiles);
        const UnwrappedTileID id(static_cast<int16_t>(wrap),
                                 CanonicalTileID(z,
                                                 static_cast<uint32_t>(x - wrap * tiles),
                                                 static_cast<uint32_t>(std::floor(wy * tiles))));
        if (cover.contains(id)) {
            return true;
        }
    }
    return false;
}

void RenderTerrain::setPlacementCover(std::set<UnwrappedTileID> cover) {
    placementCover = std::move(cover);
    placementCoverZooms = 0;
    for (const auto& id : placementCover) {
        placementCoverZooms |= 1u << id.canonical.z;
    }
}

void RenderTerrain::prepareSource(RenderOrchestrator& orchestrator) {
    // Find the DEM source if we haven't already (see header: must happen before
    // the frame's drape-target pool is built, or the first frame renders no terrain)
    if (!demSource && !impl->sourceID.empty()) {
        demSource = orchestrator.getRenderSource(impl->sourceID);
        if (!demSource) {
            Log::Warning(Event::Render, "Terrain could not find DEM source: " + impl->sourceID);
        }
    }
}

void RenderTerrain::update(RenderOrchestrator& orchestrator,
                           gfx::ShaderRegistry& shaders,
                           gfx::Context& context,
                           const TexturePool& texturePool,
                           const TransformState& state,
                           const std::shared_ptr<UpdateParameters>& updateParameters,
                           const RenderTree& /*renderTree*/,
                           UniqueChangeRequestVec& changes) {
    prepareSource(orchestrator);

    // Create layer group if we don't have one (including after rebuild)
    if (!layerGroup) {
        if (auto layerGroup_ = context.createLayerGroup(TERRAIN_LAYER_INDEX, /*initialCapacity=*/1, "terrain", false)) {
            layerGroup = std::move(layerGroup_);
            activateLayerGroup(true, changes);
        } else {
            Log::Error(Event::Render, "Failed to create terrain layer group");
            return;
        }
    }

    // Depth-pass twin of the terrain layer group; not activated in the
    // orchestrator, rendered only by renderDepth into the depth target
    if (!depthLayerGroup) {
        depthLayerGroup = context.createLayerGroup(TERRAIN_LAYER_INDEX, /*initialCapacity=*/1, "terrain-depth", false);
    }

    // Create tweaker if we don't have one
    if (!tweaker) {
        tweaker = std::make_unique<TerrainLayerTweaker>(this);
    }

    // The skirts are baked into the shared mesh, so a change of setting has to drop the mesh
    // and every tile drawable holding a buffer built from it.
    if (updateParameters && updateParameters->terrainSkirtLength != meshSkirtLength) {
        meshSkirtLength = updateParameters->terrainSkirtLength;
        mesh.reset();
        releaseOverlay();
        if (layerGroup) {
            layerGroup->clearDrawables();
        }
        if (depthLayerGroup) {
            depthLayerGroup->clearDrawables();
            depthDirty = true;
        }
        tilesWithDrawables.clear();
    }

    // If we don't have a DEM source, we can't create terrain drawables
    if (!demSource) {
        return;
    }

    // No early return when the DEM source has no tiles (below its minzoom, or before the first
    // loads): the mesh is the view's cover whatever is loaded, drawn flat until a DEM arrives.
    // Returning here drew no terrain at all below the minzoom, and on a zoom out past it left the
    // previous zoom's tiles on screen, since dropping tiles that left the cover is below.

    // Cast to LayerGroup for addDrawable
    auto* lg = static_cast<LayerGroup*>(layerGroup.get());
    if (!lg) {
        return;
    }

    // The loaded DEM tiles - rendered ones and the retained ancestors alike, so shallower mesh
    // tiles can bind an ancestor DEM. Their textures are made below, once the cover is known.
    ++demUpdateCounter;
    const std::vector<LoadedDEMTile> loadedTiles = loadedDEMTiles(demSource);
#if MLN_RENDER_BACKEND_OPENGL
    // This frame's DEM data by tile, for packing a tile into the GL array once a mesh tile binds it
    std::unordered_map<UnwrappedTileID, const DEMData*> frameDEMData;
#endif
    for (const auto& loaded : loadedTiles) {
#if MLN_RENDER_BACKEND_OPENGL
        frameDEMData.emplace(loaded.id, loaded.data);
#endif
        // All tiles come from the same raster-dem source, so they share one encoding and DEM
        // dimension
        demUnpackVector = loaded.data->getUnpackVector();
        demDim = loaded.data->dim;
    }

    // The mesh (and drape) tile set: an elevation-aware, LOD-based ideal cover
    // taken straight from the view, not from the DEM source's loaded tiles - so a
    // sparse DEM's low-zoom fallback tiles don't drag the drape resolution down
    // (blurry roads) or leave uncovered areas as skirt. DEM/drape textures fall
    // back to ancestors per tile below while exact tiles load. tileCover already
    // limits to the frustum (elevation included), so no extra cull is needed.
    // Use the cover Renderer::Impl already computed for this frame when available:
    // recomputing here can yield a different set once demDim is known (see
    // setFrameMeshCover), which would desync this mesh from the drape-target pool.
    // The cover is already capped per load mode (computeMeshCover).
    std::set<UnwrappedTileID> meshTiles = frameMeshCover ? std::move(*frameMeshCover)
                                                         : computeMeshCover(state, updateParameters);
    frameMeshCover.reset();

    // Drop drawables and cached DEM textures for tiles that left the mesh tile
    // set, keeping everything else intact between frames
    std::unordered_set<OverscaledTileID> currentTiles;
    for (const auto& id : meshTiles) {
        currentTiles.emplace(id.canonical.z, id.wrap, id.canonical);
    }
    lg->removeDrawablesIf(
        [&](gfx::Drawable& drawable) { return drawable.getTileID() && !currentTiles.contains(*drawable.getTileID()); });
    auto* depthLg = static_cast<LayerGroup*>(depthLayerGroup.get());
    if (depthLg) {
        if (depthLg->removeDrawablesIf([&](gfx::Drawable& drawable) {
                return drawable.getTileID() && !currentTiles.contains(*drawable.getTileID());
            }) > 0) {
            depthDirty = true;
        }
    }
    for (auto it = tilesWithDrawables.begin(); it != tilesWithDrawables.end();) {
        if (!currentTiles.contains(it->first)) {
            drawableDemCoords.erase(it->first);
            it = tilesWithDrawables.erase(it);
        } else {
            ++it;
        }
    }
    // A DEM tile is related to the cover when it is a mesh tile, an ancestor of one or a
    // descendant of one.
    const auto relatedToCover = [&](const UnwrappedTileID& demTile) {
        return std::any_of(meshTiles.begin(), meshTiles.end(), [&](const UnwrappedTileID& mesh) {
            return mesh == demTile || mesh.isChildOf(demTile) || demTile.isChildOf(mesh);
        });
    };
    // Retain cached DEM textures that are related to the current tile set so they
    // can serve as ancestor fallbacks while exact tiles load (as maplibre-gl-js
    // retains terrain tiles in its source cache); drop unrelated ones
    for (auto it = demTextures.begin(); it != demTextures.end();) {
        if (relatedToCover(it->first)) {
            it = std::next(it);
        } else {
#if MLN_RENDER_BACKEND_OPENGL
            freeDEMArrayLayer(it->first);
#endif
            it = demTextures.erase(it);
            context.renderingStats().numDEMTexturesReleased++;
        }
    }
    // Decode a texture for each loaded DEM tile the cover relates to, the only ones the step above
    // keeps. The DEM source loads past the mesh's reach (the cover is capped to the tiles nearest
    // the camera, and its own cover is not), and giving those tiles a texture had the step above
    // drop it again in the same update: a view at rest made and threw away textures every frame.
    for (const auto& loaded : loadedTiles) {
        if (auto existing = demTextures.find(loaded.id); existing != demTextures.end()) {
            existing->second.lastUsed = demUpdateCounter;
        } else if (!relatedToCover(loaded.id)) {
            continue;
        } else if (auto texture = createDEMTexture(context, *loaded.data)) {
            // Keep the texture available for elevation sampling by non-draped layers
            demTextures[loaded.id] = {texture, loaded.data->dim, demUpdateCounter};
            context.renderingStats().numDEMTexturesCreated++;
        }
    }
    // Cap the cache: ancestor/descendant relations accumulate while browsing
    // (zooming makes whole chains "related"), which previously grew past 2GB
    // of DEM textures and overflowed/OOMed. Evict least-recently-used entries
    // that were not used this frame until the cache is back under budget.
    if (demTextures.size() > maxDEMTextures) {
        std::vector<std::pair<uint64_t, UnwrappedTileID>> evictable;
        for (const auto& [id, entry] : demTextures) {
            if (entry.lastUsed != demUpdateCounter) {
                evictable.emplace_back(entry.lastUsed, id);
            }
        }
        std::sort(evictable.begin(), evictable.end());
        for (const auto& [lastUsed, id] : evictable) {
            if (demTextures.size() <= maxDEMTextures) {
                break;
            }
#if MLN_RENDER_BACKEND_OPENGL
            freeDEMArrayLayer(id);
#endif
            demTextures.erase(id);
            context.renderingStats().numDEMTexturesReleased++;
        }
    }

    // Create terrain drawables for each mesh tile
    const uint8_t demMaxZoom = demSource->getMaxZoom();
    for (const auto& unwrapped : meshTiles) {
        const OverscaledTileID tileID(unwrapped.canonical.z, unwrapped.wrap, unwrapped.canonical);
        // The tile's own DEM: itself, or past the DEM's maxzoom its maxzoom ancestor, which is the
        // deepest DEM that will ever load for it (see demTileFor). Binding that one as tier 2 keeps
        // an overzoomed tile on the early-out below instead of searching ancestors every frame.
        const UnwrappedTileID ownDEM = demTileFor(unwrapped, demMaxZoom);

        // Skip if the tile already has a drawable bound to its own DEM, but mark that DEM used:
        // this early-out is a tier-2 tile's only path, so the LRU could otherwise evict the
        // texture from under the drawable still sampling it.
        if (const auto existing = tilesWithDrawables.find(tileID);
            existing != tilesWithDrawables.end() && existing->second.tier == 2) {
            if (auto cached = demTextures.find(ownDEM); cached != demTextures.end()) {
                cached->second.lastUsed = demUpdateCounter;
            }
            continue;
        }

        // Resolve the DEM texture: the tile's own decoded DEM if available,
        // otherwise the closest cached ancestor as a fallback so the terrain
        // mesh stays up while the tile loads (as maplibre-gl-js does),
        // otherwise the flat placeholder
        std::shared_ptr<gfx::Texture2D> demTexture;
        // {scale, x offset, y offset, DEM dim}: maps tile-local coords (0..EXTENT)
        // into the bound DEM tile's normalized space, matching getTerrainData so
        // the terrain mesh and the elevated layers sample identically. The DEM
        // dimension rides in .w for the shader's get_elevation() call.
        std::array<float, 4> demCoords{{1.0f / util::EXTENT, 0.0f, 0.0f, static_cast<float>(demDim)}};
        uint8_t demTier = 0;
        // DEM tile whose texture / array-layer this tile uses: its zoom decides whether an
        // existing drawable is rebound, and the GL instanced-depth block reads its array layer.
        const UnwrappedTileID* demTileUsed = nullptr;

        if (auto cached = demTextures.find(ownDEM); cached != demTextures.end()) {
            cached->second.lastUsed = demUpdateCounter;
            demTexture = cached->second.texture;
            demTier = 2;
            demTileUsed = &cached->first;
            if (ownDEM != unwrapped) {
                const auto off = demSubTileOffset(unwrapped.canonical, ownDEM.canonical);
                demCoords = {{1.0f / (util::EXTENT * off.scale),
                              off.dx / off.scale,
                              off.dy / off.scale,
                              static_cast<float>(demDim)}};
            }
        } else {
            // Fall back to the closest cached ancestor DEM
            const UnwrappedTileID* ancestorID = nullptr;
            DEMTextureEntry* ancestorEntry = nullptr;
            int bestZoom = -1;
            for (auto& [candidate, entry] : demTextures) {
                if (candidate != unwrapped && unwrapped.isChildOf(candidate) &&
                    static_cast<int>(candidate.canonical.z) > bestZoom) {
                    bestZoom = candidate.canonical.z;
                    ancestorID = &candidate;
                    ancestorEntry = &entry;
                    demTexture = entry.texture;
                }
            }
            if (!demTexture) {
                // No DEM at all yet: render the mesh flat, at the height loaded around it,
                // so the draped map still shows (a briefly flat area is less jarring than a
                // hole in the terrain)
                demTexture = getFlatDEMTexture(context, standInElevation(elevationIndex.get(), unwrapped));
                if (!demTexture) {
                    continue;
                }
            } else {
                ancestorEntry->lastUsed = demUpdateCounter;
                demTier = 1;
                demTileUsed = ancestorID;
                const auto off = demSubTileOffset(unwrapped.canonical, ancestorID->canonical);
                demCoords = {{1.0f / (util::EXTENT * off.scale),
                              off.dx / off.scale,
                              off.dy / off.scale,
                              static_cast<float>(demDim)}};
            }
        }

        // If a drawable already exists for this tile, keep it until a better DEM can be
        // bound - a higher tier, or a deeper ancestor while the tile's own DEM is missing (a
        // z13 tile first built on a z6 ancestor renders flat until z12 replaces it) - then
        // replace it
        const terrain::DEMBinding binding{
            demTier, static_cast<int8_t>(demTileUsed ? static_cast<int>(demTileUsed->canonical.z) : -1)};
        if (const auto existing = tilesWithDrawables.find(tileID); existing != tilesWithDrawables.end()) {
            if (!terrain::shouldRebind(existing->second, binding)) {
                continue;
            }
            lg->removeDrawablesIf(
                [&](gfx::Drawable& drawable) { return drawable.getTileID() && *drawable.getTileID() == tileID; });
            if (depthLg) {
                depthLg->removeDrawablesIf(
                    [&](gfx::Drawable& drawable) { return drawable.getTileID() && *drawable.getTileID() == tileID; });
                depthDirty = true;
            }
            tilesWithDrawables.erase(existing);
        }
        drawableDemCoords[tileID] = demCoords;
#if MLN_RENDER_BACKEND_OPENGL
        {
            float layer = -1.0f;
            if (demTileUsed) {
                // Pack the DEM into the array for the instanced depth pass only once a mesh tile
                // binds it: packing every loaded DEM tile let the retained ancestors fill the 64
                // layers, and mesh tiles left without one drop out of the depth pass (no occlusion
                // over them). A texture is bound the frame it is made, while its DEM is loaded.
                if (!demArrayLayer.contains(*demTileUsed)) {
                    if (const auto data = frameDEMData.find(*demTileUsed); data != frameDEMData.end()) {
                        packDEMArrayLayer(context, *demTileUsed, *data->second);
                    }
                }
                if (const auto la = demArrayLayer.find(*demTileUsed); la != demArrayLayer.end()) {
                    layer = static_cast<float>(la->second);
                }
            }
            drawableDemLayer[tileID] = layer;
        }
#endif

        // Create terrain drawable for this tile
        const auto renderTarget = texturePool.getRenderTarget(unwrapped);
        if (!renderTarget) {
            continue;
        }
        auto drawable = createDrawableForTile(context, shaders, tileID, demTexture, renderTarget->getTexture());
        if (drawable) {
            lg->addDrawable(std::move(drawable));
            tilesWithDrawables[tileID] = binding;
#if !MLN_RENDER_BACKEND_OPENGL
            // Non-GL backends: one depth drawable per tile (no instancing path there).
            if (depthLg) {
                if (auto depthDrawable = createDrawableForTile(
                        context, shaders, tileID, demTexture, nullptr, MeshPass::Depth)) {
                    depthLg->addDrawable(std::move(depthDrawable));
                    depthDirty = true;
                }
            }
#endif
        }
    }

    // Debug-only, off by default: gate the whole above-ground check (per-frame free-camera +
    // elevation sampling) on the flag so it costs nothing unless explicitly enabled.
    if (updateParameters && updateParameters->debugAboveGroundLog) {
        logAboveGroundMargin(state);
    }

#if MLN_RENDER_BACKEND_OPENGL
    // GL: collect the per-instance (tile, dem_coords, dem_layer) list for the whole mesh tile
    // set and rebuild the single instanced depth drawable only when that set changes (its
    // transforms refresh every frame in updateInstancedDepthUBO). Tiles without a packed DEM
    // array layer (-1) are skipped - they briefly miss depth occlusion, the same tolerance the
    // old ancestor/placeholder fallback had.
    {
        std::vector<DepthInstance> instances;
        instances.reserve(meshTiles.size());
        std::size_t sig = 0;
        for (const auto& unwrapped : meshTiles) {
            const OverscaledTileID tileID(unwrapped.canonical.z, unwrapped.wrap, unwrapped.canonical);
            const auto lc = drawableDemLayer.find(tileID);
            if (lc == drawableDemLayer.end() || lc->second < 0.0f || instances.size() >= maxDepthInstances) {
                continue;
            }
            const auto cc = drawableDemCoords.find(tileID);
            const std::array<float, 4> coords =
                cc != drawableDemCoords.end()
                    ? cc->second
                    : std::array<float, 4>{{1.0f / util::EXTENT, 0.0f, 0.0f, static_cast<float>(demDim)}};
            instances.push_back({tileID, coords, lc->second});
            util::hash_combine(sig, std::hash<OverscaledTileID>{}(tileID));
            util::hash_combine(sig, static_cast<int>(lc->second));
        }
        depthInstances = std::move(instances);
        if (sig != depthInstanceSignature) {
            depthInstanceSignature = sig;
            rebuildInstancedDepthDrawable(context, shaders);
            depthDirty = true;
        }
    }
#endif
}

void RenderTerrain::logAboveGroundMargin(const TransformState& state) {
    // Log the camera eye's clearance over the *rendered* terrain surface each frame (throttled),
    // so the flight/interaction tests can report when the sea-level-anchored camera dips below
    // terrain - the FPV underground/white artifact (TERRAIN.md Phase 4). Groundwork for a future
    // terrain-anchored camera: a concrete, measurable "how far under, and where" signal.
    if (!demSource) {
        return;
    }
    const auto fco = state.getFreeCameraOptions();
    const auto loc = fco.getLocation(); // eye Lat/Lng + altitude in metres (engine's own conversion)
    if (!fco.position || !loc) {
        return;
    }
    const double now = util::MonotonicTimer::now().count();
    if (now - lastAboveGroundLog < kAboveGroundLogInterval) {
        return;
    }
    lastAboveGroundLog = now;

    // Sample the rendered (exaggerated) terrain height directly under the eye. The eye's
    // horizontal position is the free-camera mercator x/y (0..1); getElevation walks to the best
    // loaded DEM ancestor, so a deep sample zoom just picks the finest tile available there.
    const auto& p = *fco.position;
    constexpr int sampleZoom = 14;
    const double n = std::pow(2.0, sampleZoom);
    const double fx = p[0] * n;
    const double fy = p[1] * n;
    const auto tx = static_cast<int64_t>(std::floor(fx));
    const auto ty = static_cast<int64_t>(std::floor(fy));
    const UnwrappedTileID sampleTile(static_cast<uint8_t>(sampleZoom), tx, ty);
    const auto localX = static_cast<float>((fx - static_cast<double>(tx)) * util::EXTENT);
    const auto localY = static_cast<float>((fy - static_cast<double>(ty)) * util::EXTENT);

    const double groundM = getElevationWithExaggeration(sampleTile, localX, localY);
    const double marginM = loc->altitude - groundM;
    // Only log when the camera is near or below the terrain - the interesting case, and low
    // noise (normal viewing sits km above). A DEM miss reads as groundM==0 -> large positive
    // margin, so it also stays below this gate and is not mistaken for real clearance.
    if (marginM >= kAboveGroundAlertM) {
        return;
    }
    std::ostringstream os;
    os << std::fixed << std::setprecision(1) << "ABOVE-GROUND marginM=" << marginM << " camAltM=" << loc->altitude
       << " groundM=" << groundM << " under=" << (marginM < 0.0 ? 1 : 0) << std::setprecision(4)
       << " zoom=" << state.getZoom() << " pitch=" << state.getPitch() << " lng=" << loc->location.longitude()
       << " lat=" << loc->location.latitude();
    Log::Info(Event::Render, os.str());
}

bool RenderTerrain::normalizeTileCoordinates(UnwrappedTileID& tileID, float& x, float& y) {
    constexpr float extent = static_cast<float>(util::EXTENT);
    if (x >= 0.0f && x < extent && y >= 0.0f && y < extent) {
        return true;
    }

    const auto offsetX = static_cast<int64_t>(std::floor(x / extent));
    const auto offsetY = static_cast<int64_t>(std::floor(y / extent));

    const int64_t dim = int64_t{1} << tileID.canonical.z;
    const int64_t tileY = static_cast<int64_t>(tileID.canonical.y) + offsetY;
    if (tileY < 0 || tileY >= dim) {
        // Past a pole. The tile grid does not continue, so there is nothing to sample.
        return false;
    }

    // Rounding can leave the shifted coordinate exactly on the far edge, which belongs to
    // the next tile over; keep it inside the tile we just resolved.
    x = util::clamp(x - static_cast<float>(offsetX) * extent, 0.0f, std::nextafter(extent, 0.0f));
    y = util::clamp(y - static_cast<float>(offsetY) * extent, 0.0f, std::nextafter(extent, 0.0f));

    // x wraps around the world rather than ending: hand the constructor a global tile x and
    // let it derive the wrap.
    const int64_t globalX = static_cast<int64_t>(tileID.wrap) * dim + static_cast<int64_t>(tileID.canonical.x) +
                            offsetX;
    tileID = UnwrappedTileID(tileID.canonical.z, globalX, tileY);
    return true;
}

float RenderTerrain::getElevation(const UnwrappedTileID& tileID_, float x, float y) const {
    if (!demSource) {
        return 0.0f;
    }

    UnwrappedTileID tileID = tileID_;
    if (!normalizeTileCoordinates(tileID, x, y)) {
        return 0.0f;
    }

    // Deepest loaded DEM tile (with data) matching the requested tile or an ancestor of it
    const LoadedDEMTile* best = nullptr;
    const auto loaded = loadedDEMTiles(demSource);
    for (const auto& candidate : loaded) {
        if ((candidate.id == tileID || tileID.isChildOf(candidate.id)) &&
            (!best || candidate.id.canonical.z > best->id.canonical.z)) {
            best = &candidate;
        }
    }
    if (!best) {
        return 0.0f;
    }
    // Map the tile-local coordinate into the (possibly ancestor) DEM tile
    return sampleDEM(*best->data, demSubTileOffset(tileID.canonical, best->id.canonical), x, y);
}

float RenderTerrain::getElevationWithExaggeration(const UnwrappedTileID& tileID, float x, float y) const {
    return getElevation(tileID, x, y) * getExaggeration();
}

std::optional<std::function<float(const Point<float>&)>> RenderTerrain::elevationSampler(
    const UnwrappedTileID& tileID) const {
    if (!demSource || !isEnabled()) {
        return std::nullopt;
    }
    // Labels placed on the CPU stand on the ground as high as the wave has raised it, as the
    // shaders stand the rest (terrain_wave).
    const auto wave = getDrawableWave(tileID);
    const LoadedDEMTile* best = nullptr;
    const auto loaded = loadedDEMTiles(demSource);
    for (const auto& candidate : loaded) {
        if ((candidate.id == tileID || tileID.isChildOf(candidate.id)) &&
            (!best || candidate.id.canonical.z > best->id.canonical.z)) {
            best = &candidate;
        }
    }
    if (!best) {
        // No DEM tile covers the whole tile, as for a tile shallower than the DEM cover when no
        // ancestor has loaded: read the deepest loaded tile under each point from the height copy
        // (one frame old here, and it owns its data)
        const auto index = elevationIndex;
        if (!index) {
            return std::nullopt;
        }
        const style::Terrain::Wave& shape = impl->wave;
        return [index, tileID, wave, peak = shape.peak, crest = shape.crest](const Point<float>& p) -> float {
            const double tiles = static_cast<double>(1u << tileID.canonical.z);
            const double worldX = static_cast<double>(tileID.canonical.x) + tileID.wrap * tiles + p.x / util::EXTENT;
            const double worldY = static_cast<double>(tileID.canonical.y) + p.y / util::EXTENT;
            const LatLng latLng = Projection::unproject(
                {worldX / tiles * util::tileSize_D, worldY / tiles * util::tileSize_D}, 1.0, LatLng::Unwrapped);
            return static_cast<float>(index->getElevation(latLng).value_or(0.0)) *
                   waveHeight(p, wave, peak, crest);
        };
    }
    const DEMData* demData = best->data;
    const auto off = demSubTileOffset(tileID.canonical, best->id.canonical);
    const float exaggeration = getExaggeration();
    return [this, tileID, demData, off, exaggeration, wave](const Point<float>& p) -> float {
        // Line-label anchors and collision circles reach past the tile edge (the symbol buffer).
        // Inside the DEM tile, sample it; past it, find the neighbouring tile's height
        // (getElevation normalises the point into it) rather than clamp to this tile's edge.
        const float xInDem = (off.dx * util::EXTENT + p.x) / off.scale;
        const float yInDem = (off.dy * util::EXTENT + p.y) / off.scale;
        const float risen = waveHeight(p, wave, impl->wave.peak, impl->wave.crest);
        if (xInDem < 0.0f || xInDem >= util::EXTENT || yInDem < 0.0f || yInDem >= util::EXTENT) {
            return getElevationWithExaggeration(tileID, p.x, p.y) * risen;
        }
        return sampleDEM(*demData, off, p.x, p.y) * exaggeration * risen;
    };
}

std::array<float, 4> RenderTerrain::getDrawableWave(const UnwrappedTileID& tileID) const {
    const style::Terrain::Wave& wave = impl->wave;
    if (wave.width <= 0.0f) {
        return {0, 0, 0, 0};
    }
    // The wave's centre in world tiles at z0 (Web Mercator), x = (lon + 180) / 360,
    // y = (1 - ln(tan(lat) + sec(lat)) / pi) / 2, and the z0 world tiles a metre of ground spans
    // there, 1 / (2 pi R cos(lat)): mercator stretches ground by 1 / cos(lat).
    const double lat = util::deg2rad(wave.latitude);
    const double worldX = (wave.longitude + 180.0) / 360.0;
    const double worldY = (1.0 - std::log(std::tan(lat) + 1.0 / std::cos(lat)) / std::numbers::pi) / 2.0;
    const double scale = std::pow(2.0, tileID.canonical.z);
    const double units = util::EXTENT * scale;
    const double perMetre = units / (util::M2PI * util::EARTH_RADIUS_M * std::cos(lat));
    return {static_cast<float>((worldX - (tileID.canonical.x + tileID.wrap * scale) / scale) * units),
            static_cast<float>((worldY - tileID.canonical.y / scale) * units),
            static_cast<float>(wave.front * perMetre),
            static_cast<float>(wave.width * perMetre)};
}

std::array<float, 4> RenderTerrain::getWaveShape() const {
    return {impl->wave.peak, impl->wave.crest, 0, 0};
}

float RenderTerrain::waveHeight(const Point<float>& pos,
                                const std::array<float, 4>& wave,
                                const float peak,
                                const float crest) {
    if (wave[3] <= 0.0f) {
        return 1.0f;
    }
    const float p = (wave[2] - std::hypot(pos.x - wave[0], pos.y - wave[1])) / wave[3];
    if (p <= 0.0f) {
        return 0.0f;
    }
    if (p >= 1.0f) {
        return 1.0f;
    }
    if (p < crest) {
        return peak * (1.0f - std::pow(1.0f - p / crest, 3.0f));
    }
    const float x = (p - crest) / (1.0f - crest);
    const float settle = x < 0.5f ? 4.0f * x * x * x : 1.0f - std::pow(2.0f - 2.0f * x, 3.0f) / 2.0f;
    return peak + (1.0f - peak) * settle;
}

std::optional<LatLng> RenderTerrain::pickLatLng(const TransformState& state, const ScreenCoordinate& pixel) const {
    if (!isEnabled()) {
        return std::nullopt;
    }
    // Sample the map side's height copy, kept current every frame (updateElevationIndex): one hash
    // lookup per zoom level for each of the march's samples, and the same answer the map's pick
    // (Map::latLngForPixelOnTerrain) gives for the same pixel
    const auto& index = elevationIndex;
    if (!index) {
        return std::nullopt;
    }
    return pickTerrainSurface(
        state, pixel, [&index](const LatLng& latLng) { return index->getElevation(latLng); }, index->getMaxElevation());
}

bool RenderTerrain::updateElevationIndex() {
    if (!demSource || !isEnabled()) {
        elevationGrids.clear();
        const bool changed = elevationIndex != nullptr;
        elevationIndex.reset();
        ++elevationIndexGeneration;
        return changed;
    }
    const auto loaded = loadedDEMTiles(demSource);
    const float exaggeration = getExaggeration();
    bool changed = !elevationIndex || elevationIndex->getExaggeration() != exaggeration ||
                   loaded.size() != elevationGrids.size();
    if (!changed) {
        for (const auto& tile : loaded) {
            const auto found = elevationGrids.find(tile.id);
            if (found == elevationGrids.end() || found->second.source != tile.data) {
                changed = true;
                break;
            }
        }
    }
    if (!changed) {
        return false;
    }
    std::unordered_map<UnwrappedTileID, ElevationGridCopy> grids;
    std::vector<TerrainElevationIndex::Tile> tiles;
    tiles.reserve(loaded.size());
    for (const auto& tile : loaded) {
        ElevationGridCopy copy;
        if (const auto found = elevationGrids.find(tile.id);
            found != elevationGrids.end() && found->second.source == tile.data) {
            copy = found->second;
        } else {
            copy = {tile.data, std::make_shared<const TerrainElevationIndex::Grid>(*tile.data)};
        }
        tiles.push_back({tile.id, copy.grid});
        grids.emplace(tile.id, std::move(copy));
    }
    elevationGrids = std::move(grids);
    if (tiles.empty()) {
        // Terrain on with no DEM loaded yet: nothing to hand over, and nothing changed if the
        // map already has none
        const bool hadIndex = elevationIndex != nullptr;
        elevationIndex.reset();
        ++elevationIndexGeneration;
        return hadIndex;
    }
    elevationIndex = std::make_shared<const TerrainElevationIndex>(std::move(tiles), exaggeration);
    ++elevationIndexGeneration;
    return true;
}

std::optional<double> RenderTerrain::getElevationForLatLng(const LatLng& latLng) const {
    if (!demSource || !isEnabled()) {
        return std::nullopt;
    }
    // The height of the deepest of `tiles` that contains the point
    const auto sampleDeepest = [&](const std::vector<LoadedDEMTile>& tiles) -> std::optional<double> {
        const LoadedDEMTile* best = nullptr;
        double bestX = 0;
        double bestY = 0;
        for (const auto& candidate : tiles) {
            const UnwrappedTileID& id = candidate.id;
            const auto z = static_cast<int32_t>(id.canonical.z);
            if (best && z <= static_cast<int32_t>(best->id.canonical.z)) {
                continue;
            }
            // The integer-zoom overload projects into tile units (world size 2^z), not pixels.
            const Point<double> world = Projection::project(latLng, z);
            const double tilesAcross = std::pow(2.0, z);
            const double tx = world.x -
                              (static_cast<double>(id.canonical.x) + static_cast<double>(id.wrap) * tilesAcross);
            const double ty = world.y - static_cast<double>(id.canonical.y);
            if (tx < 0.0 || tx >= 1.0 || ty < 0.0 || ty >= 1.0) {
                continue;
            }
            best = &candidate;
            bestX = tx * util::EXTENT;
            bestY = ty * util::EXTENT;
        }
        if (!best) {
            return std::nullopt;
        }
        // Sample the tile just found; getElevation would search the DEM tiles for it again
        return static_cast<double>(
            sampleDEM(*best->data, {1.0f, 0.0f, 0.0f}, static_cast<float>(bestX), static_cast<float>(bestY)) *
            getExaggeration());
    };
    if (const auto held = sampleDeepest(loadedDEMTiles(demSource))) {
        return held;
    }
    // No tile the source holds for the cover contains the point, but its cache may: the cover
    // leaves out ground that rises above the camera, all of it around a camera put below the
    // terrain. It always includes the tile under the centre, in view or not
    // (TileParameters::coverCenter), whose height lets the clamp raise such a camera out of the
    // ground (Map::setCenterClampedToGround).
    return sampleDeepest(loadedDEMTiles(demSource, true));
}

std::vector<RenderTerrain::DrawnTile> RenderTerrain::getDrawnTiles() const {
    std::vector<DrawnTile> tiles;
    if (!layerGroup) {
        return tiles;
    }
    tiles.reserve(layerGroup->getDrawableCount());
    visitLayerGroupDrawables(*layerGroup, [&](gfx::Drawable& drawable) {
        if (const auto& tileID = drawable.getTileID(); tileID && drawable.getEnabled()) {
            tiles.push_back({*tileID, drawable.getTexture(0), getDrawableDemCoords(*tileID)});
        }
    });
    return tiles;
}

std::optional<RenderTerrain::TerrainData> RenderTerrain::getTerrainData(const UnwrappedTileID& tileID) const {
    // Find the DEM texture matching the requested tile, or its closest available ancestor
    const UnwrappedTileID* demTileID = nullptr;
    const DEMTextureEntry* entry = nullptr;
    int bestZoom = -1;
    for (const auto& [candidate, candidateEntry] : demTextures) {
        if ((candidate == tileID || tileID.isChildOf(candidate)) &&
            static_cast<int>(candidate.canonical.z) > bestZoom) {
            bestZoom = candidate.canonical.z;
            demTileID = &candidate;
            entry = &candidateEntry;
        }
    }
    if (!entry || !entry->texture) {
        return std::nullopt;
    }

    // Map tile-local coordinates (0..EXTENT) of the requested tile into
    // normalized coordinates (0..1) of the (possibly ancestor) DEM tile
    const auto off = demSubTileOffset(tileID.canonical, demTileID->canonical);

    return TerrainData{
        .demTexture = entry->texture,
        .demCoords = {{1.0f / (util::EXTENT * off.scale), off.dx / off.scale, off.dy / off.scale, 0.0f}},
        .demDim = static_cast<float>(entry->dim),
        .demZoom = demTileID->canonical.z,
    };
}

std::optional<RenderTerrain::TerrainData> RenderTerrain::getTerrainData(const UnwrappedTileID& tileID,
                                                                        gfx::Context& context) {
    auto data = getTerrainData(tileID);
    if (data && data->demZoom == tileID.canonical.z) {
        return data;
    }
    // No DEM tile of the tile's own zoom covers it. Either it is deeper than the DEM, and an
    // ancestor's is all there is to read, or it is shallower than the DEM loaded under it (a
    // source whose maxzoom is below the DEM's zoom there), under no DEM tile at all or only a
    // prefetched one zooms coarser: a z13 label tile under a z10 DEM, beside a mesh drawn from
    // z14 DEM tiles. On that its symbols, circles and extrusions stand on heights the mesh has
    // not got, sunk out of sight behind the slope they belong on or floating over a valley, or at
    // sea level. The heights loaded under it are in elevationIndex, so give it a DEM sampled from
    // them, the deepest under each point, as the mesh and elevationSampler's collision boxes have.
    const auto& index = elevationIndex;
    if (!index) {
        sampledDEMMissed = sampledDEMMissed || !data;
        return data;
    }
    auto& entry = sampledDEMTextures[tileID];
    entry.lastUsedFrame = sampledDEMFrame;
    if (entry.indexGeneration != elevationIndexGeneration) {
        const auto cover = index->cover(tileID);
        if (cover.signature != entry.cover.signature) {
            entry.coverChangedFrame = sampledDEMFrame;
        }
        entry.cover = cover;
        entry.indexGeneration = elevationIndexGeneration;
    }
    if (entry.cover.deepest < 0 || (data && entry.cover.deepest <= data->demZoom)) {
        // Nothing loaded over it is finer than the ancestor (or than sea level)
        return data;
    }
    if (!entry.texture || entry.signature != entry.cover.signature) {
        const bool due = !entry.texture || sampledDEMFrame - entry.coverChangedFrame >= sampledDEMSettleFrames ||
                         sampledDEMFrame - entry.sampledFrame >= sampledDEMMaxStaleFrames;
        if (!due || sampledDEMBuilds >= maxSampledDEMBuildsPerFrame) {
            sampledDEMDeferred = true;
        } else {
            ++sampledDEMBuilds;
            constexpr int32_t border = 2; // as DEMData's, which get_elevation addresses
            const int32_t side = sampledDEMDim + 2 * border;
            const auto heights = index->sampleGrid(tileID, sampledDEMDim, border);
            auto image = std::make_shared<PremultipliedImage>(
                Size{static_cast<uint32_t>(side), static_cast<uint32_t>(side)});
            for (size_t i = 0; i < heights.size(); ++i) {
                const auto pixel = encodeDEMHeight(demUnpackVector, heights[i]);
                std::memcpy(image->data.get() + i * 4, pixel.data(), pixel.size());
            }
            auto texture = context.createTexture2D();
            texture->setImage(image);
            texture->setSamplerConfiguration({.filter = gfx::TextureFilterType::Nearest,
                                              .wrapU = gfx::TextureWrapType::Clamp,
                                              .wrapV = gfx::TextureWrapType::Clamp});
            entry.texture = std::move(texture);
            entry.signature = entry.cover.signature;
            entry.sampledFrame = sampledDEMFrame;
            context.renderingStats().numDEMTexturesCreated++;
        }
    }
    if (!entry.texture) {
        return data;
    }
    return TerrainData{
        .demTexture = entry.texture,
        .demCoords = {{1.0f / util::EXTENT, 0.0f, 0.0f, 0.0f}},
        .demDim = static_cast<float>(sampledDEMDim),
        .demZoom = static_cast<uint8_t>(entry.cover.deepest),
    };
}

bool RenderTerrain::takeSampledDEMRedraw() {
    bool redraw = (sampledDEMMissed && elevationIndex) || sampledDEMDeferred;
    for (const auto& [id, entry] : sampledDEMTextures) {
        if (entry.lastUsedFrame == sampledDEMFrame && entry.indexGeneration != elevationIndexGeneration) {
            redraw = true;
        }
    }
    // Drawables hold their own references, so dropping the least recently asked for frees only
    // what nothing draws with; those this frame drew with stay, however many
    while (sampledDEMTextures.size() > maxSampledDEMTextures) {
        auto oldest = std::min_element(
            sampledDEMTextures.begin(), sampledDEMTextures.end(), [](const auto& a, const auto& b) {
                return a.second.lastUsedFrame < b.second.lastUsedFrame;
            });
        if (oldest->second.lastUsedFrame == sampledDEMFrame) {
            break;
        }
        sampledDEMTextures.erase(oldest);
    }
    sampledDEMMissed = false;
    sampledDEMDeferred = false;
    sampledDEMBuilds = 0;
    ++sampledDEMFrame;
    return redraw;
}

std::array<uint8_t, 4> RenderTerrain::encodeDEMHeight(const std::array<float, 4>& unpack, float metres) {
    // Both encodings weigh R, G and B as 65536, 256 and 1 steps of unpack[2] metres, offset by
    // unpack[3]: count the steps and split them into bytes
    const auto steps = std::lround((static_cast<double>(metres) + unpack[3]) / unpack[2]);
    const auto clamped = static_cast<uint32_t>(std::clamp<long>(steps, 0, 0xFFFFFF));
    return {{static_cast<uint8_t>(clamped >> 16),
             static_cast<uint8_t>((clamped >> 8) & 0xFF),
             static_cast<uint8_t>(clamped & 0xFF),
             255}};
}

float RenderTerrain::standInElevation(const TerrainElevationIndex* index, const UnwrappedTileID& tileID) {
    if (!index) {
        return 0.0f;
    }
    // A 5x5 grid from half a tile before the tile to half a tile past it
    constexpr int samples = 5;
    const double tiles = static_cast<double>(1u << tileID.canonical.z);
    double sum = 0.0;
    int hits = 0;
    for (int j = 0; j < samples; ++j) {
        for (int i = 0; i < samples; ++i) {
            const double worldX = tileID.canonical.x + tileID.wrap * tiles - 0.5 + 2.0 * i / (samples - 1);
            const double worldY = std::clamp(tileID.canonical.y - 0.5 + 2.0 * j / (samples - 1), 0.0, tiles);
            const LatLng latLng = Projection::unproject(
                {worldX / tiles * util::tileSize_D, worldY / tiles * util::tileSize_D}, 1.0, LatLng::Unwrapped);
            if (const auto height = index->getElevation(latLng)) {
                sum += *height;
                ++hits;
            }
        }
    }
    const float exaggeration = index->getExaggeration();
    return hits && exaggeration > 0.0f ? static_cast<float>(sum / hits / exaggeration) : 0.0f;
}

const std::shared_ptr<gfx::Texture2D>& RenderTerrain::getFlatDEMTexture(gfx::Context& context, float metres) {
    const auto pixel = encodeDEMHeight(demUnpackVector, metres);
    const uint32_t key = (pixel[0] << 16) | (pixel[1] << 8) | pixel[2];
    if (const auto found = flatDEMTextures.find(key); found != flatDEMTextures.end()) {
        return found->second;
    }
    // One texture a height, for the few tiles waiting on their DEM at once; drawables hold
    // their own references, so dropping the lot when it grows frees only unused ones
    if (flatDEMTextures.size() >= 64) {
        flatDEMTextures.clear();
    }
    auto image = std::make_shared<PremultipliedImage>(Size{1, 1});
    std::memcpy(image->data.get(), pixel.data(), pixel.size());
    auto texture = context.createTexture2D();
    texture->setImage(image);
    texture->setSamplerConfiguration({.filter = gfx::TextureFilterType::Nearest,
                                      .wrapU = gfx::TextureWrapType::Clamp,
                                      .wrapV = gfx::TextureWrapType::Clamp});
    return flatDEMTextures.emplace(key, std::move(texture)).first->second;
}

void RenderTerrain::renderDepth(RenderOrchestrator& orchestrator,
                                const RenderTree& renderTree,
                                PaintParameters& parameters) {
    if (!depthLayerGroup || depthLayerGroup->empty()) {
        return;
    }
    prepareDepthTarget(parameters);
    if (!depthRenderTarget) {
        return;
    }
    // The packed-depth output is a function of the camera projection and the terrain mesh set
    // only. When neither changed since the last depth render, the existing depth texture is
    // still correct - skip the whole pass. This is what makes a static scene cheap; the depth
    // is redrawn only on camera movement or a mesh/tile change. (From 604f293; without this
    // gate the pass ran every frame, which is the state that flickered.)
    const mat4& proj = parameters.transformParams.projMatrix;
    const bool cameraMoved = !lastDepthProjMatrix || *lastDepthProjMatrix != proj;
    if (!depthDirty && !cameraMoved) {
        return;
    }

#if MLN_RENDER_BACKEND_OPENGL
    // Instanced depth pass: refresh the per-instance UBO array (camera-dependent transforms)
    // and bind the packed DEM array to the unit the shader's u_dem_array sampler expects. The
    // instanced drawable carries no gfx textures, so nothing else touches this unit during the
    // depth render. (Bind integration is the main on-device shakeout item - Texture2DArray is
    // GL-only and outside the gfx texture abstraction.)
    updateInstancedDepthUBO(parameters);
    // The DEM array is bound by the instanced drawable itself (DrawableGL::setArrayTexture ->
    // bindTextures), so no manual bind here.
#endif
    depthRenderTarget->render(orchestrator, renderTree, parameters);
    lastDepthProjMatrix = proj;
    depthDirty = false;
}

void RenderTerrain::prepareDepthTarget(PaintParameters& parameters) {
    // Called at the start of the render (before the upload phase) as well as from
    // renderDepth, so the depth target already exists when the symbol tweaker binds
    // getDepthTexture() for this frame. Creating it lazily in renderDepth alone left
    // the symbols bound to the far-plane placeholder for that frame - permanently so
    // in single-frame renders like the render tests, where terrain occlusion then
    // never engaged.
    const Size size = parameters.backend.getDefaultRenderable().getSize();
    if (size.isEmpty()) {
        // Early frames can run before the surface has a real size; a degenerate
        // render target here would hand the symbol tweaker a broken texture
        return;
    }
    if (!depthRenderTarget || !depthRenderTarget->getTexture() || depthRenderTarget->getTexture()->getSize() != size) {
        depthRenderTarget = parameters.context.createRenderTarget(
            size, gfx::TextureChannelDataType::UnsignedByte, /*stencil=*/false);
        if (!depthRenderTarget) {
            return;
        }
        // Far plane everywhere the terrain does not cover (unpack_depth(1,1,1,1) ~ 1.0)
        depthRenderTarget->setClearColor(Color::white());
        // The depth is packed into the four bytes; filtering would blend the bytes, not the
        // depths, so read the texel under the point as it is
        depthRenderTarget->getTexture()->setSamplerConfiguration({.filter = gfx::TextureFilterType::Nearest,
                                                                  .wrapU = gfx::TextureWrapType::Clamp,
                                                                  .wrapV = gfx::TextureWrapType::Clamp});
    }
    // (Re)attach the depth layer group; it may not have existed yet when the
    // target was first created on an early frame
    if (depthLayerGroup) {
        depthRenderTarget->addLayerGroup(depthLayerGroup, /*replace=*/true);
        depthDirty = true; // fresh target must be drawn
    }
}

const std::shared_ptr<gfx::Texture2D>& RenderTerrain::getDepthTexture(gfx::Context& context) {
    if (depthRenderTarget && depthRenderTarget->getTexture()) {
        return depthRenderTarget->getTexture();
    }
    if (!placeholderDepthTexture) {
        // Far-plane packed depth: symbols compare as visible until the pass runs
        auto image = std::make_shared<PremultipliedImage>(Size{1, 1});
        std::memset(image->data.get(), 0xFF, image->bytes());
        placeholderDepthTexture = context.createTexture2D();
        placeholderDepthTexture->setImage(image);
        placeholderDepthTexture->setSamplerConfiguration({.filter = gfx::TextureFilterType::Nearest,
                                                          .wrapU = gfx::TextureWrapType::Clamp,
                                                          .wrapV = gfx::TextureWrapType::Clamp});
    }
    return placeholderDepthTexture;
}

float RenderTerrain::getExaggeration() const {
    return impl->exaggeration;
}

const std::string& RenderTerrain::getSourceID() const {
    return impl->sourceID;
}

bool RenderTerrain::isEnabled() const {
    return !impl->sourceID.empty();
}

const RenderTerrain::TerrainMesh& RenderTerrain::getMesh(gfx::Context& context) {
    if (!mesh) {
        generateMesh(context);
    }
    return *mesh;
}

const RenderTerrain::TerrainMesh& RenderTerrain::getDepthMesh(gfx::Context& context) {
    // The instanced depth pass reuses the full terrain mesh; the source PR's coarser
    // depth-only mesh (getDepthMesh/buildMesh) is a separable optimization not pulled here.
    return getMesh(context);
}

void RenderTerrain::generateMesh(gfx::Context& /*context*/) {
    // A regular grid mesh (reused for every tile, displaced by the DEM in the
    // vertex shader) plus a skirt: each tile edge is duplicated into a curtain
    // that the shader drops by u_ele_delta, hiding the cracks between neighbouring
    // tiles at different zoom levels. Ported from maplibre-gl-js Terrain
    // getTerrainMesh()/_buildSkirts(). TerrainSkirtLength::None builds the bare grid.
    const size_t gridSize = MESH_SIZE;
    const size_t vps = gridSize + 1; // vertices per side
    const float step = static_cast<float>(util::EXTENT) / static_cast<float>(gridSize);

    std::vector<int16_t> vertices;
    std::vector<uint16_t> indices;

    // Each vertex is 4 shorts: x, y, skirt flag (0 = surface, 1 = skirt),
    // unused. uv is derived from x,y in the shader, so the 3rd/4th shorts are free
    // to carry the skirt flag (the native analog of gl-js Pos3d.z).
    const auto addVert = [&](float x, float y, int16_t skirt) {
        vertices.push_back(static_cast<int16_t>(x));
        vertices.push_back(static_cast<int16_t>(y));
        vertices.push_back(skirt);
        vertices.push_back(0);
    };

    // Surface grid
    for (size_t y = 0; y < vps; ++y) {
        for (size_t x = 0; x < vps; ++x) {
            addVert(x * step, y * step, 0);
        }
    }
    for (size_t y = 0; y < gridSize; ++y) {
        for (size_t x = 0; x < gridSize; ++x) {
            const uint16_t topLeft = static_cast<uint16_t>(y * vps + x);
            const uint16_t topRight = static_cast<uint16_t>(topLeft + 1);
            const uint16_t bottomLeft = static_cast<uint16_t>((y + 1) * vps + x);
            const uint16_t bottomRight = static_cast<uint16_t>(bottomLeft + 1);
            indices.push_back(topLeft);
            indices.push_back(bottomLeft);
            indices.push_back(topRight);
            indices.push_back(topRight);
            indices.push_back(bottomLeft);
            indices.push_back(bottomRight);
        }
    }

    // Skirts are baked into the shared mesh; TerrainSkirtLength::None leaves the bare grid.
    if (meshSkirtLength != TerrainSkirtLength::None) {
        // Top/bottom skirt rows (reference the grid's top/bottom edge rows)
        const auto extent = static_cast<float>(util::EXTENT);
        const uint16_t offsetTop = static_cast<uint16_t>(vertices.size() / 4);
        const uint16_t offsetTopEdge = 0;
        const uint16_t offsetBottom = static_cast<uint16_t>(offsetTop + vps);
        const uint16_t offsetBottomEdge = static_cast<uint16_t>(vps * gridSize);
        for (size_t x = 0; x < vps; ++x) {
            addVert(x * step, 0.0f, 1);
        }
        for (size_t x = 0; x < vps; ++x) {
            addVert(x * step, extent, 1);
        }
        for (uint16_t x = 0; x < gridSize; ++x) {
            indices.insert(indices.end(),
                           {static_cast<uint16_t>(offsetBottomEdge + x),
                            static_cast<uint16_t>(offsetBottom + x),
                            static_cast<uint16_t>(offsetBottom + x + 1),
                            static_cast<uint16_t>(offsetBottomEdge + x),
                            static_cast<uint16_t>(offsetBottom + x + 1),
                            static_cast<uint16_t>(offsetBottomEdge + x + 1),
                            static_cast<uint16_t>(offsetTopEdge + x),
                            static_cast<uint16_t>(offsetTop + x + 1),
                            static_cast<uint16_t>(offsetTop + x),
                            static_cast<uint16_t>(offsetTopEdge + x),
                            static_cast<uint16_t>(offsetTopEdge + x + 1),
                            static_cast<uint16_t>(offsetTop + x + 1)});
        }

        // Left/right skirt frames (self-contained strips of paired surface/skirt verts)
        const uint16_t offsetLeft = static_cast<uint16_t>(vertices.size() / 4);
        const uint16_t offsetRight = static_cast<uint16_t>(offsetLeft + vps * 2);
        for (int edge = 0; edge <= 1; ++edge) {
            for (size_t y = 0; y < vps; ++y) {
                for (int16_t z = 0; z <= 1; ++z) {
                    addVert(static_cast<float>(edge) * extent, y * step, z);
                }
            }
        }
        for (uint16_t y = 0; y < gridSize * 2; y += 2) {
            indices.insert(indices.end(),
                           {static_cast<uint16_t>(offsetLeft + y),
                            static_cast<uint16_t>(offsetLeft + y + 1),
                            static_cast<uint16_t>(offsetLeft + y + 3),
                            static_cast<uint16_t>(offsetLeft + y),
                            static_cast<uint16_t>(offsetLeft + y + 3),
                            static_cast<uint16_t>(offsetLeft + y + 2),
                            static_cast<uint16_t>(offsetRight + y),
                            static_cast<uint16_t>(offsetRight + y + 3),
                            static_cast<uint16_t>(offsetRight + y + 1),
                            static_cast<uint16_t>(offsetRight + y),
                            static_cast<uint16_t>(offsetRight + y + 2),
                            static_cast<uint16_t>(offsetRight + y + 3)});
        }
    }

    mesh = TerrainMesh{nullptr, // vertexBuffer - created when building the drawable
                       nullptr, // indexBuffer - created when building the drawable
                       vertices.size() / 4,
                       indices.size(),
                       std::move(vertices),
                       std::move(indices)};
}

std::shared_ptr<gfx::Texture2D> RenderTerrain::createDEMTexture(gfx::Context& context, const DEMData& demData) {
    // Get the DEM image data
    const auto& imagePtr = demData.getImagePtr();
    if (!imagePtr || imagePtr->size.isEmpty()) {
        Log::Warning(Event::Render, "DEM data has no image");
        return nullptr;
    }

    // Create a new texture
    auto texture = context.createTexture2D();
    if (!texture) {
        Log::Error(Event::Render, "Failed to create DEM texture");
        return nullptr;
    }

    // Set the image data
    texture->setImage(imagePtr);

    // Nearest filtering: the packed Terrain-RGB/Terrarium DEM cannot be hardware
    // interpolated (blending the encoded bytes does not blend the decoded
    // elevations), so shaders decode each texel and interpolate in meters via
    // get_elevation(). This matches maplibre-gl-js, which binds the DEM NEAREST.
    texture->setSamplerConfiguration({.filter = gfx::TextureFilterType::Nearest,
                                      .wrapU = gfx::TextureWrapType::Clamp,
                                      .wrapV = gfx::TextureWrapType::Clamp});

    return texture;
}

std::unique_ptr<gfx::Drawable> RenderTerrain::createDrawableForTile(gfx::Context& context,
                                                                    gfx::ShaderRegistry& shaders,
                                                                    const OverscaledTileID& tileID,
                                                                    std::shared_ptr<gfx::Texture2D> demTexture,
                                                                    std::shared_ptr<gfx::Texture2D> mapTexture,
                                                                    MeshPass pass) {
    const bool depthPass = pass == MeshPass::Depth;
    const bool overlayPass = pass == MeshPass::Overlay;

    // Ensure mesh is generated
    const auto& terrainMesh = getMesh(context);

    if (terrainMesh.vertices.empty() || terrainMesh.indices.empty()) {
        Log::Error(Event::Render, "Terrain mesh is empty, cannot create drawable");
        return nullptr;
    }

    // Get terrain shader
    auto terrainShader = context.getGenericShader(shaders, depthPass ? "TerrainDepthShader" : "TerrainShader");
    if (!terrainShader) {
        // The depth shader is not registered on all backends yet; symbols
        // then sample the far-plane placeholder and stay visible
        if (!depthPass) {
            Log::Error(Event::Render, "Terrain shader not found");
        }
        return nullptr;
    }

    // Create drawable builder
    auto builder = context.createDrawableBuilder(depthPass     ? "terrain-depth-tile"
                                                 : overlayPass ? "terrain-overlay-tile"
                                                               : "terrain-tile");
    if (!builder) {
        Log::Error(Event::Render, "Failed to create drawable builder for terrain tile");
        return nullptr;
    }

    // The drape pass uses the Translucent render pass because it renders in
    // forward order (high index = front), unlike Opaque which renders reversed.
    builder->setShader(terrainShader);
    builder->setRenderPass(RenderPass::Translucent);
    if (depthPass) {
        // The depth pass renders packed depth with real depth testing so the
        // nearest surface wins, into the terrain depth target (renderDepth)
        builder->setDepthType(gfx::DepthMaskType::ReadWrite);
        builder->setColorMode(gfx::ColorMode::unblended());
        builder->setEnableDepth(true);
        builder->setIs3D(true);
    } else {
        // The terrain surface is 3D geometry, so it tests and writes depth: nearer
        // terrain occludes farther terrain, and - crucially - occludes the skirt
        // curtains hanging below each tile edge, so the skirts only show through
        // the cracks they exist to fill rather than drawing over the surface.
        //
        // Symbols (and other layers that occlude against terrain via the depth
        // texture) must not main-depth-test against this surface, or they would be
        // culled by the terrain they sit on - the symbol tweaker disables their
        // depth test while terrain is enabled.
        // Match maplibre-gl-js / Mapbox: the terrain surface is opaque 3D geometry
        // drawn with a depth test+write (LEQUAL, ReadWrite), not the earlier
        // depth-off / "2D for now" hack. On tiled GPUs (this device is PowerVR) opaque
        // depth-tested geometry is eligible for hidden-surface removal, so occluded
        // fragments skip the drape sample instead of always running it.
        //
        // The overlay pass is the same surface again, so the same LEQUAL test passes exactly where
        // it is in view; the overlay texture is premultiplied and blends over what is there.
        builder->setDepthType(overlayPass ? gfx::DepthMaskType::ReadOnly : gfx::DepthMaskType::ReadWrite);
        builder->setColorMode(overlayPass ? gfx::ColorMode::alphaBlended() : gfx::ColorMode::unblended());
        builder->setEnableDepth(true);
        builder->setIs3D(true);
    }

    // Set vertex data - copy vertices to raw buffer, once over for the overlay pass's drawables but
    // on OpenGL, where a drawable, not its attributes, holds the raw vertices
    std::vector<uint8_t> vertexData;
    if (overlayPass && overlayVertices) {
        builder->setVertexAttributes(overlayVertices);
    } else {
        vertexData.resize(terrainMesh.vertices.size() * sizeof(int16_t));
        std::memcpy(vertexData.data(), terrainMesh.vertices.data(), vertexData.size());
    }
    builder->setRawVertices(std::move(vertexData), terrainMesh.vertexCount, gfx::AttributeDataType::Short4);

    // Set index data and segments
    // Create a single segment covering the entire terrain mesh
    SegmentVector segments;
    segments.emplace_back(0,                       // vertex offset
                          0,                       // index offset
                          terrainMesh.vertexCount, // vertex count
                          terrainMesh.indexCount); // index count

    if (overlayPass && overlayIndices) {
        builder->setSegments(gfx::Triangles(), overlayIndices, segments.data(), segments.size());
    } else {
        std::vector<uint16_t> indexData = terrainMesh.indices;
        auto indexes = std::make_shared<gfx::IndexVectorBase>(std::move(indexData));
        if (overlayPass) {
            overlayIndices = indexes;
        }
        builder->setSegments(gfx::Triangles(), std::move(indexes), segments.data(), segments.size());
    }

    // Set the DEM texture
    if (demTexture) {
        builder->setTexture(demTexture, 0); // Texture index 0 for DEM
    }

    // The depth pass samples only the DEM and writes packed depth, so it has no
    // map texture by design; only the draped pass binds the drape render target, and the
    // overlay pass is given its own each frame (bindDrape)
    if (pass == MeshPass::Surface) {
        if (mapTexture) {
            builder->setTexture(mapTexture, 1); // Texture index 1 for map
        } else {
            Log::Warning(Event::Render, "No drape texture for terrain tile " + util::toString(tileID));
        }
    }

    // Flush to create the drawable
    builder->flush(context);

    // Get the drawable
    auto drawables = builder->clearDrawables();
    if (drawables.empty()) {
        Log::Error(Event::Render, "Failed to create terrain drawable for tile");
        return nullptr;
    }

    // Set tile ID on the drawable
    auto& drawable = drawables[0];
    drawable->setTileID(tileID);
#if !MLN_RENDER_BACKEND_OPENGL
    if (overlayPass) {
        overlayVertices = drawable->getVertexAttributes();
    }
#endif

    return std::move(drawable);
}

void RenderTerrain::prepareOverlay(gfx::Context& context,
                                   gfx::ShaderRegistry& shaders,
                                   const TexturePool& texturePool,
                                   const std::optional<terrain::DrapeSplit>& split) {
    bool held = false;
    texturePool.visitRenderTargets(
        [&](const std::shared_ptr<RenderTarget>& target) { held = held || target->getOverlayTexture(); });
    if ((!split && !held) || !layerGroup) {
        releaseOverlay();
        return;
    }
    if (split) {
        overlayIndex = split->overlayIndex;
    }
    if (!overlayLayerGroup) {
        overlayLayerGroup = context.createLayerGroup(
            TERRAIN_LAYER_INDEX, /*initialCapacity=*/1, "terrain-overlay", false);
        if (!overlayLayerGroup) {
            return;
        }
        overlayTweaker = std::make_unique<TerrainLayerTweaker>(this);
    }
    auto& group = static_cast<LayerGroup&>(*overlayLayerGroup);

    // The surface's tiles on the surface's DEMs: one the surface rebinds, this rebinds too. Looked
    // up each frame rather than kept: a group drops a drawable whose upload failed.
    group.removeDrawablesIf([&](gfx::Drawable& drawable) { return !tilesWithDrawables.contains(*drawable.getTileID()); });
    std::unordered_map<OverscaledTileID, gfx::Drawable*> overlays;
    visitLayerGroupDrawables(group, [&](gfx::Drawable& overlay) { overlays.emplace(*overlay.getTileID(), &overlay); });
    visitLayerGroupDrawables(*layerGroup, [&](gfx::Drawable& surface) {
        const auto& tileID = surface.getTileID();
        if (!tileID) {
            return;
        }
        if (const auto found = overlays.find(*tileID); found != overlays.end()) {
            auto& overlay = *found->second;
            if (overlay.getTexture(0) != surface.getTexture(0)) {
                overlay.setTexture(surface.getTexture(0), 0);
            }
            // The upload passes over a disabled drawable, and bindDrape may enable any of them
            overlay.setEnabled(true);
        } else if (auto drawable = createDrawableForTile(
                       context, shaders, *tileID, surface.getTexture(0), nullptr, MeshPass::Overlay)) {
            group.addDrawable(std::move(drawable));
        }
    });
}

void RenderTerrain::bindDrape(const TexturePool& texturePool) {
    const auto bind = [&](gfx::Drawable& drawable, const gfx::Texture2DPtr& texture) {
        if (drawable.getTexture(1) != texture) {
            drawable.setTexture(texture, 1);
        }
    };
    const auto targetOf = [&](const gfx::Drawable& drawable) -> std::shared_ptr<RenderTarget> {
        return drawable.getTileID() ? texturePool.getRenderTarget(drawable.getTileID()->toUnwrapped()) : nullptr;
    };
    if (layerGroup) {
        // A target made again (Renderer::reduceMemoryUse) is a new texture, and a tile that draws
        // the old one shows what was baked before for as long as it is in view
        visitLayerGroupDrawables(*layerGroup, [&](gfx::Drawable& surface) {
            if (const auto target = targetOf(surface)) {
                bind(surface, target->getTexture());
            }
        });
    }
    if (overlayLayerGroup) {
        visitLayerGroupDrawables(*overlayLayerGroup, [&](gfx::Drawable& overlay) {
            const auto target = targetOf(overlay);
            const auto texture = target ? target->getOverlayTexture() : nullptr;
            overlay.setEnabled(texture != nullptr);
            bind(overlay, texture);
        });
    }
}

void RenderTerrain::releaseOverlay() {
    overlayLayerGroup.reset();
    overlayTweaker.reset();
    overlayVertices.reset();
    overlayIndices.reset();
}

void RenderTerrain::activateLayerGroup(bool activate, UniqueChangeRequestVec& changes) {
    if (layerGroup) {
        if (activate) {
            changes.emplace_back(std::make_unique<AddLayerGroupRequest>(layerGroup));
        } else {
            changes.emplace_back(std::make_unique<RemoveLayerGroupRequest>(layerGroup));
        }
    }
}

void RenderTerrain::deactivate(UniqueChangeRequestVec& changes) {
    // depthLayerGroup / depthRenderTarget are owned by this RenderTerrain and
    // released with it; only the mesh layerGroup is registered separately with
    // the orchestrator, so that is all we need to unregister here.
    activateLayerGroup(false, changes);
}

#if MLN_RENDER_BACKEND_OPENGL
void RenderTerrain::packDEMArrayLayer(gfx::Context& context, const UnwrappedTileID& id, const DEMData& demData) {
    const auto& imagePtr = demData.getImagePtr();
    if (!imagePtr || imagePtr->size.isEmpty()) {
        return;
    }
    if (!demTextureArray) {
        demTextureArray = std::make_unique<gl::Texture2DArray>(static_cast<gl::Context&>(context));
    }
    // All DEM tiles from one source share a size, so this allocates once and no-ops after.
    demTextureArray->allocate(imagePtr->size, maxDEMArrayLayers);
    if (!demTextureArray->valid()) {
        return;
    }

    uint32_t layer = 0;
    if (const auto it = demArrayLayer.find(id); it != demArrayLayer.end()) {
        layer = it->second; // re-upload into the tile's existing slot
    } else if (!demArrayFreeLayers.empty()) {
        layer = demArrayFreeLayers.back();
        demArrayFreeLayers.pop_back();
        demArrayLayer[id] = layer;
    } else if (demArrayNextLayer < maxDEMArrayLayers) {
        layer = demArrayNextLayer++;
        demArrayLayer[id] = layer;
    } else {
        return; // array full - tile keeps its per-tile texture, just not instanced
    }
    demTextureArray->uploadLayer(layer, imagePtr->data.get());
}

void RenderTerrain::freeDEMArrayLayer(const UnwrappedTileID& id) {
    if (const auto it = demArrayLayer.find(id); it != demArrayLayer.end()) {
        demArrayFreeLayers.push_back(it->second);
        demArrayLayer.erase(it);
    }
}

// Build the single instanced depth drawable covering the current depthInstances: the shared
// depth mesh drawn N times, with a_instance = [0..N-1] selecting each tile's slot in the
// TerrainDepthInstanceUBO array (filled per frame in updateInstancedDepthUBO). No tile id is
// set, so the terrain tweaker skips it; no gfx textures, since the DEM array is bound manually
// in renderDepth. Called only when the tile set changes.
void RenderTerrain::rebuildInstancedDepthDrawable(gfx::Context& context, gfx::ShaderRegistry& shaders) {
    auto* depthLg = static_cast<LayerGroup*>(depthLayerGroup.get());
    if (!depthLg) {
        return;
    }
    depthLg->clearDrawables();
    const std::size_t n = depthInstances.size();
    if (n == 0 || !demTextureArray || !demTextureArray->valid()) {
        return;
    }

    const auto& depthMeshRef = getDepthMesh(context);
    if (depthMeshRef.vertices.empty() || depthMeshRef.indices.empty()) {
        return;
    }
    auto shader = context.getGenericShader(shaders, "TerrainDepthShader");
    if (!shader) {
        return;
    }
    auto builder = context.createDrawableBuilder("terrain-depth-instanced");
    if (!builder) {
        return;
    }
    builder->setShader(shader);
    builder->setRenderPass(RenderPass::Translucent);
    builder->setDepthType(gfx::DepthMaskType::ReadWrite);
    builder->setColorMode(gfx::ColorMode::unblended());
    builder->setEnableDepth(true);
    builder->setIs3D(true);

    std::vector<uint8_t> vtx(depthMeshRef.vertices.size() * sizeof(int16_t));
    std::memcpy(vtx.data(), depthMeshRef.vertices.data(), vtx.size());
    builder->setRawVertices(std::move(vtx), depthMeshRef.vertexCount, gfx::AttributeDataType::Short4);

    SegmentVector segs;
    segs.emplace_back(0, 0, depthMeshRef.vertexCount, depthMeshRef.indexCount);
    std::vector<uint16_t> idx = depthMeshRef.indices;
    builder->setSegments(gfx::Triangles(), std::move(idx), segs.data(), segs.size());

    // Per-instance index attribute (divisor 1). Its element count is the instance count the
    // GL backend draws (drawInstanced uses instanceAttrs->getMinCount()).
    auto instAttrs = context.createVertexAttributeArray();
    if (const auto& a = instAttrs->set(shaders::idTerrainInstanceVertexAttribute)) {
        for (std::size_t i = 0; i < n; ++i) {
            a->set(i, static_cast<float>(i));
        }
    }
    builder->setInstanceAttributes(std::move(instAttrs));

    builder->flush(context);
    auto drawables = builder->clearDrawables();
    if (!drawables.empty()) {
        // Bind the packed DEM array as u_dem_array (slot idTerrainDEMArrayTexture); DrawableGL
        // binds it in bindTextures() with the program active, using the shader sampler location.
        static_cast<gl::DrawableGL&>(*drawables[0])
            .setArrayTexture(demTextureArray.get(), shaders::idTerrainDEMArrayTexture);
        depthLg->addDrawable(std::move(drawables[0]));
    }
}

// Refresh the per-instance UBO array every frame (the transform depends on the camera) and
// bind it + the shared props UBO directly on the instanced drawable, so the terrain tweaker's
// layer-level TerrainDrawableUBO consolidation does not clobber it. Bound at idTerrainDrawableUBO
// as the array the shader indexes by a_instance.
void RenderTerrain::updateInstancedDepthUBO(PaintParameters& parameters) {
    auto* depthLg = static_cast<LayerGroup*>(depthLayerGroup.get());
    const std::size_t n = depthInstances.size();

    if (!depthLg || n == 0) {
        return;
    }
    auto& context = parameters.context;

    // The shader declares the block as a fixed array u_inst[TERRAIN_MAX_INSTANCES]
    // (== maxDepthInstances), so GLES requires the bound buffer/range to be at least
    // that full static size (sizeof(UBO) * maxDepthInstances). Allocate the whole block
    // and fill only the first n entries; the rest stay zero-initialized. Sizing the
    // buffer to n instead triggers "Bound buffer is too small" and the draw is dropped.
    std::vector<shaders::TerrainDepthInstanceUBO> arr(maxDepthInstances);
    for (std::size_t i = 0; i < n; ++i) {
        const auto& inst = depthInstances[i];
        mat4 m = parameters.matrixForTile(inst.tileID.toUnwrapped());
#if !MLN_RENDER_BACKEND_OPENGL
        m[2] = 0.5 * (m[2] + m[3]);
        m[6] = 0.5 * (m[6] + m[7]);
        m[10] = 0.5 * (m[10] + m[11]);
        m[14] = 0.5 * (m[14] + m[15]);
#endif
        arr[i].matrix = util::cast<float>(m);
        arr[i].dem_coords = inst.demCoords;
        arr[i].dem_layer = inst.demLayer;
        arr[i].pad1 = arr[i].pad2 = arr[i].pad3 = 0.0f;
    }
    const std::size_t bytes = sizeof(shaders::TerrainDepthInstanceUBO) * maxDepthInstances;
    if (!depthInstanceUBO || depthInstanceUBO->getSize() < bytes) {
        depthInstanceUBO = context.createUniformBuffer(arr.data(), bytes, false, true);
    } else {
        depthInstanceUBO->update(arr.data(), bytes);
    }

    // Shared evaluated props (unpack / exaggeration / skirt offset), same as the tweaker.
    const auto zoom = std::max(parameters.state.getZoom(), 0.0);
    const float elevationOffset = static_cast<float>(util::M2PI * util::EARTH_RADIUS_M / std::pow(2.0, zoom) / 5.0);
    const shaders::TerrainEvaluatedPropsUBO propsUBO = {.unpack = getDEMUnpackVector(),
                                                        .exaggeration = getExaggeration(),
                                                        .elevation_offset = elevationOffset,
                                                        .wave_peak = impl->wave.peak,
                                                        .wave_crest = impl->wave.crest};

    depthLg->visitDrawables([&](gfx::Drawable& drawable) {
        auto& u = drawable.mutableUniformBuffers();
        u.set(shaders::idTerrainDrawableUBO, depthInstanceUBO);
        u.createOrUpdate(shaders::idTerrainEvaluatedPropsUBO, &propsUBO, context);
    });
}
#endif

} // namespace mln
