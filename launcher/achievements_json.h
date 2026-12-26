// The Achievements page's data (achievements-1224), for the three launchers: the list built in (src/achievements_table.h)
// and what the game wrote into achievements.json in the player's data folder. Only read here, never written.
// A hidden one is only counted: its name does not leave this file.
#pragma once

#include "json.h"
#include "util.h"
#include "../src/achievements_file.h"
#include "../src/achievements_table.h"

#include <algorithm>

namespace toa::achievements
{
inline json::Value pageJson(const std::filesystem::path &folder)
{
    const Files files(folder);
    Data data;
    Read read = readFile(files.main, data);
    if (read == Read::Missing || read == Read::Damaged) // as the game does: the copy from an earlier start
    {
        const bool copy = readFile(files.copy, data) == Read::Ok;
        read = copy || read == Read::Missing ? Read::Ok : read;
    }
    uint32_t others = 0u;
    for (size_t i = 0u; i < kAll; ++i)
        others += data.has(kRows[i].id) ? 1u : 0u;
    json::Value groups = json::Value::array();
    for (size_t g = 0u; g < std::size(kGroups); ++g)
    {
        json::Value rows = json::Value::array(), marks = json::Value::array();
        int hidden = 0;
        for (size_t i = 0u; i < kCount; ++i)
        {
            const Row &row = kRows[i];
            if (row.group != g)
                continue;
            const auto at = data.earned.find(std::string_view(row.id));
            const bool got = at != data.earned.end();
            marks.push(got);
            if (!got && (row.hidden == Hidden::UntilEarned || (row.hidden == Hidden::UntilMet && !data.met.contains(row.boss))))
            {
                ++hidden;
                continue;
            }
            json::Value one = json::Value::object().set("id", row.id).set("name", row.name).set("text", row.text);
            if (got)
                one.set("at", static_cast<double>(at->second.at)).set("old", at->second.old);
            else if (row.target > 1u)
            {
                const auto most = data.progress.find(std::string_view(row.id));
                const uint32_t n = i == kAll ? others : most == data.progress.end() ? 0u : most->second;
                one.set("have", static_cast<double>(std::min(n, row.target))).set("target", static_cast<double>(row.target));
            }
            else if (!row.old)
                one.set("fresh", true); // an earlier save cannot tell
            rows.push(std::move(one));
        }
        groups.push(json::Value::object()
                        .set("id", kGroups[g].id)
                        .set("name", kGroups[g].name)
                        .set("text", kGroups[g].text)
                        .set("marks", std::move(marks))
                        .set("hidden", hidden)
                        .set("rows", std::move(rows)));
    }
    return json::Value::object().set("groups", std::move(groups)).set("read", read == Read::Ok);
}
}
