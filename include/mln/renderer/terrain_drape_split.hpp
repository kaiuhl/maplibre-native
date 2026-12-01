#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

namespace mln {
namespace terrain {

/// Where the terrain drape is cut in two, so a custom layer can draw on the terrain between them.
///
/// Draped layers below the splitting layer are baked into a tile's base texture, which the terrain
/// mesh draws. Those above it are baked into the tile's overlay texture, transparent where they
/// draw nothing, which the same mesh draws again over it. The custom layers between draw on the
/// terrain in the main pass, after the first and before the second.
struct DrapeSplit {
    /// The splitting layer's index: draped layers above it go into the overlay
    int32_t layerIndex = 0;
    /// The overlay draws before the first layer at or above this index: the first layer over the
    /// splitting one that is not itself a custom layer. The custom layers between, which draw on
    /// the terrain as the splitting one does, stay under the overlay whatever tiles have loaded.
    int32_t overlayIndex = 0;

    bool isAbove(int32_t index) const noexcept { return index > layerIndex; }

    friend bool operator==(const DrapeSplit&, const DrapeSplit&) = default;
};

/// The split of `count` layers in style order: the lowest layer that splits the drape, if any layer
/// above it could be draped. `splits(i)` is whether layer i asks to and is drawn; `isCustom(i)`
/// whether it is a custom layer.
template <typename Splits, typename IsCustom>
std::optional<DrapeSplit> findDrapeSplit(std::size_t count, Splits&& splits, IsCustom&& isCustom) {
    std::size_t i = 0;
    while (i < count && !splits(i)) {
        ++i;
    }
    if (i == count) {
        return std::nullopt;
    }
    for (std::size_t above = i + 1; above < count; ++above) {
        if (!isCustom(above)) {
            return DrapeSplit{.layerIndex = static_cast<int32_t>(i), .overlayIndex = static_cast<int32_t>(above)};
        }
    }
    return std::nullopt;
}

} // namespace terrain
} // namespace mln
