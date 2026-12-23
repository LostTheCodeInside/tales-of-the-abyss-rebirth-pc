#pragma once
// The log page's rows (backlog-1222): the lines of text_log.h under headings, wrapped to the page's width. Plain functions
// on the game's own letters (USA: one byte a letter, Japan: Shift-JIS), unit-tested without the game.
#include "text_log.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace toa::log_page
{
    struct Row
    {
        enum class Type : uint8_t
        {
            Heading, // `text`
            Text,    // `name` (where the speaker changes), `text`
            Choice,  // `options`, `picked`
        };
        Type type = Type::Text;
        bool system = false; // found / received ...: its own colour
        std::string name, text;
        std::vector<std::string> options;
        int picked = -1; // which of `options`, -1: none of them
    };
    struct Words
    {
        std::string skit, skipped, battle, worldMap, onlySkipped; // "Skit: ", ", skipped", ...
    };
    using Width = std::function<float(const std::string &)>;

    inline bool isLead(uint8_t c, bool sjis) { return sjis && ((c >= 0x81u && c <= 0x9Fu) || (c >= 0xE0u && c <= 0xFCu)); }
    // Bytes of the letter or button icon at `i`.
    inline size_t letterSize(const std::string &s, size_t i, bool sjis)
    {
        const uint8_t c = static_cast<uint8_t>(s[i]);
        return std::min<size_t>(c == 0x0Bu || isLead(c, sjis) ? 2u : 1u, s.size() - i);
    }

    // A line break that ends a sentence is the writer's; any other one is there for the width of the game's window.
    inline bool endsSentence(const std::string &s, bool sjis)
    {
        if (sjis && s.size() >= 2u)
        {
            const std::string last = s.substr(s.size() - 2u);
            if (last == "\x81\x42" || last == "\x81\x48" || last == "\x81\x49" || last == "\x81\x63" || last == "\x81\x76" || last == "\x81\x78")
                return true; // full stop, ?, !, ..., closing brackets
        }
        const char c = s.empty() ? '\0' : s.back();
        return c == '.' || c == '!' || c == '?' || c == '"' || c == ')' || c == ':';
    }
    inline std::vector<std::string> split(const std::string &s)
    {
        std::vector<std::string> out(1);
        for (const char c : s)
            if (c == '\n')
                out.emplace_back();
            else
                out.back() += c;
        return out;
    }
    inline std::vector<std::string> paragraphs(const std::string &s, bool sjis)
    {
        std::vector<std::string> out;
        bool join = false;
        for (std::string line : split(s))
        {
            while (!line.empty() && line.back() == ' ')
                line.pop_back();
            while (!line.empty() && line.front() == ' ')
                line.erase(0u, 1u);
            if (line.empty())
            {
                join = false;
                continue;
            }
            if (join && !sjis) // Japanese has no spaces and often no full stop there: the game's own breaks stay
                out.back() += " " + line;
            else
                out.push_back(line);
            join = !endsSentence(line, sjis);
        }
        return out;
    }
    // At spaces, a word wider than the row (and Japanese text, which has none) between letters.
    inline void wrap(const std::string &s, float room, const Width &width, bool sjis, std::vector<std::string> &out)
    {
        std::string row;
        size_t space = std::string::npos; // in `row`
        for (size_t i = 0u; i < s.size();)
        {
            const size_t n = letterSize(s, i, sjis);
            const std::string letter = s.substr(i, n);
            i += n;
            if (!row.empty() && letter != " " && width(row + letter) > room)
            {
                const size_t cut = space != std::string::npos ? space : row.size();
                std::string rest = row.substr(cut);
                row.resize(cut);
                rest.erase(0u, rest.empty() || rest.front() != ' ' ? 0u : 1u);
                out.push_back(row);
                row = rest;
                space = std::string::npos;
            }
            if (letter == " ")
            {
                if (row.empty())
                    continue;
                space = row.size();
            }
            row += letter;
        }
        while (!row.empty() && row.back() == ' ')
            row.pop_back();
        if (!row.empty())
            out.push_back(row);
    }

    inline std::string heading(const text_log::Line &line, const Words &words)
    {
        using text_log::Kind;
        if (line.kind != Kind::Skit && line.kind != Kind::Battle && !line.here) // a scene somewhere: only the line, no name
            return line.skipped ? words.onlySkipped : std::string();
        std::string out = line.kind == Kind::Skit ? words.skit + line.place : line.kind == Kind::Battle ? words.battle : line.place.empty() ? words.worldMap : line.place;
        return line.skipped ? out + words.skipped : out;
    }

    // `room`: the text column. `gap`: between two options in a row.
    inline std::vector<Row> makeRows(const std::vector<text_log::Line> &lines, float room, float headingRoom, float gap, const Width &width, const Words &words, bool sjis)
    {
        std::vector<Row> out;
        std::string last, speaker;
        for (const text_log::Line &line : lines)
        {
            if (const std::string now = heading(line, words); now != last)
            {
                last = now;
                speaker.clear();
                std::vector<std::string> fit;
                wrap(now, headingRoom, width, sjis, fit);
                Row row;
                row.type = Row::Type::Heading;
                row.text = fit.empty() ? now : fit.front();
                out.push_back(row);
            }
            std::vector<std::string> texts = split(line.text), options;
            const size_t count = line.kind == text_log::Kind::Choice ? std::min<size_t>(static_cast<size_t>(std::max(line.options, 0)), texts.size()) : 0u;
            options.assign(texts.end() - static_cast<std::ptrdiff_t>(count), texts.end());
            texts.resize(texts.size() - count);
            std::string body;
            for (const std::string &t : texts)
                body += (body.empty() ? "" : "\n") + t;
            std::vector<std::string> wrapped;
            for (const std::string &p : paragraphs(body, sjis))
                wrap(p, room, width, sjis, wrapped);
            for (size_t i = 0u; i < wrapped.size(); ++i)
            {
                Row row;
                row.system = line.kind == text_log::Kind::System;
                if (i == 0u && line.name != speaker)
                    row.name = speaker = line.name;
                row.text = wrapped[i];
                out.push_back(row);
            }
            Row row;
            row.type = Row::Type::Choice;
            float used = 0.0f;
            for (size_t i = 0u; i < options.size(); ++i)
            {
                std::string option = options[i];
                option.erase(0u, std::min(option.find_first_not_of(' '), option.size()));
                std::vector<std::string> fit;
                wrap(option, room - gap, width, sjis, fit);
                option = fit.empty() ? option : fit.front();
                const float w = width(option) + gap;
                if (!row.options.empty() && used + w > room)
                {
                    out.push_back(row);
                    row.options.clear();
                    row.picked = -1;
                    used = 0.0f;
                }
                if (static_cast<int>(i) == line.picked)
                    row.picked = static_cast<int>(row.options.size());
                row.options.push_back(option);
                used += w;
            }
            if (!row.options.empty())
                out.push_back(row);
            if (count != 0u)
                speaker.clear();
        }
        return out;
    }
}
