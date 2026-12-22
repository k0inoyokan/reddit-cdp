#pragma once

#include <string>
#include <string_view>

namespace reddit {

class IStorageRepository {
public:
    virtual ~IStorageRepository() = default;

    [[nodiscard]] virtual bool contains(std::string_view postId) const = 0;
    virtual void markAsDownloaded(std::string_view postId, std::string_view subreddit) = 0;
};

} // namespace reddit
