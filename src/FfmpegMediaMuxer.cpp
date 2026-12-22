#include "FfmpegMediaMuxer.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <spawn.h>
#include <spdlog/spdlog.h>
#include <sys/wait.h>
#include <system_error>
#include <unistd.h>
#include <vector>

extern char** environ;

namespace reddit {

namespace {

std::string readFdAll(int fd) {
    std::string output;
    std::array<char, 4096> buf{};
    while (true) {
        const ssize_t n = ::read(fd, buf.data(), buf.size());
        if (n > 0) {
            output.append(buf.data(), static_cast<std::size_t>(n));
        } else if (n == 0) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
    return output;
}

void removeFileQuietly(const std::filesystem::path& path, std::string_view context) {
    std::error_code ec;
    if (std::filesystem::exists(path, ec)) {
        std::filesystem::remove(path, ec);
        if (ec) {
            spdlog::warn("[muxer] failed to remove {} path={} err={}", context, path.string(), ec.message());
        }
    }
}

} // namespace

FfmpegMediaMuxer::FfmpegMediaMuxer(std::string ffmpegBinary)
    : ffmpegBinary_(std::move(ffmpegBinary)) {}

bool FfmpegMediaMuxer::muxVideoAndAudio(
    const std::filesystem::path& videoPath,
    const std::filesystem::path& audioPath,
    const std::filesystem::path& outputPath,
    std::stop_token stopToken) {
    if (stopToken.stop_requested()) {
        spdlog::info("[muxer] cancelled before start output={}", outputPath.string());
        return false;
    }

    std::error_code ec;
    if (!std::filesystem::exists(videoPath, ec) || ec) {
        spdlog::error("[muxer] video input missing path={}", videoPath.string());
        return false;
    }

    const bool hasAudio = !audioPath.empty() && std::filesystem::exists(audioPath, ec) && !ec;

    const auto parentDir = outputPath.parent_path();
    if (!parentDir.empty()) {
        std::filesystem::create_directories(parentDir, ec);
        if (ec) {
            spdlog::error("[muxer] failed to create output dir={} err={}", parentDir.string(), ec.message());
            return false;
        }
    }

    const std::string ext = outputPath.has_extension() ? outputPath.extension().string() : ".mp4";
    const std::filesystem::path tempOutput =
        outputPath.string() + ".part." + std::to_string(::getpid()) + ext;
    removeFileQuietly(tempOutput, "stale temp file");

    int stderrPipe[2]{-1, -1};
    if (::pipe(stderrPipe) != 0) {
        spdlog::error("[muxer] pipe() failed err={}", std::strerror(errno));
        return false;
    }

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);

    int devNull = ::open("/dev/null", O_RDONLY);
    if (devNull >= 0) {
        posix_spawn_file_actions_adddup2(&actions, devNull, STDIN_FILENO);
        posix_spawn_file_actions_addclose(&actions, devNull);
    }
    posix_spawn_file_actions_addclose(&actions, stderrPipe[0]);
    posix_spawn_file_actions_adddup2(&actions, stderrPipe[1], STDERR_FILENO);
    posix_spawn_file_actions_adddup2(&actions, stderrPipe[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&actions, stderrPipe[1]);

    const std::string videoStr = videoPath.string();
    const std::string audioStr = audioPath.string();
    const std::string tempStr = tempOutput.string();

    std::vector<std::string> argsStorage;
    argsStorage.reserve(hasAudio ? 16 : 12);
    argsStorage.push_back(ffmpegBinary_);
    argsStorage.push_back("-y");
    argsStorage.push_back("-loglevel");
    argsStorage.push_back("error");
    argsStorage.push_back("-i");
    argsStorage.push_back(videoStr);
    if (hasAudio) {
        argsStorage.push_back("-i");
        argsStorage.push_back(audioStr);
        argsStorage.push_back("-map");
        argsStorage.push_back("0:v:0");
        argsStorage.push_back("-map");
        argsStorage.push_back("1:a:0");
    }
    argsStorage.push_back("-c");
    argsStorage.push_back("copy");
    argsStorage.push_back("-movflags");
    argsStorage.push_back("+faststart");
    argsStorage.push_back(tempStr);

    std::vector<char*> argv;
    argv.reserve(argsStorage.size() + 1);
    for (auto& s : argsStorage) {
        argv.push_back(s.data());
    }
    argv.push_back(nullptr);

    pid_t pid = -1;
    const int spawnRc = ::posix_spawnp(&pid, ffmpegBinary_.c_str(), &actions, nullptr, argv.data(), environ);

    posix_spawn_file_actions_destroy(&actions);
    ::close(stderrPipe[1]);
    if (devNull >= 0) {
        ::close(devNull);
    }

    if (spawnRc != 0) {
        ::close(stderrPipe[0]);
        spdlog::error(
            "[muxer] posix_spawnp failed binary={} output={} err={}",
            ffmpegBinary_,
            outputPath.string(),
            std::strerror(spawnRc));
        removeFileQuietly(tempOutput, "temp output after spawn error");
        return false;
    }

    std::atomic<bool> stopRequestedByCallback{false};
    std::stop_callback stopCb(stopToken, [&]() {
        stopRequestedByCallback.store(true, std::memory_order_release);
        if (pid > 0) {
            ::kill(pid, SIGTERM);
        }
    });

    if (stopToken.stop_requested()) {
        stopRequestedByCallback.store(true, std::memory_order_release);
        ::kill(pid, SIGTERM);
    }

    std::string ffmpegOutput = readFdAll(stderrPipe[0]);
    ::close(stderrPipe[0]);

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            spdlog::error("[muxer] waitpid failed pid={} err={}", pid, std::strerror(errno));
            removeFileQuietly(tempOutput, "temp output after waitpid error");
            return false;
        }
    }

    const bool cancelled = stopToken.stop_requested() || stopRequestedByCallback.load(std::memory_order_acquire);
    if (cancelled) {
        spdlog::warn("[muxer] cancelled during ffmpeg pid={} output={}", pid, outputPath.string());
        removeFileQuietly(tempOutput, "incomplete temp output on cancel");
        removeFileQuietly(outputPath, "partial output on cancel");
        return false;
    }

    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        const int exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        const int termSig = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
        spdlog::error(
            "[muxer] ffmpeg failed pid={} exit={} sig={} output={} stderr={}",
            pid,
            exitCode,
            termSig,
            outputPath.string(),
            ffmpegOutput);
        removeFileQuietly(tempOutput, "incomplete temp output on ffmpeg error");
        removeFileQuietly(outputPath, "partial output on ffmpeg error");
        return false;
    }

    std::filesystem::rename(tempOutput, outputPath, ec);
    if (ec) {
        spdlog::error(
            "[muxer] rename failed temp={} output={} err={}",
            tempOutput.string(),
            outputPath.string(),
            ec.message());
        removeFileQuietly(tempOutput, "temp output after rename error");
        return false;
    }

    return true;
}

} // namespace reddit
