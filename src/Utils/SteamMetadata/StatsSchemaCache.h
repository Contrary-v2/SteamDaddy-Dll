#ifndef STATSSCHEMACACHE_H
#define STATSSCHEMACACHE_H

#include "Steam/Types.h"

#include <cstdint>
#include <string>
#include <unordered_map>

namespace StatsSchemaCache
{
    // Counts total achievements (number of achievement bits entries in the schema).
    // Source: <Steam>/appcache/stats/UserGameStatsSchema_<appid>.bin, which the
    // Steam client caches once a game has been loaded.
    //
    // Returns true when an exact achievement count was resolved (including 0 when
    // the game has no achievements); returns false if no local schema exists or
    // parsing failed, in which case callers should skip injection.
    //
    // Only successful parses are cached; missing files are not cached so future
    // queries retry after the game writes its schema on first launch.
    bool GetAchievementTotal(AppId_t appId, uint32_t& total);

    // Real local achievement unlock state, joined by schema internal_name:
    //   1. UserGameStatsSchema_<appid>.bin:
    //      stat node name = stat index in local archive; bits child name = bit
    //      index; bits child "name" field = achievement internal_name.
    //   2. UserGameStats_<steamid3>_<appid>.bin:
    //      cache -> <stat index> -> { data / pendingbits (unlock bitmask),
    //      AchievementTimes { <bit index> = unlock unix timestamp } }.
    //
    // Both files are cached by mtime so newly unlocked achievements show up
    // immediately on the next query.
    struct RealUnlock
    {
        bool     unlocked = false;
        uint32_t unlock_time = 0;   // Unix seconds; 0 when locked
    };

    // steamId3 is the low 32 bits of the 64-bit SteamID; passing 0 scans all
    // UserGameStats_*_<appid>.bin archives and selects the most recently modified
    // file (the active account's archive is updated on unlock).
    //
    // Returns true when a state map was resolved (may be empty if all locked);
    // returns false when schema/archive is missing or unreadable.
    bool GetRealUnlockState(AppId_t appId, uint32_t steamId3,
                            std::unordered_map<std::string, RealUnlock>& out);
}

#endif // STATSSCHEMACACHE_H
