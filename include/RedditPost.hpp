#pragma once

#include <string>
#include <vector>

namespace reddit {

struct RedditPost {
    std::string id;
    std::string title;
    std::string sourceUrl;
    std::string subreddit;

    std::vector<std::string> imageUrls;
    std::vector<std::string> galleryUrls;
    std::vector<std::string> videoManifestUrls;
    std::vector<std::string> directVideoUrls;

    std::string dashUrl;
    std::string fallbackUrl;

    std::vector<std::string> tags;
};

} // namespace reddit
