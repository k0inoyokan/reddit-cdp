#pragma once

#include "IStorageRepository.hpp"

#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace reddit {

class JsonStorageRepository final : public IStorageRepository {
public:
    explicit JsonStorageRepository(std::filesystem::path storagePath);
    ~JsonStorageRepository() override = default;

    JsonStorageRepository(const JsonStorageRepository&) = delete;
    JsonStorageRepository& operator=(const JsonStorageRepository&) = delete;

    [[nodiscard]] bool contains(std::string_view postId) const override;
    void markAsDownloaded(std::string_view postId, std::string_view subreddit) override;

private:
    struct Record {
        std::string subreddit;
        std::string downloadedAt;
    };

    void loadFromDisk();
    void saveToDiskLocked() const;
    [[nodiscard]] static std::string currentUtcTimestamp();

    std::filesystem::path storagePath_;
    mutable std::mutex mutex_;
    std::unordered_map<std::string, Record> records_;
};

} // namespace reddit
