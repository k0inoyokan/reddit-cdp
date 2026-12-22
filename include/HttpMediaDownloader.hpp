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
        std::filesystem::path downloadDirectory{"downloads"};
        std::size_t workerCount{4};
        std::size_t maxRetries{3};
        std::chrono::milliseconds baseRetryDelay{500};
        std::chrono::milliseconds requestTimeout{30000};
        bool force{false};
        bool writeMetadata{true};
        std::string ffmpegBinary{"ffmpeg"};
        std::string userAgent{"reddit-cdp/0.1 (+https://github.com/local/reddit-cdp)"};
    };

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
            std::filesystem::path tempDirectory = {});
        ~PostMetadataGuard();

        PostMetadataGuard(const PostMetadataGuard&) = delete;
        PostMetadataGuard& operator=(const PostMetadataGuard&) = delete;
        PostMetadataGuard(PostMetadataGuard&&) noexcept;
        PostMetadataGuard& operator=(PostMetadataGuard&&) noexcept;
    };

    HttpMediaDownloader(
        ThreadSafeQueue<RedditPost>& inputQueue,
        IStorageRepository* storage,
        IMediaMuxer* muxer,
        Options options = {});

    ~HttpMediaDownloader();

    HttpMediaDownloader(const HttpMediaDownloader&) = delete;
    HttpMediaDownloader& operator=(const HttpMediaDownloader&) = delete;

    void start(std::stop_token externalStopToken = {});
    void stop();
    void cancel();
    void logSummary() const;

    [[nodiscard]] std::size_t downloadedPostsCount() const noexcept;
    [[nodiscard]] std::size_t downloadedFilesCount() const noexcept;
    [[nodiscard]] std::size_t skippedPostsCount() const noexcept;
    [[nodiscard]] std::size_t failedPostsCount() const noexcept;

private:
    struct DecodedPostMeta {
        std::string id;
        std::string title;
        std::string subreddit;
        std::vector<std::string> tags;
    };

    void workerLoop(std::stop_token workerStopToken, std::stop_token shutdownStopToken);
    void processPost(const RedditPost& post, std::stop_token stopToken);

    [[nodiscard]] bool isStopped(std::stop_token workerStopToken, std::stop_token shutdownStopToken) const noexcept;

    [[nodiscard]] std::filesystem::path subredditDirectory(std::string_view subreddit) const;
    [[nodiscard]] std::filesystem::path mediaDirectory(std::string_view subreddit, bool isVideo) const;
    [[nodiscard]] std::filesystem::path tempPostDirectory(std::string_view postId) const;

    [[nodiscard]] static std::string sanitizeUtf8FilenameStem(
        std::string_view postId,
        std::string_view title,
        std::optional<std::size_t> galleryIndex = std::nullopt,
        std::size_t maxUtf8Bytes = 200);

    [[nodiscard]] std::filesystem::path buildDestinationPath(
        std::string_view subreddit,
        std::string_view postId,
        std::string_view title,
        std::string_view extension,
        bool isVideo,
        std::optional<std::size_t> galleryIndex = std::nullopt) const;

    [[nodiscard]] static bool fileExistsNonEmpty(const std::filesystem::path& path);
    [[nodiscard]] static std::string decodeBasicHtmlEntities(std::string_view input);
    [[nodiscard]] static std::string guessExtensionFromUrl(std::string_view url, bool isVideo);
    [[nodiscard]] static std::string toLowerAscii(std::string_view input);

    [[nodiscard]] bool downloadImages(
        const DecodedPostMeta& meta,
        const std::vector<std::string>& urls,
        bool isGallery,
        const std::filesystem::path& tempDir,
        std::stop_token stopToken);

    [[nodiscard]] bool downloadVideos(
        const RedditPost& post,
        const DecodedPostMeta& meta,
        const std::filesystem::path& tempDir,
        std::stop_token stopToken);

    [[nodiscard]] bool downloadDashStream(
        const RedditPost& post,
        const DecodedPostMeta& meta,
        const std::string& manifestUrl,
        const std::filesystem::path& tempDir,
        std::stop_token stopToken);

    [[nodiscard]] std::optional<std::string> fetchRedgifsMediaUrl(
        std::string_view sourceUrl,
        std::stop_token stopToken);

    [[nodiscard]] std::optional<std::string> fetchRedgifsBearerToken(std::stop_token stopToken);

    [[nodiscard]] bool downloadFileWithRetry(
        std::string_view url,
        const std::filesystem::path& destination,
        std::stop_token stopToken,
        std::string_view postId,
        const std::vector<std::pair<std::string, std::string>>& extraHeaders = {});

    [[nodiscard]] std::optional<std::string> httpGetTextWithRetry(
        std::string_view url,
        std::stop_token stopToken,
        std::string_view postId,
        const std::vector<std::pair<std::string, std::string>>& extraHeaders = {},
        long* outStatusCode = nullptr);

    [[nodiscard]] bool writeTitleMetadataTag(
        const std::filesystem::path& filePath,
        std::string_view title,
        const std::vector<std::string>& tags,
        std::stop_token stopToken,
        std::string_view postId) const;

    [[nodiscard]] static bool embedJpegMetadata(
        const std::filesystem::path& filePath,
        std::string_view title,
        const std::vector<std::string>& tags,
        std::string_view postId);

    [[nodiscard]] bool embedMediaMetadataWithFfmpeg(
        const std::filesystem::path& filePath,
        std::string_view title,
        const std::vector<std::string>& tags,
        std::stop_token stopToken,
        std::string_view postId) const;

    [[nodiscard]] static bool sleepWithStopToken(
        std::chrono::milliseconds delay,
        std::stop_token stopToken);

    ThreadSafeQueue<RedditPost>& inputQueue_;
    IStorageRepository* storage_{nullptr};
    IMediaMuxer* muxer_{nullptr};
    Options options_;

    mutable std::mutex lifecycleMutex_;
    std::stop_source shutdownSource_;
    std::stop_token externalStopToken_;
    std::vector<std::jthread> workers_;
    bool running_{false};

    mutable std::mutex redgifsTokenMutex_;
    std::string cachedRedgifsToken_;
    std::chrono::steady_clock::time_point redgifsTokenExpiry_{};

    std::atomic<std::size_t> downloadedPosts_{0};
    std::atomic<std::size_t> downloadedFiles_{0};
    std::atomic<std::size_t> skippedPosts_{0};
    std::atomic<std::size_t> failedPosts_{0};
};

} // namespace reddit
