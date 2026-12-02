#include "dllmain.h"
#include "Hooks_IPC.h"
#include "IPCMessages.gen.h"
#include "Hooks_IPC_ISteamUser.h"
#include "Hooks_IPC_ISteamUtils.h"
#include "HookMacros.h"
#include "Hooks_Misc.h"
#include "Pipe/PipeManager.h"
#include "Pipe/Features/DenuvoAuth/DenuvoAuth.h"
#include "Utils/SteamMetadata/IPCLoader.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <new>
#include <utility>
#include <vector>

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

    RESOLVE_FUNC(GetPipeClient, CPipeClient*, void* pEngine, HSteamPipe hSteamPipe);

    static CPipeClient* GetPipe(void* pServer, HSteamPipe hSteamPipe) {
        return oGetPipeClient ? oGetPipeClient(pServer, hSteamPipe) : nullptr;
    }

    //  Handler dispatch table
    struct ResolvedHandler {
        uint64_t     key;           // (static_cast<uint64_t>(interfaceID) << 32) | funcHash
        const char*  interfaceName;
        const char*  methodName;
        IPCHandlerFn pre;
        IPCHandlerFn post;

        ResolvedHandler(const IPCHandlerEntry& entry, const IPCLoader::Method& method) noexcept
            : key((static_cast<uint64_t>(method.interfaceID) << 32) | method.funcHash),
              interfaceName(entry.interfaceName),
              methodName(entry.methodName),
              pre(entry.pre),
              post(entry.post) {}

        std::string DebugString() const {
            return std::format("{}::{} -> key=0x{:016X}",
                interfaceName ? interfaceName : "",
                methodName ? methodName : "",
                key);
        }
    };
    NoDestructor<std::vector<ResolvedHandler>> g_Handlers;

    // SteamStub-wrapped launchers embed a legacy IPC method hash for
    // GetAppOwnershipTicketExtendedData; map it to the current handler so
    // ticket requests from older stubs do not fall through and exit with 54.
    uint32 g_legacyTicketHash = 0;
    size_t g_legacyTicketIndex = static_cast<size_t>(-1);

    static const ResolvedHandler* FindHandler(EIPCInterface iface, uint32 funcHash) {
        const uint64_t targetKey = (static_cast<uint64_t>(iface) << 32) | funcHash;
        for (const auto& e : *g_Handlers) {
            if (e.key == targetKey) return &e;
        }
        if (funcHash == g_legacyTicketHash && g_legacyTicketIndex < g_Handlers->size()) {
            const ResolvedHandler& e = (*g_Handlers)[g_legacyTicketIndex];
            if ((e.key >> 32) == static_cast<uint64_t>(iface)) return &e;
        }
        return nullptr;
    }

    static void HandleHandshake(void* pServer, HSteamPipe hSteamPipe, std::span<uint8> body)
    {
        IPCMessages::IPCHandshakeReq handshake{body};
        if (!handshake.ok()) return;

        CPipeClient* pipe = GetPipe(pServer, hSteamPipe);
        if (!pipe) return;
        // set client PID 
        pipe->m_clientPID = handshake.pid();

        LOG_IPC_DEBUG("Received handshake from {},{}", pipe->DebugString(), handshake.DebugString());
        PipeManager::OnHandshake(pipe);
    }

    HOOK_FUNC(IPCProcessMessage, bool, void* pServer, HSteamPipe hSteamPipe,
              CUtlBuffer* pRead, CUtlBuffer* pWrite)
    {
        // Parse request header once for this buffer
        IPCMessages::IPCRequest request{pRead};
        if (!request.ok())
            return oIPCProcessMessage(pServer, hSteamPipe, pRead, pWrite);

        const EIPCCommand cmd = request.command();

        // 1. Handshake messages
        if (cmd == EIPCCommand::Handshake) {
            HandleHandshake(pServer, hSteamPipe, request.body());
            return oIPCProcessMessage(pServer, hSteamPipe, pRead, pWrite);
        }

        // 2. InterfaceCall messages
        if (cmd == EIPCCommand::InterfaceCall) {
            IPCMessages::IPCInterfaceCall call{request.body()};
            if (!call.ok())
                return oIPCProcessMessage(pServer, hSteamPipe, pRead, pWrite);

            // Detect the first SteamNetworkingSockets call (interface 46) so state is tracked.
            // Skipped once already seen or when OnlineFix is not active.
            if (Hooks_Misc::IsOnlineFixActive() && !Hooks_Misc::IsNetworkingSocketsActive()) {
                if (call.interfaceID() == EIPCInterface::IClientNetworkingSocketsSerialized)
                    Hooks_Misc::NotifyNetworkingSocketsUsed();
            }

            // For OnlineFix games, intercept IClientRemoteStorage (interface 13):
            // If the method passes an AppID as its first parameter (e.g. *ForApp calls),
            // rewrite 480 to realAppId before steamclient processes it.
            // NOTE: We do NOT blindly scan the entire payload to avoid corrupting file
            // data in FileWrite calls that might contain 480 (0x000001E0) as content.
            if (Hooks_Misc::IsOnlineFixActive() && call.interfaceID() == EIPCInterface::IClientRemoteStorage) {
                if (Hooks_Misc::GetAppIDForCurrentPipeWrap() == Hooks_Misc::kOnlineFixAppId) {
                    const AppId_t realAppId = Hooks_Misc::ResolvePipeAppId();
                    if (realAppId != 0 && call.body().size() >= sizeof(uint32_t)) {
                        uint32_t firstArg = 0;
                        memcpy(&firstArg, call.body().data(), sizeof(uint32_t));
                        if (firstArg == Hooks_Misc::kOnlineFixAppId) {
                            memcpy(const_cast<uint8_t*>(call.body().data()), &realAppId, sizeof(uint32_t));
                            LOG_IPC_DEBUG("IClientRemoteStorage IPC: mapped AppID {} -> {} in request header arg",
                                          Hooks_Misc::kOnlineFixAppId, realAppId);
                        }
                    }
                }
            }

            // Lookup handler by interface ID + method hash.
            // If matched and app is configured in Lua or OnlineFix is active, resolve pipe and invoke handlers.
            if (const auto* handler = FindHandler(call.interfaceID(), call.funcHash())) {
                if (CPipeClient* pipe = GetPipe(pServer, hSteamPipe)) {
                    AppId_t currentAppId = Hooks_Misc::ResolvePipeAppId();
                    if (currentAppId == 0 && pipe) {
                        currentAppId = PipeManager::DenuvoAuth::GetAuthorizedAppId(pipe);
                    }
                    // For OnlineFix games: only allow handlers when the app is in Lua config.
                    // Exception: IClientUtils::GetAppID may pass through (handled by ShouldReportOnlineFixAppId).
                    // Allowing all handlers when IsOnlineFixActive() causes genuine games to have
                    // their ownership tickets forged/overridden, breaking multiplayer (Capcom Error 54).
                    // A genuine (non-Lua) game launched with -onlinefix has pipe appid 480,
                    // so only IClientUtils::GetAppID is let through to restore the real id.
                    const bool onlineFixAppIdQuery =
                        Hooks_Misc::IsOnlineFixActive() &&
                        call.interfaceID() == EIPCInterface::IClientUtils &&
                        handler->methodName && strcmp(handler->methodName, "GetAppID") == 0;
                    if (currentAppId != 0 &&
                        (onlineFixAppIdQuery || LuaConfig::HasDepot(currentAppId, false))) {
                        LOG_IPC_TRACE("Resolved IPC handler: {} {}", pipe->DebugString(), handler->DebugString());
                        if (handler->pre)
                            handler->pre(pipe, pRead, pWrite);

                        bool result = oIPCProcessMessage(pServer, hSteamPipe, pRead, pWrite);

                        if (result && handler->post)
                            handler->post(pipe, pRead, pWrite);

                        return result;
                    }
                }
            }
        }

        // All other IPC messages pass through to the original function.
        return oIPCProcessMessage(pServer, hSteamPipe, pRead, pWrite);
    }

} // namespace


namespace Hooks_IPC {

    void Install() {
        RESOLVE_C(GetPipeClient);

        // Each module registers a static array. Hash lookup against the
        // IPCLoader metadata happens inside RegisterHandlers.
        Hooks_IPC_ISteamUser::Register();
        Hooks_IPC_ISteamUtils::Register();

        LOG_IPC_INFO("Hooks_IPC: {} handlers registered", g_Handlers->size());

        HOOK_BEGIN();
        INSTALL_HOOK_C(IPCProcessMessage);
        HOOK_END();
    }

    void Uninstall() {
        g_legacyTicketHash = 0;
        g_legacyTicketIndex = static_cast<size_t>(-1);
        UNHOOK_BEGIN();
        UNINSTALL_HOOK_C(IPCProcessMessage);
        UNHOOK_END();
    }

    void RegisterHandlers(std::span<const IPCHandlerEntry> entries) {
        for (const auto& e : entries) {
            const auto* m = IPCLoader::Find(e.interfaceName, e.methodName);
            if (!m) {
                LOG_IPC_WARN("[Handler Disabled] no IPC spec for {}", e.DebugString());
                continue;
            }
            const uint64_t key = (static_cast<uint64_t>(m->interfaceID) << 32) | m->funcHash;
            auto it = std::ranges::find_if(*g_Handlers, [key](const ResolvedHandler& h) { return h.key == key; });
            size_t handlerIndex = 0;
            if (it != g_Handlers->end()) {
                *it = ResolvedHandler(e, *m);
                handlerIndex = static_cast<size_t>(std::distance(g_Handlers->begin(), it));
                LOG_IPC_DEBUG("Hooks_IPC: updated {}", it->DebugString());
            } else {
                auto& handler = g_Handlers->emplace_back(e, *m);
                handlerIndex = g_Handlers->size() - 1;
                LOG_IPC_DEBUG("Hooks_IPC: resolved {}", handler.DebugString());
            }

            if (m->interfaceID == EIPCInterface::IClientUser &&
                e.methodName && std::strcmp(e.methodName, "GetAppOwnershipTicketExtendedData") == 0) {
                g_legacyTicketHash = 0xC7E71244;
                g_legacyTicketIndex = handlerIndex;
                LOG_IPC_INFO("Hooks_IPC: legacy ticket hash 0x{:08X} also accepted", g_legacyTicketHash);
            }
        }
    }

}
