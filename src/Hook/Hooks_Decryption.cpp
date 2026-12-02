#include "Hooks_Decryption.h"
#include "HookMacros.h"
#include "Hooks_Package.h"
#include "Steam/Enums.h"
#include "Utils/Config/LuaConfig.h"
#include "Utils/Logging/Log.h"
#include "Utils/Tickets/AppTicket.h"
#include "dllmain.h"

#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <string_view>
#include <unordered_map>

namespace {

    std::atomic<void*> g_pConfigStoreLocal{nullptr};

    // ── In-memory ticket cache (passively harvested from ConfigStore reads) ──
    std::mutex              g_TicketMtx;
    std::condition_variable g_TicketCv;
    std::unordered_map<AppId_t, std::vector<uint8_t>> g_Tickets;
    uint64_t g_TicketSteamId = 0;

    void HarvestAppticket(std::string_view name, const char* data, size_t size) {
        static constexpr std::string_view kPrefix = "apptickets\\";
        if (!name.starts_with(kPrefix)) return;

        const char* begin = name.data() + kPrefix.size();
        char* end = nullptr;
        const unsigned long value = std::strtoul(begin, &end, 10);
        if (value == 0 || value > UINT32_MAX || !end || *end != '\0') return;

        Hooks_Decryption::CacheAppOwnershipTicket(
            static_cast<AppId_t>(value), reinterpret_cast<const uint8_t*>(data), size);
    }

    HOOK_FUNC(ConfigStoreGetBinary, int32, void* pObject, EConfigStore eConfigStore, const char* KeyName, char* Key, uint32 KeySize) {
        const auto origGetBinary = oConfigStoreGetBinary;
        if (!origGetBinary) {
            return 0;
        }
        if (!KeyName) {
            return origGetBinary(pObject, eConfigStore, KeyName, Key, KeySize);
        }

        if (eConfigStore == k_EConfigStoreUserLocal && pObject) {
            void* currentLocal = g_pConfigStoreLocal.load(std::memory_order_acquire);
            if (currentLocal != pObject) {
                g_pConfigStoreLocal.store(pObject, std::memory_order_release);
                LOG_DECRYPTIONKEY_DEBUG("ConfigStoreGetBinary: captured local ConfigStore at {}", pObject);
            }
        }

        std::string_view name(KeyName);
        LOG_DECRYPTIONKEY_DEBUG("ConfigStore::GetBinary called for pObject={}, eConfigStore={}, KeyName='{}'", 
                                    pObject, static_cast<uint32>(eConfigStore), name);

        // Local ownership ticket reads (used by SteamStub DRM and ticket cross-checks).
        constexpr std::string_view kAppTicketPrefix = "apptickets\\";
        if (name.starts_with(kAppTicketPrefix)) {
            const int32 got = origGetBinary(pObject, eConfigStore, KeyName, Key, KeySize);

            AppId_t ticketAppId = 0;
            const std::string_view idPart = name.substr(kAppTicketPrefix.size());
            auto [ptr, ec] = std::from_chars(idPart.data(), idPart.data() + idPart.size(), ticketAppId);
            if (ec != std::errc{} || ptr != idPart.data() + idPart.size() || ticketAppId == 0) {
                return got;
            }

            if (got > 0 && Key && static_cast<uint32>(got) <= KeySize) {
                HarvestAppticket(name, Key, static_cast<size_t>(got));

                if (static_cast<size_t>(got) >= AppTicket::kAppTicketSteamIdOffset + sizeof(uint64_t)) {
                    uint64_t loggedSid = 0;
                    std::memcpy(&loggedSid, Key + AppTicket::kAppTicketSteamIdOffset, sizeof(loggedSid));
                    LOG_DECRYPTIONKEY_INFO("ConfigStore appticket '{}': ret={} sid={} (account {})",
                                           name, got, loggedSid,
                                           static_cast<uint32_t>(loggedSid & 0xFFFFFFFFull));

                    // For non-owned / -dauth2 apps, align the cached ConfigStore ticket SteamID
                    // with the active spoof identity so account-switched Denuvo checks pass.
                    if (LuaConfig::HasDepot(ticketAppId, false) &&
                        (!Hooks_Package::HasValidLicense(ticketAppId) || LuaConfig::IsDAuth2(ticketAppId))) {
                        const uint64_t wantedSid = AppTicket::GetSpoofSteamID(ticketAppId);
                        if (loggedSid != 0 && wantedSid != 0 && loggedSid != wantedSid) {
                            std::memcpy(Key + AppTicket::kAppTicketSteamIdOffset, &wantedSid, sizeof(wantedSid));
                            LOG_DECRYPTIONKEY_INFO("ConfigStore appticket '{}': rewritten sid {} -> {}",
                                                   name, loggedSid, wantedSid);
                        }
                    }
                } else {
                    LOG_DECRYPTIONKEY_DEBUG("ConfigStore appticket '{}': ret={}", name, got);
                }
                return got;
            }

            LOG_DECRYPTIONKEY_DEBUG("ConfigStore appticket '{}': ret={}", name, got);

            if (got <= 0 && Key && KeySize != 0 &&
                LuaConfig::HasDepot(ticketAppId, false) &&
                (!Hooks_Package::HasValidLicense(ticketAppId) || LuaConfig::IsDAuth2(ticketAppId))) {
                AppTicket::AppOwnershipTicket forged{};
                if (AppTicket::GetAppOwnershipTicket(ticketAppId, forged, AppTicket::AppTicketSource::ForgeOnly) &&
                    !forged.data.empty() && forged.data.size() <= KeySize) {
                    if (forged.data.size() > AppTicket::kAppTicketAppIdOffset + sizeof(AppId_t)) {
                        std::memcpy(forged.data.data() + AppTicket::kAppTicketAppIdOffset,
                                    &ticketAppId, sizeof(AppId_t));
                    }
                    std::memcpy(Key, forged.data.data(), forged.data.size());
                    LOG_DECRYPTIONKEY_DEBUG("ConfigStore appticket '{}': provided forged ticket ({} bytes)",
                                            name, forged.data.size());
                    return static_cast<int32>(forged.data.size());
                }
                LOG_DECRYPTIONKEY_WARN("ConfigStore appticket '{}': no donor ticket available to forge", name);
            }
            return got;
        }

        // Expected shape: ".../<DepotId>\DecryptionKey" or ".../<DepotId>/DecryptionKey"
        constexpr std::string_view kDecryptionKeySuffix = "DecryptionKey";
        if (name.size() > kDecryptionKeySuffix.size() + 1 && name.ends_with(kDecryptionKeySuffix)) {
            const size_t sep = name.size() - kDecryptionKeySuffix.size() - 1;
            if (name[sep] == '\\' || name[sep] == '/') {
                const size_t start = name.find_last_of("\\/", sep - 1);
                const size_t idStart = (start == std::string_view::npos) ? 0 : start + 1;
                if (idStart < sep) {
                    const std::string_view idStr = name.substr(idStart, sep - idStart);

                    AppId_t depotId = 0;
                    auto [ptr, ec] = std::from_chars(idStr.data(), idStr.data() + idStr.size(), depotId);
                    if (ec == std::errc{} && ptr == idStr.data() + idStr.size() &&
                        depotId != 0 && depotId != k_uAppIdInvalid) {
                        if (const auto& key = LuaConfig::GetDecryptionKey(depotId);
                            !key.empty() && key.size() <= static_cast<size_t>((std::numeric_limits<int32>::max)())) {
                            if (Key && KeySize >= key.size()) {
                                LOG_DECRYPTIONKEY_INFO("Providing decryption key for depot {}: {}", depotId,
                                                       spdlog::to_hex(key.data(), key.data() + key.size()));
                                std::memcpy(Key, key.data(), key.size());
                                return static_cast<int32>(key.size());
                            }
                            LOG_DECRYPTIONKEY_WARN("Decryption key for depot {} is too large ({} bytes) for buffer ({} bytes)",
                                                    depotId, key.size(), KeySize);
                        }
                    }
                }
            }
        }
        const int32 result = origGetBinary(pObject, eConfigStore, KeyName, Key, KeySize);
        if (result > 0 && Key && static_cast<uint32>(result) <= KeySize) {
            HarvestAppticket(name, Key, static_cast<size_t>(result));
        }
        return result;
    }

    [[nodiscard]] std::vector<uint8_t> ReadConfigStoreLocalBinary(const char* keyName) {
        if (!keyName) {
            return {};
        }

        void* pLocal = g_pConfigStoreLocal.load(std::memory_order_acquire);
        const auto origGetBinary = oConfigStoreGetBinary;
        if (!pLocal || !origGetBinary) {
            LOG_DECRYPTIONKEY_WARN("GetConfigStoreLocalBinary: ConfigStoreGetBinary not ready, cannot get binary value");
            return {};
        }

        constexpr size_t kInitialBufferSize = 4096;
        constexpr int32  kMaxSafeBufferSize  = 1024 * 1024; // 1MB safe ceiling

        uint8_t stackBuf[kInitialBufferSize];
        int32 result = origGetBinary(pLocal, k_EConfigStoreUserLocal,
                                     keyName,
                                     reinterpret_cast<char*>(stackBuf),
                                     static_cast<uint32>(sizeof(stackBuf)));
        if (result <= 0) {
            LOG_DECRYPTIONKEY_DEBUG("GetConfigStoreLocalBinary: failed to read KeyName='{}'", keyName);
            return {};
        }

        if (result <= static_cast<int32>(sizeof(stackBuf))) {
            std::vector<uint8_t> value(stackBuf, stackBuf + result);
            LOG_DECRYPTIONKEY_DEBUG("GetConfigStoreLocalBinary: got value for KeyName='{}' ({} bytes)",
                                    keyName, value.size());
            return value;
        }

        if (result > kMaxSafeBufferSize) {
            LOG_DECRYPTIONKEY_WARN("GetConfigStoreLocalBinary: requested size {} exceeds maximum safe limit {} for KeyName='{}'",
                                   result, kMaxSafeBufferSize, keyName);
            return {};
        }

        LOG_DECRYPTIONKEY_DEBUG("GetConfigStoreLocalBinary: buffer truncated ({}/{}), resizing and retrying for KeyName='{}'",
                               sizeof(stackBuf), result, keyName);
        std::vector<uint8_t> value(static_cast<size_t>(result));
        result = origGetBinary(pLocal, k_EConfigStoreUserLocal,
                               keyName,
                               reinterpret_cast<char*>(value.data()),
                               static_cast<uint32>(value.size()));
        if (result <= 0 || result > static_cast<int32>(value.size())) {
            LOG_DECRYPTIONKEY_WARN("GetConfigStoreLocalBinary: retry failed or returned invalid size {} for KeyName='{}'",
                                   result, keyName);
            return {};
        }

        value.resize(static_cast<size_t>(result));
        LOG_DECRYPTIONKEY_DEBUG("GetConfigStoreLocalBinary: got value for KeyName='{}' ({} bytes)",
                                keyName, value.size());
        return value;
    }
}

namespace Hooks_Decryption {
    void Install() {
        HOOK_BEGIN();
        INSTALL_HOOK_C(ConfigStoreGetBinary);
        HOOK_END();
    }

    void Uninstall() {
        UNHOOK_BEGIN();
        UNINSTALL_HOOK_C(ConfigStoreGetBinary);
        UNHOOK_END();
    }

    std::vector<uint8_t> GetCacheAppOwnershipTicket(AppId_t appId) {
        if (appId == 0 || appId == k_uAppIdInvalid) {
            return {};
        }

        constexpr std::string_view kPrefix = "apptickets\\";
        char keyName[32];
        std::memcpy(keyName, kPrefix.data(), kPrefix.size());
        auto [ptr, ec] = std::to_chars(keyName + kPrefix.size(), keyName + sizeof(keyName) - 1, appId);
        if (ec != std::errc{}) {
            return {};
        }
        *ptr = '\0';

        std::vector<uint8_t> ticket = ReadConfigStoreLocalBinary(keyName);
        if (ticket.empty()) {
            LOG_DECRYPTIONKEY_DEBUG("no cached ticket for AppId {}", appId);
            return ticket;
        }
        LOG_DECRYPTIONKEY_DEBUG("got cached ticket for AppId {} ({} bytes)", appId, ticket.size());
        return ticket;
    }

    std::vector<uint8_t> GetReliableSourceTicket() {
        // High-reliability candidate ladder for baseline ticket forging:
        // 1. 228980: Steamworks Common Redistributables (standard 178-byte ticket present on almost all installations)
        // 2. 480: Spacewar (Valve official public test component, accessible on all accounts)
        constexpr std::array<AppId_t, 2> kReliableSourceAppIds = {
            228980,
            480,
        };

        for (AppId_t appId : kReliableSourceAppIds) {
            std::vector<uint8_t> ticket = GetCacheAppOwnershipTicket(appId);
            if (ticket.size() >= (AppTicket::kAppTicketMinimumValidSize + AppTicket::kAppTicketSignatureSize)) {
                LOG_DECRYPTIONKEY_INFO("GetReliableSourceTicket: selected baseline ticket from AppId {} ({} bytes)",
                                       appId, ticket.size());
                return ticket;
            }
        }

        LOG_DECRYPTIONKEY_WARN("GetReliableSourceTicket: no valid baseline ticket found in ConfigStore");
        return {};
    }

    void CacheAppOwnershipTicket(AppId_t appId, const uint8_t* data, size_t size) {
        if (!data || appId == 0 || size <= AppTicket::kAppTicketSignatureSize) return;

        std::vector<uint8_t> bytes(data, data + size);
        uint64_t steamId = 0;
        if (bytes.size() < AppTicket::kAppTicketSteamIdOffset + sizeof(steamId)) return;
        std::memcpy(&steamId, bytes.data() + AppTicket::kAppTicketSteamIdOffset, sizeof(steamId));
        if (steamId == 0) return;

        bool isNew = false;
        {
            std::lock_guard<std::mutex> lock(g_TicketMtx);
            if (g_TicketSteamId != 0 && g_TicketSteamId != steamId) {
                LOG_DECRYPTIONKEY_INFO("ownership ticket cache flushed: SteamID {:017} -> {:017}",
                                       g_TicketSteamId, steamId);
                g_Tickets.clear();
            }
            g_TicketSteamId = steamId;
            isNew = g_Tickets.find(appId) == g_Tickets.end();
            g_Tickets[appId] = std::move(bytes);
        }
        if (isNew) {
            LOG_DECRYPTIONKEY_INFO("harvested ownership ticket for AppId {} ({} bytes, SteamID {:017})",
                                   appId, size, steamId);
        }
        g_TicketCv.notify_all();
    }

    std::vector<uint8_t> GetMemCachedAppOwnershipTicket(AppId_t appId) {
        std::lock_guard<std::mutex> lock(g_TicketMtx);
        const auto it = g_Tickets.find(appId);
        return it == g_Tickets.end() ? std::vector<uint8_t>{} : it->second;
    }

    std::vector<uint8_t> GetAnyMemCachedAppOwnershipTicket() {
        std::lock_guard<std::mutex> lock(g_TicketMtx);
        return g_Tickets.empty() ? std::vector<uint8_t>{} : g_Tickets.begin()->second;
    }

    std::vector<uint8_t> WaitForCachedTicket(AppId_t appId, uint32_t timeoutMs) {
        std::unique_lock<std::mutex> lock(g_TicketMtx);
        const bool have = g_TicketCv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [appId] {
            const auto it = g_Tickets.find(appId);
            return it != g_Tickets.end() && !it->second.empty();
        });
        if (!have) return {};
        return g_Tickets.at(appId);
    }
}
