#pragma once

#include "DashManifestParser.hpp"
#include "IMediaMuxer.hpp"
#include "IStorageRepository.hpp"
#include "RedditPost.hpp"
#include "ThreadSafeQueue.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace reddit {

class HttpMediaDownloader {
public:
    struct Options {
        std::size_t workerCount{4};
        std::filesystem::path downloadDirectory{"downloads"};
        std::string ffmpegBinary{"ffmpeg"};
        std::chrono::milliseconds requestTimeout{std::chrono::seconds(30)};
        std::size_t maxRetries{3};
        std::chrono::milliseconds retryBaseDelay{std::chrono::milliseconds(500)};
        bool force{false};
    };

    HttpMediaDownloader(
        ThreadSafeQueue<RedditPost>& queue,
        IStorageRepository* storage,
        IMediaMuxer* muxer,
        Options options = {});

    ~HttpMediaDownloader();

    HttpMediaDownloader(const HttpMediaDownloader&) = delete;
    HttpMediaDownloader& operator=(const HttpMediaDownloader&) = delete;

    void start();
    void stop();
    void cancel();
    void logSummary() const;

    [[nodiscard]] std::size_t downloadedCount() const noexcept;
    [[nodiscard]] std::size_t skippedCount() const noexcept;
    [[nodiscard]] std::size_t failedCount() const noexcept;

private:
    struct PostMetadataGuard {
        std::string postId;
        std::string title;
        std::vector<std::string> tags;
        std::filesystem::path tempDir;
        bool active{true};

        PostMetadataGuard(
            std::string id,
            std::string postTitle,
            std::vector<std::string> postTags,
            std::filesystem::path tmpDir);
        ~PostMetadataGuard();

        PostMetadataGuard(const PostMetadataGuard&) = delete;
        PostMetadataGuard& operator=(const PostMetadataGuard&) = delete;
    };

    void workerLoop(std::stop_token threadStopToken);
    bool processPost(const RedditPost& post, std::stop_token stopToken, const std::filesystem::path& postTempDir);

    bool downloadImages(
        const RedditPost& post,
        const std::filesystem::path& imagesDir,
        const std::filesystem::path& postTempDir,
        std::stop_token stopToken);

    bool downloadVideos(
        const RedditPost& post,
        const std::filesystem::path& videosDir,
        const std::filesystem::path& postTempDir,
        std::stop_token stopToken);

    bool downloadDashVideo(
        const RedditPost& post,
        const std::string& manifestUrl,
        const std::filesystem::path& outputPath,
        const std::filesystem::path& postTempDir,
        std::stop_token stopToken);

    [[nodiscard]] std::optional<std::string> fetchRedgifsDirectUrl(
        std::string_view sourceUrl,
        std::stop_token stopToken);

    [[nodiscard]] std::optional<std::string> fetchRedgifsToken(std::stop_token stopToken);

    [[nodiscard]] bool downloadUrlToFile(
        std::string_view url,
        const std::filesystem::path& destination,
        std::stop_token stopToken,
        std::string_view bearerToken = {});

    [[nodiscard]] std::optional<std::string> httpGetText(
        std::string_view url,
        std::stop_token stopToken,
        std::string_view bearerToken = {});

    [[nodiscard]] std::filesystem::path buildSubredditRoot(std::string_view subreddit) const;
    [[nodiscard]] std::filesystem::path buildMediaFilePath(
        const std::filesystem::path& mediaDir,
        std::string_view postId,
        std::string_view title,
        std::string_view extension,
        std::optional<std::size_t> galleryIndex = std::nullopt) const;

    [[nodiscard]] static std::string sanitizeAndTruncateUtf8(
        std::string_view input,
        std::size_t maxBytes);

    [[nodiscard]] static std::string decodeBasicHtmlEntities(std::string_view input);
    [[nodiscard]] static std::string guessExtensionFromUrl(
        std::string_view url,
        std::string_view fallbackExt);
    [[nodiscard]] static std::string toLowerAscii(std::string_view input);
    [[nodiscard]] static bool fileExistsNonEmpty(const std::filesystem::path& path);

    bool writeTitleMetadataTag(
        const std::filesystem::path& filePath,
        std::string_view title,
        const std::vector<std::string>& tags,
        std::stop_token stopToken,
        std::string_view postId) const;

    bool writeJpegMetadata(
        const std::filesystem::path& filePath,
        std::string_view title,
        const std::vector<std::string>& tags,
        std::string_view postId) const;

    bool writeFfmpegMetadata(
        const std::filesystem::path& filePath,
        std::string_view title,
        const std::vector<std::string>& tags,
        std::stop_token stopToken,
        std::string_view postId) const;

    ThreadSafeQueue<RedditPost>& queue_;
    IStorageRepository* storage_{nullptr};
    IMediaMuxer* muxer_{nullptr};
    Options options_;

    std::stop_source shutdownSource_;
    std::mutex workersMutex_;
    std::vector<std::jthread> workers_;
    std::atomic<bool> started_{false};

    mutable std::mutex tokenMutex_;
    std::string redgifsToken_;
    std::chrono::steady_clock::time_point redgifsTokenExpiry_{};

    std::atomic<std::size_t> downloadedCount_{0};
    std::atomic<std::size_t> skippedCount_{0};
    std::atomic<std::size_t> failedCount_{0};
};

} // namespace reddit
