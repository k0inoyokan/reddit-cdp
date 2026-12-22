#pragma once

#include "IStorageRepository.hpp"
#include "RedditPost.hpp"
#include "ThreadSafeQueue.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ix {
class WebSocket;
} // namespace ix

namespace reddit {

class CdpScraper {
public:
    using PostCallback = std::function<void(RedditPost)>;

    CdpScraper(
        std::size_t maxPosts,
        std::chrono::milliseconds scrollInterval,
        IStorageRepository* storage,
        bool allSorts = false,
        bool force = false);

    CdpScraper(
        std::size_t maxPosts,
        std::chrono::milliseconds scrollInterval,
        IStorageRepository* storage,
        ThreadSafeQueue<RedditPost>* outputQueue,
        bool allSorts = false,
        bool force = false);

    ~CdpScraper();

    CdpScraper(const CdpScraper&) = delete;
    CdpScraper& operator=(const CdpScraper&) = delete;

    void setPostCallback(PostCallback callback);

    [[nodiscard]] bool connect(
        const std::string& host,
        std::uint16_t port,
        std::stop_token stopToken);

    void disconnect();

    [[nodiscard]] std::size_t run(std::stop_token stopToken);

    [[nodiscard]] std::size_t emittedCount() const noexcept;

private:
    struct PendingResponse {
        std::string url;
        std::string mimeType;
    };

    [[nodiscard]] std::optional<std::string> fetchDebuggerWsUrl(
        const std::string& host,
        std::uint16_t port,
        std::stop_token stopToken) const;

    [[nodiscard]] static std::vector<std::string> resolveHostAddresses(
        const std::string& host,
        std::uint16_t port);

    [[nodiscard]] std::string sendCdpCommand(
        const std::string& method,
        const std::string& paramsJson,
        std::stop_token stopToken);

    void handleCdpMessage(const std::string& message, std::stop_token stopToken);
    void processJsonPayload(std::string_view payload, std::stop_token stopToken);
    void processListingObject(const void* jsonPtr, std::stop_token stopToken);
    void processPostObject(const void* jsonPtr, std::stop_token stopToken);

    [[nodiscard]] bool emitPost(RedditPost post);

    [[nodiscard]] std::vector<std::string> buildSortModes() const;
    [[nodiscard]] std::optional<std::string> fetchPageViaContext(
        std::string_view sortMode,
        std::string_view afterToken,
        std::stop_token stopToken);

    static void addTagUnique(std::vector<std::string>& tags, std::string_view rawTag);
    static void populateTags(RedditPost& post, const void* postJsonPtr);

    static void appendMediaDeduplicated(
        std::vector<std::string>& target,
        std::unordered_map<std::string, std::size_t>& indexByFilename,
        std::string url,
        bool preferOriginal);

    [[nodiscard]] static std::string decodeHtmlEntities(std::string_view input);
    [[nodiscard]] static std::string normalizeWhitespace(std::string_view input);
    [[nodiscard]] static std::string extractFilenameKey(std::string_view url);
    [[nodiscard]] static bool isDirectIRedditUrl(std::string_view url);
    [[nodiscard]] static bool sleepInterruptible(
        std::chrono::milliseconds duration,
        std::stop_token stopToken);

    std::size_t maxPosts_;
    std::chrono::milliseconds scrollInterval_;
    IStorageRepository* storage_{nullptr};
    ThreadSafeQueue<RedditPost>* outputQueue_{nullptr};
    bool allSorts_{false};
    bool force_{false};

    PostCallback postCallback_;

    mutable std::mutex stateMutex_;
    std::unique_ptr<ix::WebSocket> ws_;
    bool connected_{false};
    std::atomic<std::uint64_t> nextCommandId_{1};
    std::atomic<std::size_t> emittedCount_{0};

    std::unordered_set<std::string> seenPostIds_;
    std::unordered_map<std::string, PendingResponse> pendingResponses_;

    std::mutex responseMutex_;
    std::string pendingCommandId_;
    std::string pendingCommandResult_;
    bool pendingCommandReady_{false};
};

} // namespace reddit
