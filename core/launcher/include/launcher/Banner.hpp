#ifndef CORE_LAUNCHER_INCLUDE_LAUNCHER_BANNER_HPP
#define CORE_LAUNCHER_INCLUDE_LAUNCHER_BANNER_HPP

#include <cstdint>
#include <span>
#include <vector>

namespace Launcher {

struct Picture {
    std::uint32_t Width = 0;
    std::uint32_t Height = 0;
    std::vector<std::uint8_t> Pixels;
};

struct PictureRegion {
    float Left = 0.0f;
    float Top = 0.0f;
    float Right = 1.0f;
    float Bottom = 1.0f;
};

Picture DecodePicture(std::span<const std::uint8_t> png);
Picture Shrink(const Picture& picture, std::uint32_t maximumWidth);
PictureRegion CoverRegion(float pictureWidth, float pictureHeight, float width, float height, float verticalPosition);

}

#endif
