#pragma once

#include <filesystem>
#include <stop_token>

namespace reddit {

class IMediaMuxer {
public:
    virtual ~IMediaMuxer() = default;

    [[nodiscard]] virtual bool muxVideoAndAudio(
        const std::filesystem::path& videoPath,
        const std::filesystem::path& audioPath,
        const std::filesystem::path& outputPath,
        std::stop_token stopToken) = 0;
};

} // namespace reddit
