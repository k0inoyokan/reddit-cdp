#include "CdpScraper.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstring>
#include <ixwebsocket/IXHttpClient.h>
#include <ixwebsocket/IXWebSocket.h>
#include <netdb.h>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>
#include <sstream>
#include <sys/socket.h>
#include <sys/types.h>
#include <utility>

namespace reddit {

namespace {

using json = nlohmann::json;

constexpr std::string_view kDefaultUserAgent =
    "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36";

std::string toLowerAsciiCopy(std::string_view input) {
    std::string out(input);
    for (char& ch : out) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return out;
}

std::string trimAscii(std::string_view input) {
    std::size_t begin = 0;
    while (begin < input.size() &&
           std::isspace(static_cast<unsigned char>(input[begin])) != 0) {
        ++begin;
    }
    std::size_t end = input.size();
    while (end > begin &&
           std::isspace(static_cast<unsigned char>(input[end - 1])) != 0) {
        --end;
    }
    return std::string(input.substr(begin, end - begin));
}

std::string formatHostForUrl(std::string_view host) {
    if (!host.empty() && host.front() == '[' && host.back() == ']') {
        return std::string(host);
    }
    if (host.find(':') != std::string_view::npos) {
        return "[" + std::string(host) + "]";
    }
    return std::string(host);
}

std::string normalizeUrlEscapes(std::string rawUrl) {
    std::string decoded = CdpScraper::decodeHtmlEntities(rawUrl);
    std::string result;
    result.reserve(decoded.size());
    for (std::size_t i = 0; i < decoded.size(); ++i) {
        if (decoded[i] == '\\' && i + 1 < decoded.size() && decoded[i + 1] == '/') {
            result.push_back('/');
            ++i;
        } else {
            result.push_back(decoded[i]);
        }
    }
    return result;
}

std::string stripQueryAndFragment(std::string_view url) {
    const std::size_t qPos = url.find_first_of("?#");
    if (qPos == std::string_view::npos) {
        return std::string(url);
    }
    return std::string(url.substr(0, qPos));
}

bool hasMediaExtension(std::string_view pathOrUrl) {
    const std::string clean = toLowerAsciiCopy(stripQueryAndFragment(pathOrUrl));
    static constexpr std::array<std::string_view, 8> kExts = {
        ".jpg", ".jpeg", ".png", ".webp", ".gif", ".mp4", ".mov", ".webm"
    };
    for (std::string_view ext : kExts) {
        if (clean.ends_with(ext)) {
            return true;
        }
    }
    return false;
}

std::string jsonEscapeString(std::string_view input) {
    return json(input).dump();
}

std::string extractSubredditFromUrl(std::string_view url) {
    const std::string_view marker = "/r/";
    const std::size_t pos = url.find(marker);
    if (pos == std::string_view::npos) {
        return {};
    }
    const std::size_t start = pos + marker.size();
    const std::size_t end = url.find_first_of("/?#", start);
    if (end == std::string_view::npos) {
        return std::string(url.substr(start));
    }
    return std::string(url.substr(start, end - start));
}

std::string safeStringField(const json& obj, std::string_view key) {
    const std::string k(key);
    if (!obj.is_object() || !obj.contains(k) || obj[k].is_null()) {
        return {};
    }
    if (obj[k].is_string()) {
        return obj[k].get<std::string>();
    }
    return {};
}

bool safeBoolField(const json& obj, std::string_view key) {
    const std::string k(key);
    if (!obj.is_object() || !obj.contains(k) || obj[k].is_null()) {
        return false;
    }
    if (obj[k].is_boolean()) {
        return obj[k].get<bool>();
    }
    return false;
}

std::string extractRedgifsSlug(std::string_view url) {
    const std::string lower = toLowerAsciiCopy(url);
    const std::string_view marker = "redgifs.com/watch/";
    const std::size_t pos = lower.find(marker);
    if (pos == std::string_view::npos) {
        return {};
    }
    const std::size_t start = pos + marker.size();
    const std::size_t end = lower.find_first_of("/?#", start);
    return std::string(url.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start));
}

std::string normalizeImgurVideoUrl(std::string_view url) {
    std::string clean = stripQueryAndFragment(url);
    const std::string lower = toLowerAsciiCopy(clean);
    if (lower.ends_with(".gifv")) {
        clean.replace(clean.size() - 5, 5, ".mp4");
    }
    return clean;
}

} // namespace

CdpScraper::CdpScraper(
    std::size_t maxPosts,
    std::chrono::milliseconds scrollInterval,
    IStorageRepository* storage,
    bool allSorts,
    bool force)
    : maxPosts_(maxPosts),
      scrollInterval_(scrollInterval),
      storage_(storage),
      outputQueue_(nullptr),
      allSorts_(allSorts),
      force_(force) {}

CdpScraper::CdpScraper(
    std::size_t maxPosts,
    std::chrono::milliseconds scrollInterval,
    IStorageRepository* storage,
    ThreadSafeQueue<RedditPost>* outputQueue,
    bool allSorts,
    bool force)
    : maxPosts_(maxPosts),
      scrollInterval_(scrollInterval),
      storage_(storage),
      outputQueue_(outputQueue),
      allSorts_(allSorts),
      force_(force) {}

CdpScraper::~CdpScraper() {
    disconnect();
}

void CdpScraper::setPostCallback(PostCallback callback) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    postCallback_ = std::move(callback);
}

std::vector<std::string> CdpScraper::resolveHostAddresses(
    const std::string& host,
    std::uint16_t port) {
    std::vector<std::string> endpoints;

    std::string cleanHost = host;
    if (cleanHost.size() >= 2 && cleanHost.front() == '[' && cleanHost.back() == ']') {
        cleanHost = cleanHost.substr(1, cleanHost.size() - 2);
    }

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_ADDRCONFIG;

    const std::string service = std::to_string(port);
    addrinfo* result = nullptr;
    const int gaiRc = ::getaddrinfo(cleanHost.c_str(), service.c_str(), &hints, &result);
    if (gaiRc != 0 || result == nullptr) {
        spdlog::warn(
            "[cdp] getaddrinfo failed host={} port={} err={}",
            host,
            port,
            ::gai_strerror(gaiRc));
        endpoints.push_back(formatHostForUrl(cleanHost) + ":" + service);
        return endpoints;
    }

    for (addrinfo* rp = result; rp != nullptr; rp = rp->ai_next) {
        char hostBuf[NI_MAXHOST]{};
        char servBuf[NI_MAXSERV]{};
        const int niRc = ::getnameinfo(
            rp->ai_addr,
            rp->ai_addrlen,
            hostBuf,
            sizeof(hostBuf),
            servBuf,
            sizeof(servBuf),
            NI_NUMERICHOST | NI_NUMERICSERV);
        if (niRc != 0) {
            continue;
        }
        std::string addrStr(hostBuf);
        if (addrStr.find(':') != std::string::npos) {
            addrStr = "[" + addrStr + "]";
        }
        std::string endpoint = addrStr + ":" + std::string(servBuf);
        if (std::find(endpoints.begin(), endpoints.end(), endpoint) == endpoints.end()) {
            endpoints.push_back(std::move(endpoint));
        }
    }

    ::freeaddrinfo(result);

    if (endpoints.empty()) {
        endpoints.push_back(formatHostForUrl(cleanHost) + ":" + service);
    }
    return endpoints;
}

std::optional<std::string> CdpScraper::fetchDebuggerWsUrl(
    const std::string& host,
    std::uint16_t port,
    std::stop_token stopToken) const {
    const std::vector<std::string> endpoints = resolveHostAddresses(host, port);
    const std::array<std::string_view, 2> paths = {"/json/list", "/json"};

    constexpr std::size_t kMaxAttempts = 5;
    for (std::size_t attempt = 1; attempt <= kMaxAttempts; ++attempt) {
        if (stopToken.stop_requested()) {
            return std::nullopt;
        }

        for (const std::string& endpoint : endpoints) {
            for (std::string_view path : paths) {
                if (stopToken.stop_requested()) {
                    return std::nullopt;
                }

                ix::HttpClient httpClient;
                httpClient.set civilTimeOut(5);
                ix::HttpRequestArgsPtr args = httpClient.createRequestArgs();
                args->connectTimeout = 5;
                args->transferTimeout = 10;
                args->extraHeaders["User-Agent"] = std::string(kDefaultUserAgent);

                const std::string url = "http://" + endpoint + std::string(path);
                ix::HttpResponsePtr response = httpClient.get(url, args);
                if (!response) {
                    spdlog::debug("[cdp] http null response url={} attempt={}", url, attempt);
                    continue;
                }

                if (response->statusCode == 429 || response->statusCode == 403) {
                    const auto backoff = std::chrono::milliseconds(1000 * attempt);
                    spdlog::warn(
                        "[cdp] http {} on {} attempt={} backoff={}ms",
                        response->statusCode,
                        url,
                        attempt,
                        backoff.count());
                    if (!sleepInterruptible(backoff, stopToken)) {
                        return std::nullopt;
                    }
                    continue;
                }

                if (response->statusCode < 200 || response->statusCode >= 300) {
                    spdlog::debug(
                        "[cdp] http status={} url={} attempt={}",
                        response->statusCode,
                        url,
                        attempt);
                    continue;
                }

                try {
                    const json targets = json::parse(response->body);
                    if (!targets.is_array()) {
                        continue;
                    }

                    std::optional<std::string> fallbackWs;
                    for (const auto& target : targets) {
                        if (!target.is_object()) {
                            continue;
                        }
                        const std::string wsUrl = safeStringField(target, "webSocketDebuggerUrl");
                        if (wsUrl.empty()) {
                            continue;
                        }
                        const std::string type = safeStringField(target, "type");
                        const std::string targetUrl = safeStringField(target, "url");
                        if (type == "page" && targetUrl.find("reddit.com") != std::string::npos) {
                            return wsUrl;
                        }
                        if (type == "page" && !fallbackWs.has_value()) {
                            fallbackWs = wsUrl;
                        } else if (!fallbackWs.has_value()) {
                            fallbackWs = wsUrl;
                        }
                    }

                    if (fallbackWs.has_value()) {
                        return fallbackWs;
                    }
                } catch (const std::exception& ex) {
                    spdlog::warn("[cdp] failed to parse targets json url={} err={}", url, ex.what());
                }
            }
        }

        if (attempt < kMaxAttempts) {
            const auto delay = std::chrono::milliseconds(500 * attempt);
            if (!sleepInterruptible(delay, stopToken)) {
                return std::nullopt;
            }
        }
    }

    spdlog::error("[cdp] unable to resolve webSocketDebuggerUrl from {}:{}", host, port);
    return std::nullopt;
}

bool CdpScraper::connect(
    const std::string& host,
    std::uint16_t port,
    std::stop_token stopToken) {
    disconnect();

    const std::optional<std::string> wsUrl = fetchDebuggerWsUrl(host, port, stopToken);
    if (!wsUrl.has_value() || wsUrl->empty()) {
        return false;
    }

    auto ws = std::make_unique<ix::WebSocket>();
    ws->setUrl(*wsUrl);
    ws->setPingInterval(15);
    ws->disableAutomaticReconnection();

    std::mutex openMutex;
    std::condition_variable openCv;
    bool openDone = false;
    bool openSuccess = false;

    ws->setOnMessageCallback([this, stopToken, &openMutex, &openCv, &openDone, &openSuccess](
                                 const ix::WebSocketMessagePtr& msg) {
        if (!msg) {
            return;
        }
        switch (msg->type) {
            case ix::WebSocketMessageType::Open: {
                {
                    std::lock_guard<std::mutex> lock(openMutex);
                    openDone = true;
                    openSuccess = true;
                }
                openCv.notify_all();
                break;
            }
            case ix::WebSocketMessageType::Error: {
                spdlog::error(
                    "[cdp] websocket error reason={} retries={}",
                    msg->errorInfo.reason,
                    msg->errorInfo.retries);
                {
                    std::lock_guard<std::mutex> lock(openMutex);
                    openDone = true;
                    openSuccess = false;
                }
                openCv.notify_all();
                break;
            }
            case ix::WebSocketMessageType::Close: {
                spdlog::debug(
                    "[cdp] websocket closed code={} reason={}",
                    msg->closeInfo.code,
                    msg->closeInfo.reason);
                {
                    std::lock_guard<std::mutex> lock(openMutex);
                    openDone = true;
                }
                openCv.notify_all();
                break;
            }
            case ix::WebSocketMessageType::Message: {
                handleCdpMessage(msg->str, stopToken);
                break;
            }
            default:
                break;
        }
    });

    ws->start();

    std::stop_callback stopCb(stopToken, [&ws, &openMutex, &openCv, &openDone]() {
        ws->stop();
        {
            std::lock_guard<std::mutex> lock(openMutex);
            openDone = true;
        }
        openCv.notify_all();
    });

    {
        std::unique_lock<std::mutex> lock(openMutex);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!openDone && !stopToken.stop_requested()) {
            if (openCv.wait_until(lock, deadline) == std::cv_status::timeout) {
                break;
            }
        }
    }

    if (stopToken.stop_requested() || !openSuccess) {
        ws->stop();
        spdlog::error("[cdp] failed to connect websocket url={}", *wsUrl);
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        ws_ = std::move(ws);
        connected_ = true;
    }

    (void)sendCdpCommand("Page.enable", "{}", stopToken);
    (void)sendCdpCommand("Runtime.enable", "{}", stopToken);
    (void)sendCdpCommand("Network.enable", "{\"maxTotalBufferSize\":268435456}", stopToken);

    spdlog::info("[cdp] connected to {}", *wsUrl);
    return true;
}

void CdpScraper::disconnect() {
    std::unique_ptr<ix::WebSocket> wsToStop;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        connected_ = false;
        wsToStop = std::move(ws_);
    }
    if (wsToStop) {
        wsToStop->stop();
    }
}

std::string CdpScraper::sendCdpCommand(
    const std::string& method,
    const std::string& paramsJson,
    std::stop_token stopToken) {
    const std::string id = std::to_string(nextCommandId_.fetch_add(1, std::memory_order_relaxed));

    ix::WebSocket* wsPtr = nullptr;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (!connected_ || !ws_) {
            return {};
        }
        wsPtr = ws_.get();
    }

    {
        std::lock_guard<std::mutex> lock(responseMutex_);
        pendingCommandId_ = id;
        pendingCommandResult_.clear();
        pendingCommandReady_ = false;
    }

    const std::string payload =
        "{\"id\":" + id + ",\"method\":" + jsonEscapeString(method) +
        ",\"params\":" + (paramsJson.empty() ? "{}" : paramsJson) + "}";

    const ix::WebSocketSendInfo sendInfo = wsPtr->send(payload);
    if (!sendInfo.success) {
        spdlog::warn("[cdp] failed to send command method={} id={}", method, id);
        return {};
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (std::chrono::steady_clock::now() < deadline) {
        if (stopToken.stop_requested()) {
            return {};
        }
        {
            std::lock_guard<std::mutex> lock(responseMutex_);
            if (pendingCommandReady_ && pendingCommandId_ == id) {
                return pendingCommandResult_;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    spdlog::warn("[cdp] command timed out method={} id={}", method, id);
    return {};
}

void CdpScraper::handleCdpMessage(const std::string& message, std::stop_token stopToken) {
    json msg;
    try {
        msg = json::parse(message);
    } catch (const std::exception&) {
        return;
    }

    if (!msg.is_object()) {
        return;
    }

    if (msg.contains("id") && msg["id"].is_number_integer()) {
        const std::string id = std::to_string(msg["id"].get<std::int64_t>());
        std::lock_guard<std::mutex> lock(responseMutex_);
        if (pendingCommandId_ == id) {
            pendingCommandResult_ = msg.contains("result") ? msg["result"].dump() : "{}";
            pendingCommandReady_ = true;
        }
        return;
    }

    const std::string method = safeStringField(msg, "method");
    if (!msg.contains("params") || !msg["params"].is_object()) {
        return;
    }
    const json& params = msg["params"];

    if (method == "Network.responseReceived") {
        const std::string requestId = safeStringField(params, "requestId");
        if (requestId.empty() || !params.contains("response") || !params["response"].is_object()) {
            return;
        }
        const json& resp = params["response"];
        const std::string url = safeStringField(resp, "url");
        const std::string mime = toLowerAsciiCopy(safeStringField(resp, "mimeType"));
        if (url.find("reddit.com") != std::string::npos &&
            (mime.find("json") != std::string::npos || url.find(".json") != std::string::npos)) {
            std::lock_guard<std::mutex> lock(stateMutex_);
            pendingResponses_[requestId] = PendingResponse{url, mime};
        }
    } else if (method == "Network.loadingFinished") {
        const std::string requestId = safeStringField(params, "requestId");
        if (requestId.empty()) {
            return;
        }
        std::optional<PendingResponse> pending;
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            auto it = pendingResponses_.find(requestId);
            if (it != pendingResponses_.end()) {
                pending = it->second;
                pendingResponses_.erase(it);
            }
        }
        if (!pending.has_value()) {
            return;
        }

        const std::string bodyResp = sendCdpCommand(
            "Network.getResponseBody",
            "{\"requestId\":" + jsonEscapeString(requestId) + "}",
            stopToken);
        if (bodyResp.empty()) {
            return;
        }
        try {
            const json parsed = json::parse(bodyResp);
            const std::string body = safeStringField(parsed, "body");
            const bool base64Encoded = safeBoolField(parsed, "base64Encoded");
            if (!body.empty() && !base64Encoded) {
                processJsonPayload(body, stopToken);
            }
        } catch (const std::exception&) {
        }
    } else if (method == "Runtime.consoleAPICalled") {
        if (!params.contains("args") || !params["args"].is_array()) {
            return;
        }
        for (const auto& arg : params["args"]) {
            if (arg.is_object() && arg.contains("value") && arg["value"].is_string()) {
                const std::string val = arg["value"].get<std::string>();
                if (val.starts_with("{") || val.starts_with("[")) {
                    processJsonPayload(val, stopToken);
                }
            }
        }
    }
}

void CdpScraper::processJsonPayload(std::string_view payload, std::stop_token stopToken) {
    if (stopToken.stop_requested()) {
        return;
    }
    if (maxPosts_ > 0 && emittedCount_.load(std::memory_order_acquire) >= maxPosts_) {
        return;
    }

    json parsed;
    try {
        parsed = json::parse(payload);
    } catch (const std::exception&) {
        return;
    }

    if (parsed.is_array()) {
        for (const auto& item : parsed) {
            processListingObject(&item, stopToken);
        }
    } else if (parsed.is_object()) {
        processListingObject(&parsed, stopToken);
    }
}

void CdpScraper::processListingObject(const void* jsonPtr, std::stop_token stopToken) {
    if (jsonPtr == nullptr || stopToken.stop_requested()) {
        return;
    }
    const auto& node = *static_cast<const json*>(jsonPtr);

    if (node.is_object()) {
        const std::string kind = safeStringField(node, "kind");
        if (kind == "t3" && node.contains("data") && node["data"].is_object()) {
            processPostObject(&node["data"], stopToken);
            return;
        }
        if (node.contains("data") && node["data"].is_object()) {
            const json& data = node["data"];
            if (data.contains("children") && data["children"].is_array()) {
                for (const auto& child : data["children"]) {
                    processListingObject(&child, stopToken);
                }
                return;
            }
        }
        if (node.contains("subreddit") && (node.contains("title") || node.contains("url"))) {
            processPostObject(&node, stopToken);
            return;
        }
        for (const auto& [key, value] : node.items()) {
            if (key == "media_metadata" || key == "secure_media_embed") {
                continue;
            }
            if (value.is_object() || value.is_array()) {
                processListingObject(&value, stopToken);
            }
        }
    } else if (node.is_array()) {
        for (const auto& elem : node) {
            processListingObject(&elem, stopToken);
        }
    }
}

void CdpScraper::processPostObject(const void* jsonPtr, std::stop_token stopToken) {
    if (jsonPtr == nullptr || stopToken.stop_requested()) {
        return;
    }
    if (maxPosts_ > 0 && emittedCount_.load(std::memory_order_acquire) >= maxPosts_) {
        return;
    }

    const auto& postJson = *static_cast<const json*>(jsonPtr);
    if (!postJson.is_object()) {
        return;
    }

    RedditPost post;
    post.id = safeStringField(postJson, "id");
    if (post.id.empty()) {
        post.id = safeStringField(postJson, "name");
    }
    if (post.id.empty()) {
        return;
    }

    post.title = decodeHtmlEntities(safeStringField(postJson, "title"));
    post.subreddit = safeStringField(postJson, "subreddit");
    const std::string permalink = safeStringField(postJson, "permalink");
    if (!permalink.empty()) {
        post.sourceUrl = permalink.starts_with("http")
                             ? permalink
                             : ("https://www.reddit.com" + permalink);
    } else {
        post.sourceUrl = normalizeUrlEscapes(safeStringField(postJson, "url"));
    }
    if (post.subreddit.empty()) {
        post.subreddit = extractSubredditFromUrl(post.sourceUrl);
    }

    populateTags(post, &postJson);

    std::unordered_map<std::string, std::size_t> imageIndexByFilename;
    std::unordered_map<std::string, std::size_t> galleryIndexByFilename;

    auto extractMediaFromObj = [&](const json& obj) {
        const std::string rawUrl = normalizeUrlEscapes(safeStringField(obj, "url"));
        const std::string lowerUrl = toLowerAsciiCopy(rawUrl);

        if (lowerUrl.find("i.redd.it/") != std::string::npos && hasMediaExtension(lowerUrl)) {
            appendMediaDeduplicated(post.imageUrls, imageIndexByFilename, rawUrl, true);
        } else if (lowerUrl.find("preview.redd.it/") != std::string::npos &&
                   hasMediaExtension(lowerUrl)) {
            appendMediaDeduplicated(post.imageUrls, imageIndexByFilename, rawUrl, false);
        } else if (lowerUrl.find("redgifs.com/watch/") != std::string::npos) {
            post.directVideoUrls.push_back(rawUrl);
        } else if (lowerUrl.find("imgur.com/") != std::string::npos &&
                   (lowerUrl.ends_with(".gifv") || lowerUrl.ends_with(".mp4"))) {
            post.directVideoUrls.push_back(normalizeImgurVideoUrl(rawUrl));
        } else if (lowerUrl.ends_with(".mp4") || lowerUrl.ends_with(".mov") ||
                   lowerUrl.ends_with(".webm")) {
            post.directVideoUrls.push_back(rawUrl);
        }

        if (obj.contains("secure_media") && obj["secure_media"].is_object()) {
            const json& sm = obj["secure_media"];
            if (sm.contains("reddit_video") && sm["reddit_video"].is_object()) {
                const json& rv = sm["reddit_video"];
                if (post.dashUrl.empty()) {
                    post.dashUrl = normalizeUrlEscapes(safeStringField(rv, "dash_url"));
                }
                if (post.fallbackUrl.empty()) {
                    post.fallbackUrl = normalizeUrlEscapes(safeStringField(rv, "fallback_url"));
                }
                const std::string hlsUrl = normalizeUrlEscapes(safeStringField(rv, "hls_url"));
                if (!hlsUrl.empty()) {
                    post.videoManifestUrls.push_back(hlsUrl);
                }
            }
            if (sm.contains("oembed") && sm["oembed"].is_object()) {
                const std::string provider = toLowerAsciiCopy(safeStringField(sm["oembed"], "provider_name"));
                const std::string thumb = normalizeUrlEscapes(safeStringField(sm["oembed"], "thumbnail_url"));
                if (provider.find("redgifs") != std::string::npos && !thumb.empty()) {
                    const std::string slug = extractRedgifsSlug(rawUrl);
                    if (!slug.empty()) {
                        post.directVideoUrls.push_back("https://www.redgifs.com/watch/" + slug);
                    }
                }
            }
        }

        if (obj.contains("preview") && obj["preview"].is_object()) {
            const json& preview = obj["preview"];
            if (preview.contains("reddit_video_preview") &&
                preview["reddit_video_preview"].is_object()) {
                const json& rvp = preview["reddit_video_preview"];
                if (post.dashUrl.empty()) {
                    post.dashUrl = normalizeUrlEscapes(safeStringField(rvp, "dash_url"));
                }
                if (post.fallbackUrl.empty()) {
                    post.fallbackUrl = normalizeUrlEscapes(safeStringField(rvp, "fallback_url"));
                }
            }
            if (preview.contains("images") && preview["images"].is_array()) {
                for (const auto& img : preview["images"]) {
                    if (!img.is_object() || !img.contains("source") || !img["source"].is_object()) {
                        continue;
                    }
                    const std::string srcUrl =
                        normalizeUrlEscapes(safeStringField(img["source"], "url"));
                    if (!srcUrl.empty() && hasMediaExtension(srcUrl)) {
                        const bool isDirect = isDirectIRedditUrl(srcUrl);
                        appendMediaDeduplicated(
                            post.imageUrls, imageIndexByFilename, srcUrl, isDirect);
                    }
                }
            }
        }

        if (obj.contains("gallery_data") && obj["gallery_data"].is_object() &&
            obj.contains("media_metadata") && obj["media_metadata"].is_object()) {
            const json& gData = obj["gallery_data"];
            const json& meta = obj["media_metadata"];
            if (gData.contains("items") && gData["items"].is_array()) {
                for (const auto& item : gData["items"]) {
                    if (!item.is_object()) {
                        continue;
                    }
                    const std::string mediaId = safeStringField(item, "media_id");
                    if (mediaId.empty() || !meta.contains(mediaId) || !meta[mediaId].is_object()) {
                        continue;
                    }
                    const json& entry = meta[mediaId];
                    std::string ext = "jpg";
                    const std::string mime = toLowerAsciiCopy(safeStringField(entry, "m"));
                    if (mime.find("png") != std::string::npos) {
                        ext = "png";
                    } else if (mime.find("gif") != std::string::npos) {
                        ext = "gif";
                    } else if (mime.find("webp") != std::string::npos) {
                        ext = "webp";
                    }

                    std::string chosenUrl;
                    if (entry.contains("s") && entry["s"].is_object()) {
                        chosenUrl = normalizeUrlEscapes(safeStringField(entry["s"], "u"));
                        if (chosenUrl.empty()) {
                            chosenUrl = normalizeUrlEscapes(safeStringField(entry["s"], "gif"));
                        }
                    }
                    if (chosenUrl.empty()) {
                        chosenUrl = "https://i.redd.it/" + mediaId + "." + ext;
                    }
                    appendMediaDeduplicated(
                        post.galleryUrls, galleryIndexByFilename, chosenUrl, isDirectIRedditUrl(chosenUrl));
                }
            }
        }
    };

    extractMediaFromObj(postJson);

    if (postJson.contains("crosspost_parent_list") && postJson["crosspost_parent_list"].is_array()) {
        for (const auto& parent : postJson["crosspost_parent_list"]) {
            if (parent.is_object()) {
                extractMediaFromObj(parent);
                populateTags(post, &parent);
            }
        }
    }

    if (!post.dashUrl.empty()) {
        post.videoManifestUrls.push_back(post.dashUrl);
    }

    const bool hasAnyMedia = !post.imageUrls.empty() || !post.galleryUrls.empty() ||
                             !post.videoManifestUrls.empty() || !post.directVideoUrls.empty() ||
                             !post.dashUrl.empty() || !post.fallbackUrl.empty();
    if (!hasAnyMedia) {
        return;
    }

    (void)emitPost(std::move(post));
}

bool CdpScraper::emitPost(RedditPost post) {
    if (maxPosts_ > 0 && emittedCount_.load(std::memory_order_acquire) >= maxPosts_) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (!seenPostIds_.insert(post.id).second) {
            return false;
        }
    }

    if (!force_ && storage_ != nullptr && storage_->contains(post.id)) {
        spdlog::debug("[cdp] skip already downloaded post={}", post.id);
        return false;
    }

    PostCallback cbCopy;
    ThreadSafeQueue<RedditPost>* queueCopy = nullptr;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        cbCopy = postCallback_;
        queueCopy = outputQueue_;
    }

    if (queueCopy != nullptr) {
        queueCopy->push(post);
    }
    if (cbCopy) {
        cbCopy(std::move(post));
    }

    emittedCount_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

std::vector<std::string> CdpScraper::buildSortModes() const {
    if (!allSorts_) {
        return {"hot"};
    }
    return {"hot", "new", "top", "rising"};
}

std::optional<std::string> CdpScraper::fetchPageViaContext(
    std::string_view sortMode,
    std::string_view afterToken,
    std::stop_token stopToken) {
    if (stopToken.stop_requested()) {
        return std::nullopt;
    }

    const std::string expr =
        "(async () => {"
        "  const sort = " + jsonEscapeString(sortMode) + ";"
        "  const after = " + jsonEscapeString(afterToken) + ";"
        "  const m = window.location.pathname.match(/\\/r\\/([^\\/]+)/);"
        "  const base = m ? `/r/${m[1]}/${sort}.json` : `/${sort}.json`;"
        "  const params = new URLSearchParams({ raw_json: '1', limit: '100' });"
        "  if (after) params.set('after', after);"
        "  const resp = await fetch(`${base}?${params.toString()}`, { credentials: 'include' });"
        "  if (!resp.ok) return JSON.stringify({ error: resp.status });"
        "  return await resp.text();"
        "})()";

    const std::string paramsJson =
        "{\"expression\":" + jsonEscapeString(expr) +
        ",\"awaitPromise\":true,\"returnByValue\":true}";

    const std::string rawResult = sendCdpCommand("Runtime.evaluate", paramsJson, stopToken);
    if (rawResult.empty()) {
        return std::nullopt;
    }

    try {
        const json res = json::parse(rawResult);
        if (!res.contains("result") || !res["result"].is_object()) {
            return std::nullopt;
        }
        const json& rObj = res["result"];
        if (!rObj.contains("value") || !rObj["value"].is_string()) {
            return std::nullopt;
        }
        const std::string body = rObj["value"].get<std::string>();
        const json check = json::parse(body);
        if (check.is_object() && check.contains("error")) {
            spdlog::warn("[cdp] fetch error sort={} err={}", sortMode, check["error"].dump());
            return std::nullopt;
        }
        return body;
    } catch (const std::exception& ex) {
        spdlog::warn("[cdp] Runtime.evaluate parse error sort={} err={}", sortMode, ex.what());
        return std::nullopt;
    }
}

std::size_t CdpScraper::run(std::stop_token stopToken) {
    const std::vector<std::string> sorts = buildSortModes();

    for (const std::string& sortMode : sorts) {
        if (stopToken.stop_requested()) {
            break;
        }
        if (maxPosts_ > 0 && emittedCount_.load(std::memory_order_acquire) >= maxPosts_) {
            break;
        }

        std::string afterToken;
        for (std::size_t page = 0; page < 25; ++page) {
            if (stopToken.stop_requested()) {
                break;
            }
            if (maxPosts_ > 0 && emittedCount_.load(std::memory_order_acquire) >= maxPosts_) {
                break;
            }

            const std::optional<std::string> body =
                fetchPageViaContext(sortMode, afterToken, stopToken);
            if (!body.has_value() || body->empty()) {
                break;
            }

            processJsonPayload(*body, stopToken);

            std::string nextAfter;
            try {
                const json root = json::parse(*body);
                if (root.is_object() && root.contains("data") && root["data"].is_object()) {
                    nextAfter = safeStringField(root["data"], "after");
                }
            } catch (const std::exception&) {
                break;
            }

            if (nextAfter.empty() || nextAfter == afterToken) {
                break;
            }
            afterToken = std::move(nextAfter);

            if (!sleepInterruptible(scrollInterval_, stopToken)) {
                break;
            }
        }
    }

    return emittedCount_.load(std::memory_order_acquire);
}

std::size_t CdpScraper::emittedCount() const noexcept {
    return emittedCount_.load(std::memory_order_acquire);
}

void CdpScraper::addTagUnique(std::vector<std::string>& tags, std::string_view rawTag) {
    const std::string normalized = normalizeWhitespace(decodeHtmlEntities(rawTag));
    if (normalized.empty()) {
        return;
    }
    const std::string lowerCandidate = toLowerAsciiCopy(normalized);
    for (const std::string& existing : tags) {
        if (toLowerAsciiCopy(existing) == lowerCandidate) {
            return;
        }
    }
    tags.push_back(normalized);
}

void CdpScraper::populateTags(RedditPost& post, const void* postJsonPtr) {
    if (postJsonPtr == nullptr) {
        return;
    }
    const auto& postJson = *static_cast<const json*>(postJsonPtr);
    if (!postJson.is_object()) {
        return;
    }

    addTagUnique(post.tags, "reddit");
    if (!post.subreddit.empty()) {
        addTagUnique(post.tags, post.subreddit);
    }

    addTagUnique(post.tags, safeStringField(postJson, "link_flair_text"));
    addTagUnique(post.tags, safeStringField(postJson, "author_flair_text"));
    addTagUnique(post.tags, safeStringField(postJson, "flair_text"));

    if (safeBoolField(postJson, "over_18") || safeBoolField(postJson, "nsfw")) {
        addTagUnique(post.tags, "nsfw");
    }
}

void CdpScraper::appendMediaDeduplicated(
    std::vector<std::string>& target,
    std::unordered_map<std::string, std::size_t>& indexByFilename,
    std::string url,
    bool preferOriginal) {
    if (url.empty()) {
        return;
    }
    const std::string key = extractFilenameKey(url);
    if (key.empty()) {
        if (std::find(target.begin(), target.end(), url) == target.end()) {
            target.push_back(std::move(url));
        }
        return;
    }

    auto it = indexByFilename.find(key);
    if (it == indexByFilename.end()) {
        indexByFilename.emplace(key, target.size());
        target.push_back(std::move(url));
        return;
    }

    const std::size_t existingIdx = it->second;
    if (preferOriginal && !isDirectIRedditUrl(target[existingIdx])) {
        target[existingIdx] = std::move(url);
    }
}

std::string CdpScraper::decodeHtmlEntities(std::string_view input) {
    std::string out;
    out.reserve(input.size());

    for (std::size_t i = 0; i < input.size(); ++i) {
        if (input[i] != '&') {
            out.push_back(input[i]);
            continue;
        }
        const std::size_t semi = input.find(';', i + 1);
        if (semi == std::string_view::npos || semi - i > 12) {
            out.push_back(input[i]);
            continue;
        }
        const std::string_view ent = input.substr(i + 1, semi - i - 1);
        if (ent == "amp") {
            out.push_back('&');
        } else if (ent == "lt") {
            out.push_back('<');
        } else if (ent == "gt") {
            out.push_back('>');
        } else if (ent == "quot") {
            out.push_back('"');
        } else if (ent == "apos" || ent == "#39") {
            out.push_back('\'');
        } else if (ent == "nbsp") {
            out.push_back(' ');
        } else if (!ent.empty() && ent.front() == '#') {
            unsigned long code = 0;
            try {
                if (ent.size() > 2 && (ent[1] == 'x' || ent[1] == 'X')) {
                    code = std::stoul(std::string(ent.substr(2)), nullptr, 16);
                } else {
                    code = std::stoul(std::string(ent.substr(1)), nullptr, 10);
                }
            } catch (const std::exception&) {
                code = 0;
            }
            if (code > 0 && code <= 0x7F) {
                out.push_back(static_cast<char>(code));
            } else {
                out.append(input.substr(i, semi - i + 1));
            }
        } else {
            out.append(input.substr(i, semi - i + 1));
        }
        i = semi;
    }

    return out;
}

std::string CdpScraper::normalizeWhitespace(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    bool prevSpace = false;

    for (char ch : input) {
        if (ch == '\r' || ch == '\n' || ch == '\t' || ch == ';' || ch == ' ') {
            if (!prevSpace && !out.empty()) {
                out.push_back(' ');
                prevSpace = true;
            }
        } else {
            out.push_back(ch);
            prevSpace = false;
        }
    }

    return trimAscii(out);
}

std::string CdpScraper::extractFilenameKey(std::string_view url) {
    const std::string clean = stripQueryAndFragment(url);
    const std::size_t slash = clean.find_last_of('/');
    if (slash == std::string::npos || slash + 1 >= clean.size()) {
        return {};
    }
    return toLowerAsciiCopy(clean.substr(slash + 1));
}

bool CdpScraper::isDirectIRedditUrl(std::string_view url) {
    const std::string lower = toLowerAsciiCopy(url);
    return lower.find("://i.redd.it/") != std::string::npos;
}

bool CdpScraper::sleepInterruptible(
    std::chrono::milliseconds duration,
    std::stop_token stopToken) {
    const auto step = std::chrono::milliseconds(50);
    auto remaining = duration;
    while (remaining.count() > 0) {
        if (stopToken.stop_requested()) {
            return false;
        }
        const auto chunk = remaining < step ? remaining : step;
        std::this_thread::sleep_for(chunk);
        remaining -= chunk;
    }
    return !stopToken.stop_requested();
}

} // namespace reddit
