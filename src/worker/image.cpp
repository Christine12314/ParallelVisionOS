#include "protocol.hpp"

#include <algorithm>
#include <stdexcept>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

namespace pv {
namespace {
std::size_t pixel_count(int width, int height) {
    if (std::min(width, height) < 1 || std::max(width, height) > max_image_side)
        throw std::invalid_argument("image dimensions out of range");
    const auto count = static_cast<std::size_t>(width) * height;
    if (count > max_image_pixels)
        throw std::invalid_argument("image pixel limit exceeded");
    return count;
}

void validate_image(const Image& image) {
    if ((image.channels != 1 && image.channels != 3) ||
        image.pixels.size() != pixel_count(image.width, image.height) * image.channels)
        throw std::invalid_argument("invalid image shape or size");
}

cv::Mat view(const Image& image) {
    return cv::Mat(image.height, image.width, CV_MAKETYPE(CV_8U, image.channels),
                   const_cast<std::uint8_t*>(image.pixels.data()));
}

Image from_mat(const cv::Mat& mat) {
    const auto contiguous = mat.isContinuous() ? mat : mat.clone();
    return {mat.cols, mat.rows, mat.channels(),
            Bytes(contiguous.data, contiguous.data + mat.total() * mat.elemSize())};
}

cv::Mat apply(const cv::Mat& input, Operation operation) {
    cv::Mat output;
    switch (operation) {
        case Operation::gray: cv::cvtColor(input, output, cv::COLOR_BGR2GRAY); break;
        case Operation::invert: cv::bitwise_not(input, output); break;
        case Operation::blur:
            cv::GaussianBlur(input, output, {3, 3}, 0, 0, cv::BORDER_REPLICATE);
            break;
        default: throw std::invalid_argument("unknown image operation");
    }
    return output;
}
} // namespace

int result_channels(Operation operation) {
    switch (operation) {
        case Operation::gray: return 1;
        case Operation::invert:
        case Operation::blur: return 3;
    }
    throw std::invalid_argument("unknown image operation");
}

Image decode_image(const Bytes& encoded) {
    if (encoded.empty() || encoded.size() > 64 * 1024 * 1024)
        throw std::invalid_argument("encoded input must contain 1 byte to 64 MiB");
    const auto mat = cv::imdecode(encoded, cv::IMREAD_COLOR | cv::IMREAD_IGNORE_ORIENTATION);
    pixel_count(mat.cols, mat.rows);
    return from_mat(mat);
}

Bytes encode_png(const Image& image) {
    validate_image(image);
    Bytes out;
    if (!cv::imencode(".png", view(image), out))
        throw std::runtime_error("PNG encoding failed");
    return out;
}

Image serial_image(const Image& image, Operation operation) {
    validate_image(image);
    if (image.channels != 3)
        throw std::invalid_argument("serial input must be BGR");
    return from_mat(apply(view(image), operation));
}

std::vector<TileRect> split_image(int width, int height) {
    pixel_count(width, height);
    std::vector<TileRect> tiles;
    for (int y = 0; y < height; y += tile_side)
        for (int x = 0; x < width; x += tile_side)
            tiles.push_back({x, y, std::min(tile_side, width - x),
                                   std::min(tile_side, height - y)});
    return tiles;
}

TileTask make_tile(const Image& image, TileRect rect, Attempt attempt, Operation operation) {
    validate_image(image);
    if (image.channels != 3 || rect.x < 0 || rect.y < 0 ||
        rect.width < 1 || rect.width > tile_side || rect.height < 1 || rect.height > tile_side ||
        rect.x > image.width - rect.width || rect.y > image.height - rect.height)
        throw std::invalid_argument("tile is outside BGR image");
    const int halo = operation == Operation::blur ? 1 : 0;
    Bytes pixels;
    pixels.reserve((rect.width + 2 * halo) * (rect.height + 2 * halo) * 3);
    for (int y = -halo; y < rect.height + halo; ++y) {
        const int source_y = std::clamp(rect.y + y, 0, image.height - 1);
        for (int x = -halo; x < rect.width + halo; ++x) {
            const int source_x = std::clamp(rect.x + x, 0, image.width - 1);
            const auto offset = (static_cast<std::size_t>(source_y) * image.width + source_x) * 3;
            pixels.insert(pixels.end(), image.pixels.data() + offset,
                          image.pixels.data() + offset + 3);
        }
    }
    TileTask task{attempt, rect, operation, std::move(pixels)};
    ipc::validate_task(task);
    return task;
}

Image assemble_image(int width, int height, Operation operation,
                     const std::vector<Image>& committed_tiles) {
    const auto rects = split_image(width, height);
    const int channels = result_channels(operation);
    if (rects.size() != committed_tiles.size())
        throw std::invalid_argument("tile count does not match the image");
    Image out{width, height, channels, Bytes(pixel_count(width, height) * channels)};
    for (std::size_t i = 0; i < rects.size(); ++i) {
        const auto& rect = rects[i];
        const auto& tile = committed_tiles[i];
        validate_image(tile);
        if (tile.width != rect.width || tile.height != rect.height || tile.channels != channels)
            throw std::invalid_argument("tile shape does not match the manifest");
        for (int y = 0; y < rect.height; ++y) {
            const auto offset = (static_cast<std::size_t>(rect.y + y) * width + rect.x) * channels;
            std::copy_n(tile.pixels.data() + y * rect.width * channels, rect.width * channels,
                        out.pixels.data() + offset);
        }
    }
    return out;
}

Image ipc::compute_tile(const TileTask& task) {
    validate_task(task);
    const int halo = task.operation == Operation::blur ? 1 : 0;
    cv::Mat input(task.rect.height + 2 * halo, task.rect.width + 2 * halo, CV_8UC3,
                  const_cast<std::uint8_t*>(task.bgr.data()));
    const auto output = apply(input, task.operation);
    return from_mat(output(cv::Rect(halo, halo, task.rect.width, task.rect.height)));
}
} // namespace pv
