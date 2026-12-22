#pragma once

#include "IMediaMuxer.hpp"

#include <filesystem>
#include <stop_token>
#include <string>

namespace reddit {

class FfmpegMediaMuxer final : public IMediaMuxer {
public:
    explicit FfmpegMediaMuxer(std::string ffmpegBinary = "ffmpeg");
    ~FfmpegMediaMuxer() override = default;

    [[nodiscard]] bool muxVideoAndAudio(
        const std::filesystem::path& videoPath,
        const std::filesystem::path& audioPath,
        const std::filesystem::path& outputPath,
        std::stop_token stopToken) override;

private:
    std::string ffmpegBinary_;
};

} // namespace reddit
