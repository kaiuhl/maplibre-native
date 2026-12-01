#include <mln/gfx/context.hpp>

#include <mln/gfx/offscreen_texture.hpp>

namespace mln::gfx {
gfx::ContextObserver Context::nullObserver;

std::unique_ptr<OffscreenTexture> Context::createOffscreenTextureSharingDepth(OffscreenTexture& depthOwner,
                                                                              TextureChannelDataType type) {
    return createOffscreenTexture(depthOwner.getSize(), type, /*depth=*/true, /*stencil=*/true);
}
} // namespace mln::gfx
