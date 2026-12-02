#include "RemoteToml.h"
#include "dllmain.h"
#include "OSTPlatform/include/Encoding.h"
#include "OSTPlatform/include/Http.h"
#include "Utils/Config/Config.h"
#include "Utils/Logging/Log.h"
#include "Utils/SteamMetadata/SteamDiagnostics.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <vector>
#include <toml++/toml.hpp>

namespace RemoteToml {

namespace {
    // Upstream pattern repositories:
    // 1. mmxlyo/steam-monitor: full signature coverage (including GetRedirectedAppId & RemoteStorage_ResolvePath)
    // 2. huanyuejue/steam-monitor: upstream fork covering newest stable+beta builds
    // 3. madoiscool/steam-monitor: automated mirror fallback
    // 4. hazre/steam-monitor: original OpenSteamTool pattern branch
    constexpr const char* kMmxlyoJsdelivrTemplate =
        "https://cdn.jsdelivr.net/gh/mmxlyo/steam-monitor@{channel}/{component}/{sha256}.toml";
    constexpr const char* kMmxlyoGithubTemplate =
        "https://raw.githubusercontent.com/mmxlyo/steam-monitor/"
        "{channel}/{component}/{sha256}.toml";
    constexpr const char* kMmxlyoGhProxyTemplate =
        "https://gh-proxy.com/https://raw.githubusercontent.com/mmxlyo/steam-monitor/"
        "{channel}/{component}/{sha256}.toml";

    constexpr const char* kHuanyuejueJsdelivrTemplate =
        "https://cdn.jsdelivr.net/gh/huanyuejue/steam-monitor@main/{channel}/{component}/{sha256}.toml";
    constexpr const char* kHuanyuejueGithubTemplate =
        "https://raw.githubusercontent.com/huanyuejue/steam-monitor/"
        "main/{channel}/{component}/{sha256}.toml";
    constexpr const char* kHuanyuejueGhProxyTemplate =
        "https://gh-proxy.com/https://raw.githubusercontent.com/huanyuejue/steam-monitor/"
        "main/{channel}/{component}/{sha256}.toml";

    constexpr const char* kMadoiscoolJsdelivrTemplate =
        "https://cdn.jsdelivr.net/gh/madoiscool/steam-monitor@{channel}/{component}/{sha256}.toml";
    constexpr const char* kMadoiscoolGithubTemplate =
        "https://raw.githubusercontent.com/madoiscool/steam-monitor/"
        "{channel}/{component}/{sha256}.toml";
    constexpr const char* kMadoiscoolGhProxyTemplate =
        "https://gh-proxy.com/https://raw.githubusercontent.com/madoiscool/steam-monitor/"
        "{channel}/{component}/{sha256}.toml";

    constexpr const char* kHazreJsdelivrTemplate =
        "https://cdn.jsdelivr.net/gh/hazre/steam-monitor@main/{channel}/{component}/{sha256}.toml";
    constexpr const char* kHazreGithubTemplate =
        "https://raw.githubusercontent.com/hazre/steam-monitor/"
        "main/{channel}/{component}/{sha256}.toml";
    constexpr const char* kHazreGhProxyTemplate =
        "https://gh-proxy.com/https://raw.githubusercontent.com/hazre/steam-monitor/"
        "main/{channel}/{component}/{sha256}.toml";

    static bool HasPlaceholder(std::string_view text, std::string_view placeholder)
    {
        return text.find(placeholder) != std::string_view::npos;
    }

    static bool IsValidTemplate(std::string_view urlTemplate)
    {
        return HasPlaceholder(urlTemplate, "{channel}") &&
               HasPlaceholder(urlTemplate, "{component}") &&
               HasPlaceholder(urlTemplate, "{sha256}");
    }

    static void ReplaceAll(std::string& text,
                           std::string_view from,
                           std::string_view to)
    {
        size_t pos = 0;
        while ((pos = text.find(from, pos)) != std::string::npos) {
            text.replace(pos, from.size(), to);
            pos += to.size();
        }
    }

    static std::string ExpandTemplate(std::string urlTemplate,
                                      const Request& request,
                                      std::string_view sha256)
    {
        ReplaceAll(urlTemplate, "{channel}", request.channel);
        ReplaceAll(urlTemplate, "{component}", request.component);
        ReplaceAll(urlTemplate, "{sha256}", sha256);
        return urlTemplate;
    }

    static std::vector<std::string> BuildUrlTemplates()
    {
        std::vector<std::string> templates;

        const std::string customTemplate = Config::GetRemoteUrlTemplate();
        if (!customTemplate.empty()) {
            if (IsValidTemplate(customTemplate)) {
                templates.push_back(customTemplate);
            } else {
                LOG_WARN("RemoteToml: remote.url_template must contain "
                         "{channel}, {component}, and {sha256}; skipping invalid custom template");
            }
        }

        const std::string order = Config::GetRemoteOrder();
        if (order == "github-first") {
            // mmxlyo primary
            templates.push_back(kMmxlyoGithubTemplate);
            templates.push_back(kMmxlyoJsdelivrTemplate);
            templates.push_back(kMmxlyoGhProxyTemplate);
            // huanyuejue primary fork
            templates.push_back(kHuanyuejueGithubTemplate);
            templates.push_back(kHuanyuejueJsdelivrTemplate);
            templates.push_back(kHuanyuejueGhProxyTemplate);
            // madoiscool fallback
            templates.push_back(kMadoiscoolGithubTemplate);
            templates.push_back(kMadoiscoolJsdelivrTemplate);
            templates.push_back(kMadoiscoolGhProxyTemplate);
            // hazre fallback
            templates.push_back(kHazreGithubTemplate);
            templates.push_back(kHazreJsdelivrTemplate);
            templates.push_back(kHazreGhProxyTemplate);
        } else if (order == "gh-proxy-first") {
            // mmxlyo primary
            templates.push_back(kMmxlyoGhProxyTemplate);
            templates.push_back(kMmxlyoJsdelivrTemplate);
            templates.push_back(kMmxlyoGithubTemplate);
            // huanyuejue primary fork
            templates.push_back(kHuanyuejueGhProxyTemplate);
            templates.push_back(kHuanyuejueJsdelivrTemplate);
            templates.push_back(kHuanyuejueGithubTemplate);
            // madoiscool fallback
            templates.push_back(kMadoiscoolGhProxyTemplate);
            templates.push_back(kMadoiscoolJsdelivrTemplate);
            templates.push_back(kMadoiscoolGithubTemplate);
            // hazre fallback
            templates.push_back(kHazreGhProxyTemplate);
            templates.push_back(kHazreJsdelivrTemplate);
            templates.push_back(kHazreGithubTemplate);
        } else {
            // jsdelivr-first (default: fastest global CDN edge distribution)
            // mmxlyo primary
            templates.push_back(kMmxlyoJsdelivrTemplate);
            templates.push_back(kMmxlyoGithubTemplate);
            templates.push_back(kMmxlyoGhProxyTemplate);
            // huanyuejue primary fork
            templates.push_back(kHuanyuejueJsdelivrTemplate);
            templates.push_back(kHuanyuejueGithubTemplate);
            templates.push_back(kHuanyuejueGhProxyTemplate);
            // madoiscool fallback
            templates.push_back(kMadoiscoolJsdelivrTemplate);
            templates.push_back(kMadoiscoolGithubTemplate);
            templates.push_back(kMadoiscoolGhProxyTemplate);
            // hazre fallback
            templates.push_back(kHazreJsdelivrTemplate);
            templates.push_back(kHazreGithubTemplate);
            templates.push_back(kHazreGhProxyTemplate);
        }

        return templates;
    }

    static bool ValidateTomlContent(std::string_view body, std::string* outError = nullptr)
    {
        try {
            const auto tbl = toml::parse(body);
            return !tbl.empty();
        } catch (const toml::parse_error& e) {
            if (outError) *outError = e.description();
            return false;
        }
    }

    // Hard-bounded WinHTTP request wrapper so stalled TCP/TLS connections cannot
    // block the InitThread startup sequence indefinitely.
    static OSTPlatform::Http::Result ExecuteWithDeadline(const char* url, uint32_t budgetMs)
    {
        struct State {
            std::mutex mutex;
            std::condition_variable cv;
            bool done = false;
            OSTPlatform::Http::Result result;
        };

        auto state = std::make_shared<State>();
        const std::string urlCopy = url ? url : "";

        std::thread worker([state, urlCopy] {
            auto r = OSTPlatform::Http::Execute(L"GET", urlCopy.c_str(), nullptr, 0, nullptr);
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                state->result = std::move(r);
                state->done = true;
            }
            state->cv.notify_all();
        });

        {
            std::unique_lock<std::mutex> lock(state->mutex);
            if (state->cv.wait_for(lock, std::chrono::milliseconds(budgetMs),
                                   [&] { return state->done; })) {
                lock.unlock();
                worker.join();
                return state->result;
            }
        }

        LOG_WARN("RemoteToml: request exceeded {}ms deadline, abandoning URL {}", budgetMs, urlCopy);
        worker.detach();
        return OSTPlatform::Http::Result{};
    }

    // Out-of-process fallback using Windows built-in System32\curl.exe (Win10 1803+)
    // for environments where WinHTTP TLS/connection setup stalls.
    static bool FetchWithCurl(const std::string& url,
                              const std::filesystem::path& outPath,
                              std::string& body)
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        fs::remove(outPath, ec);

        struct Cleanup {
            std::filesystem::path path;
            ~Cleanup() {
                std::error_code cleanupEc;
                std::filesystem::remove(path, cleanupEc);
            }
        } cleanup{outPath};

        wchar_t sysDir[MAX_PATH] = {};
        const UINT sysLen = GetSystemDirectoryW(sysDir, MAX_PATH);
        if (sysLen == 0 || sysLen >= MAX_PATH) {
            LOG_WARN("RemoteToml: GetSystemDirectoryW failed (error={})", GetLastError());
            return false;
        }
        std::wstring curlExe(sysDir, sysLen);
        curlExe += L"\\curl.exe";
        if (GetFileAttributesW(curlExe.c_str()) == INVALID_FILE_ATTRIBUTES) {
            LOG_WARN("RemoteToml: curl.exe not present in system directory, fallback unavailable");
            return false;
        }

        std::wstring cmd = L"\"" + curlExe + L"\" -sS -L --max-time 10 -o \"";
        cmd += outPath.wstring();
        cmd += L"\" \"";
        cmd += OSTPlatform::Encoding::Utf8ToWide(url);
        cmd += L"\"";

        std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
        cmdBuf.push_back(L'\0');

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, FALSE,
                            CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            LOG_WARN("RemoteToml: curl fallback failed to start (error={})", GetLastError());
            return false;
        }

        if (WaitForSingleObject(pi.hProcess, 12000) != WAIT_OBJECT_0) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 2000);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            LOG_WARN("RemoteToml: curl fallback timed out {}", url);
            return false;
        }

        DWORD exitCode = 1;
        GetExitCodeProcess(pi.hProcess, &exitCode);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);

        if (exitCode != 0) {
            LOG_WARN("RemoteToml: curl fallback exited {} ({})", exitCode, url);
            return false;
        }

        {
            std::ifstream ifs(outPath, std::ios::binary);
            if (ifs) {
                body.assign((std::istreambuf_iterator<char>(ifs)),
                            std::istreambuf_iterator<char>());
            }
        }
        fs::remove(outPath, ec);
        if (body.empty()) {
            LOG_WARN("RemoteToml: curl fallback produced empty body ({})", url);
            return false;
        }
        return true;
    }

    std::filesystem::path GetCacheFilePath(const Request& request, const std::string& sha256)
    {
        using OSTPlatform::Encoding::PathFromUtf8;
        namespace fs = std::filesystem;
        fs::path steamRoot = PathFromUtf8(request.dllPath).parent_path();
        fs::path baseDir = PathFromUtf8(GetStorageDirectory());
        if (baseDir.empty()) {
            baseDir = steamRoot;
        }
        return baseDir / "steamdaddy" / request.channel / request.component / (sha256 + ".toml");
    }
} // namespace

Result Fetch(const Request& request)
{
    namespace fs = std::filesystem;
    using OSTPlatform::Encoding::PathFromUtf8;
    Result out;

    // 1. Compute SHA-256 of DLL on disk
    const auto hashStart = std::chrono::steady_clock::now();
    out.sha256 = SteamDiagnostics::Sha256Of(request.dllPath);
    const auto hashMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - hashStart).count();

    if (out.sha256.empty()) {
        LOG_WARN("RemoteToml({}/{}): Sha256Of failed for {} ({} ms)",
                 request.channel, request.component, request.dllPath, hashMs);
        return out;
    }
    LOG_INFO("RemoteToml({}/{}): sha256 = {} ({} ms)",
             request.channel, request.component, out.sha256, hashMs);

    // 2. Resolve cache path & ensure cache directory exists
    fs::path cachePath = GetCacheFilePath(request, out.sha256);
    fs::path cacheDir = cachePath.parent_path();
    std::error_code ec;
    fs::create_directories(cacheDir, ec);

    // Check local storage directory first, then fallback to steam install dir if in portable mode
    fs::path localPath = cachePath;
    bool found = fs::exists(localPath, ec) && !ec;
    if (!found && IsPortableMode()) {
        fs::path steamRoot = PathFromUtf8(request.dllPath).parent_path();
        fs::path steamCachePath = steamRoot / "steamdaddy" / request.channel / request.component / (out.sha256 + ".toml");
        if (fs::exists(steamCachePath, ec) && !ec) {
            localPath = steamCachePath;
            found = true;
        }
    }

    if (found) {
        ec.clear();
        const auto sz = fs::file_size(localPath, ec);
        if (!ec && sz > 0) {
            std::ifstream ifs(localPath, std::ios::binary);
            if (ifs) {
                std::string buf((std::istreambuf_iterator<char>(ifs)),
                                 std::istreambuf_iterator<char>());
                if (!buf.empty()) {
                    LOG_INFO("RemoteToml({}/{}): loaded from cache {}",
                             request.channel, request.component, localPath.string());
                    out.body = std::move(buf);
                    out.ok = true;
                    out.fromCache = true;
                    return out;
                }
            }
            LOG_WARN("RemoteToml({}/{}): cache file exists but empty: {}",
                     request.channel, request.component, localPath.string());
        }
    }

    // 3. Cache miss: poll mirrors in order (capped at 30s total to avoid
    //    blocking InitThread for minutes on restricted/slow networks).
    constexpr auto kMirrorCrawlTimeout = std::chrono::seconds{30};
    const auto crawlStart = std::chrono::steady_clock::now();

    const std::vector<std::string> urlTemplates = BuildUrlTemplates();
    OSTPlatform::Http::Result http;
    std::string lastUrl;
    size_t notFoundCount = 0;
    bool gotValidToml = false;

    for (size_t i = 0; i < urlTemplates.size(); ++i) {
        if (std::chrono::steady_clock::now() - crawlStart > kMirrorCrawlTimeout) {
            LOG_WARN("RemoteToml({}/{}): mirror crawl exceeded {}s budget, stopping at mirror {}/{}",
                     request.channel, request.component,
                     static_cast<int>(kMirrorCrawlTimeout.count()), i, urlTemplates.size());
            break;
        }

        lastUrl = ExpandTemplate(urlTemplates[i], request, out.sha256);
        LOG_INFO("RemoteToml({}/{}): downloading {}",
                 request.channel, request.component, lastUrl);

        constexpr uint32_t kRequestBudgetMs = 5000;
        http = ExecuteWithDeadline(lastUrl.c_str(), kRequestBudgetMs);

        if (http.ok && http.status == 200 && !http.body.empty()) {
            std::string tomlErr;
            if (ValidateTomlContent(http.body, &tomlErr)) {
                gotValidToml = true;
                break;
            }
            LOG_WARN("RemoteToml({}/{}): mirror returned invalid TOML: {} ({})",
                     request.channel, request.component, lastUrl, tomlErr);
        }

        if (!(http.ok && http.status == 404)) {
            fs::path tmpOut = cachePath;
            tmpOut += ".curl";
            std::string curlBody;
            LOG_INFO("RemoteToml({}/{}): trying curl fallback {}",
                     request.channel, request.component, lastUrl);
            if (FetchWithCurl(lastUrl, tmpOut, curlBody)) {
                std::string tomlErr;
                if (ValidateTomlContent(curlBody, &tomlErr)) {
                    http.body = std::move(curlBody);
                    http.status = 200;
                    http.ok = true;
                    gotValidToml = true;
                    break;
                }
                LOG_WARN("RemoteToml({}/{}): curl fallback returned invalid TOML: {} ({})",
                         request.channel, request.component, lastUrl, tomlErr);
            }
        }

        const bool hasNext = (i + 1 < urlTemplates.size());
        if (http.ok && http.status == 404) {
            ++notFoundCount;
            LOG_WARN("RemoteToml({}/{}): mirror 404: {}{}",
                     request.channel, request.component, lastUrl,
                     hasNext ? ", trying next mirror" : "");
        } else if (hasNext) {
            LOG_WARN("RemoteToml({}/{}): mirror failed (ok={} HTTP={}), falling back",
                     request.channel, request.component, http.ok, http.status);
        }
    }

    // 4. Remote OK -> write cache atomically via .tmp, return body
    if (gotValidToml && http.ok && http.status == 200 && !http.body.empty()) {
        fs::path tmpPath = cachePath;
        tmpPath += ".tmp";
        std::error_code writeEc;
        {
            std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
            if (ofs) {
                ofs.write(http.body.data(), static_cast<std::streamsize>(http.body.size()));
                ofs.close();
            }
            if (!ofs) writeEc = std::make_error_code(std::errc::io_error);
        }
        if (!writeEc) {
            fs::remove(cachePath, writeEc);
            if (!writeEc) fs::rename(tmpPath, cachePath, writeEc);
        }
        if (writeEc) {
            LOG_WARN("RemoteToml({}/{}): could not write cache {} ({})",
                     request.channel, request.component, cachePath.string(), writeEc.message());
            std::error_code cleanupEc;
            fs::remove(tmpPath, cleanupEc);
        } else {
            LOG_INFO("RemoteToml({}/{}): cached to {}",
                     request.channel, request.component, cachePath.string());
        }
        out.body = std::move(http.body);
        out.ok = true;
        return out;
    }

    // 5. Failure
    out.allNotFound = !urlTemplates.empty() && notFoundCount == urlTemplates.size();
    if (out.allNotFound) {
        LOG_WARN("RemoteToml({}/{}): upstream has not published (all {} mirrors 404, last URL: {})",
                 request.channel, request.component, urlTemplates.size(),
                 lastUrl.empty() ? "<none>" : lastUrl);
    } else {
        LOG_WARN("RemoteToml({}/{}): no source available (last URL: {} HTTP {})",
                 request.channel, request.component,
                 lastUrl.empty() ? "<none>" : lastUrl, http.status);
    }
    return out;
}

bool Invalidate(const Request& request)
{
    namespace fs = std::filesystem;
    using OSTPlatform::Encoding::PathFromUtf8;
    const std::string sha256 = SteamDiagnostics::Sha256Of(request.dllPath);
    if (sha256.empty()) return false;

    fs::path cachePath = GetCacheFilePath(request, sha256);
    std::error_code ec;
    bool removed = fs::remove(cachePath, ec);
    if (IsPortableMode()) {
        fs::path steamRoot = PathFromUtf8(request.dllPath).parent_path();
        fs::path steamCachePath = steamRoot / "steamdaddy" / request.channel / request.component / (sha256 + ".toml");
        std::error_code ec2;
        if (fs::remove(steamCachePath, ec2)) removed = true;
    }
    if (removed) {
        LOG_WARN("RemoteToml({}/{}): removed stale cache {}",
                 request.channel, request.component, cachePath.string());
    }
    return removed;
}

} // namespace RemoteToml
