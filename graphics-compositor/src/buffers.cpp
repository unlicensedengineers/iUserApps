#include "common.hpp"

void present_to_framebuffer(const ui::Canvas& source, const FramebufferView& target) {
    const std::uint64_t presentStart = std::gettime();
    const std::uint32_t sourceWidth = static_cast<std::uint32_t>(source.width());
    const std::uint32_t sourceHeight = static_cast<std::uint32_t>(source.height());
    const std::uint32_t copyWidth = sourceWidth < target.width ? sourceWidth : target.width;
    const std::uint32_t copyHeight = sourceHeight < target.height ? sourceHeight : target.height;

    for (std::uint32_t y = 0; y < copyHeight; ++y) {
        present_texel_row_to_framebuffer(
            &source.pixels()[y * source.pitch()],
            &target.pixels[y * target.pitch],
            copyWidth
        );
    }

    std::fb_flush(0, 0, copyWidth, copyHeight);
    add_elapsed(presentStart, &gTiming.presentMs);
}

SceneBuffer::~SceneBuffer() {
    delete[] pixels;
}

bool SceneBuffer::initialize(std::uint32_t width, std::uint32_t height) {
    if (width == 0 || height == 0) {
        return false;
    }
    delete[] pixels;
    canvas = ui::Canvas();
    pixels = new (std::nothrow) std::uint32_t[static_cast<std::size_t>(width) * static_cast<std::size_t>(height)];
    if (pixels == nullptr) {
        return false;
    }
    canvas = ui::Canvas(pixels, static_cast<int>(width), static_cast<int>(height), static_cast<int>(width));
    canvas.clear(ui::rgb(kBackground));
    return true;
}
