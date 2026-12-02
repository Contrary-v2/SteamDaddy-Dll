#include "StatsSchemaCache.h"

#include "dllmain.h"
#include "OSTPlatform/include/Encoding.h"
#include "Utils/Logging/Log.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// ════════════════════════════════════════════════════════════════
//  StatsSchemaCache
//
//  Parses Steam client's locally cached binary KeyValues stats schema
//  and local UserGameStats unlock archives.
//
//  Binary KV dialect:
//    loop { u8 type; if type == 8 (End) close container;
//           name = null-terminated UTF-8 string; value }
//    Common types: 0 = None (container), 1 = String (null-terminated),
//    2 = Int32 (fixed 4 bytes). Conservative support for 3/6/7 (4 bytes)
//    and 4/5 (8 bytes).
//
//  Schema layout:
//    <appid> { stats { <stat> { type, type_int, bits { <per-achievement> } } } }
//    Achievement stat blocks have type "ACHIEVEMENTS" / "GROUPACHIEVEMENTS"
//    or type_int 4 / 5.
// ════════════════════════════════════════════════════════════════

namespace
{
    constexpr size_t kMaxSchemaFileBytes = 8 * 1024 * 1024;
    constexpr int    kMaxDepth           = 24;
    constexpr size_t kMaxNameBytes       = 4096;

    enum class KVType : uint8_t
    {
        None       = 0,
        String     = 1,
        Int32      = 2,
        WideString = 3,
        Int64      = 4,
        Float32    = 5,
        Color      = 6,
        Pointer    = 7,
        End        = 8,
    };

    struct KVNode
    {
        std::string          name;
        KVType               type = KVType::None;
        std::string          stringValue;
        int32_t              int32Value = 0;
        std::vector<KVNode>  children;

        const KVNode* Find(std::string_view key) const
        {
            for (const auto& child : children) {
                if (child.name.size() == key.size() &&
                    _strnicmp(child.name.c_str(), key.data(), key.size()) == 0)
                    return &child;
            }
            return nullptr;
        }
    };

    class KVReader
    {
    public:
        explicit KVReader(const std::vector<uint8_t>& data) : m_data(data) {}

        // Reads container children directly into `out` without extra wrapper layers.
        bool ReadNodes(std::vector<KVNode>& out, int depth)
        {
            if (depth > kMaxDepth) return false;

            while (true) {
                const uint8_t raw = ReadU8();
                if (!m_ok) return false;
                if (raw == static_cast<uint8_t>(KVType::End)) return true;
                if (raw > static_cast<uint8_t>(KVType::End)) return false;

                KVNode node;
                node.type = static_cast<KVType>(raw);
                if (!ReadString(node.name)) return false;

                switch (node.type) {
                case KVType::None:
                    if (!ReadNodes(node.children, depth + 1))
                        return false;
                    break;
                case KVType::String:
                    if (!ReadString(node.stringValue)) return false;
                    node.int32Value = atoi(node.stringValue.c_str());
                    break;
                case KVType::Int32:
                case KVType::WideString:
                case KVType::Color:
                case KVType::Pointer: {
                    const uint32_t v = ReadU32();
                    if (!m_ok) return false;
                    node.int32Value = static_cast<int32_t>(v);
                    break;
                }
                case KVType::Int64:
                case KVType::Float32:
                    if (!Skip(8)) return false;
                    break;
                default:
                    return false;
                }

                out.push_back(std::move(node));
            }
        }

    private:
        uint8_t ReadU8()
        {
            if (m_pos >= m_data.size()) { m_ok = false; return 0; }
            return m_data[m_pos++];
        }

        uint32_t ReadU32()
        {
            if (m_pos + 4 > m_data.size()) { m_ok = false; return 0; }
            uint32_t v;
            memcpy(&v, m_data.data() + m_pos, 4);
            m_pos += 4;
            return v;
        }

        bool ReadString(std::string& out)
        {
            out.clear();
            while (true) {
                if (m_pos >= m_data.size()) { m_ok = false; return false; }
                const char c = static_cast<char>(m_data[m_pos++]);
                if (c == '\0') return true;
                out.push_back(c);
                if (out.size() > kMaxNameBytes) { m_ok = false; return false; }
            }
        }

        bool Skip(size_t n)
        {
            if (m_pos + n > m_data.size()) { m_ok = false; return false; }
            m_pos += n;
            return true;
        }

        const std::vector<uint8_t>& m_data;
        size_t m_pos = 0;
        bool   m_ok  = true;
    };

    bool IsAchievementStat(const KVNode& stat)
    {
        const KVNode* typeStr = stat.Find("type");
        if (typeStr && !typeStr->stringValue.empty()) {
            if (_stricmp(typeStr->stringValue.c_str(), "ACHIEVEMENTS") == 0 ||
                _stricmp(typeStr->stringValue.c_str(), "GROUPACHIEVEMENTS") == 0)
                return true;
        }
        const KVNode* typeInt = stat.Find("type_int");
        if (typeInt && (typeInt->int32Value == 4 || typeInt->int32Value == 5))
            return true;
        return false;
    }

    struct CachedFile
    {
        std::filesystem::file_time_type mtime;
        KVNode root;
        bool   valid = false;
    };

    std::mutex g_cacheMutex;
    std::unordered_map<uint32_t, uint32_t> g_cache;
    std::unordered_map<std::string, CachedFile> g_fileCache;

    bool LoadKVFile(const std::filesystem::path& path, KVNode& root)
    {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(path, ec) || ec) return false;
        if (std::filesystem::file_size(path, ec) > kMaxSchemaFileBytes || ec) return false;
        const auto mtime = std::filesystem::last_write_time(path, ec);
        if (ec) return false;

        const std::string key = OSTPlatform::Encoding::PathToUtf8(path);
        {
            std::lock_guard<std::mutex> lock(g_cacheMutex);
            const auto it = g_fileCache.find(key);
            if (it != g_fileCache.end() && it->second.valid && it->second.mtime == mtime) {
                root = it->second.root;
                return true;
            }
        }

        std::ifstream file(path, std::ios::binary);
        if (!file) return false;
        std::vector<uint8_t> data((std::istreambuf_iterator<char>(file)),
                                   std::istreambuf_iterator<char>());
        if (data.empty()) return false;

        KVReader reader(data);
        KVNode parsed;
        if (!reader.ReadNodes(parsed.children, 0)) return false;

        LOG_ACHIEVEMENT_DEBUG("LoadKVFile: parsed OK path='{}' bytes={} rootChildren={}",
                              key, data.size(), parsed.children.size());

        {
            std::lock_guard<std::mutex> lock(g_cacheMutex);
            auto& entry = g_fileCache[key];
            entry.mtime = mtime;
            entry.root  = parsed;
            entry.valid = true;
        }
        root = std::move(parsed);
        return true;
    }

    struct SchemaAchBit
    {
        std::string statName;
        uint32_t    bitIndex = 0;
        std::string internalName;
    };

    void CollectSchemaAchievements(const KVNode& root, uint32_t appId,
                                   std::vector<SchemaAchBit>& out, uint32_t& total)
    {
        char appidName[16];
        snprintf(appidName, sizeof(appidName), "%u", static_cast<unsigned>(appId));

        LOG_ACHIEVEMENT_DEBUG("CollectSchemaAchievements: appId={} appidName='{}' rootChildren={}",
                              appId, appidName, root.children.size());

        const KVNode* appNode = root.Find(appidName);
        if (!appNode) {
            LOG_ACHIEVEMENT_WARN("CollectSchemaAchievements: appId={} app node '{}' NOT FOUND",
                                 appId, appidName);
            return;
        }
        const KVNode* stats = appNode->Find("stats");
        if (!stats) {
            LOG_ACHIEVEMENT_WARN("CollectSchemaAchievements: appId={} 'stats' NOT FOUND under '{}'",
                                 appId, appidName);
            return;
        }
        LOG_ACHIEVEMENT_DEBUG("CollectSchemaAchievements: appId={} stats children={}",
                              appId, stats->children.size());

        for (const auto& stat : stats->children) {
            const KVNode* bits = stat.Find("bits");
            if (!IsAchievementStat(stat) || !bits) continue;
            for (const auto& bit : bits->children) {
                SchemaAchBit item;
                item.statName = stat.name;
                item.bitIndex = static_cast<uint32_t>(atoi(bit.name.c_str()));
                if (const KVNode* nm = bit.Find("name"))
                    item.internalName = nm->stringValue;
                out.push_back(std::move(item));
            }
            total += static_cast<uint32_t>(bits->children.size());
        }
    }

} // namespace

namespace StatsSchemaCache
{

bool GetAchievementTotal(AppId_t appId, uint32_t& total)
{
    if (appId == 0) return false;

    {
        std::lock_guard<std::mutex> lock(g_cacheMutex);
        const auto it = g_cache.find(appId);
        if (it != g_cache.end()) {
            total = it->second;
            return true;
        }
    }

    if (SteamInstallPath[0] == '\0') return false;

    const std::filesystem::path schemaPath =
        OSTPlatform::Encoding::PathFromUtf8(SteamInstallPath) /
        "appcache" / "stats" /
        ("UserGameStatsSchema_" + std::to_string(static_cast<unsigned>(appId)) + ".bin");

    KVNode root;
    if (!LoadKVFile(schemaPath, root)) return false;

    std::vector<SchemaAchBit> bits;
    uint32_t count = 0;
    CollectSchemaAchievements(root, appId, bits, count);

    {
        std::lock_guard<std::mutex> lock(g_cacheMutex);
        g_cache[appId] = count;
    }
    LOG_ACHIEVEMENT_DEBUG("StatsSchemaCache: appId={} achievement total = {}", appId, count);

    total = count;
    return true;
}

bool GetRealUnlockState(AppId_t appId, uint32_t steamId3,
                        std::unordered_map<std::string, RealUnlock>& out)
{
    out.clear();
    if (appId == 0 || SteamInstallPath[0] == '\0') return false;

    const std::filesystem::path statsDir =
        OSTPlatform::Encoding::PathFromUtf8(SteamInstallPath) / "appcache" / "stats";
    const std::filesystem::path schemaPath =
        statsDir / ("UserGameStatsSchema_" + std::to_string(static_cast<unsigned>(appId)) + ".bin");

    KVNode schemaRoot;
    if (!LoadKVFile(schemaPath, schemaRoot)) {
        LOG_ACHIEVEMENT_WARN("GetRealUnlockState: schema load failed: {}",
                             OSTPlatform::Encoding::PathToUtf8(schemaPath));
        return false;
    }

    std::vector<SchemaAchBit> bits;
    uint32_t total = 0;
    CollectSchemaAchievements(schemaRoot, appId, bits, total);
    if (bits.empty()) {
        LOG_ACHIEVEMENT_WARN("GetRealUnlockState: no schema achievements appId={}", appId);
        return false;
    }

    // Prefer the specified user's archive; otherwise select the most recently
    // modified UserGameStats_*_<appid>.bin archive.
    std::filesystem::path bestPath;
    if (steamId3 != 0) {
        const std::filesystem::path candidate =
            statsDir / ("UserGameStats_" + std::to_string(static_cast<unsigned>(steamId3)) +
                        "_" + std::to_string(static_cast<unsigned>(appId)) + ".bin");
        std::error_code ec;
        if (std::filesystem::is_regular_file(candidate, ec) && !ec) {
            bestPath = candidate;
        }
    }
    if (bestPath.empty()) {
        std::error_code ec;
        std::filesystem::file_time_type bestTime{};
        const std::string prefix = "UserGameStats_";
        const std::string suffix = "_" + std::to_string(static_cast<unsigned>(appId)) + ".bin";
        for (const auto& entry : std::filesystem::directory_iterator(statsDir, ec)) {
            if (ec) break;
            if (!entry.is_regular_file(ec) || ec) continue;
            const std::string name = OSTPlatform::Encoding::PathToUtf8(entry.path().filename());
            if (name.size() <= prefix.size() + suffix.size()) continue;
            if (name.compare(0, prefix.size(), prefix) != 0) continue;
            if (name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) continue;
            if (name.compare(prefix.size(), name.size() - prefix.size() - suffix.size(), "Schema") == 0)
                continue;
            const auto t = entry.last_write_time(ec);
            if (ec) continue;
            if (bestPath.empty() || t > bestTime) {
                bestPath = entry.path();
                bestTime = t;
            }
        }
    }
    if (bestPath.empty()) {
        LOG_ACHIEVEMENT_WARN("GetRealUnlockState: archive not found appId={} steamId3={}",
                             appId, steamId3);
        return false;
    }

    KVNode statsRoot;
    if (!LoadKVFile(bestPath, statsRoot)) {
        LOG_ACHIEVEMENT_WARN("GetRealUnlockState: archive load failed: {}",
                             OSTPlatform::Encoding::PathToUtf8(bestPath));
        return false;
    }

    std::unordered_map<std::string, const KVNode*> statNodes;
    std::function<void(const KVNode&)> walk = [&](const KVNode& node) {
        for (const auto& child : node.children) {
            if (child.type != KVType::None) continue;
            if (child.Find("data") || child.Find("pendingbits") || child.Find("AchievementTimes"))
                statNodes[child.name] = &child;
            walk(child);
        }
    };
    walk(statsRoot);
    if (statNodes.empty()) {
        LOG_ACHIEVEMENT_WARN("GetRealUnlockState: no stat nodes found in archive: {}",
                             OSTPlatform::Encoding::PathToUtf8(bestPath));
    }

    for (const auto& bit : bits) {
        RealUnlock u;
        const auto statIt = statNodes.find(bit.statName);
        if (statIt != statNodes.end()) {
            const KVNode* statNode = statIt->second;
            uint32_t mask = 0;
            bool hasMask = false;
            if (const KVNode* pb = statNode->Find("pendingbits")) {
                mask = static_cast<uint32_t>(pb->int32Value);
                hasMask = true;
            }
            if (const KVNode* d = statNode->Find("data")) {
                mask = static_cast<uint32_t>(d->int32Value);
                hasMask = true;
            }
            if (hasMask)
                u.unlocked = ((mask >> (bit.bitIndex & 31)) & 1u) != 0;

            if (const KVNode* times = statNode->Find("AchievementTimes")) {
                char idxName[16];
                snprintf(idxName, sizeof(idxName), "%u", bit.bitIndex);
                if (const KVNode* t = times->Find(idxName))
                    u.unlock_time = static_cast<uint32_t>(t->int32Value);
            }
        }
        if (!bit.internalName.empty())
            out[bit.internalName] = u;
    }

    LOG_ACHIEVEMENT_DEBUG("StatsSchemaCache: appId={} real unlock state: entries={} archive={}",
                          appId, out.size(), OSTPlatform::Encoding::PathToUtf8(bestPath));
    return true;
}

} // namespace StatsSchemaCache
