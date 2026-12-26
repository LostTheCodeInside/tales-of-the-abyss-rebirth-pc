#pragma once
// achievements.json (achievements-1224): what the player has earned, one file for both releases, in the player's data
// folder. The game writes it, the launcher only reads it. Nothing of it goes into a save.
//
//   { "format": 1,
//     "earned":   { "<id>": { "at": <unix time>, "disc": "SLUS-21386", "old": true } },
//     "progress": { "<id>": <number> },  the highest seen, for the page
//     "met":      [ <monster number> ],  bosses whose fight has begun once
//     "mystic":   [ <character 1..6> ],  who has used a Mystic Arte
//     "cheated":  [ "<16 hex>" ] }       saves made with cheats on (hash of the save's own records)
//
// Rules: earned never goes away; two files are joined, not replaced (two games open at once); ids, keys and values this
// build does not know stay as they are; a damaged file is put aside and the copy from the last start is used; a file that
// cannot be read or understood is never written over.
#include "../launcher/json.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace toa::achievements
{
    constexpr int kFormat = 1;
    constexpr size_t kMaxFileBytes = 1u << 20, kMaxCheated = 4096u, kMaxNames = 4096u;
    
    struct Earned
    {
        int64_t at = 0;
        std::string disc;
        bool old = false; // came with an earlier save
        bool operator==(const Earned &) const = default;
    };

    struct Data
    {
        std::map<std::string, Earned, std::less<>> earned;
        std::map<std::string, uint32_t, std::less<>> progress;
        std::set<uint16_t> met;
        std::set<uint8_t> mystic;
        std::vector<std::string> cheated;    // oldest first
        json::Value root = json::Value::object(); // the file as it was read: what is not known here is written back
        bool operator==(const Data &o) const
        {
            return earned == o.earned && progress == o.progress && met == o.met && mystic == o.mystic && cheated == o.cheated;
        }

        [[nodiscard]] bool has(std::string_view id) const { return earned.find(id) != earned.end(); }
        [[nodiscard]] bool isCheated(std::string_view key) const { return std::find(cheated.begin(), cheated.end(), key) != cheated.end(); }
        void addCheated(std::string key)
        {
            if (isCheated(key))
                return;
            cheated.push_back(std::move(key));
            if (cheated.size() > kMaxCheated)
                cheated.erase(cheated.begin(), cheated.end() - kMaxCheated);
        }
    };

    inline bool isKey(std::string_view s)
    {
        return s.size() == 16u && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
    }

    // Everything of `from` into `into`; true when `into` changed. The earlier time wins.
    inline bool join(Data &into, const Data &from)
    {
        const Data before = into;
        for (const auto &[id, e] : from.earned)
        {
            const auto [at, added] = into.earned.try_emplace(id, e);
            if (!added && e.at < at->second.at)
                at->second = e;
        }
        for (const auto &[id, n] : from.progress)
        {
            uint32_t &mine = into.progress[id];
            mine = std::max(mine, n);
        }
        into.met.insert(from.met.begin(), from.met.end());
        into.mystic.insert(from.mystic.begin(), from.mystic.end());
        for (const std::string &key : from.cheated)
            into.addCheated(key);
        return !(into == before);
    }

    enum class Parsed : uint8_t
    {
        Ok,
        Damaged,  // not JSON, or not an object
        Unknown,  // a newer build's file whose parts have another shape: leave it alone
    };

    namespace detail
    {
        // A member, or nullptr when it is not there (or null).
        inline const json::Value *member(const json::Value &object, std::string_view key)
        {
            const json::Value &v = object[key];
            return v.isNull() ? nullptr : &v;
        }
        inline std::optional<uint64_t> whole(const json::Value &v, uint64_t most)
        {
            if (v.type() != json::Value::Type::Number)
                return std::nullopt;
            const double n = v.number(-1.0);
            if (!(n >= 0.0) || n > static_cast<double>(most) || n != std::floor(n))
                return std::nullopt;
            return static_cast<uint64_t>(n);
        }
    }

    inline Parsed parse(std::string_view text, Data &out)
    {
        out = Data{};
        if (text.size() > kMaxFileBytes)
            return Parsed::Damaged;
        std::optional<json::Value> root = json::parse(text);
        if (!root || !root->isObject())
            return Parsed::Damaged;
        const json::Value *format = detail::member(*root, "format");
        const bool newer = format && format->number(0.0) > kFormat;
        const Parsed odd = newer ? Parsed::Unknown : Parsed::Damaged;
        if (!format || format->number(0.0) < 1.0)
            return Parsed::Damaged;
        if (const json::Value *v = detail::member(*root, "earned"))
        {
            if (!v->isObject())
                return odd;
            for (const auto &[id, e] : v->members())
            {
                if (!e.isObject())
                    return odd;
                Earned one;
                if (const json::Value *at = detail::member(e, "at"))
                    one.at = static_cast<int64_t>(detail::whole(*at, uint64_t{1} << 40).value_or(0u));
                if (const json::Value *disc = detail::member(e, "disc"); disc && disc->isString() && disc->string().size() <= 32u)
                    one.disc = disc->string();
                if (const json::Value *old = detail::member(e, "old"))
                    one.old = old->boolean();
                if (!id.empty() && id.size() <= 64u && out.earned.size() < kMaxNames)
                    out.earned.emplace(id, std::move(one));
            }
        }
        if (const json::Value *v = detail::member(*root, "progress"))
        {
            if (!v->isObject())
                return odd;
            for (const auto &[id, n] : v->members())
                if (const auto value = detail::whole(n, 0xFFFFFFFFu); value && !id.empty() && id.size() <= 64u && out.progress.size() < kMaxNames)
                    out.progress[id] = static_cast<uint32_t>(*value);
        }
        const auto numbers = [&](const char *key, uint64_t most, auto add) {
            const json::Value *v = detail::member(*root, key);
            if (!v)
                return true;
            if (!v->isArray())
                return false;
            for (const json::Value &n : v->items())
                if (const auto value = detail::whole(n, most))
                    add(*value);
            return true;
        };
        if (!numbers("met", 1023u, [&](uint64_t n) { out.met.insert(static_cast<uint16_t>(n)); }) ||
            !numbers("mystic", 6u, [&](uint64_t n) { if (n != 0u) out.mystic.insert(static_cast<uint8_t>(n)); }))
            return odd;
        if (const json::Value *v = detail::member(*root, "cheated"))
        {
            if (!v->isArray())
                return odd;
            for (const json::Value &key : v->items())
                if (key.isString() && isKey(key.string()))
                    out.addCheated(key.string());
        }
        out.root = std::move(*root);
        return Parsed::Ok;
    }

    inline std::string format(const Data &d)
    {
        json::Value root = d.root.isObject() ? d.root : json::Value::object();
        const json::Value *had = detail::member(root, "format");
        if (!had || had->number(0.0) < kFormat)
            root.set("format", kFormat);
        const auto object = [&](const char *key) {
            const json::Value *v = detail::member(root, key);
            return v && v->isObject() ? *v : json::Value::object();
        };
        json::Value earned = object("earned");
        for (const auto &[id, e] : d.earned)
        {
            const json::Value *was = detail::member(earned, id);
            json::Value one = was && was->isObject() ? *was : json::Value::object();
            one.set("at", static_cast<long long>(e.at));
            one.set("disc", e.disc);
            if (e.old)
                one.set("old", true);
            earned.set(id, std::move(one));
        }
        root.set("earned", std::move(earned));
        json::Value progress = object("progress");
        for (const auto &[id, n] : d.progress)
            progress.set(id, static_cast<unsigned long long>(n));
        root.set("progress", std::move(progress));
        json::Value met = json::Value::array(), mystic = json::Value::array(), cheated = json::Value::array();
        for (const uint16_t n : d.met)
            met.push(static_cast<int>(n));
        for (const uint8_t n : d.mystic)
            mystic.push(static_cast<int>(n));
        for (const std::string &key : d.cheated)
            cheated.push(key);
        root.set("met", std::move(met));
        root.set("mystic", std::move(mystic));
        root.set("cheated", std::move(cheated));
        return json::dump(root) + "\n";
    }
}
