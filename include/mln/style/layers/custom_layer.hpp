#pragma once

#include <mln/style/layer.hpp>
#include <mln/style/layers/custom_layer_host.hpp>

#include <memory>

namespace mln {

namespace style {

class CustomLayer final : public Layer {
public:
    CustomLayer(const std::string& id, std::unique_ptr<CustomLayerHost> host);

    CustomLayer(const CustomLayer&) = delete;
    ~CustomLayer() final;
    /// Whether the terrain drape is split at this layer, for a layer that draws on the terrain:
    /// the draped layers above it are drawn over it rather than baked into the ground under it.
    /// On Metal the layer leaves the encoder no cull mode, depth bias or fill mode of its own, which
    /// the ground drawn after it would take. The lowest splitting layer wins. No effect without terrain. Default: false.
    bool getSplitsTerrainDrape() const;
    void setSplitsTerrainDrape(bool);

    class Impl;
    const Impl& impl() const;
    Mutable<Impl> mutableImpl() const;

private:
    std::optional<conversion::Error> setPropertyInternal(const std::string& name,
                                                         const conversion::Convertible& value) final;
    StyleProperty getProperty(const std::string&) const final;
    std::unique_ptr<Layer> cloneRef(const std::string& id) const final;
    Mutable<Layer::Impl> mutableBaseImpl() const final;
};

} // namespace style
} // namespace mln
