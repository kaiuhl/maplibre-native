#pragma once

#include <mln/map/mode.hpp>
#include <mln/style/terrain_impl.hpp>
#include <mln/util/immutable.hpp>
#include <mln/tile/tile_id.hpp>
#include <mln/util/constants.hpp>
#include <mln/gfx/vertex_buffer.hpp>
#include <mln/gfx/index_buffer.hpp>
#include <mln/renderer/dem_elevation_provider.hpp>
#include <mln/renderer/terrain_cache_policy.hpp>
#include <mln/renderer/terrain_drape_split.hpp>
#include <mln/renderer/texture_pool.hpp>
#include <mln/renderer/terrain_elevation_index.hpp>
#include <mln/util/mat4.hpp>
#include <mln/util/geo.hpp>
#include <mln/util/geometry.hpp>

#include <array>
#include <memory>
#include <map>
#include <set>
#include <string>
#include <optional>
#include <functional>
#include <vector>
#include <cstdint>
#include <unordered_map>

namespace mln {

class LatLng;
class TransformState;
class UpdateParameters;
class RenderSource;
class PaintParameters;
class RenderTree;
class LayerGroupBase;
class TerrainLayerTweaker;
class DEMData;
using LayerGroupBasePtr = std::shared_ptr<LayerGroupBase>;
using UniqueChangeRequestVec = std::vector<std::unique_ptr<class ChangeRequest>>;

namespace gfx {
class Context;
class Drawable;
class IndexVectorBase;
class ShaderRegistry;
class Texture2D;
class VertexAttributeArray;
} // namespace gfx

namespace util {
struct TileCoverParameters;
} // namespace util

#if MLN_RENDER_BACKEND_OPENGL
namespace gl {
class Texture2DArray;
} // namespace gl
#endif

/**
 * @brief Manages 3D terrain rendering using DEM (Digital Elevation Model) data
 *
 * RenderTerrain is responsible for:
 * - Loading and caching DEM tiles from raster-dem sources
 * - Generating and caching terrain mesh geometry
 * - Providing elevation lookups for any coordinate
 * - Managing GPU resources for terrain rendering
 */
class RenderTerrain {
public:
    RenderTerrain(Immutable<style::Terrain::Impl>);
    ~RenderTerrain();

    /// The terrain mesh (and drape render target) tile set, computed as an
    /// elevation-aware, LOD-based ideal cover directly from the transform - like
    /// maplibre-gl-js `coveringTiles({tileSize: 512, terrain})` - rather than
    /// from the DEM source's loaded render tiles. This matters for sparse DEMs
    /// (e.g. mapterhorn), where high-zoom tiles 404 and native falls back to a
    /// lower-zoom DEM tile: deriving the mesh cover from that fallback set would
    /// drag the drape resolution down with it (large low-zoom drape targets =
    /// blurry roads) and leave uncovered areas as skirt until the DEM loads. The
    /// mesh cover instead stays at the view's ideal zoom; the DEM/drape textures
    /// fall back to ancestors per tile while exact tiles load. Needs the DEM
    /// source, so it is a member (not static). Returns {} when there is none.
    /// It is meshCover over the DEM source, with the frame's LOD settings and the load mode's
    /// tile cap.
    std::set<UnwrappedTileID> computeMeshCover(const TransformState& state,
                                               const std::shared_ptr<UpdateParameters>& updateParameters) const;

    /// How high the ground stands under each tile, as this terrain draws it from `dem` (its
    /// exaggeration and wave): what both the mesh cover and every source's cover test tiles at.
    DEMElevationProvider elevationProvider(const RenderSource* dem) const;

    /// The mesh cover of a view: idealMeshCover with the terrain's LOD (coverLodMode of the map's,
    /// which `coverParams` carries), its one-ring (dilateMeshCover), the frustum trim, then
    /// capMeshCover into `maxTiles` (0: no cap).
    static std::set<UnwrappedTileID> meshCover(util::TileCoverParameters coverParams,
                                               double zoom,
                                               uint16_t tileSize,
                                               uint8_t demMaxZoom,
                                               size_t maxTiles);

    /// The tile LOD the terrain covers with, given the map's (UpdateParameters::tileLodMode).
    /// The default, one zoom for the whole view until the pitch passes tileLodPitchThreshold,
    /// becomes maplibre-gl-js's per-tile zoom (TileLodMode::Adaptive), which gl-js applies to
    /// every tile cover whenever terrain is present: finest near the camera, coarser with
    /// distance. Kept at one zoom, a steep view at a high zoom needed hundreds of tiles to reach
    /// the ground at the top of the screen (230 at z17 tilted 60 deg over a summit). A map that
    /// chose a variable zoom itself keeps it. The DEM source keeps the map's: it loads the DEM
    /// tiles of the mesh's coarse tiles as well (meshDEMTiles).
    static TileLodMode coverLodMode(TileLodMode mapMode) {
        return mapMode == TileLodMode::Default ? TileLodMode::Adaptive : mapMode;
    }

    /// `cover` and its one-ring: every 8-neighbour of each tile at that tile's zoom, less those
    /// that would overlap a tile already in it, so the mesh never holds two tiles of one place.
    static std::set<UnwrappedTileID> dilateMeshCover(const std::set<UnwrappedTileID>& cover);

    /// The point the mesh-tile cap measures distance from, in normalized web-mercator [0, 1]:
    /// the ground under the camera (the map centre when the map is not tilted).
    static std::array<double, 2> meshTileCapOrigin(const TransformState& state);

    /// The mesh-tile cap (TerrainLoadBudget::maxMeshTiles) that meshCover applies: `tiles` in at
    /// most `maxTiles` tiles (0: no cap) that cover the same ground. While there are more, the
    /// tile that is the most of its own widths away from `origin` (normalized web-mercator), the
    /// smallest on screen, gives way to its parent, which takes the place of every tile inside
    /// it. Coarsening keeps every tile's ground drawn: dropping the farthest tiles instead left
    /// the ground they held as bare background, the top of a steep view at a high zoom. The
    /// ground under `origin` keeps its zoom longest; ties go by tile ID.
    static std::set<UnwrappedTileID> capMeshCover(std::set<UnwrappedTileID> tiles,
                                                  size_t maxTiles,
                                                  const std::array<double, 2>& origin);

    /// Whether `cover` holds a tile under the point `point` (tile-local, 0..EXTENT) of `tileID`.
    /// `zooms` has bit z set for each zoom z of the tiles in `cover`.
    static bool coverHolds(const std::set<UnwrappedTileID>& cover,
                           uint32_t zooms,
                           const UnwrappedTileID& tileID,
                           const Point<float>& point);

    /// Take this frame's mesh cover for symbol placement (groundDrawnAt). The orchestrator
    /// hands it over before it places symbols, ahead of the renderer, which draws the same.
    void setPlacementCover(std::set<UnwrappedTileID> cover);

    /// Whether the terrain draws ground under the point `point` (tile-local) of `tileID`: a tile of
    /// the cover handed to setPlacementCover holds it.
    bool groundDrawnAt(const UnwrappedTileID& tileID, const Point<float>& point) const {
        return coverHolds(placementCover, placementCoverZooms, tileID, point);
    }

    /// The elevation-aware ideal mesh cover for `zoom` (the frame's LOD-shifted zoom), before
    /// the one-ring dilation and the tile cap. Once the view's own zoom (the transform's, before
    /// any LOD shift) is past the DEM source's `demMaxZoom`, it keeps covering at the view's zoom,
    /// so each draped tile stays one 1024 px target per view tile instead of one maxzoom drape
    /// stretched over 2^dz view tiles; the deeper tiles sample the maxzoom DEM through
    /// `demTileFor`. That overzoomed cover goes no deeper than round(`zoom`), the covering zoom of
    /// a 512 px drape tile, whatever the DEM's `tileSize`. Up to `demMaxZoom` the cover is clamped
    /// to it, whatever the covering zoom.
    /// Returns {} when `zoom` covers below zoom 0.
    static std::set<UnwrappedTileID> idealMeshCover(const util::TileCoverParameters& coverParams,
                                                    double zoom,
                                                    uint16_t tileSize,
                                                    uint8_t demMaxZoom);

    /// The DEM tile that is a mesh tile's own: the tile itself, or for a tile deeper than the
    /// DEM source's `demMaxZoom`, its ancestor at that zoom - the deepest DEM that will ever load
    /// for it.
    static UnwrappedTileID demTileFor(const UnwrappedTileID& meshTile, uint8_t demMaxZoom);

    /// The DEM tiles of the mesh tiles in `cover` coarser than `demMaxZoom` (each one's own, the
    /// tile itself), as the DEM source keys them (TileParameters::terrainMeshTiles). The source
    /// covers the view with its own tiles; the mesh draws far ground coarser than those, by its
    /// LOD and further by its cap, and a mesh tile with neither its own DEM tile nor an
    /// ancestor's is drawn flat, away from the ground it stands for: off the screen for ground
    /// far below the camera. A tile at or past `demMaxZoom` binds its maxzoom tile, which the
    /// source's cover holds or stands in for with a coarser one.
    static std::vector<OverscaledTileID> coarseMeshDEMTiles(const std::set<UnwrappedTileID>& cover,
                                                            uint8_t demMaxZoom);

    /// coarseMeshDEMTiles of `cover` for the DEM source; none before the source is bound.
    std::vector<OverscaledTileID> meshDEMTiles(const std::set<UnwrappedTileID>& cover) const;

    /// Resolve the DEM render source from the orchestrator if not yet bound.
    /// Renderer::Impl::render calls this before building the frame's drape-target
    /// pool from computeMeshCover: the source is otherwise first bound inside
    /// update(), which runs after the pool is built, so the FIRST frame after a
    /// style (re)load computed an empty cover -> zero drape targets -> update()
    /// created no terrain drawables -> terrain rendered nothing. Continuous
    /// rendering hid this (frame 2 recovers); single-frame still renders - the
    /// render tests - stayed blank.
    void prepareSource(class RenderOrchestrator& orchestrator);

    /// Cache the mesh cover Renderer::Impl computed for this frame, so update()
    /// meshes exactly the tile set the drape-target pool was built from.
    /// computeMeshCover() is not stable within a frame: it derives its tile size
    /// from `demDim`, which is 0 until the first DEM decodes and only then takes
    /// the source's real value. For a 256px DEM the pre-pool call therefore falls
    /// back to 512 and covers a different (shallower) tile set than the in-update
    /// call, so every getRenderTarget() lookup missed and no terrain drawable was
    /// ever created - the map rendered empty.
    void setFrameMeshCover(std::set<UnwrappedTileID> cover) { frameMeshCover = std::move(cover); }

    /**
     * @brief Update terrain rendering (create/update drawables)
     * @param orchestrator Render orchestrator for accessing render sources
     * @param shaders Shader registry for getting terrain shader
     * @param context Graphics context for creating drawables and layer groups
     * @param state Transform state
     * @param updateParameters Update parameters
     * @param renderTree Render tree
     * @param changes Vector to collect change requests
     */
    void update(class RenderOrchestrator& orchestrator,
                gfx::ShaderRegistry& shaders,
                gfx::Context& context,
                const TexturePool& texturePool,
                const TransformState& state,
                const std::shared_ptr<UpdateParameters>& updateParameters,
                const RenderTree& renderTree,
                UniqueChangeRequestVec& changes);

    /**
     * @brief Move tile-local coordinates outside [0, EXTENT) onto the neighbouring tile
     *
     * Geometry that crosses a tile edge - a label placed along a line, or a map centre
     * near a boundary - asks for elevation beyond the tile it started in. Clamping such a
     * coordinate to the tile edge answers with the wrong elevation and looks plausible;
     * resolving it to the tile that actually contains the point does not. Mirrors
     * maplibre-gl-js `OverscaledTileID.normalizeCoordinates` (#7040).
     *
     * @param tileID [in,out] the tile the coordinates are relative to; replaced by the tile
     *               that contains them, wrapping around the antimeridian
     * @param x [in,out] x relative to the tile, may start outside [0, EXTENT)
     * @param y [in,out] y relative to the tile, may start outside [0, EXTENT)
     * @return false when the point lies past a pole, where there is no tile to resolve to
     */
    static bool normalizeTileCoordinates(UnwrappedTileID& tileID, float& x, float& y);

    /**
     * @brief Get elevation at a specific tile coordinate
     * @param tileID The tile containing the coordinate
     * @param x X coordinate within the tile, may be outside [0, EXTENT)
     * @param y Y coordinate within the tile, may be outside [0, EXTENT)
     * @return Elevation in meters (or 0 if no DEM data available)
     */
    float getElevation(const UnwrappedTileID& tileID, float x, float y) const;

    /**
     * @brief Get elevation with exaggeration applied
     * @param tileID The tile containing the coordinate
     * @param x X coordinate within the tile
     * @param y Y coordinate within the tile
     * @return Elevation in meters with exaggeration multiplier applied
     */
    float getElevationWithExaggeration(const UnwrappedTileID& tileID, float x, float y) const;

    /**
     * @brief Exaggerated height (metres) of the rendered terrain surface at a geographic
     * coordinate, sampled from the deepest loaded DEM tile that contains it: rendered tiles and
     * the ancestors retained for elevation lookups alike, so a point outside the rendered cover
     * still reads its height. Where none of those contains it, from the deepest tile in the DEM
     * source's tile cache that does: the cover leaves out the ground under a camera below the
     * terrain, which the centre clamp needs to raise it out. Render-thread only.
     *
     * @param latLng the position to sample
     * @return nullopt when terrain is off or no loaded DEM tile covers the point yet
     */
    std::optional<double> getElevationForLatLng(const LatLng& latLng) const;

    /**
     * @brief Coordinate of the draped surface under a screen pixel (y-down view pixels, as
     * rendered-feature queries use). The pixel's view ray is marched from just below the camera
     * down to sea level, sampling the terrain height at each candidate plane, and the first
     * crossing (the nearest surface, so a ridge in front wins) is bisected. Inverse of
     * Map::pixelForLatLng(latLng, elevation). Samples the height copy (getElevationIndex), so it
     * answers as Map::latLngForPixelOnTerrain does. nullopt without terrain or loaded heights,
     * without a camera altitude, when the camera is inside the terrain, or when the ray never meets
     * the surface.
     */
    std::optional<LatLng> pickLatLng(const TransformState& state, const ScreenCoordinate& pixel) const;

    /**
     * @brief Bring the map side's copy of the terrain heights (getElevationIndex) up to date.
     * Cheap when nothing changed: it rebuilds only when the loaded DEM tiles or the exaggeration
     * differ from the last call, copying just the tiles it has not copied before, and drops the
     * copy while terrain is off. Render-thread only.
     * @return true when getElevationIndex changed, so the map needs the new one
     */
    bool updateElevationIndex();

    /// The map side's copy of the terrain heights, as of the last updateElevationIndex; null while
    /// terrain is off or no DEM tile is loaded.
    const std::shared_ptr<const TerrainElevationIndex>& getElevationIndex() const { return elevationIndex; }

    /// Zoom levels of already-loaded DEM ancestors kept above the cover
    /// (TileParameters::retainAncestorLevels). The cover follows the declared maxzoom (16 with
    /// overzoom), while layers can draw from tiles as shallow as ~z9 (far-field distance LOD,
    /// low-maxzoom sources), so reach eight levels up; none is requested for it.
    static constexpr uint8_t demAncestorLevels = 8;

    /**
     * @brief Per-tile elevation sampler for CPU-side symbol projection (line-placed labels):
     * tile-local point -> exaggerated metres, from the DEM tile covering `tileID` or its
     * closest loaded ancestor, and for points past that DEM tile's edge from the neighbouring one
     * (getElevation). Where neither has loaded (a tile shallower than the DEM cover), from the
     * deepest loaded tile under each point, through the height copy. Valid for the current frame
     * only. nullopt without DEM data.
     */
    std::optional<std::function<float(const Point<float>&)>> elevationSampler(const UnwrappedTileID& tileID) const;

    /**
     * @brief The wave the terrain rises in (style::Terrain::Wave) in `tileID`'s own units
     * (0..EXTENT): its centre x and y, front and width, all zero when there is none. The terrain
     * mesh and everything standing on it (symbols, circles, fill extrusions and elevationSampler)
     * scale their height by waveHeight there, so labels and markers rise with their ground.
     */
    std::array<float, 4> getDrawableWave(const UnwrappedTileID& tileID) const;

    /// The wave's peak and crest (style::Terrain::Wave), then two zeros: the shaders' wave_shape.
    std::array<float, 4> getWaveShape() const;

    /**
     * @brief How much of its height the ground stands at `pos` (tile units) under `wave`
     * (getDrawableWave): the Metal shaders' terrain_wave, line for line.
     */
    static float waveHeight(const Point<float>& pos, const std::array<float, 4>& wave, float peak, float crest);

    /**
     * @brief Get the terrain exaggeration multiplier
     */
    float getExaggeration() const;

    /**
     * @brief Get the source ID providing DEM data
     */
    const std::string& getSourceID() const;

    /**
     * @brief Check if terrain is enabled and has DEM data
     */
    bool isEnabled() const;

    /**
     * @brief Remove the terrain's mesh layer group from the orchestrator.
     *
     * Must be queued (and the changes processed) before this RenderTerrain is
     * destroyed. activateLayerGroup() registers the mesh layer group with the
     * orchestrator, which then holds its own reference; dropping RenderTerrain
     * alone leaves that group behind, so the orchestrator keeps drawing an
     * orphaned terrain surface (a second, floating terrain layer appears after
     * the user toggles 3D terrain off and back on).
     */
    void deactivate(UniqueChangeRequestVec& changes);

    /**
     * @brief Get the DEM unpack vector for the source's raster-dem encoding
     */
    const std::array<float, 4>& getDEMUnpackVector() const { return demUnpackVector; }

    /**
     * @brief {scale, x offset, y offset, DEM dim} mapping a terrain drawable's
     * tile-local position (0..EXTENT) into its bound DEM texture's normalized
     * space, for the shader's get_elevation() (see the demCoords built in update)
     */
    std::array<float, 4> getDrawableDemCoords(const OverscaledTileID& tileID) const {
        const auto it = drawableDemCoords.find(tileID);
        return it != drawableDemCoords.end()
                   ? it->second
                   : std::array<float, 4>{{1.0f / util::EXTENT, 0.0f, 0.0f, static_cast<float>(demDim)}};
    }

    /**
     * @brief Per-tile DEM binding data for layers that sample elevation in their
     * vertex shaders (the native analog of maplibre-gl-js terrain.getTerrainData)
     */
    struct TerrainData {
        std::shared_ptr<gfx::Texture2D> demTexture;
        /// scale and x/y offset mapping tile-local coordinates (0..EXTENT) of the
        /// requested tile into normalized coordinates (0..1) of the DEM tile
        std::array<float, 4> demCoords;
        float demDim;
        /// Zoom of the DEM tile the texture is, or for one sampled from several, the deepest
        uint8_t demZoom = 0;
    };

    /**
     * @brief Get the DEM texture and coordinate mapping covering the given tile,
     * from the matching DEM tile or its closest available ancestor
     */
    std::optional<TerrainData> getTerrainData(const UnwrappedTileID&) const;

    /**
     * @brief As getTerrainData, and for a tile shallower than the DEM loaded over it - one from a
     * source whose maxzoom is below the DEM's zoom there, under no DEM tile or only a prefetched
     * one zooms coarser - a DEM texture of its own sampled from the heights loaded under it, so
     * its symbols, circles and extrusions stand on the heights the terrain mesh draws and the CPU
     * places them on (elevationSampler), not at sea level or on the coarse tile's.
     */
    std::optional<TerrainData> getTerrainData(const UnwrappedTileID&, gfx::Context&);

    /**
     * @brief Called once a frame after updateElevationIndex: whether a DEM getTerrainData sampled
     * for this frame's drawables is out of date with the heights now loaded, was wanted before any
     * had, or was left for a later frame, so the frame after should draw them again. Starts the
     * next frame.
     */
    bool takeSampledDEMRedraw();

    /// Mesh resolution (grid cells per side)
    static constexpr size_t MESH_SIZE = 128;

    /// A tile the terrain pass draws this frame and the DEM it is lifted by.
    struct DrawnTile {
        OverscaledTileID id;
        std::shared_ptr<gfx::Texture2D> demTexture;
        /// As TerrainData::demCoords, with the DEM dimension in w
        std::array<float, 4> demCoords;
    };

    /**
     * @brief The tiles the terrain pass draws this frame, for layers that draw the terrain
     * surface themselves (custom layers), the native analog of maplibre-gl-js
     * `terrain.tileManager.getRenderableTiles()` with `getTerrainData` for each
     */
    std::vector<DrawnTile> getDrawnTiles() const;

    /**
     * @brief A 1x1 DEM texture at sea level, bound when no DEM tile is available,
     * so shaders that declare the DEM sampler always have a valid binding
     */
    const std::shared_ptr<gfx::Texture2D>& getPlaceholderDEMTexture(gfx::Context& context) {
        return getFlatDEMTexture(context, 0.0f);
    }

    /// The pixel that `unpack` (DEMData::getUnpackVector) decodes to `metres`. All-zero bytes
    /// are no height at all: -10000 m in Terrain-RGB and -32768 m in Terrarium.
    static std::array<uint8_t, 4> encodeDEMHeight(const std::array<float, 4>& unpack, float metres);

    /// Height in metres, unexaggerated, to draw a mesh tile flat at while neither its DEM nor an
    /// ancestor's has loaded: the mean of what `index` has loaded over the tile and half a tile
    /// around it (neighbours, or the children a zoom-out leaves), else sea level. Drawn at sea
    /// level or below, a tile among mountains is a pit whose walls are its neighbours' skirts.
    static float standInElevation(const TerrainElevationIndex* index, const UnwrappedTileID& tileID);

    /**
     * @brief Get the terrain implementation
     */
    const Immutable<style::Terrain::Impl>& getImpl() const { return impl; }

    /**
     * @brief Take a new exaggeration over the same DEM source in place.
     *
     * Everything the terrain holds - meshes, DEM textures, drape targets - is independent of the
     * exaggeration, which is read per frame, and the elevation index rebuilds itself when it sees
     * the exaggeration move. So an app can animate the height without the terrain being torn down
     * and rebuilt, flat, on every step.
     */
    void setImpl(Immutable<style::Terrain::Impl> impl_) { impl = std::move(impl_); }

    /**
     * @brief Get the terrain mesh for a specific tile
     *
     * Returns a cached mesh or generates a new one. The mesh is a regular grid
     * that will be displaced by DEM data in the vertex shader.
     *
     * @param tileID The tile ID (unused currently - same mesh for all tiles)
     * @return Pointer to vertex buffer and index buffer
     */
    struct TerrainMesh {
        std::shared_ptr<gfx::VertexBuffer<float>> vertexBuffer;
        std::shared_ptr<gfx::IndexBuffer> indexBuffer;
        size_t vertexCount;
        size_t indexCount;
        std::vector<int16_t> vertices; // Raw vertex data (x, y pairs as short2)
        std::vector<uint16_t> indices; // Raw index data
    };

    const TerrainMesh& getMesh(gfx::Context& context);

    /// Mesh used by the instanced depth pass. Aliased to the full terrain mesh for now;
    /// the coarser depth-only mesh optimization from the source PR can be pulled separately.
    const TerrainMesh& getDepthMesh(gfx::Context& context);

    /**
     * @brief Get the layer group for terrain drawables
     */
    const LayerGroupBasePtr& getLayerGroup() const { return layerGroup; }

    /**
     * @brief Render the terrain depth pass: the terrain meshes drawn with the
     * depth-packing shader into a viewport-sized render target, sampled by the
     * symbol shaders for occlusion (maplibre-gl-js calculate_visibility)
     */
    void renderDepth(RenderOrchestrator&, const RenderTree&, PaintParameters&);

    /**
     * @brief Ensure the depth render target exists for this frame's size.
     *
     * Must run before the upload phase so the symbol tweaker binds the real
     * depth texture rather than the far-plane placeholder; renderDepth then
     * renders into it later the same frame, before the symbols draw.
     */
    void prepareDepthTarget(PaintParameters&);

    /// The packed-RGBA terrain depth texture for the current frame, or a 1x1
    /// far-plane placeholder while the depth pass has not rendered yet
    const std::shared_ptr<gfx::Texture2D>& getDepthTexture(gfx::Context&);

    /// Layer group holding the terrain depth-pass drawables (not part of the
    /// orchestrator; rendered only by renderDepth)
    const LayerGroupBasePtr& getDepthLayerGroup() const { return depthLayerGroup; }

    /**
     * @brief Make this frame's overlay pass ready: the mesh drawn again over the custom layers at
     * the drape's split, each tile textured with its target's overlay (terrain::DrapeSplit).
     *
     * Must run after update() and before the upload phase. Where nothing splits the drape and no
     * target still holds an overlay, the pass is empty and everything it held is released.
     */
    void prepareOverlay(gfx::Context&,
                        gfx::ShaderRegistry&,
                        const TexturePool&,
                        const std::optional<terrain::DrapeSplit>&);

    /// Texture the surface with the targets' drapes and the overlay pass with their overlays, once
    /// this frame's have been baked; a tile whose target has no overlay is not drawn again.
    void bindDrape(const TexturePool&);

    /// The overlay pass's drawables, or null for no pass. Not part of the orchestrator: drawn by
    /// Renderer::Impl ahead of the first layer group at or above getOverlayIndex.
    const LayerGroupBasePtr& getOverlayLayerGroup() const { return overlayLayerGroup; }
    TerrainLayerTweaker* getOverlayTweaker() const { return overlayTweaker.get(); }
    int32_t getOverlayIndex() const { return overlayIndex; }

    /**
     * @brief Get the terrain layer tweaker
     */
    TerrainLayerTweaker* getTweaker() const { return tweaker.get(); }

    // Immutable terrain configuration
    Immutable<style::Terrain::Impl> impl;

private:
    enum class MeshPass : uint8_t {
        Surface,
        Depth,
        Overlay
    };

    /**
     * @brief Generate terrain mesh geometry
     *
     * Creates a regular grid mesh (default 128x128) with border frames
     * to prevent stitching artifacts between tiles.
     */
    void generateMesh(gfx::Context& context);

    /**
     * @brief Activate or deactivate the layer group
     */
    void activateLayerGroup(bool activate, UniqueChangeRequestVec& changes);

    // Terrain mesh (shared across all tiles)
    std::optional<TerrainMesh> mesh;
    // The skirt setting the cached mesh was built with. update() drops the mesh and every
    // tile drawable built from it when the map's setting no longer matches.
    TerrainSkirtLength meshSkirtLength = TerrainSkirtLength::Auto;

    // Layer group for terrain drawables
    LayerGroupBasePtr layerGroup;

    // Layer group and viewport-sized target for the terrain depth pass
    LayerGroupBasePtr depthLayerGroup;
    std::shared_ptr<RenderTarget> depthRenderTarget;
    // The depth pass output only changes when the camera moves or the terrain mesh
    // set changes, so it is re-rendered only then (as maplibre-gl-js's maybeDrawDepth
    // does) instead of every frame. depthDirty is set when depth drawables are added
    // or removed; lastDepthProjMatrix detects camera movement.
    bool depthDirty = true;
    std::optional<mat4> lastDepthProjMatrix;
    // See getDepthTexture
    std::shared_ptr<gfx::Texture2D> placeholderDepthTexture;

    // The overlay pass (prepareOverlay), and where it draws: the index of the last split, which
    // stays while targets baked under that split still hold overlays. Its drawables share one copy
    // of the mesh, and it has a tweaker of its own, since a tweaker holds one buffer of UBOs in its
    // layer group's drawable order.
    LayerGroupBasePtr overlayLayerGroup;
    std::unique_ptr<TerrainLayerTweaker> overlayTweaker;
    std::shared_ptr<gfx::VertexAttributeArray> overlayVertices;
    std::shared_ptr<gfx::IndexVectorBase> overlayIndices;
    int32_t overlayIndex = 0;
    void releaseOverlay();

    // Terrain layer tweaker for UBO updates
    std::unique_ptr<TerrainLayerTweaker> tweaker;

    // Mesh drawables by tile, with the DEM they were built on (tier: 0 = placeholder/flat,
    // 1 = ancestor fallback, 2 = own DEM, plus that DEM's zoom); a drawable is replaced
    // whenever terrain::shouldRebind says a better DEM can be bound - a higher tier, or a
    // deeper ancestor within the fallback tier
    std::unordered_map<OverscaledTileID, terrain::DEMBinding> tilesWithDrawables;

    // Per-drawable scale/offset into the bound DEM texture ({1,0,0,0} unless
    // an ancestor tile's DEM is bound); read by the terrain layer tweaker
    std::map<OverscaledTileID, std::array<float, 4>> drawableDemCoords;
#if MLN_RENDER_BACKEND_OPENGL
    // Per-tile demTextureArray layer (own or ancestor DEM), -1 when the tile has no packed DEM;
    // feeds the instanced depth pass (see rebuildInstancedDepthDrawable / depthInstances).
    std::map<OverscaledTileID, float> drawableDemLayer;
#endif


    // Log the camera eye's clearance over the rendered terrain (throttled), so tests can report
    // when the sea-level-anchored camera dips below terrain (TERRAIN.md Phase 4). See the .cpp.
    void logAboveGroundMargin(const TransformState& state);
    double lastAboveGroundLog = 0.0;
    static constexpr double kAboveGroundLogInterval = 0.25; // seconds
    // Only log when the eye is within this clearance of the terrain (or below it); above this,
    // stay silent to keep normal viewing noise-free. Also filters DEM-miss (groundM==0) rows.
    static constexpr double kAboveGroundAlertM = 1000.0; // metres

    // The mesh-tile cap now comes from the per-map TerrainLoadMode
    // (TerrainLoadBudget::maxMeshTiles) rather than a single constant, so Quality keeps a long
    // terrain render distance while Balanced/Performance trade it for frame time. See
    // RenderTerrain::update.

    // Cached DEM source
    RenderSource* demSource = nullptr;
    /// Mesh cover for the current frame, set by Renderer::Impl before the drape
    /// target pool is built; consumed (and cleared) by update()
    std::optional<std::set<UnwrappedTileID>> frameMeshCover;
    /// The frame's mesh cover as symbol placement sees it (setPlacementCover), and a bit for each
    /// zoom in it
    std::set<UnwrappedTileID> placementCover;
    uint32_t placementCoverZooms = 0;

    // DEM decode vector for the source's encoding (default: Mapbox Terrain-RGB)
    std::array<float, 4> demUnpackVector = {{6553.6f, 25.6f, 0.1f, 10000.0f}};

    // DEM tile inner dimension (e.g. 256/512), source-constant; rides in
    // dem_coords.w so the shader's get_elevation() knows the texel grid
    int32_t demDim = 0;

    // DEM textures by tile, for elevation sampling by non-draped layers
    struct DEMTextureEntry {
        std::shared_ptr<gfx::Texture2D> texture;
        int32_t dim;
        uint64_t lastUsed = 0;
    };
    std::map<UnwrappedTileID, DEMTextureEntry> demTextures;
    // Retention cap for demTextures (~1MB per 514x514 DEM texture); entries not
    // used in the current frame are evicted least-recently-used first beyond
    // this, preventing unbounded growth while browsing (previously reached 2GB+)
    static constexpr size_t maxDEMTextures = 96;

    /// getTerrainData's textures for tiles shallower than the DEM loaded over them, sampled from
    /// elevationIndex; rebuilt when the heights loaded over the tile change (TerrainElevationIndex::
    /// cover, looked up once per index)
    struct SampledDEMEntry {
        std::shared_ptr<gfx::Texture2D> texture;
        /// The cover the texture was sampled from, and the frame it was
        std::size_t signature = 0;
        uint64_t sampledFrame = 0;
        TerrainElevationIndex::Cover cover;
        /// The frame `cover` last changed in
        uint64_t coverChangedFrame = 0;
        uint64_t indexGeneration = 0;
        uint64_t lastUsedFrame = 0;
    };
    std::map<UnwrappedTileID, SampledDEMEntry> sampledDEMTextures;
    static constexpr int32_t sampledDEMDim = 256;
    /// Kept beyond those a frame draws with, which are never dropped
    static constexpr size_t maxSampledDEMTextures = 32;
    /// Sampling one takes a third of a millisecond or more: a frame samples this many, and those
    /// left over draw on their ancestor's DEM, or the one sampled before, until the frames after
    static constexpr int maxSampledDEMBuildsPerFrame = 4;
    /// A tile's DEM gone stale is sampled again once the heights over it have not changed for
    /// this many frames, or this many after it was last sampled while they keep changing: turning
    /// the map loads and drops the DEM tiles under a shallow tile every few frames, and sampling
    /// it each time rebuilt one z12 tile 33 times in two 4 s turns (Mt Hood, iOS simulator)
    static constexpr uint64_t sampledDEMSettleFrames = 15;
    static constexpr uint64_t sampledDEMMaxStaleFrames = 60;
    /// Bumped whenever elevationIndex is replaced
    uint64_t elevationIndexGeneration = 0;
    /// Frames counted by takeSampledDEMRedraw; whether this one asked for a sampled DEM before any
    /// height had loaded, how many it sampled, and whether it left any for the next
    uint64_t sampledDEMFrame = 0;
    bool sampledDEMMissed = false;
    int sampledDEMBuilds = 0;
    bool sampledDEMDeferred = false;
    uint64_t demUpdateCounter = 0;

    /// Per-tile height copies behind elevationIndex, kept across rebuilds so a new tile set
    /// copies only its new tiles. `source` identifies the DEM the copy was taken from.
    struct ElevationGridCopy {
        const DEMData* source = nullptr;
        std::shared_ptr<const TerrainElevationIndex::Grid> grid;
    };
    std::unordered_map<UnwrappedTileID, ElevationGridCopy> elevationGrids;
    std::shared_ptr<const TerrainElevationIndex> elevationIndex;

#if MLN_RENDER_BACKEND_OPENGL
    // OpenGL-only: the same DEM tiles packed into one GL_TEXTURE_2D_ARRAY so the
    // depth pass (and later the surface pass) can sample a per-instance layer in a
    // single instanced draw instead of one draw per tile. Populated alongside the
    // per-tile textures above (which remain the source of truth for CPU elevation
    // and non-instanced sampling); a simple free-list recycles layer slots as tiles
    // come and go. Cap the layer count to keep the array a bounded size.
    static constexpr uint32_t maxDEMArrayLayers = 64;
    std::unique_ptr<gl::Texture2DArray> demTextureArray;
    std::map<UnwrappedTileID, uint32_t> demArrayLayer; // tile -> array layer index
    std::vector<uint32_t> demArrayFreeLayers;          // recycled layer slots
    uint32_t demArrayNextLayer = 0;                    // next never-used slot
    void packDEMArrayLayer(gfx::Context&, const UnwrappedTileID&, const DEMData&);
    void freeDEMArrayLayer(const UnwrappedTileID&);

    // Instanced depth pass: one draw covers every mesh tile, sampling each tile's DEM from
    // its demTextureArray layer (see terrain_depth.vertex / TerrainDepthInstanceUBO). Rebuilt
    // when the tile set changes; the per-instance transform matrix is refreshed every frame in
    // updateInstancedDepthUBO (renderDepth), since it depends on the camera.
    static constexpr uint32_t maxDepthInstances = 64; // must match TERRAIN_MAX_INSTANCES in shader
    struct DepthInstance {
        OverscaledTileID tileID;
        std::array<float, 4> demCoords; // scale, x/y offset, dem_dim (.w)
        float demLayer;                 // demTextureArray layer for this tile (own or ancestor)
    };
    std::vector<DepthInstance> depthInstances; // current tile set, index == a_instance / gl_InstanceID
    std::size_t depthInstanceSignature = 0;    // hash of the tile set the instanced drawable was built for
    gfx::UniformBufferPtr depthInstanceUBO;    // TerrainDepthInstanceUBO[N], refreshed per frame
    void rebuildInstancedDepthDrawable(gfx::Context&, gfx::ShaderRegistry&);
    void updateInstancedDepthUBO(PaintParameters&);
#endif

    /// A 1x1 DEM texture decoding to `metres` in the source's encoding (getPlaceholderDEMTexture,
    /// standInElevation)
    const std::shared_ptr<gfx::Texture2D>& getFlatDEMTexture(gfx::Context&, float metres);
    /// getFlatDEMTexture's textures, keyed by their pixel
    std::unordered_map<uint32_t, std::shared_ptr<gfx::Texture2D>> flatDEMTextures;

    // Layer index (terrain renders early in 3D pass, use negative index)
    static constexpr int32_t TERRAIN_LAYER_INDEX = -1000;

    /**
     * @brief Create a DEM texture from DEMData
     * @param context Graphics context
     * @param demData DEM elevation data
     * @return Shared pointer to created texture
     */
    std::shared_ptr<gfx::Texture2D> createDEMTexture(gfx::Context& context, const DEMData& demData);

    /**
     * @brief Create a terrain drawable for a specific tile, for one of the passes over the mesh:
     * the draped surface, the depth read for occlusion, or the overlay (prepareOverlay)
     * @param context Graphics context
     * @param shaders Shader registry
     * @param tileID Tile ID for this drawable
     * @param demTexture DEM texture for elevation data
     * @return Unique pointer to created drawable
     */
    std::unique_ptr<gfx::Drawable> createDrawableForTile(gfx::Context& context,
                                                         gfx::ShaderRegistry& shaders,
                                                         const OverscaledTileID& tileID,
                                                         std::shared_ptr<gfx::Texture2D> demTexture,
                                                         std::shared_ptr<gfx::Texture2D> mapTexture,
                                                         MeshPass pass = MeshPass::Surface);
};

} // namespace mln
