#include "Hooks_Misc.h"
#include "HookMacros.h"
#include "Utils/HookSupport/VehCommon.h"
#include "Utils/CloudRedirect/CloudRedirectHost.h"
#include "Pipe/Features/DenuvoAuth/DenuvoSync.h"
#include "Utils/Config/LuaConfig.h"
#include "dllmain.h"
#include "OSTPlatform/include/Encoding.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <mutex>
#include <new>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace {
    template <typename T>
    class NoDestructor final {
        alignas(T) std::byte m_storage[sizeof(T)];

    public:
        template <typename... Args>
        explicit NoDestructor(Args&&... args) {
            std::construct_at(reinterpret_cast<T*>(m_storage), std::forward<Args>(args)...);
        }

        ~NoDestructor() = default;

        NoDestructor(const NoDestructor&) = delete;
        NoDestructor& operator=(const NoDestructor&) = delete;
        NoDestructor(NoDestructor&&) = delete;
        NoDestructor& operator=(NoDestructor&&) = delete;

        [[nodiscard]] T* get() noexcept { return std::launder(reinterpret_cast<T*>(m_storage)); }
        [[nodiscard]] const T* get() const noexcept { return std::launder(reinterpret_cast<const T*>(m_storage)); }
        [[nodiscard]] T& operator*() noexcept { return *get(); }
        [[nodiscard]] const T& operator*() const noexcept { return *get(); }
        [[nodiscard]] T* operator->() noexcept { return get(); }
        [[nodiscard]] const T* operator->() const noexcept { return get(); }
    };

    // ── Resolve-only functions ─────────────────────────────────────
    RESOLVE_FUNC(CUtlBufferEnsureCapacity, void*, CUtlBuffer* pCUtlBuffer, uint32 newCapacity);

    // ── VEH-captured functions (one-shot int3) ───────────────────────────────
    // On int3 hit, ctx->Rcx is stored to the named output variable.
    CAPTURE_THIS_FUNC(GetAppIDForCurrentPipe, AppId_t,      g_steamEngine,    void*);
    CAPTURE_THIS_FUNC(GetAppDataFromAppInfo,  int64,        g_pCAppInfoCache, void*, AppId_t, const char*, uint8*, int32);

    // Most recently launched non-companion game AppID (fallback when packed
    // Denuvo executables request tickets before steamclient binds the pipe).
    std::atomic<AppId_t> g_launchedAppId{0};

    // Assumes one game at a time.  Set by SpawnProcess VEH when -onlinefix
    // is detected; cleared when a non-onlinefix game launches.
    std::atomic<AppId_t> g_OnlineFixRealAppId{0};
    // True once the game starts SteamNetworkingSockets P2P (see GetAppID handler).
    std::atomic<bool>    g_NetworkingSocketsActive{false};
    // If true, suppress flipping GetAppID to 480.
    // By default in -onlinefix, we keep real AppID so games can read their saves,
    // access user data, and authenticate properly.
    // Flipped to false only if user explicitly passes -p2pflip.
    std::atomic<bool>    g_SuppressAppIdFlip{true};
    std::mutex           g_GameNameMutex;
    NoDestructor<std::unordered_map<AppId_t, std::string>> g_GameNameCache;

    static bool IsCompanionSpawn(AppId_t appId, const char* pExePath, const char* cmdLine) noexcept {
        constexpr AppId_t kSteamworksCommonRedistAppId = 228980;
        if (appId == 0 || appId == kSteamworksCommonRedistAppId || appId == Hooks_Misc::kOnlineFixAppId) {
            return true;
        }
        auto containsIgnoreCase = [](const char* text, std::string_view needle) noexcept -> bool {
            if (!text || needle.empty()) return false;
            const std::string_view haystack(text);
            return !std::ranges::search(haystack, needle, [](unsigned char a, unsigned char b) noexcept {
                return std::tolower(a) == std::tolower(b);
            }).empty();
        };
        return containsIgnoreCase(pExePath, "GameOverlayUI.exe") ||
               containsIgnoreCase(cmdLine,  "GameOverlayUI.exe") ||
               containsIgnoreCase(pExePath, "steamerrorreporter") ||
               containsIgnoreCase(cmdLine,  "steamerrorreporter");
    }

    // ── SpawnProcess interception ────────────────────────────────────────────
    // CUser_SpawnProcess(pCUser, pExePath, pCommandLine, pWorkingDir,
    //                    pGameID, ...)
    // arg1=pCUser, arg2=pExePath, arg3=pCommandLine, arg4=pWorkingDir
    // arg5=pGameID (CGameID*; low 24 bits = AppId)
    static void OnSpawnProcessHit(OSTPlatform::Trap::Context& ctx, const VehCommon::Int3Site& /*site*/) {
        CGameID* pGameID = VehCommon::GetArg<CGameID*>(ctx, 5);
        if (!pGameID) return;
        AppId_t appId = static_cast<AppId_t>(pGameID->AppID(true));
        const char* pExePath = VehCommon::GetArg<const char*>(ctx, 2);
        const char* cmdLine = VehCommon::GetArg<const char*>(ctx, 3);

        PipeManager::DenuvoAuth::OnSpawnProcess(appId, pExePath, cmdLine);
        LuaConfig::PrewarmStatSteamId(appId);

        if (appId != 0 && !IsCompanionSpawn(appId, pExePath, cmdLine)) {
            g_launchedAppId.store(appId, std::memory_order_release);
        }

        if (cmdLine && PipeManager::DenuvoAuth::HasCmdLineArg(cmdLine, "-onlinefix"))
        {
            // By default, keep real AppID so games can find their save files and authenticate.
            // Only flip GetAppID to 480 if user explicitly passes -p2pflip.
            // If user explicitly passes upstream's -realappid flag, keep real AppID.
            const bool explicitFlip = PipeManager::DenuvoAuth::HasCmdLineArg(cmdLine, "-p2pflip");
            const bool explicitReal = PipeManager::DenuvoAuth::HasCmdLineArg(cmdLine, "-realappid");
            const bool suppress = explicitReal || !explicitFlip;
            g_NetworkingSocketsActive.store(false, std::memory_order_release);
            g_SuppressAppIdFlip.store(suppress, std::memory_order_release);
            g_OnlineFixRealAppId.store(appId, std::memory_order_release);
            pGameID->SetAppID(kOnlineFixAppId);
            CloudRedirectHost::AddApp(appId);
            LOG_MISC_INFO("SpawnProcess: appid {} -> {}, suppressFlip={}, cmd=\"{}\"",
                          appId, kOnlineFixAppId, suppress, cmdLine);
        } else if (!IsCompanionSpawn(appId, pExePath, cmdLine)) {
            Hooks_Misc::ResetOnlineFixState();
        }
    }

    // ── SteamController_OptedInMask ──────────────────────────────────────────
    // Called by CUser_BuildSpawnEnvBlock with pGameID's appid to
    // compute EnableConfiguratorSupport and the SDL_* env vars.
    // With 480 the spawned game inherits Spacewar's Steam Input
    // opt-in and gameoverlayrenderer hijacks the XInput stream.
    HOOK_FUNC(OptedInMask, int64,void* pThis, AppId_t appId)
    {
        const AppId_t realAppId = g_OnlineFixRealAppId.load(std::memory_order_acquire);
        if (appId == kOnlineFixAppId && realAppId != 0) {
            LOG_MISC_INFO("OptedInMask: appid {} -> {}", appId, realAppId);
            appId = realAppId;
        }
        return oOptedInMask(pThis, appId);
    }

    // ── CUser_BuildSpawnEnvBlock ─────────────────────────────────────────────
    // pOverlayCGameID drives SteamOverlayGameId, which the in-game
    // overlay reads for screenshot tags, community URLs, and asset
    // selection.  pCGameID drives SteamGameId / SteamAppId; leave it
    // at 480 so the in-game ownership bypass holds.
    HOOK_FUNC(BuildSpawnEnvBlock, int64,
              void* pThis, CGameID* pCGameID, void* a3, void* env,
              CGameID* pOverlayCGameID, void* a6, int a7,
              void* a8, void* a9, unsigned int a10, char a11)
    {
        const AppId_t realAppId = g_OnlineFixRealAppId.load(std::memory_order_acquire);
        if (realAppId != 0 && pOverlayCGameID
            && pOverlayCGameID->AppID(true) == kOnlineFixAppId) 
        {
            LOG_MISC_INFO("BuildSpawnEnvBlock: SetAppID in OverlayCGameID {} -> {}",
                          pOverlayCGameID->AppID(true), realAppId);
            pOverlayCGameID->SetAppID(realAppId);
        }
        return oBuildSpawnEnvBlock(pThis, pCGameID, a3, env,
                                    pOverlayCGameID, a6, a7,
                                    a8, a9, a10, a11);
    }

    // ── GetRedirectedAppId ───────────────────────────────────────────────────
    // Queries Valve's appidredirect table in CUserRemoteStorage.
    // When OnlineFix is active and AppID is 480, redirect to real AppID so all
    // quota queries, remotecache.vdf operations, and AutoCloud logic use real AppID.
    HOOK_FUNC(GetRedirectedAppId, AppId_t, AppId_t appId)
    {
        if (appId == kOnlineFixAppId && Hooks_Misc::IsOnlineFixActive()) {
            const AppId_t realAppId = g_OnlineFixRealAppId.load(std::memory_order_acquire);
            if (realAppId != 0) {
                LOG_MISC_DEBUG("GetRedirectedAppId: redirecting AppID {} -> {}", appId, realAppId);
                return realAppId;
            }
        }
        return oGetRedirectedAppId ? oGetRedirectedAppId(appId) : appId;
    }

    // ── RemoteStorage_ResolvePath ────────────────────────────────────────────
    // CUserRemoteStorage::ResolvePath calculates physical on-disk paths:
    // userdata/<SteamID>/<AppID>/remote/<filename> or /local/<filename>.
    // When OnlineFix is active and AppID is 480, redirect to real AppID so
    // file reads and writes go directly to the real AppID's folder.
    HOOK_FUNC(RemoteStorage_ResolvePath, bool,
              void* pThis, AppId_t appId, int32 ePathType,
              const char* pchRelativePath, void* pstrResolvedPath)
    {
        if (appId == kOnlineFixAppId && Hooks_Misc::IsOnlineFixActive()) {
            const AppId_t realAppId = g_OnlineFixRealAppId.load(std::memory_order_acquire);
            if (realAppId != 0) {
                LOG_MISC_DEBUG("RemoteStorage_ResolvePath: appid {} -> {}, ePathType={}, path='{}'",
                              appId, realAppId, ePathType, pchRelativePath ? pchRelativePath : "(null)");
                appId = realAppId;
            }
        }
        return oRemoteStorage_ResolvePath ? oRemoteStorage_ResolvePath(pThis, appId, ePathType, pchRelativePath, pstrResolvedPath) : false;
    }

}

namespace Hooks_Misc {
    void Install() {
        RESOLVE_C(CUtlBufferEnsureCapacity);
        g_launchedAppId.store(0, std::memory_order_release);

        ARM_CAPTURE_C(GetAppIDForCurrentPipe);
        ARM_CAPTURE_C(GetAppDataFromAppInfo);

        ARM_INT3_C(SpawnProcess, true, &OnSpawnProcessHit, nullptr);

        HOOK_BEGIN();
        INSTALL_HOOK_C(BuildSpawnEnvBlock);
        INSTALL_HOOK_C(OptedInMask);
        INSTALL_HOOK_OPTIONAL_C(GetRedirectedAppId);
        INSTALL_HOOK_OPTIONAL_C(RemoteStorage_ResolvePath);
        HOOK_END();
    }

    void Uninstall() {
        UNHOOK_BEGIN();
        UNINSTALL_HOOK(BuildSpawnEnvBlock);
        UNINSTALL_HOOK(OptedInMask);
        UNINSTALL_HOOK(GetRedirectedAppId);
        UNINSTALL_HOOK(RemoteStorage_ResolvePath);
        UNHOOK_END();

        ResetOnlineFixState();
        g_launchedAppId.store(0, std::memory_order_release);
        {
            std::scoped_lock lock(g_GameNameMutex);
            g_GameNameCache->clear();
        }
    }

    AppId_t GetAppIDForCurrentPipeWrap() {
        if (!CAPTURE_READY(GetAppIDForCurrentPipe)) {
            LOG_MISC_WARN("GetAppIDForCurrentPipeWrap called before capture — returning 0");
            return 0;
        }
        auto appid = oGetAppIDForCurrentPipe(g_steamEngine);
        if (!appid) {
            LOG_MISC_TRACE("GetAppIDForCurrentPipeWrap: AppId=0(Not GamePipe)");
        } else {
            LOG_MISC_TRACE("GetAppIDForCurrentPipeWrap: AppId={}", appid);
        }
        return appid;
    }

    
    AppId_t ResolvePipeAppId() {
        const AppId_t pipeAppId = GetAppIDForCurrentPipeWrap();
        if (pipeAppId == kOnlineFixAppId) {
            const AppId_t realAppId = g_OnlineFixRealAppId.load(std::memory_order_acquire);
            if (realAppId != 0) return realAppId;
        }
        return pipeAppId;
    }

    AppId_t ResolveAppId() {
        const AppId_t pipeAppId = ResolvePipeAppId();
        if (pipeAppId != 0) return pipeAppId;
        const AppId_t onlineFixId = g_OnlineFixRealAppId.load(std::memory_order_acquire);
        if (onlineFixId != 0) return onlineFixId;
        return g_launchedAppId.load(std::memory_order_acquire);
    }

    void ResetOnlineFixState() {
        const AppId_t oldAppId = g_OnlineFixRealAppId.exchange(0, std::memory_order_release);
        g_NetworkingSocketsActive.store(false, std::memory_order_release);
        g_SuppressAppIdFlip.store(true, std::memory_order_release);
        if (oldAppId != 0) {
            LOG_MISC_INFO("ResetOnlineFixState: atomically cleared OnlineFix state (was appid {})", oldAppId);
        }
    }

    bool IsOnlineFixActive() {
        return g_OnlineFixRealAppId.load(std::memory_order_acquire) != 0;
    }

    bool IsNetworkingSocketsActive() {
        return g_NetworkingSocketsActive.load(std::memory_order_acquire);
    }

    void NotifyNetworkingSocketsUsed() {
        if (g_OnlineFixRealAppId.load(std::memory_order_acquire) != 0) {
            if (!g_NetworkingSocketsActive.exchange(true, std::memory_order_acq_rel)) {
                if (g_SuppressAppIdFlip.load(std::memory_order_acquire)) {
                    LOG_MISC_INFO("NetworkingSockets active: keeping real appid {} (-realappid / default)", g_OnlineFixRealAppId.load(std::memory_order_acquire));
                } else {
                    LOG_MISC_INFO("NetworkingSockets active: GetAppID now reports 480 for cert match (-p2pflip)");
                }
            }
        }
    }

    bool ShouldReportOnlineFixAppId() {
        // The flip exists so a P2P socket's appid matches the 480 session cert,
        // which some titles need (#146). It is blunt though: from the moment it
        // trips, every GetAppID answer is the fake appid for the rest of the
        // process's life. Games that ask Steam for their own appid during later
        // startup then get 480 and misbehave — Bodycam (2406770) black-screens
        // straight after login this way, and How to Fish (4001890) exits with 86.
        //
        // Both behaviours are needed by different games, and the call itself
        // gives no way to tell them apart, so -p2pflip opts in per launch.
        if (g_SuppressAppIdFlip.load(std::memory_order_acquire)) return false;
        return g_OnlineFixRealAppId.load(std::memory_order_acquire) != 0 && g_NetworkingSocketsActive.load(std::memory_order_acquire);
    }
    
    bool EnsureBufferCapacity(CUtlBuffer* pWrite, uint32 newCapacity, bool updatePut)
    {
        if (!pWrite || newCapacity > static_cast<uint32>(INT32_MAX)) return false;
        const int targetCapacity = static_cast<int>(newCapacity);
        if (pWrite->m_Memory.m_pMemory == nullptr || pWrite->m_Memory.m_nAllocationCount < targetCapacity) {
            if (pWrite->m_Memory.m_nGrowSize < 0) {
                LOG_MISC_WARN("EnsureBufferCapacity: cannot grow external fixed buffer (alloc={}, requested={})",
                              pWrite->m_Memory.m_nAllocationCount, targetCapacity);
                return false;
            }
            if (!oCUtlBufferEnsureCapacity) {
                LOG_MISC_WARN("EnsureBufferCapacity: oCUtlBufferEnsureCapacity not resolved");
                return false;
            }
            LOG_MISC_DEBUG("Before ensuring CUtlBuffer capacity: {}", pWrite->DebugString());
            oCUtlBufferEnsureCapacity(pWrite, newCapacity);
            LOG_MISC_DEBUG("After ensuring CUtlBuffer capacity: {}", pWrite->DebugString());
            if (pWrite->m_Memory.m_pMemory == nullptr || pWrite->m_Memory.m_nAllocationCount < targetCapacity) {
                LOG_MISC_WARN("EnsureBufferCapacity: buffer grow failed (alloc={}, requested={})",
                              pWrite->m_Memory.m_nAllocationCount, targetCapacity);
                return false;
            }
        }
        if (updatePut && pWrite->m_Put < targetCapacity) {
            pWrite->m_Put = targetCapacity;
        }
        return true;
    }

    // ── Game name ────────────────────────────────────────────────
    std::string GetGameNameByAppID(AppId_t appId)
    {
        {
            std::scoped_lock lock(g_GameNameMutex);
            auto it = g_GameNameCache->find(appId);
            if (it != g_GameNameCache->end()) return it->second;
        }

        std::string name;

        if (CAPTURE_READY(GetAppDataFromAppInfo)) {
            char buf[256] = {};
            // "common/name" triggers auto-localization: the function detects
            // prefix "common" (keyType=2) + key "name", then tries
            // "name_localized/<current_lang>" before falling back to "name".
            // Returns strlen+1 on success, -1 on failure.
            int64 len = oGetAppDataFromAppInfo(g_pCAppInfoCache, appId, "common/name",
                reinterpret_cast<uint8*>(buf), sizeof(buf));
            if (len > 1) {
                const size_t copyLen = (std::min)(static_cast<size_t>(len - 1), sizeof(buf) - 1);
                name.assign(buf, copyLen);
            }
        }

        LOG_MISC_DEBUG("GetGameNameByAppID({}): {}", appId, name);

        // Only cache valid non-empty names so uninitialized/early calls don't poison the cache
        if (!name.empty()) {
            std::scoped_lock lock(g_GameNameMutex);
            if (g_GameNameCache->size() >= 512) {
                g_GameNameCache->clear();
            }
            g_GameNameCache->emplace(appId, name);
        }
        return name;
    }

    static std::atomic<AccountID_t> g_ActiveAccountID{0};

    void SetActiveAccountID(AccountID_t accountId) {
        g_ActiveAccountID.store(accountId, std::memory_order_release);
        if (accountId != 0) {
            LOG_MISC_DEBUG("SetActiveAccountID: updated active AccountID to {}", accountId);
        } else {
            LOG_MISC_DEBUG("SetActiveAccountID: invalidated cached AccountID");
        }
    }

    AccountID_t GetActiveAccountID() {
        const AccountID_t cached = g_ActiveAccountID.load(std::memory_order_acquire);
        if (cached != 0) return cached;

        // 1. Fast-path: Win32 registry atomic read (Windows)
        DWORD activeUser = 0;
        DWORD bytes = sizeof(activeUser);
        if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam\\ActiveProcess", L"ActiveUser",
                         RRF_RT_REG_DWORD, nullptr, &activeUser, &bytes) == ERROR_SUCCESS && activeUser != 0) {
            g_ActiveAccountID.store(activeUser, std::memory_order_release);
            LOG_MISC_DEBUG("GetActiveAccountID: resolved from registry -> {}", activeUser);
            return activeUser;
        }

        // 2. Fallback: safe portable/zero-registry scan across userdata/
        if (SteamInstallPath[0] != '\0') {
            std::error_code ec;
            std::filesystem::path userdataPath = OSTPlatform::Encoding::PathFromUtf8(SteamInstallPath) / "userdata";
            if (std::filesystem::exists(userdataPath, ec) && std::filesystem::is_directory(userdataPath, ec) && !ec) {
                std::filesystem::file_time_type bestTime{};
                AccountID_t bestId = 0;
                for (const auto& entry : std::filesystem::directory_iterator(userdataPath, ec)) {
                    if (ec) break;
                    if (!entry.is_directory(ec) || ec) continue;
                    std::string folderName = entry.path().filename().string();
                    AccountID_t candidateId = 0;
                    auto [ptr, convEc] = std::from_chars(folderName.data(), folderName.data() + folderName.size(), candidateId);
                    if (convEc == std::errc{} && ptr == folderName.data() + folderName.size() && candidateId != 0) {
                        auto cfgPath = entry.path() / "config" / "localconfig.vdf";
                        if (std::filesystem::exists(cfgPath, ec) && !ec) {
                            auto mtime = std::filesystem::last_write_time(cfgPath, ec);
                            if (!ec && (bestId == 0 || mtime > bestTime)) {
                                bestTime = mtime;
                                bestId = candidateId;
                            }
                        }
                    }
                }
                if (bestId != 0) {
                    g_ActiveAccountID.store(bestId, std::memory_order_release);
                    LOG_MISC_DEBUG("GetActiveAccountID: resolved from userdata -> {}", bestId);
                    return bestId;
                }
            }
        }
        return 0;
    }
}
