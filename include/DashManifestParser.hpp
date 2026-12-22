#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace reddit {

struct DashManifest {
    std::string videoUrl;
    std::optional<std::string> audioUrl;
};

class DashManifestParser {
public:
    [[nodiscard]] static std::optional<DashManifest> parse(
        std::string_view manifestContent,
        std::string_view baseUrl = {});
};

} // namespace reddit
