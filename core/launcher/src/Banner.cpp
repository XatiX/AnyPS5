#include <launcher/Banner.hpp>
#include <limits>
#include <memory>
#include <stdexcept>

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#include <stb_image.h>

namespace Launcher {

Picture DecodePicture(std::span<const std::uint8_t> png) {
    if (png.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) throw std::runtime_error("the picture is too large");
    int width = 0;
    int height = 0;
    int channels = 0;
    const std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> pixels(stbi_load_from_memory(png.data(), static_cast<int>(png.size()), &width, &height, &channels, 4), stbi_image_free);
    if (!pixels) throw std::runtime_error("the picture cannot be decoded");
    Picture picture{static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height), {}};
    picture.Pixels.assign(pixels.get(), pixels.get() + static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4u);
    return picture;
}

Picture Shrink(const Picture& picture, const std::uint32_t maximumWidth) {
    if (maximumWidth == 0 || picture.Width <= maximumWidth) return picture;
    const auto step = (picture.Width + maximumWidth - 1u) / maximumWidth;
    Picture result{picture.Width / step, picture.Height / step, {}};
    if (result.Height == 0) return picture;
    result.Pixels.resize(static_cast<std::size_t>(result.Width) * result.Height * 4u);
    for (std::uint32_t y = 0; y < result.Height; ++y) {
        for (std::uint32_t x = 0; x < result.Width; ++x) {
            for (std::uint32_t channel = 0; channel < 4u; ++channel) {
                std::uint64_t sum = 0;
                for (std::uint32_t row = 0; row < step; ++row)
                    for (std::uint32_t column = 0; column < step; ++column)
                        sum += picture.Pixels[(static_cast<std::size_t>(y * step + row) * picture.Width + x * step + column) * 4u + channel];
                result.Pixels[(static_cast<std::size_t>(y) * result.Width + x) * 4u + channel] = static_cast<std::uint8_t>(sum / (static_cast<std::uint64_t>(step) * step));
            }
        }
    }
    return result;
}

PictureRegion CoverRegion(const float pictureWidth, const float pictureHeight, const float width, const float height, const float verticalPosition) {
    PictureRegion region;
    if (pictureWidth <= 0.0f || pictureHeight <= 0.0f || width <= 0.0f || height <= 0.0f) return region;
    const auto shown = (pictureWidth / pictureHeight) / (width / height);
    if (shown < 1.0f) {
        region.Top = (1.0f - shown) * verticalPosition;
        region.Bottom = region.Top + shown;
    } else {
        region.Left = (1.0f - 1.0f / shown) * 0.5f;
        region.Right = region.Left + 1.0f / shown;
    }
    return region;
}

}
