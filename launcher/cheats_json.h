// The Cheats page's data (cheats-1211), for both launchers: the built-in list (built in, cheats_list.h) and the player's
// own .pnach files in <data folder>/cheats. The page only gets names and ids; toa.ini keeps the choice ([Cheats], config.cpp)
// and toa.exe reads it (src/cheats.cpp).
#pragma once

#include "json.h"
#include "util.h"
#include "../src/cheats_list.h"

namespace toa::cheats
{
inline json::Value pageJson(const fs::path &folder)
{
    json::Value builtin = json::Value::array();
    for (const Entry &entry : parseBuiltin(builtinText()))
        builtin.push(json::Value::object()
                         .set("id", entry.id)
                         .set("group", entry.group)
                         .set("name", entry.name)
                         .set("note", entry.note)
                         .set("choice", entry.choice));
    json::Value files = json::Value::array();
    json::Value problems = json::Value::object(); // name -> why toa.exe would not load it
    for (const std::string &name : listOwnFiles(folder))
    {
        files.push(name);
        if (const std::string why = fileProblem(folder / fs::path(name)); !why.empty())
            problems.set(name, why);
    }
    return json::Value::object()
        .set("builtin", std::move(builtin))
        .set("files", std::move(files))
        .set("problems", std::move(problems))
        .set("folder", utf8(folder))
        .set("max", static_cast<double>(kMaxOwnFiles));
}
}
