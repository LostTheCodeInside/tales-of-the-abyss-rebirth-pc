// util.h for macOS (and any POSIX host): UTF-8 paths, errno messages, fsync'd atomic writes, a built-in SHA-256.
#include "../util.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <memory>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <mach-o/dyld.h>
#else
#include <iconv.h>
#endif

namespace toa
{
    namespace
    {
        // Decodes one UTF-8 sequence at text[i]; returns its length or 0 when it is malformed.
        size_t utf8Sequence(std::string_view text, size_t i, char32_t &code)
        {
            const unsigned char lead = static_cast<unsigned char>(text[i]);
            size_t length = 0;
            char32_t minimum = 0;
            if (lead < 0x80u)
            {
                code = lead;
                return 1;
            }
            if ((lead & 0xE0u) == 0xC0u)
                length = 2, code = lead & 0x1Fu, minimum = 0x80;
            else if ((lead & 0xF0u) == 0xE0u)
                length = 3, code = lead & 0x0Fu, minimum = 0x800;
            else if ((lead & 0xF8u) == 0xF0u)
                length = 4, code = lead & 0x07u, minimum = 0x10000;
            else
                return 0;
            if (i + length > text.size())
                return 0;
            for (size_t k = 1; k < length; ++k)
            {
                const unsigned char next = static_cast<unsigned char>(text[i + k]);
                if ((next & 0xC0u) != 0x80u)
                    return 0;
                code = (code << 6) | (next & 0x3Fu);
            }
            if (code < minimum || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF))
                return 0;
            return length;
        }

        void appendUtf8(std::string &out, char32_t code)
        {
            if (code < 0x80)
                out += static_cast<char>(code);
            else if (code < 0x800)
            {
                out += static_cast<char>(0xC0 | (code >> 6));
                out += static_cast<char>(0x80 | (code & 0x3F));
            }
            else if (code < 0x10000)
            {
                out += static_cast<char>(0xE0 | (code >> 12));
                out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                out += static_cast<char>(0x80 | (code & 0x3F));
            }
            else
            {
                out += static_cast<char>(0xF0 | (code >> 18));
                out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
                out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                out += static_cast<char>(0x80 | (code & 0x3F));
            }
        }

        std::string describe(const fs::path &path, int code) { return utf8(path) + ": " + systemMessage(code); }

        struct FdCloser
        {
            int fd = -1;
            ~FdCloser()
            {
                if (fd >= 0)
                    ::close(fd);
            }
        };

        int openRead(const fs::path &path) { return ::open(path.c_str(), O_RDONLY | O_CLOEXEC); }
        int openWrite(const fs::path &path)
        {
            return ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0644);
        }

        bool writeAll(int fd, const char *data, size_t size)
        {
            while (size > 0)
            {
                const ssize_t done = ::write(fd, data, size);
                if (done < 0)
                {
                    if (errno == EINTR)
                        continue;
                    return false;
                }
                data += done;
                size -= static_cast<size_t>(done);
            }
            return true;
        }

        ssize_t readSome(int fd, char *data, size_t size)
        {
            for (;;)
            {
                const ssize_t done = ::read(fd, data, size);
                if (done >= 0 || errno != EINTR)
                    return done;
            }
        }

        // fsync, and on macOS F_FULLFSYNC so the data leaves the drive's cache too.
        bool flush(int fd)
        {
#ifdef F_FULLFSYNC
            if (::fcntl(fd, F_FULLFSYNC) == 0)
                return true;
#endif
            return ::fsync(fd) == 0;
        }

        // A rename is durable once its folder is flushed.
        void flushFolder(const fs::path &directory)
        {
            const int fd = ::open(directory.empty() ? "." : directory.c_str(), O_RDONLY | O_CLOEXEC);
            if (fd >= 0)
            {
                ::fsync(fd);
                ::close(fd);
            }
        }

        // SHA-256 (FIPS 180-4), portable so hashes match the Windows build byte for byte.
        struct Sha256State
        {
            uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                             0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
            unsigned char block[64] = {};
            size_t used = 0;
            uint64_t bits = 0;

            static uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

            void compress(const unsigned char *p)
            {
                static const uint32_t k[64] = {
                    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
                    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
                    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
                    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
                    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
                    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
                    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
                    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
                uint32_t w[64];
                for (int i = 0; i < 16; ++i)
                    w[i] = (uint32_t(p[i * 4]) << 24) | (uint32_t(p[i * 4 + 1]) << 16) | (uint32_t(p[i * 4 + 2]) << 8) |
                           uint32_t(p[i * 4 + 3]);
                for (int i = 16; i < 64; ++i)
                {
                    const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
                    const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
                    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
                }
                uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
                for (int i = 0; i < 64; ++i)
                {
                    const uint32_t t1 = hh + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
                    const uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
                    hh = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
                }
                h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e, h[5] += f, h[6] += g, h[7] += hh;
            }

            void update(const unsigned char *data, size_t size)
            {
                bits += static_cast<uint64_t>(size) * 8u;
                while (size > 0)
                {
                    const size_t take = std::min(size, sizeof(block) - used);
                    std::memcpy(block + used, data, take);
                    used += take, data += take, size -= take;
                    if (used == sizeof(block))
                    {
                        compress(block);
                        used = 0;
                    }
                }
            }

            std::string finish()
            {
                const uint64_t total = bits;
                const unsigned char one = 0x80, zero = 0;
                update(&one, 1);
                while (used != 56)
                    update(&zero, 1);
                unsigned char length[8];
                for (int i = 0; i < 8; ++i)
                    length[i] = static_cast<unsigned char>(total >> (56 - 8 * i));
                update(length, 8);
                static const char digits[] = "0123456789abcdef";
                std::string out;
                for (const uint32_t word : h)
                    for (int shift = 28; shift >= 0; shift -= 4)
                        out += digits[(word >> shift) & 0xFu];
                return out;
            }
        };
    }

    // On POSIX, paths are already UTF-8 bytes; the wide helpers exist for the shared code that still uses them.
    std::wstring widen(std::string_view text)
    {
        std::wstring out;
        for (size_t i = 0; i < text.size();)
        {
            char32_t code = 0;
            const size_t length = utf8Sequence(text, i, code);
            if (length == 0)
            {
                out += L'\uFFFD';
                ++i;
                continue;
            }
            out += static_cast<wchar_t>(code);
            i += length;
        }
        return out;
    }

    std::string narrow(std::wstring_view wide)
    {
        std::string out;
        for (const wchar_t ch : wide)
            appendUtf8(out, static_cast<char32_t>(ch) > 0x10FFFF ? U'\uFFFD' : static_cast<char32_t>(ch));
        return out;
    }

    std::string utf8(const fs::path &path) { return path.native(); }

    fs::path pathFromUtf8(std::string_view text) { return fs::path(std::string(text)); }

    bool validUtf8(std::string_view text)
    {
        for (size_t i = 0; i < text.size();)
        {
            char32_t code = 0;
            const size_t length = utf8Sequence(text, i, code);
            if (length == 0)
                return false;
            i += length;
        }
        return true;
    }

    std::string bytesToUtf8(std::string_view bytes)
    {
        if (validUtf8(bytes))
            return std::string(bytes);
        std::string out; // Latin-1, the closest thing to an ANSI code page here
        for (const char ch : bytes)
            appendUtf8(out, static_cast<unsigned char>(ch));
        return out;
    }

    SystemError lastSystemError() { return errno; }

    std::string systemMessage(SystemError code)
    {
        char text[256] = {};
#if defined(__APPLE__) || !defined(_GNU_SOURCE)
        if (strerror_r(code, text, sizeof(text)) != 0)
            std::snprintf(text, sizeof(text), "error %d", code);
        return text;
#else
        return strerror_r(code, text, sizeof(text)); // GNU variant returns the message
#endif
    }

    bool moveFile(const fs::path &from, const fs::path &to, bool replace)
    {
#ifdef __APPLE__
        const int done = replace ? ::rename(from.c_str(), to.c_str())
                                 : ::renamex_np(from.c_str(), to.c_str(), RENAME_EXCL);
#else
        int done;
        if (replace)
            done = ::rename(from.c_str(), to.c_str());
        else
        {
            done = ::link(from.c_str(), to.c_str()); // fails with EEXIST like RENAME_EXCL
            if (done == 0)
                ::unlink(from.c_str());
        }
#endif
        if (done != 0)
            return false;
        flushFolder(to.parent_path());
        return true;
    }

    bool deleteFile(const fs::path &path) { return ::unlink(path.c_str()) == 0; }

    fs::path exeDirectory()
    {
#ifdef __APPLE__
        uint32_t size = 0;
        _NSGetExecutablePath(nullptr, &size);
        std::string buffer(size, '\0');
        if (_NSGetExecutablePath(buffer.data(), &size) != 0)
            return {};
        buffer.resize(std::strlen(buffer.c_str()));
        std::error_code ec;
        const fs::path resolved = fs::canonical(buffer, ec);
        return (ec ? fs::path(buffer) : resolved).parent_path();
#else
        std::error_code ec;
        return fs::read_symlink("/proc/self/exe", ec).parent_path();
#endif
    }

    std::string fromShiftJisHalfwidth(std::string_view bytes)
    {
        std::string decoded;
#ifdef __APPLE__
        CFStringRef text = CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8 *>(bytes.data()),
                                                   static_cast<CFIndex>(bytes.size()), kCFStringEncodingDOSJapanese,
                                                   false);
        if (!text)
            return {};
        const CFIndex limit =
            CFStringGetMaximumSizeForEncoding(CFStringGetLength(text), kCFStringEncodingUTF8) + 1;
        std::vector<char> buffer(static_cast<size_t>(limit), '\0');
        if (CFStringGetCString(text, buffer.data(), limit, kCFStringEncodingUTF8))
            decoded = buffer.data();
        CFRelease(text);
#else
        iconv_t cd = iconv_open("UTF-8", "CP932");
        if (cd == reinterpret_cast<iconv_t>(-1))
            return {};
        std::string input(bytes);
        std::vector<char> buffer(bytes.size() * 4 + 4);
        char *in = input.data(), *end = buffer.data();
        size_t inLeft = input.size(), outLeft = buffer.size();
        iconv(cd, &in, &inLeft, &end, &outLeft);
        iconv_close(cd);
        decoded.assign(buffer.data(), static_cast<size_t>(end - buffer.data()));
#endif
        // Full-width ASCII (U+FF01..FF5E) and the ideographic space become plain letters, as LCMAP_HALFWIDTH does.
        std::string out;
        for (size_t i = 0; i < decoded.size();)
        {
            char32_t code = 0;
            size_t length = utf8Sequence(decoded, i, code);
            if (length == 0)
                length = 1, code = U'\uFFFD';
            if (code >= 0xFF01 && code <= 0xFF5E)
                code -= 0xFEE0;
            else if (code == 0x3000)
                code = U' ';
            appendUtf8(out, code);
            i += length;
        }
        while (!out.empty() && (out.back() == ' ' || out.back() == '\0'))
            out.pop_back();
        return out;
    }

    FileInfo fileInfo(const fs::path &path)
    {
        FileInfo info;
        struct stat data{};
        if (::stat(path.c_str(), &data) != 0)
            return info;
        info.exists = true;
        info.directory = S_ISDIR(data.st_mode);
        info.size = static_cast<uint64_t>(data.st_size);
#ifdef __APPLE__
        const struct timespec &when = data.st_mtimespec;
#else
        const struct timespec &when = data.st_mtim;
#endif
        info.modifiedMs = static_cast<int64_t>(when.tv_sec) * 1000 + when.tv_nsec / 1000000;
        return info;
    }

    bool writeFileAtomic(const fs::path &path, std::string_view data, std::string &error)
    {
        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
        fs::path temporary = path;
        temporary += ".tmp";
        {
            FdCloser file{openWrite(temporary)};
            if (file.fd < 0)
            {
                error = describe(temporary, errno);
                return false;
            }
            if (!writeAll(file.fd, data.data(), data.size()) || !flush(file.fd))
            {
                error = describe(temporary, errno);
                ::unlink(temporary.c_str());
                return false;
            }
        }
        if (::rename(temporary.c_str(), path.c_str()) != 0)
        {
            error = describe(path, errno);
            ::unlink(temporary.c_str());
            return false;
        }
        flushFolder(path.parent_path());
        return true;
    }

    std::optional<std::string> readFile(const fs::path &path, uint64_t limit, std::string &error)
    {
        FdCloser file{openRead(path)};
        if (file.fd < 0)
        {
            error = describe(path, errno);
            return std::nullopt;
        }
        struct stat data{};
        if (::fstat(file.fd, &data) != 0 || static_cast<uint64_t>(data.st_size) > limit)
        {
            error = utf8(path) + ": larger than " + std::to_string(limit) + " bytes";
            return std::nullopt;
        }
        std::string out(static_cast<size_t>(data.st_size), '\0');
        size_t done = 0;
        while (done < out.size())
        {
            const ssize_t read = readSome(file.fd, out.data() + done, out.size() - done);
            if (read <= 0)
            {
                error = read < 0 ? describe(path, errno) : utf8(path) + ": shorter than expected";
                return std::nullopt;
            }
            done += static_cast<size_t>(read);
        }
        return out;
    }

    Sha256::Sha256() : m_hash(new Sha256State) {}
    Sha256::~Sha256() { delete static_cast<Sha256State *>(m_hash); }
    void Sha256::update(const void *data, size_t size)
    {
        static_cast<Sha256State *>(m_hash)->update(static_cast<const unsigned char *>(data), size);
    }
    std::string Sha256::hex() { return static_cast<Sha256State *>(m_hash)->finish(); }

    std::optional<std::string> hashFile(const fs::path &path, std::string &error, uint64_t *size)
    {
        FdCloser file{openRead(path)};
        if (file.fd < 0)
        {
            error = describe(path, errno);
            return std::nullopt;
        }
        Sha256 hash;
        std::vector<char> buffer(1u << 20);
        uint64_t total = 0;
        for (;;)
        {
            const ssize_t read = readSome(file.fd, buffer.data(), buffer.size());
            if (read < 0)
            {
                error = describe(path, errno);
                return std::nullopt;
            }
            if (read == 0)
                break;
            hash.update(buffer.data(), static_cast<size_t>(read));
            total += static_cast<uint64_t>(read);
        }
        if (size)
            *size = total;
        return hash.hex();
    }

    std::optional<std::string> copyVerified(const fs::path &source, const fs::path &target, std::string &error)
    {
        std::error_code ec;
        fs::create_directories(target.parent_path(), ec);
        FdCloser in{openRead(source)};
        if (in.fd < 0)
        {
            error = describe(source, errno);
            return std::nullopt;
        }
        std::string expected;
        {
            FdCloser out{openWrite(target)};
            if (out.fd < 0)
            {
                error = describe(target, errno);
                return std::nullopt;
            }
            Sha256 hash;
            std::vector<char> buffer(1u << 20);
            for (;;)
            {
                const ssize_t read = readSome(in.fd, buffer.data(), buffer.size());
                if (read < 0)
                {
                    error = describe(source, errno);
                    return std::nullopt;
                }
                if (read == 0)
                    break;
                hash.update(buffer.data(), static_cast<size_t>(read));
                if (!writeAll(out.fd, buffer.data(), static_cast<size_t>(read)))
                {
                    error = describe(target, errno);
                    return std::nullopt;
                }
            }
            if (!flush(out.fd))
            {
                error = describe(target, errno);
                return std::nullopt;
            }
            expected = hash.hex();
        }
        auto copied = hashFile(target, error);
        if (!copied)
            return std::nullopt;
        if (expected.empty() || *copied != expected)
        {
            error = utf8(target) + ": the copy does not match the original (SHA-256)";
            return std::nullopt;
        }
        return expected;
    }

    // Same rules as Windows, so a name the page accepts on one host is valid on the other.
    bool validFileName(std::string_view name)
    {
        if (name.empty() || name.size() > 128u || name == "." || name == "..")
            return false;
        for (const char ch : name)
        {
            const unsigned char byte = static_cast<unsigned char>(ch);
            if (byte < 0x20u || ch == '/' || ch == '\\' || ch == ':' || ch == '*' || ch == '?' || ch == '"' ||
                ch == '<' || ch == '>' || ch == '|')
                return false;
        }
        if (name.back() == '.' || name.back() == ' ')
            return false;
        // Device names (NUL, COM1.txt, CONIN$, superscript COM1-3, "NUL .png", ...) open a device instead of a file: the stem
        // before the first dot, trailing spaces trimmed, compared without case.
        std::string stem(name.substr(0, name.find('.')));
        while (!stem.empty() && stem.back() == ' ')
            stem.pop_back();
        for (char &ch : stem)
            ch = static_cast<char>(ch >= 'a' && ch <= 'z' ? ch - 32 : ch);
        if (stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL" || stem == "CONIN$" || stem == "CONOUT$" ||
            stem == "CLOCK$")
            return false;
        if (stem.rfind("COM", 0) == 0 || stem.rfind("LPT", 0) == 0)
        {
            const std::string digit = stem.substr(3);
            if ((digit.size() == 1u && digit[0] >= '0' && digit[0] <= '9') || digit == "\xC2\xB9" || digit == "\xC2\xB2" ||
                digit == "\xC2\xB3")
                return false;
        }
        return true;
    }

    std::optional<fs::path> childPath(const fs::path &directory, std::string_view name)
    {
        if (!validFileName(name))
            return std::nullopt;
        const fs::path child = directory / pathFromUtf8(name);
        // A symlink named like the child must not lead out of directory.
        std::error_code ec;
        const fs::path parent = fs::weakly_canonical(directory, ec);
        const fs::path resolved = fs::weakly_canonical(child, ec);
        if (ec || resolved.parent_path() != parent)
            return std::nullopt;
        return child;
    }

    std::string timestampName()
    {
        const std::time_t now = std::time(nullptr);
        struct tm local{};
        localtime_r(&now, &local);
        char text[32];
        std::strftime(text, sizeof(text), "%Y-%m-%d_%H-%M-%S", &local);
        return text;
    }

    uint64_t folderSize(const fs::path &directory, uint64_t *files)
    {
        uint64_t total = 0;
        uint64_t count = 0;
        std::error_code ec;
        for (fs::recursive_directory_iterator it(directory, fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec))
        {
            std::error_code entryError;
            if (it->is_regular_file(entryError))
            {
                total += it->file_size(entryError);
                ++count;
            }
        }
        if (files)
            *files = count;
        return total;
    }
}
