#include "ui/window_snapshot.h"

#include <iostream>

namespace {

using namespace atrium;

// 7×5 缩到 3×2，覆盖行尾填充、不能整除的区间和透明外边距。
bool CheckAverage()
{
    WindowPicture src;
    src.ok = true;
    src.width = 7;
    src.height = 5;
    src.image.width = src.width + 2 * kPicturePad;
    src.image.height = src.height + 2 * kPicturePad;
    std::vector<uint8_t> pixels(size_t(src.image.width) * src.image.height * 4, 0xff);
    for (int y = 0; y < src.height; ++y)
        for (int x = 0; x < src.width; ++x) {
            auto* pixel = pixels.data() + 4 * (size_t(y + kPicturePad) * src.image.width + x + kPicturePad);
            pixel[0] = uint8_t(2 * x);
            pixel[1] = uint8_t(2 * y);
            pixel[2] = uint8_t(x + y);
        }
    src.image = IconImage::FromBgra(src.image.width, src.image.height, std::move(pixels));
    const auto result = Smaller(src, 3);
    if (!result.ok || result.width != 3 || result.height != 2 || !result.shadow.Empty())
        return false;
    constexpr int kBlue[] = {2, 7, 11};
    constexpr int kGreen[] = {2, 7};
    for (int y = 0; y < result.image.height; ++y)
        for (int x = 0; x < result.image.width; ++x) {
            const auto* pixel = result.image.Data() + 4 * (size_t(y) * result.image.width + x);
            const int col = x - kPicturePad, row = y - kPicturePad;
            if (col < 0 || col >= result.width || row < 0 || row >= result.height) {
                if (pixel[0] || pixel[1] || pixel[2] || pixel[3])
                    return false;
            } else if (pixel[0] != kBlue[col] || pixel[1] != kGreen[row] || pixel[2] != (kBlue[col] + kGreen[row]) / 2 || pixel[3] != 255) {
                return false;
            }
        }
    return true;
}

bool CheckCorners()
{
    const auto picture = PlaceholderPicture({}, 47, 21, false);
    const auto alpha = [&](int x, int y) { return picture.image.Bytes().at((size_t(y + kPicturePad) * picture.image.width + x + kPicturePad) * 4 + 3); };
    if (alpha(0, 0) != 0 || alpha(23, 0) != 255 || alpha(0, 10) != 255 || alpha(23, 10) != 255)
        return false;
    for (int y = 0; y < picture.height; ++y)
        for (int x = 0; x < picture.width; ++x)
            if (alpha(x, y) != alpha(picture.width - 1 - x, y) || alpha(x, y) != alpha(x, picture.height - 1 - y))
                return false;
    const auto tiny = PlaceholderPicture({}, 1, 1, true);
    return tiny.image.Bytes().at((size_t(kPicturePad) * tiny.image.width + kPicturePad) * 4 + 3) == 255;
}

bool CheckReducedCorners()
{
    const auto src = PlaceholderPicture({}, 192, 120, false);
    const auto reduced = Smaller(src, 96);
    if (!reduced.ok || reduced.width != 96 || reduced.height != 60 || reduced.corner != src.corner * .5f)
        return false;
    for (int y = 0; y < reduced.height; ++y)
        for (int x = 0; x < reduced.width; ++x) {
            const auto index = size_t(y + kPicturePad) * reduced.image.width + x + kPicturePad;
            const auto origin = size_t(2 * y + kPicturePad) * src.image.width + 2 * x + kPicturePad;
            for (int c = 0; c < 4; ++c) {
                const auto* pixel = src.image.Data() + 4 * origin + c;
                const auto* below = pixel + 4 * src.image.width;
                if (reduced.image.Bytes()[4 * index + c] != (pixel[0] + pixel[4] + below[0] + below[4]) / 4)
                    return false;
            }
        }
    return true;
}

} // namespace

int main()
{
    if (!CheckAverage() || !CheckCorners() || !CheckReducedCorners()) {
        std::cerr << "窗口缩略图的颜色、边距或圆角异常。\n";
        return 1;
    }
    return 0;
}
