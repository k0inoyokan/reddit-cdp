#include "JsonStorageRepository.hpp"

#include <chrono>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>
#include <sstream>
#include <system_error>
#include <unistd.h>

namespace reddit {

JsonStorageRepository::JsonStorageRepository(std::filesystem::path storagePath)
    : storagePath_(std::move(storagePath)) {
    std::lock_guard<std::mutex> lock(mutex_);
    loadFromDisk();
}

bool JsonStorageRepository::contains(std::string_view postId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return records_.contains(std::string(postId));
}

void JsonStorageRepository::markAsDownloaded(std::string_view postId, std::string_view subreddit) {
    if (postId.empty()) {
        spdlog::warn("[storage] skip markAsDownloaded: empty postId");
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    const std::string key(postId);
    auto& record = records_[key];
    record.subreddit = std::string(subreddit);
    if (record.downloadedAt.empty()) {
        record.downloadedAt = currentUtcTimestamp();
    }

    saveToDiskLocked();
}

void JsonStorageRepository::loadFromDisk() {
    std::error_code ec;
    if (!std::filesystem::exists(storagePath_, ec)) {
        return;
    }

    std::ifstream input(storagePath_, std::ios::in | std::ios::binary);
    if (!input.is_open()) {
        spdlog::error("[storage] failed to open history file path={}", storagePath_.string());
        return;
    }

    try {
        nlohmann::json root;
        input >> root;

        const nlohmann::json* postsObj = nullptr;
        if (root.is_object() && root.contains("posts") && root["posts"].is_object()) {
            postsObj = &root["posts"];
        } else if (root.is_object()) {
            postsObj = &root;
        }

        if (postsObj == nullptr) {
            spdlog::warn("[storage] unexpected JSON structure in path={}", storagePath_.string());
            return;
        }

        records_.clear();
        for (const auto& [postId, entry] : postsObj->items()) {
            if (postId == "version") {
                continue;
            }
            Record rec;
            if (entry.is_object()) {
                rec.subreddit = entry.value("subreddit", std::string{});
                rec.downloadedAt = entry.value("downloaded_at", std::string{});
            } else if (entry.is_string()) {
                rec.subreddit = entry.get<std::string>();
            }
            records_.emplace(postId, std::move(rec));
        }
    } catch (const std::exception& ex) {
        spdlog::error("[storage] failed to parse JSON path={} err={}", storagePath_.string(), ex.what());
    }
}

void JsonStorageRepository::saveToDiskLocked() const {
    std::error_code ec;
    const auto parent = storagePath_.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            spdlog::error("[storage] failed to create dir path={} err={}", parent.string(), ec.message());
            return;
        }
    }

    nlohmann::json root = nlohmann::json::object();
    root["version"] = 1;
    nlohmann::json posts = nlohmann::json::object();
    for (const auto& [postId, rec] : records_) {
        posts[postId] = {
            {"subreddit", rec.subreddit},
            {"downloaded_at", rec.downloadedAt}
        };
    }
    root["posts"] = std::move(posts);

    const std::filesystem::path tempPath =
        storagePath_.string() + ".tmp." + std::to_string(::getpid());

    {
        std::ofstream out(tempPath, std::ios::out | std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            spdlog::error("[storage] failed to open temp file path={}", tempPath.string());
            return;
        }
        const std::string dumped = root.dump(2);
        out.write(dumped.data(), static_cast<std::streamsize>(dumped.size()));
        out.flush();
        if (!out.good()) {
            spdlog::error("[storage] failed to write temp file path={}", tempPath.string());
            out.close();
            std::filesystem::remove(tempPath, ec);
            return;
        }
    }

    std::filesystem::rename(tempPath, storagePath_, ec);
    if (ec) {
        spdlog::error(
            "[storage] failed to rename temp={} to={} err={}",
            tempPath.string(),
            storagePath_.string(),
            ec.message());
        std::filesystem::remove(tempPath, ec);
    }
}

std::string JsonStorageRepository::currentUtcTimestamp() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tmUtc{};
    gmtime_r(&tt, &tmUtc);

    std::ostringstream oss;
    oss << std::put_time(&tmUtc, "%Y-%m-%dT%H:%M:%SZ");
    return oss.str();
}

} // namespace reddit
