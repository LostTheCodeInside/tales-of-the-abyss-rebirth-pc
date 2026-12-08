// update_common.cpp - the launcher's updates from GitHub releases, the parts that are the same on every system.
//
// The check asks api.github.com for the latest release (drafts and pre-releases are never "latest"). An install
// downloads the release's SHA256SUMS.txt and its signature SHA256SUMS.txt.sig first, and goes on only when the
// signature is good for the public key compiled in (release_key.inc; tools/release_key.ps1, tools/sign_release.ps1).
// Then, in this order: update-manifest.txt (every file of the release and its SHA-256) must be the signed one;
// TalesOfTheAbyss-<version>-win.zip is hashed as it arrives and must be the signed one; its entry list (tar -tf)
// may hold only the manifest's files, which must all be files a release has (allowed()); only then is it unpacked,
// into update\files\, where every file must be a plain file with the manifest's SHA-256 and nothing else may be;
// and its CHANGELOG.md must be the version the tag names (an old signed release under a newer tag is refused).
// Files are swapped inside the game folder: the old file is kept as <name>.old (a hard link, or a copy) and the new
// one is renamed over it, so no file is missing meanwhile; the launcher goes last; a step that fails puts every file
// back. The .old files and the update folder go at the next start. Settings, saves, states, the shader cache, the
// disc files, logs and texture packs (textures/) are never touched. Every network step has timeouts and a size limit, and uses HTTPS only.
#include "update_impl.h"
#include <algorithm>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <set>
#include <system_error>

namespace update
{
    const char *const kRepo = "LostTheCodeInside/tales-of-the-abyss-rebirth-pc";

    namespace
    {
        constexpr long long kZipCap = 512ll << 20;       // the download
        constexpr long long kFileCap = 1024ll << 20;     // one unpacked file (toa.exe is ~380 MB)
        constexpr long long kUnpackedCap = 2048ll << 20; // all of them
        constexpr size_t kMaxFiles = 2000;
        constexpr size_t kListingCap = 4u << 20;

        // the files a release has by exact name (tools/package_release.ps1): the top of the game folder, and single files in
        // folders the release does not own (kFileDirs: anything else the player keeps there is never touched)
        const char *const kTopFiles[] = {"toa.exe",      "toa_launcher.exe", "SDL3.dll",  "pcsx2gs.dll",
                                         "CHANGELOG.md", "LICENSE",          "PLAYING.md", "README.txt",
                                         "recomplauncher.json", "models/realesr-animevideov3.toaesr"};
        const char *const kFileDirs[] = {"models"}; // the folders of kTopFiles' deeper names: plain folders only
        // the folders a release owns: whatever is in them comes from the release
        const char *const kTrees[] = {"launcher-ui", "resources", "licenses"};
        constexpr const char *kLauncher = "toa_launcher.exe";
        // the player's own folders: a package entry in one is refused even if a later list names it (texture packs and
        // their dumps live in textures/SLUS-21386/; compared without case, as Windows names are)
        const char *const kUserDirs[] = {"textures"};

        std::vector<std::string> split(const std::string &rel)
        {
            std::vector<std::string> parts;
            size_t start = 0;
            for (;;)
            {
                const size_t slash = rel.find('/', start);
                parts.push_back(rel.substr(start, slash == std::string::npos ? std::string::npos : slash - start));
                if (slash == std::string::npos)
                    return parts;
                start = slash + 1;
            }
        }

        bool iequal(const std::string &a, const std::string &b)
        {
            return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y)
                                                      { return std::tolower(static_cast<unsigned char>(x)) ==
                                                               std::tolower(static_cast<unsigned char>(y)); });
        }

        // One name of a path: plain characters, no leading or trailing dot (Windows drops trailing dots), no device
        // name (CON, NUL, COM1, ... with any extension), never "<x>.old" (that is the swap's own second name).
        bool plainName(const std::string &name)
        {
            if (name.empty() || name.size() > 64 || name.front() == '.' || name.back() == '.')
                return false;
            for (char c : name)
                if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_'))
                    return false;
            const std::string stem = name.substr(0, name.find('.'));
            static const char *const devices[] = {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"};
            for (const char *d : devices)
                if (iequal(stem, d))
                    return false;
            if (stem.size() == 4 && (iequal(stem.substr(0, 3), "COM") || iequal(stem.substr(0, 3), "LPT")) &&
                std::isdigit(static_cast<unsigned char>(stem[3])))
                return false;
            return !(name.size() > 4 && iequal(name.substr(name.size() - 4), ".old"));
        }

        bool plainPath(const std::string &rel, size_t maxDepth)
        {
            if (rel.empty() || rel.size() > 200)
                return false;
            const std::vector<std::string> parts = split(rel);
            if (parts.size() > maxDepth)
                return false;
            return std::all_of(parts.begin(), parts.end(), plainName);
        }

        std::string lowered(std::string s)
        {
            for (char &c : s)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return s;
        }

        std::string generic(const fs::path &p)
        {
            const std::u8string u = p.generic_u8string();
            return std::string(u.begin(), u.end());
        }

        fs::path pathOf(const std::string &rel) // rel: allowed(), so plain ASCII
        {
            return fs::path(std::u8string(rel.begin(), rel.end()));
        }

        // test mode: a file the swap fails on (only with the local test server)
        // (TOA_UPDATE_TEST_CRASH: the process ends there, as on a power loss)
        bool failHere([[maybe_unused]] const std::string &rel)
        {
#ifndef TOA_UPDATE_TESTING
            return false;
#else
            if (!sys::testMode())
                return false;
            if (const char *crash = std::getenv("TOA_UPDATE_TEST_CRASH"); crash && rel == crash)
                std::_Exit(9);
            const char *at = std::getenv("TOA_UPDATE_TEST_FAIL");
            return at && rel == at;
#endif
        }

        // test mode: the process ends after rel's old file got its .old name and before the new one is in
        void crashMid([[maybe_unused]] const std::string &rel)
        {
#ifdef TOA_UPDATE_TESTING
            if (const char *at = std::getenv("TOA_UPDATE_TEST_CRASH_MID"); at && rel == at && sys::testMode())
                std::_Exit(9);
#endif
        }

        // a limit, which test mode may lower (TOA_UPDATE_TEST_<name>) to reach it with small test packages
        long long limit([[maybe_unused]] const char *name, long long value)
        {
#ifdef TOA_UPDATE_TESTING
            if (const char *v = std::getenv(name); v && sys::testMode())
                return std::atoll(v);
#endif
            return value;
        }

        bool readFile(const fs::path &path, size_t cap, std::string &out)
        {
            std::ifstream in(path, std::ios::binary);
            if (!in)
                return false;
            out.clear();
            char buffer[65536];
            while (in.read(buffer, sizeof buffer), in.gcount() > 0)
            {
                out.append(buffer, static_cast<size_t>(in.gcount()));
                if (out.size() > cap)
                    return false;
            }
            return true;
        }

        void makeWritable(const fs::path &path)
        {
            std::error_code ec;
            fs::permissions(path, fs::perms::owner_write, fs::perm_options::add, ec);
        }

    }

    // ---- versions, GitHub's JSON, SHA256SUMS.txt, CHANGELOG.md ---------------------------------------------------

    std::vector<int> versionParts(const std::string &v)
    {
        std::vector<int> parts;
        size_t i = !v.empty() && (v[0] == 'v' || v[0] == 'V') ? 1 : 0;
        while (i < v.size() && std::isdigit(static_cast<unsigned char>(v[i])) && parts.size() < 8)
        {
            int n = 0;
            while (i < v.size() && std::isdigit(static_cast<unsigned char>(v[i])))
                n = std::min(n * 10 + (v[i++] - '0'), 1000000);
            parts.push_back(n);
            if (i < v.size() && v[i] == '.')
                i++;
            else
                break;
        }
        return parts;
    }

    bool validTag(const std::string &tag)
    {
        // v1.2.3: three numbers of at most four digits
        size_t i = !tag.empty() && tag[0] == 'v' ? 1 : 0;
        for (int part = 0; part < 3; part++)
        {
            const size_t start = i;
            while (i < tag.size() && std::isdigit(static_cast<unsigned char>(tag[i])))
                i++;
            if (i == start || i - start > 4)
                return false;
            if (part < 2)
            {
                if (i >= tag.size() || tag[i] != '.')
                    return false;
                i++;
            }
        }
        return i == tag.size();
    }

    std::string withoutV(const std::string &tag)
    {
        return !tag.empty() && (tag[0] == 'v' || tag[0] == 'V') ? tag.substr(1) : tag;
    }

    bool newer(const std::string &a, const std::string &b)
    {
        std::vector<int> x = versionParts(a), y = versionParts(b);
        const size_t n = std::max(x.size(), y.size());
        x.resize(n);
        y.resize(n);
        return x > y;
    }

    bool configured() { return sys::keyReady(); }

    std::string releasePage() { return std::string("https://github.com/") + kRepo + "/releases/latest"; }

    // \" and \\ are unescaped, nothing else (tag names are plain)
    std::string jsonField(const std::string &j, const char *key)
    {
        int depth = 0;
        bool value = false; // after "key": at depth 1
        std::string s, lastKey;
        for (size_t i = 0; i < j.size(); i++)
        {
            const char c = j[i];
            if (c == '"')
            {
                s.clear();
                for (i++; i < j.size() && j[i] != '"'; i++)
                {
                    if (j[i] == '\\' && i + 1 < j.size())
                        i++;
                    s += j[i];
                }
                if (depth != 1)
                    continue;
                if (!value)
                    lastKey = s;
                else if (lastKey == key)
                    return s;
                else
                    value = false;
            }
            else if (c == ':' && depth == 1)
                value = true;
            else if (c == ',' && depth == 1)
                value = false;
            else if (c == '{' || c == '[')
                depth++;
            else if (c == '}' || c == ']')
                depth--;
        }
        return "";
    }

    std::string listedHash(const std::string &sums, const std::string &name)
    {
        size_t p = 0;
        while (p < sums.size())
        {
            const size_t e = sums.find('\n', p);
            std::string line = sums.substr(p, e == std::string::npos ? std::string::npos : e - p);
            p = e == std::string::npos ? sums.size() : e + 1;
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            if (line.size() != 66 + name.size() || line.compare(64, 2, "  ") != 0 || line.compare(66, std::string::npos, name) != 0)
                continue;
            std::string h = line.substr(0, 64);
            for (char &c : h)
            {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (!std::isxdigit(static_cast<unsigned char>(c)))
                    return "";
            }
            return h;
        }
        return "";
    }

    std::string hex(const unsigned char *bytes, size_t count)
    {
        static const char digits[] = "0123456789abcdef";
        std::string s;
        for (size_t i = 0; i < count; i++)
        {
            s += digits[bytes[i] >> 4];
            s += digits[bytes[i] & 15];
        }
        return s;
    }

    std::string changelogVersion(const std::string &text)
    {
        size_t p = 0;
        while (p < text.size())
        {
            size_t e = text.find('\n', p);
            if (e == std::string::npos)
                e = text.size();
            if (e - p > 3 && text.compare(p, 3, "## ") == 0 && std::isdigit(static_cast<unsigned char>(text[p + 3])))
            {
                size_t n = p + 3;
                while (n < e && !std::isspace(static_cast<unsigned char>(text[n])))
                    n++;
                return text.substr(p + 3, n - p - 3);
            }
            p = e + 1;
        }
        return "";
    }

    // ---- a release's notes, for the launcher's pop-up ----------------------------------------------------------------
    namespace
    {
        const size_t kNoteChars = 16384; // of GitHub's text decoded: plenty for 4 KB of notes, a bound on the work
        const size_t kLineChars = 1024;  // of one line

        void putUtf8(std::string &o, char32_t c)
        {
            if (c < 0x80)
                o += static_cast<char>(c);
            else if (c < 0x800)
            {
                o += static_cast<char>(0xC0 | (c >> 6));
                o += static_cast<char>(0x80 | (c & 0x3F));
            }
            else if (c < 0x10000)
            {
                o += static_cast<char>(0xE0 | (c >> 12));
                o += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
                o += static_cast<char>(0x80 | (c & 0x3F));
            }
            else
            {
                o += static_cast<char>(0xF0 | (c >> 18));
                o += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
                o += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
                o += static_cast<char>(0x80 | (c & 0x3F));
            }
        }

        // the UTF-8 character at s[i] (i moves past it); a broken one is U+FFFD
        char32_t getUtf8(const std::string &s, size_t &i)
        {
            const unsigned char c = static_cast<unsigned char>(s[i++]);
            if (c < 0x80)
                return c;
            const int n = c >= 0xC2 && c < 0xE0 ? 1 : c >= 0xE0 && c < 0xF0 ? 2 : c >= 0xF0 && c < 0xF5 ? 3 : 0;
            if (!n)
                return 0xFFFD;
            char32_t v = c & (0x3F >> n);
            for (int k = 0; k < n; k++)
            {
                if (i >= s.size() || (static_cast<unsigned char>(s[i]) & 0xC0) != 0x80)
                    return 0xFFFD;
                v = v << 6 | (static_cast<unsigned char>(s[i++]) & 0x3F);
            }
            const char32_t least[4] = {0, 0x80, 0x800, 0x10000};
            return v < least[n] || v > 0x10FFFF || (v >= 0xD800 && v < 0xE000) ? 0xFFFD : v;
        }

        // four hex digits at j[i] (i moves past them)
        bool hex4(const std::string &j, size_t &i, size_t e, char32_t &v)
        {
            if (i > e || e - i < 4)
                return false;
            v = 0;
            for (int k = 0; k < 4; k++)
            {
                const char h = j[i + k];
                const int d = h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10 : h >= 'A' && h <= 'F' ? h - 'A' + 10 : -1;
                if (d < 0)
                    return false;
                v = v << 4 | static_cast<char32_t>(d);
            }
            i += 4;
            return true;
        }

        // the JSON string j[i, e) (between its quotes), escapes decoded
        std::u32string jsonDecode(const std::string &j, size_t i, size_t e)
        {
            std::u32string o;
            while (i < e && o.size() < kNoteChars)
            {
                if (j[i] != '\\')
                {
                    o += getUtf8(j, i);
                    continue;
                }
                if (++i >= e)
                    break;
                const char c = j[i++];
                if (c == 'n')
                    o += U'\n';
                else if (c == 't')
                    o += U'\t';
                else if (c == 'r')
                    o += U'\r';
                else if (c == 'b' || c == 'f')
                {
                }
                else if (c == 'u')
                {
                    char32_t v;
                    if (!hex4(j, i, e, v))
                    {
                        o += 0xFFFD;
                        continue;
                    }
                    if (v >= 0xD800 && v < 0xDC00) // the first half of a pair
                    {
                        char32_t lo = 0;
                        const size_t back = i;
                        if (e - i >= 6 && j[i] == '\\' && j[i + 1] == 'u' && (i += 2, hex4(j, i, e, lo)) && lo >= 0xDC00 && lo < 0xE000)
                            v = 0x10000 + ((v - 0xD800) << 10) + (lo - 0xDC00);
                        else
                        {
                            i = back;
                            v = 0xFFFD;
                        }
                    }
                    else if (v >= 0xDC00 && v < 0xE000)
                        v = 0xFFFD;
                    o += v;
                }
                else
                    o += static_cast<char32_t>(static_cast<unsigned char>(c)); // \" \\ \/ (and anything else) as itself
            }
            return o;
        }

        // the string value of key in the outermost object, decoded; false if there is none
        bool jsonText(const std::string &j, const char *key, std::u32string &out)
        {
            int depth = 0;
            bool value = false;
            std::string lastKey;
            for (size_t i = 0; i < j.size(); i++)
            {
                const char c = j[i];
                if (c == '"')
                {
                    const size_t a = ++i;
                    for (; i < j.size() && j[i] != '"'; i++)
                        if (j[i] == '\\')
                            i++;
                    const size_t e = std::min(i, j.size());
                    if (depth != 1)
                        continue;
                    if (!value)
                    {
                        lastKey = j.substr(a, e - a);
                        continue;
                    }
                    value = false;
                    if (lastKey == key)
                    {
                        out = jsonDecode(j, a, e);
                        return true;
                    }
                }
                else if (c == ':' && depth == 1)
                    value = true;
                else if (c == ',' && depth == 1)
                    value = false;
                else if (c == '{' || c == '[')
                    depth++;
                else if (c == '}' || c == ']')
                    depth--;
            }
            return false;
        }

        // never drawn: control characters and the invisible ones (zero-width, joiners, direction marks and overrides,
        // tags, variation selectors, fillers), which could hide or reorder what the notes say
        bool hiddenChar(char32_t c)
        {
            return c < 0x20 || (c >= 0x7F && c < 0xA0) || c == 0xAD || c == 0x34F || c == 0x61C || c == 0x115F || c == 0x1160 ||
                   c == 0x17B4 || c == 0x17B5 || (c >= 0x180B && c <= 0x180F) || (c >= 0x200B && c <= 0x200F) ||
                   (c >= 0x2028 && c <= 0x202E) || (c >= 0x2060 && c <= 0x206F) || c == 0x3164 || (c >= 0xFE00 && c <= 0xFE0F) ||
                   c == 0xFEFF || c == 0xFFA0 || (c >= 0xFFF0 && c <= 0xFFFB) || (c >= 0xE0000 && c <= 0xE0FFF);
        }

        bool asciiPunct(char32_t c) { return c < 0x80 && std::ispunct(static_cast<int>(c)); }
        bool asciiAlpha(char32_t c) { return c < 0x80 && std::isalpha(static_cast<int>(c)); }

        // one line's inline markdown: [text](link) and ![text](image) keep the text, <https://...> its address;
        // emphasis and code marks, ~~ and HTML tags go; \* and the like are the character itself
        std::u32string inlinePlain(const std::u32string &s)
        {
            std::u32string o;
            size_t skipAt = std::u32string::npos, skipTo = 0; // a link's "](...)" after its text
            for (size_t i = 0; i < s.size(); i++)
            {
                if (i == skipAt)
                {
                    i = skipTo;
                    skipAt = std::u32string::npos;
                    continue;
                }
                const char32_t c = s[i];
                if (c == U'\\' && i + 1 < s.size() && asciiPunct(s[i + 1]))
                {
                    o += s[++i];
                    continue;
                }
                if (c == U'`' || c == U'*')
                    continue;
                if (c == U'~' && i + 1 < s.size() && s[i + 1] == U'~')
                {
                    i++;
                    continue;
                }
                if (c == U'!' && i + 1 < s.size() && s[i + 1] == U'[')
                    continue;
                if (c == U'[' && skipAt == std::u32string::npos)
                {
                    const size_t mid = s.find(U"](", i + 1);
                    const size_t end = mid == std::u32string::npos ? mid : s.find(U')', mid + 2);
                    if (end != std::u32string::npos)
                    {
                        skipAt = mid;
                        skipTo = end;
                        continue;
                    }
                }
                if (c == U'<' && i + 1 < s.size() && (s[i + 1] == U'/' || s[i + 1] == U'!' || asciiAlpha(s[i + 1])))
                {
                    const size_t end = s.find(U'>', i + 1);
                    if (end != std::u32string::npos)
                    {
                        const std::u32string in = s.substr(i + 1, end - i - 1);
                        if (in.compare(0, 7, U"http://") == 0 || in.compare(0, 8, U"https://") == 0)
                            o += in;
                        i = end;
                        continue;
                    }
                }
                o += c;
            }
            return o;
        }

        void trim(std::u32string &s)
        {
            const size_t a = s.find_first_not_of(U' ');
            if (a == std::u32string::npos)
            {
                s.clear();
                return;
            }
            s.erase(0, a);
            while (!s.empty() && s.back() == U' ')
                s.pop_back();
        }
    }

    std::string releaseNotes(const std::string &json, size_t maxBytes)
    {
        std::u32string body;
        if (!jsonText(json, "body", body))
            return "";
        std::string out, last; // last: the kind of line put out last ("" blank or nothing yet, "- ", "p")
        bool fence = false;
        size_t p = 0;
        while (p < body.size())
        {
            size_t e = body.find(U'\n', p);
            if (e == std::u32string::npos)
                e = body.size();
            std::u32string line;
            for (size_t i = p; i < e && line.size() < kLineChars; i++)
            {
                const char32_t c = body[i] == U'\t' ? U' ' : body[i];
                if (!hiddenChar(c))
                    line += c;
            }
            p = e + 1;
            const size_t indent = line.find_first_not_of(U' ');
            trim(line);
            if (line.empty())
            {
                if (!last.empty() && out.size() < maxBytes)
                    out += '\n';
                last.clear();
                continue;
            }
            if (line.compare(0, 3, U"```") == 0 || line.compare(0, 3, U"~~~") == 0)
            {
                fence = !fence;
                continue;
            }
            std::string kind = "p", prefix;
            if (!fence)
            {
                if (line[0] == U'#') // a heading, any level
                {
                    const size_t h = line.find_first_not_of(U'#');
                    if (h != std::u32string::npos && h <= 6 && line[h] == U' ')
                    {
                        line.erase(0, h + 1);
                        kind = prefix = "### ";
                    }
                }
                while (!line.empty() && line[0] == U'>') // a quote: its text
                {
                    line.erase(0, 1);
                    trim(line);
                }
                bool rule = line.size() >= 3;
                for (char32_t c : line)
                    rule = rule && (c == line[0] && (c == U'-' || c == U'*' || c == U'_'));
                if (rule)
                    continue;
                if (line.size() > 1 && (line[0] == U'-' || line[0] == U'*' || line[0] == U'+') && line[1] == U' ')
                {
                    line.erase(0, 2);
                    kind = prefix = "- ";
                }
                else if (kind == "p" && last == "- " && indent >= 2)
                    prefix = "  "; // the bullet's text goes on
                line = inlinePlain(line);
                trim(line);
                if (line.empty())
                    continue;
            }
            std::string text = prefix;
            for (char32_t c : line)
                putUtf8(text, c);
            text += '\n';
            if (kind == "### " && !last.empty())
                text = "\n" + text;
            if (out.size() + text.size() > maxBytes) // cut: what is left is on the release page
            {
                if (!out.empty() && out.back() != '\n')
                    out += '\n';
                if (!last.empty())
                    out += '\n';
                putUtf8(out, 0x2026);
                out += '\n';
                break;
            }
            out += text;
            last = prefix == "  " ? "- " : kind;
        }
        while (!out.empty() && out.back() == '\n')
            out.pop_back();
        return out;
    }

    // ---- the package -------------------------------------------------------------------------------------------------

    bool allowed(const std::string &rel)
    {
        if (!plainPath(rel, 6))
            return false;
        if (std::any_of(std::begin(kTopFiles), std::end(kTopFiles), [&](const char *t) { return rel == t; }))
            return true;
        const std::vector<std::string> parts = split(rel);
        std::string first = parts.empty() ? std::string() : parts[0];
        std::transform(first.begin(), first.end(), first.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        if (std::any_of(std::begin(kUserDirs), std::end(kUserDirs), [&](const char *t) { return first == t; }))
            return false;
        if (parts.size() == 1)
            return false;
        return std::any_of(std::begin(kTrees), std::end(kTrees), [&](const char *t) { return parts[0] == t; });
    }

    bool skipped(const std::string &rel)
    {
        return (rel == "shadercache" || rel.rfind("shadercache/", 0) == 0) && plainPath(rel, 4);
    }

    bool parseManifest(const std::string &text, std::map<std::string, std::string> &files, std::string &error)
    {
        files.clear();
        std::set<std::string> folded; // Windows names ignore case: two entries may not differ only in case
        size_t p = 0;
        while (p < text.size())
        {
            const size_t e = text.find('\n', p);
            std::string line = text.substr(p, e == std::string::npos ? std::string::npos : e - p);
            p = e == std::string::npos ? text.size() : e + 1;
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            if (line.empty())
                continue;
            if (line.size() < 67 || line.compare(64, 2, "  ") != 0)
            {
                error = "the file list has a bad line";
                return false;
            }
            std::string hash = line.substr(0, 64);
            const std::string rel = line.substr(66);
            for (char &c : hash)
            {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (!std::isxdigit(static_cast<unsigned char>(c)))
                {
                    error = "the file list has a bad line";
                    return false;
                }
            }
            if (!allowed(rel))
            {
                error = "the package holds a file a release never has: " + rel.substr(0, 80);
                return false;
            }
            if (!folded.insert(lowered(rel)).second || files.size() >= kMaxFiles)
            {
                error = "the file list names a file twice: " + rel;
                return false;
            }
            files[rel] = hash;
        }
        for (const char *need : {"toa.exe", kLauncher, "CHANGELOG.md"})
            if (!files.count(need))
            {
                error = std::string("the package has no ") + need;
                return false;
            }
        return true;
    }

    bool checkListing(const std::string &listing, const std::map<std::string, std::string> &files, std::string &error)
    {
        if (listing.size() > kListingCap)
        {
            error = "the package lists too many files";
            return false;
        }
        std::set<std::string> folders, seen;
        for (const auto &[rel, hash] : files)
            for (size_t slash = rel.find('/'); slash != std::string::npos; slash = rel.find('/', slash + 1))
                folders.insert(rel.substr(0, slash));
        size_t p = 0, entries = 0;
        while (p < listing.size())
        {
            const size_t e = listing.find('\n', p);
            std::string entry = listing.substr(p, e == std::string::npos ? std::string::npos : e - p);
            p = e == std::string::npos ? listing.size() : e + 1;
            if (!entry.empty() && entry.back() == '\r')
                entry.pop_back();
            if (entry.empty())
                continue;
            if (++entries > kMaxFiles * 2)
            {
                error = "the package lists too many files";
                return false;
            }
            const bool folder = entry.back() == '/';
            const std::string name = folder ? entry.substr(0, entry.size() - 1) : entry;
            bool ok;
            if (skipped(name))
                ok = true;
            else if (folder)
                ok = folders.count(name) > 0;
            else
                ok = files.count(name) > 0 && seen.insert(name).second;
            if (!ok)
            {
                error = "the package holds an unexpected entry: " + entry.substr(0, 80);
                return false;
            }
        }
        for (const auto &[rel, hash] : files)
            if (!seen.count(rel))
            {
                error = "the package is missing " + rel;
                return false;
            }
        return true;
    }

    bool checkStaging(const fs::path &staging, const std::map<std::string, std::string> &files, std::string &error)
    {
        std::error_code ec;
        std::set<std::string> found;
        long long total = 0;
        fs::recursive_directory_iterator it(staging, fs::directory_options::none, ec), end;
        for (; !ec && it != end; it.increment(ec))
        {
            const fs::file_status status = it->symlink_status(ec);
            if (ec)
                break;
            const std::string rel = generic(it->path().lexically_relative(staging));
            if (ec)
                break;
            if (fs::is_directory(status))
                continue;
            if (!fs::is_regular_file(status))
            {
                error = "the package holds something other than files: " + rel.substr(0, 80);
                return false;
            }
            const auto listed = files.find(rel);
            if (listed == files.end())
            {
                error = "the package unpacked an unexpected file: " + rel.substr(0, 80);
                return false;
            }
            const long long size = static_cast<long long>(fs::file_size(it->path(), ec));
            total += size;
            if (ec || size > kFileCap || total > kUnpackedCap)
            {
                error = "the package is larger than a release can be";
                return false;
            }
            std::string sha;
            if (!sys::sha256File(it->path(), sha) || sha != listed->second)
            {
                error = "a file in the package is damaged: " + rel;
                return false;
            }
            found.insert(rel);
        }
        if (ec)
        {
            error = "couldn't read the unpacked files";
            return false;
        }
        if (found.size() != files.size())
        {
            error = "the package did not unpack every file";
            return false;
        }
        return true;
    }

    std::vector<std::string> staleFiles(const fs::path &dir, const std::map<std::string, std::string> &files)
    {
        // Windows names ignore case: a file renamed only in case between releases is the same file, not a stale one
        std::set<std::string> keep;
        for (const auto &[rel, hash] : files)
            keep.insert(lowered(rel));
        std::vector<std::string> stale;
        for (const char *tree : kTrees)
        {
            std::error_code ec;
            fs::recursive_directory_iterator it(dir / tree, fs::directory_options::none, ec), end;
            for (; !ec && it != end && stale.size() < kMaxFiles; it.increment(ec))
            {
                const fs::file_status status = it->symlink_status(ec);
                if (ec || !fs::is_regular_file(status))
                    continue;
                const std::string rel = generic(it->path().lexically_relative(dir));
                if (!ec && allowed(rel) && !keep.count(lowered(rel)))
                    stale.push_back(rel);
            }
        }
        return stale;
    }

    bool verboseListing(const std::string &tvf, std::string &names, unsigned long long &bytes, std::string &error)
    {
        names.clear();
        bytes = 0;
        if (tvf.size() > kListingCap)
        {
            error = "the package's file list is too long";
            return false;
        }
        size_t p = 0;
        while (p < tvf.size())
        {
            size_t e = tvf.find('\n', p);
            if (e == std::string::npos)
                e = tvf.size();
            std::vector<std::string> fields;
            std::string field;
            for (size_t i = p; i <= e; i++)
            {
                const char c = i < e ? tvf[i] : ' ';
                if (c == ' ' || c == '\t' || c == '\r')
                {
                    if (!field.empty())
                        fields.push_back(field);
                    field.clear();
                }
                else
                    field += c;
            }
            p = e + 1;
            if (fields.empty())
                continue;
            const std::string &size = fields.size() == 9 ? fields[4] : std::string();
            if (size.empty() || (fields[0][0] != '-' && fields[0][0] != 'd') || size.size() > 12 || !std::all_of(size.begin(), size.end(), [](char c) { return c >= '0' && c <= '9'; }))
            {
                error = "couldn't read the package's file list";
                return false;
            }
            const unsigned long long n = std::stoull(size);
            if (n > static_cast<unsigned long long>(limit("TOA_UPDATE_TEST_FILE_CAP", kFileCap)))
            {
                error = "a file in the package is too big: " + fields.back();
                return false;
            }
            bytes += n;
            if (bytes > static_cast<unsigned long long>(limit("TOA_UPDATE_TEST_UNPACKED_CAP", kUnpackedCap)))
            {
                error = "the package is too big";
                return false;
            }
            names += fields.back();
            names += '\n';
        }
        return true;
    }

    bool plainTrees(const fs::path &dir, std::string &error)
    {
        // kTopFiles' folders: the folder itself plain (the release's file is checked like a top file); the player's
        // other files there are none of the update's business
        for (const char *folder : kFileDirs)
        {
            std::error_code ec;
            const fs::file_status status = fs::symlink_status(dir / folder, ec);
            if (fs::exists(status) && !fs::is_directory(status))
            {
                error = std::string("the ") + folder + " folder is a link, not a plain folder";
                return false;
            }
        }
        for (const char *tree : kTrees)
        {
            std::error_code ec;
            const fs::file_status status = fs::symlink_status(dir / tree, ec);
            if (!fs::exists(status))
                continue;
            if (!fs::is_directory(status)) // a link or junction (or a file) is not followed
            {
                error = std::string("the ") + tree + " folder is a link, not a plain folder";
                return false;
            }
            // every entry below: a plain folder or file (the iterator never follows a link; MSVC reports a
            // junction as its own type, so it fails both tests)
            size_t seen = 0;
            fs::recursive_directory_iterator it(dir / tree, fs::directory_options::none, ec), end;
            for (; !ec && it != end; it.increment(ec))
            {
                const fs::file_status st = it->symlink_status(ec);
                if (ec || ++seen > kMaxFiles * 4 || (!fs::is_directory(st) && !fs::is_regular_file(st)))
                {
                    error = "a link or a special file is in " + generic(it->path().lexically_relative(dir));
                    return false;
                }
            }
            if (ec)
            {
                error = std::string("couldn't read the ") + tree + " folder";
                return false;
            }
        }
        return true;
    }

    // ---- the journal -------------------------------------------------------------------------------------------------

    std::string journalText(const std::string &state, const std::vector<Step> &steps)
    {
        std::string out = "{\"state\":\"" + state + "\",\"steps\":[\n";
        for (size_t i = 0; i < steps.size(); i++)
            out += "{\"rel\":\"" + steps[i].rel + "\",\"had\":" + (steps[i].had ? "1" : "0") + ",\"remove\":" +
                   (steps[i].remove ? "1" : "0") + (i + 1 < steps.size() ? "},\n" : "}\n");
        return out + "]}\n";
    }

    bool parseJournal(const std::string &text, std::string &state, std::vector<Step> &steps)
    {
        steps.clear();
        state = jsonField(text, "state");
        if (state != "swapping" && state != "committed")
            return false;
        size_t p = 0;
        const std::string head = "{\"rel\":\"";
        while ((p = text.find(head, p)) != std::string::npos)
        {
            p += head.size();
            const size_t q = text.find('"', p);
            if (q == std::string::npos)
                return false;
            Step step;
            step.rel = text.substr(p, q - p);
            const std::string tail = text.substr(q, 22);
            if (!allowed(step.rel) || tail.size() < 22 || tail.compare(0, 8, "\",\"had\":") != 0 || tail.compare(9, 10, ",\"remove\":") != 0)
                return false;
            step.had = tail[8] == '1';
            step.remove = tail[19] == '1';
            steps.push_back(step);
            p = q;
        }
        return !steps.empty() && steps.size() <= kMaxFiles * 2;
    }

    namespace
    {
        fs::path suffixed(const fs::path &target, const char *suffix)
        {
            fs::path p = target;
            p += suffix;
            return p;
        }

        // text into file through a temp file and a rename: the file is the old text or the new, never half
        bool writeAtomic(const fs::path &file, const std::string &text)
        {
            const fs::path tmp = suffixed(file, ".tmp");
            {
                std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
                out.write(text.data(), static_cast<std::streamsize>(text.size()));
                out.flush();
                if (!out)
                    return false;
            }
            // the data on the disk before the name: after a power cut the file is the old text or the new, never empty
            return sys::flush(tmp) && sys::replace(tmp, file);
        }

        bool writeJournal(const fs::path &work, const std::string &state, const std::vector<Step> &steps)
        {
            return writeAtomic(work / "swap.json", journalText(state, steps));
        }

        bool ourState(const fs::path &work)
        {
            std::error_code ec;
            return fs::is_directory(fs::symlink_status(work, ec)) && fs::is_regular_file(fs::symlink_status(work / kMarker, ec));
        }

        // the .del files undo leaves (a running new launcher moved aside): gone once nothing runs them
        bool removeDel(const fs::path &dir, const std::vector<Step> &steps)
        {
            bool clean = true;
            for (const Step &step : steps)
            {
                std::error_code ec;
                const fs::path del = suffixed(dir / pathOf(step.rel), ".del");
                if (!fs::exists(fs::symlink_status(del, ec)))
                    continue;
                makeWritable(del);
                if (!fs::remove(del, ec))
                    clean = false;
            }
            return clean;
        }
    }

    namespace
    {
        // every <allowed>.old (top files, the trees) whose file is missing is put back; .del files go
        bool restoreOrphans(const fs::path &dir)
        {
            std::vector<fs::path> found;
            std::error_code ec;
            for (const char *top : kTopFiles)
                for (const char *suffix : {".old", ".del"})
                    if (fs::exists(fs::symlink_status(suffixed(dir / top, suffix), ec)))
                        found.push_back(suffixed(dir / top, suffix));
            for (const char *tree : kTrees)
            {
                fs::recursive_directory_iterator it(dir / tree, fs::directory_options::none, ec), end;
                for (size_t n = 0; !ec && it != end && n < kMaxFiles * 4; it.increment(ec), n++)
                {
                    const std::string name = it->path().filename().string();
                    if (fs::is_regular_file(it->symlink_status(ec)) && name.size() > 4 &&
                        (name.compare(name.size() - 4, 4, ".old") == 0 || name.compare(name.size() - 4, 4, ".del") == 0))
                        found.push_back(it->path());
                }
            }
            bool clean = true;
            for (const fs::path &p : found)
            {
                fs::path target = p;
                target.replace_extension();
                const std::string rel = generic(target.lexically_relative(dir));
                if (!allowed(rel))
                    continue; // not a name a release has: not ours
                const bool del = p.extension() == ".del";
                if (!del && !fs::exists(fs::symlink_status(target, ec)))
                {
                    if (!sys::replace(p, target))
                        clean = false;
                }
                else if (del)
                {
                    makeWritable(p);
                    if (!fs::remove(p, ec))
                        clean = false;
                }
            }
            return clean;
        }
    }

    bool undoSteps(const fs::path &dir, const std::vector<Step> &steps)
    {
        bool clean = true;
        for (auto it = steps.rbegin(); it != steps.rend(); ++it)
        {
            std::error_code ec;
            const fs::path target = dir / pathOf(it->rel), old = suffixed(target, ".old"), del = suffixed(target, ".del");
            if (it->had)
            {
                if (!fs::exists(fs::symlink_status(old, ec)))
                    continue; // this step never started: the old file is still in place
                if (sys::replace(old, target))
                    continue;
                // the new file is in use (the running new launcher): it moves aside, the old one comes back
                makeWritable(target);
                fs::rename(target, del, ec);
                if (ec || !sys::replace(old, target))
                    clean = false;
            }
            else if (!it->remove && fs::exists(fs::symlink_status(target, ec)))
            {
                makeWritable(target); // a file the release added: it goes
                if (!fs::remove(target, ec))
                {
                    fs::rename(target, del, ec);
                    if (ec)
                        clean = false;
                }
            }
        }
        return clean;
    }

    bool swapIn(const fs::path &dir, const fs::path &work, const std::map<std::string, std::string> &files,
                const std::vector<std::string> &stale, std::string &error)
    {
        // the order: every file but the launcher, the stale ones out, the launcher last. Each old file is renamed
        // to .old (Windows allows that for a running exe), then the new one is moved in. The journal names every
        // step before the first rename and says "committed" after the last: until then any stop (power loss)
        // is undone at the next start (cleanup), from the journal.
        const fs::path staging = work / "files";
        std::vector<Step> steps;
        for (const auto &[rel, hash] : files)
            if (rel != kLauncher)
                steps.push_back({rel, false, false});
        for (const std::string &rel : stale)
            steps.push_back({rel, false, true});
        steps.push_back({kLauncher, false, false});
        for (Step &step : steps)
        {
            std::error_code ec;
            const fs::path target = dir / pathOf(step.rel), old = suffixed(target, ".old");
            const fs::file_status status = fs::symlink_status(target, ec);
            if (fs::exists(status) && !fs::is_regular_file(status))
            {
                error = step.rel + " is not a plain file";
                return false;
            }
            step.had = fs::exists(status);
            if (fs::exists(fs::symlink_status(old, ec))) // an earlier update's leftover, never the player's (allowed() has no .old)
            {
                makeWritable(old);
                if (!fs::remove(old, ec))
                {
                    error = "couldn't replace " + step.rel + " (is it open?)";
                    return false;
                }
            }
        }
        if (!writeJournal(work, "swapping", steps))
        {
            error = "can't write to the game folder";
            return false;
        }
        for (size_t i = 0; i < steps.size(); i++)
        {
            const Step &step = steps[i];
            const fs::path target = dir / pathOf(step.rel), old = suffixed(target, ".old");
            std::error_code ec;
            bool ok = !failHere(step.rel);
            if (ok && step.had)
            {
                makeWritable(target);
                fs::rename(target, old, ec);
                ok = !ec;
                if (ok)
                    crashMid(step.rel);
            }
            if (ok && !step.remove)
            {
                fs::create_directories(target.parent_path(), ec);
                ok = sys::replace(staging / pathOf(step.rel), target);
            }
            if (!ok)
            {
                const std::vector<Step> started(steps.begin(), steps.begin() + static_cast<std::ptrdiff_t>(i) + 1);
                const bool back = undoSteps(dir, started) && removeDel(dir, started);
                if (back) // every file is the old one again: the journal goes (else cleanup tries again at the next start)
                    fs::remove(work / "swap.json", ec);
                const fs::space_info space = fs::space(dir, ec);
                error = !ec && space.available < (1u << 20) ? std::string("the disk is full")
                                                            : "couldn't " + std::string(step.remove ? "remove " : "replace ") + step.rel + " (is it open?)";
                return false;
            }
        }
        if (!writeJournal(work, "committed", steps))
            update::log("the journal could not say committed: the next start puts the old files back");
        return true;
    }

    // ---- the interface -------------------------------------------------------------------------------------------------

    bool latest(std::string &tag, std::string &notes, std::string &error)
    {
        tag.clear();
        notes.clear();
        std::string body;
        int status = 0;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(limit("TOA_UPDATE_TEST_CHECK_MS", 60000));
        if (!sys::get(true, std::string("/repos/") + kRepo + "/releases/latest", 1 << 20, status, &body, nullptr, nullptr, nullptr, deadline))
        {
            error = "Couldn't reach GitHub. Check the connection.";
            return false;
        }
        if (status == 404)
            return true; // nothing released yet
        if (status != 200)
        {
            error = status == 403 || status == 429 ? std::string("GitHub is limiting requests. Try again later.")
                                                   : "GitHub answered " + std::to_string(status) + ".";
            return false;
        }
        const std::string t = jsonField(body, "tag_name");
        if (!validTag(t))
        {
            error = "GitHub's answer named no version.";
            return false;
        }
        notes = releaseNotes(body, 4096);
        tag = t;
        return true;
    }

    namespace
    {
        struct Held
        {
            void *handle;
            explicit Held(const fs::path &file) : handle(sys::hold(file)) {}
            ~Held() { sys::release(handle); }
        };

        bool install2(const fs::path &dir, const fs::path &work, const std::string &tag, Progress &progress, std::string &error)
        {
            const std::string version = withoutV(tag);
            const fs::path staging = work / "files";
            const std::string zipName = "TalesOfTheAbyss-" + version + "-win.zip"; // validTag: plain ASCII
            const fs::path zip = work / zipName;
            std::error_code ec;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(limit("TOA_UPDATE_TEST_INSTALL_MS", 30 * 60000));

            // the signed list of hashes first: nothing big is fetched for a release that isn't ours
            const std::string base = std::string("/") + kRepo + "/releases/download/" + tag + "/";
            std::string sums, sig, manifest;
            int status = 0;
            if (!sys::get(false, base + kSums, 64 << 10, status, &sums, nullptr, nullptr, nullptr, deadline) || status != 200)
            {
                error = status == 404 ? "the release has no SHA256SUMS.txt" : "couldn't download the release";
                return false;
            }
            if (!sys::get(false, base + kSums + ".sig", 4 << 10, status, &sig, nullptr, nullptr, nullptr, deadline) || status != 200)
            {
                error = status == 404 ? "the release is not signed" : "couldn't download the release";
                return false;
            }
            if (!sys::signatureOk(sums, sig))
            {
                error = "the release's signature is not valid";
                return false;
            }
            const std::string wantZip = listedHash(sums, zipName), wantManifest = listedHash(sums, kManifest);
            if (wantZip.empty() || wantManifest.empty())
            {
                error = "the release has no Windows package";
                return false;
            }
            update::log("signature ok, %s %s", zipName.c_str(), wantZip.c_str());
            if (!sys::get(false, base + kManifest, 1 << 20, status, &manifest, nullptr, nullptr, nullptr, deadline) || status != 200)
            {
                error = "couldn't download the release";
                return false;
            }
            if (sys::sha256(manifest) != wantManifest) // the bytes that are parsed are the bytes that are checked
            {
                error = "the release's file list is not the signed one";
                return false;
            }
            std::map<std::string, std::string> files;
            if (!parseManifest(manifest, files, error))
                return false;

            // the package, hashed as it arrives
            const fs::path part = suffixed(zip, ".part");
            std::string zipSha;
            if (!sys::get(false, base + zipName, kZipCap, status, nullptr, &part, &zipSha, &progress, deadline) || status != 200)
            {
                const fs::space_info space = fs::space(dir, ec);
                error = !ec && space.available < (16u << 20) ? "the disk is full" : "couldn't download the release";
                return false;
            }
            if (zipSha != wantZip)
            {
                error = "the download is damaged (not the signed file)";
                return false;
            }
            fs::rename(part, zip, ec);
            if (ec)
            {
                error = "can't write to the game folder";
                return false;
            }

            // from here the zip can't change: held open with no writer allowed, hashed again, listed, unpacked
            progress.phase = kCheck;
            const Held held(zip);
            std::string again;
            if (!held.handle || !sys::sha256File(zip, again) || again != wantZip)
            {
                error = "the download is damaged (not the signed file)";
                return false;
            }
            std::string tvf, listing;
            unsigned long long unpacked = 0;
            if (!sys::tarList(zip, tvf, error, deadline) || !verboseListing(tvf, listing, unpacked, error) || !checkListing(listing, files, error))
                return false;
            const fs::space_info space = fs::space(dir, ec);
            const unsigned long long zipBytes = fs::file_size(zip, ec);
            if (!ec && space.available < unpacked + (zipBytes + unpacked) / 10) // the zip is on the disk already
            {
                error = "the disk is full";
                return false;
            }
            if (!fs::create_directory(staging, ec) || ec)
            {
                error = "can't write to the game folder";
                return false;
            }
            if (!sys::tarExtract(zip, staging, error, deadline) || !checkStaging(staging, files, error))
                return false;
            std::string changelog;
            readFile(staging / "CHANGELOG.md", 1u << 20, changelog);
            const std::string packaged = changelogVersion(changelog);
            if (packaged != version)
            {
                error = "the package is version " + (packaged.empty() ? std::string("?") : packaged) + ", not " + version;
                return false;
            }
            if (!plainTrees(dir, error))
                return false;
            const std::vector<std::string> stale = staleFiles(dir, files);

            int gate = kIdle;
            if (!progress.gate.compare_exchange_strong(gate, kReplacing))
            {
                error = "the launcher was closed";
                return false;
            }
            progress.phase = kReplace;
            const bool swapped = swapIn(dir, work, files, stale, error);
            progress.gate = kIdle;
            if (!swapped)
                return false;
            fs::remove_all(staging, ec); // the moved files are gone from it; the zip and the journal stay for cleanup()
            fs::remove(zip, ec);
            update::log("installed %s (%d files, %d removed)", version.c_str(), static_cast<int>(files.size()), static_cast<int>(stale.size()));
            return true;
        }
    }

    bool install(const fs::path &dir, const std::string &tag, Progress &progress, std::string &error)
    {
        progress.phase = kDownload;
        progress.done = 0;
        progress.total = 0;
        if (!configured())
        {
            error = "updates aren't set up in this build";
            return false;
        }
        if (!validTag(tag))
        {
            error = "the release's name is not a version";
            return false;
        }
        const fs::path work = dir / kStateDir;
        std::error_code ec;
        if (fs::exists(fs::symlink_status(work, ec)))
        {
            if (!ourState(work))
            {
                error = std::string("a file or folder named ") + kStateDir + " is in the way";
                return false;
            }
            if (fs::exists(work / "swap.json", ec))
            {
                error = "the last update isn't finished; open the launcher again first";
                return false;
            }
            fs::remove_all(work, ec);
        }
        if (!plainTrees(dir, error))
            return false;
        if (!fs::create_directory(work, ec) || ec || !writeAtomic(work / kMarker, "The launcher's update work folder.\n"))
        {
            error = "can't write to the game folder";
            return false;
        }
        const bool ok = install2(dir, work, tag, progress, error);
        if (!ok && !fs::exists(work / "swap.json", ec)) // nothing was replaced (or all of it is back): the work goes
            fs::remove_all(work, ec);
        return ok;
    }

    bool cleanup(const fs::path &dir)
    {
        // The journal decides: "committed" -> the .old files go; "swapping" (cut off) -> every step is undone; no
        // journal -> nothing was replaced. update-state/ goes only once that has fully worked; a failed restore
        // keeps it (and every .old) for the next start.
        const fs::path work = dir / kStateDir;
        std::error_code ec;
        if (!fs::exists(fs::symlink_status(work, ec)) || !ourState(work))
            return true; // nothing of ours (a folder of that name without the marker is the player's)
        bool clean = true;
        std::string text;
        if (fs::exists(work / "swap.json", ec))
        {
            std::string state;
            std::vector<Step> steps;
            if (!readFile(work / "swap.json", 4u << 20, text) || !parseJournal(text, state, steps))
            {
                // a journal that can't be read (damaged outside the launcher): every old file whose new one is not
                // there comes back (that covers the launcher cut off between its two renames), then the state goes,
                // so no install is refused for good
                clean = restoreOrphans(dir);
                update::log(clean ? "cleanup: unreadable journal, missing files put back from .old" : "cleanup: unreadable journal, some .old files couldn't be put back");
                if (clean)
                {
                    fs::remove_all(work, ec);
                    clean = !ec;
                }
                return clean;
            }
            if (state == "committed")
            {
                for (const Step &step : steps)
                {
                    std::error_code e;
                    const fs::path old = suffixed(dir / pathOf(step.rel), ".old");
                    if (!step.had || !fs::exists(fs::symlink_status(old, e)))
                        continue;
                    makeWritable(old);
                    if (!fs::remove(old, e))
                        clean = false; // the old launcher may still be closing: next start
                }
            }
            else
            {
                clean = undoSteps(dir, steps);
                update::log(clean ? "cleanup: an install was cut off, the old files are back" : "cleanup: an install was cut off, some old files couldn't be put back yet");
            }
            clean = removeDel(dir, steps) && clean;
        }
        if (clean)
        {
            fs::remove_all(work, ec);
            clean = !ec;
        }
        return clean;
    }

    void log(const char *format, ...)
    {
        const char *path = std::getenv("TOA_UPDATE_LOG");
        if (!path || !*path)
            return;
        char buffer[1024];
        va_list args;
        va_start(args, format);
        std::vsnprintf(buffer, sizeof buffer, format, args);
        va_end(args);
        if (FILE *f = std::fopen(path, "a"))
        {
            std::fprintf(f, "%s\n", buffer);
            std::fclose(f);
        }
    }
}
