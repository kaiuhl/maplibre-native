#include <mln/renderer/dem_elevation_provider.hpp>

#include <mln/renderer/sources/render_raster_dem_source.hpp>

#include <algorithm>

namespace mln {

DEMElevationProvider::DEMElevationProvider(const RenderSource* demSource_,
                                           double exaggeration_,
                                           const style::Terrain::Wave& wave_)
    : demSource(demSource_ && demSource_->baseImpl->type == style::SourceType::RasterDEM
                    ? static_cast<const RenderRasterDEMSource*>(demSource_)
                    : nullptr),
      exaggeration(exaggeration_),
      wave(wave_) {}

Range<double> DEMElevationProvider::wavedRange(const Range<double>& range, const style::Terrain::Wave& wave) {
    if (wave.width <= 0.0f) {
        return range;
    }
    // Rolling, the wave draws the ground anywhere from flat (ahead of its front) to `peak` times its
    // height (at its crest), and raises it to its own height behind it.
    const auto [low, high] = std::minmax({0.0, range.min * wave.peak, range.max * wave.peak, range.min, range.max});
    return {low, high};
}

std::optional<Range<double>> DEMElevationProvider::getTileElevationRange(const CanonicalTileID& id) const {
    if (!demSource) {
        return std::nullopt;
    }

    // The tile's own DEM, or failing that the deepest loaded ancestor's, or failing that the
    // range of the loaded DEM nearest the tile (see the header).
    auto range = demSource->getElevationRange(id);
    if (!range) {
        range = demSource->getNearbyElevationRange(id);
    }
    if (!range) {
        return std::nullopt;
    }

    // Exaggeration is applied to the mesh in the terrain vertex shader, so the bounds
    // have to carry it too, or an exaggerated peak would still be culled.
    return wavedRange({range->min * exaggeration, range->max * exaggeration}, wave);
}

} // namespace mln
