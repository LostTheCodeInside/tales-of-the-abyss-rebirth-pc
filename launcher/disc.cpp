#include "disc.h"

#include "util.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <system_error>
#include <vector>

#ifndef _WIN32
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace toa
{
    namespace
    {
        constexpr uint64_t kSector = 2048u;

        uint32_t le32(const unsigned char *p)
        {
            return static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8 | static_cast<uint32_t>(p[2]) << 16 |
                   static_cast<uint32_t>(p[3]) << 24;
        }

#ifdef _WIN32
        class Image
        {
        public:
            explicit Image(const fs::path &path)
                : m_file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                     OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, nullptr))
            {
            }
            ~Image()
            {
                if (m_file != INVALID_HANDLE_VALUE)
                    CloseHandle(m_file);
            }
            Image(const Image &) = delete;
            Image &operator=(const Image &) = delete;

            bool open() const { return m_file != INVALID_HANDLE_VALUE; }
            uint64_t size() const
            {
                LARGE_INTEGER size{};
                return GetFileSizeEx(m_file, &size) ? static_cast<uint64_t>(size.QuadPart) : 0u;
            }
            bool read(uint64_t offset, void *buffer, uint32_t size) const
            {
                LARGE_INTEGER position{};
                position.QuadPart = static_cast<LONGLONG>(offset);
                DWORD got = 0;
                return SetFilePointerEx(m_file, position, nullptr, FILE_BEGIN) &&
                       ReadFile(m_file, buffer, size, &got, nullptr) && got == size;
            }

        private:
            HANDLE m_file;
        };
#else
        class Image
        {
        public:
            explicit Image(const fs::path &path) : m_file(::open(path.c_str(), O_RDONLY | O_CLOEXEC)) {}
            ~Image()
            {
                if (m_file >= 0)
                    ::close(m_file);
            }
            Image(const Image &) = delete;
            Image &operator=(const Image &) = delete;

            bool open() const { return m_file >= 0; }
            uint64_t size() const
            {
                struct stat info{};
                return ::fstat(m_file, &info) == 0 ? static_cast<uint64_t>(info.st_size) : 0u;
            }
            bool read(uint64_t offset, void *buffer, uint32_t size) const
            {
                auto *bytes = static_cast<unsigned char *>(buffer);
                uint32_t done = 0;
                while (done < size)
                {
                    const ssize_t got = ::pread(m_file, bytes + done, size - done, static_cast<off_t>(offset + done));
                    if (got < 0 && errno == EINTR)
                        continue;
                    if (got <= 0)
                        return false;
                    done += static_cast<uint32_t>(got);
                }
                return true;
            }

        private:
            int m_file;
        };
#endif

        // A new file written in pieces and flushed to the disk before it is closed (the partial files of extraction).
#ifdef _WIN32
        class OutFile
        {
        public:
            explicit OutFile(const fs::path &path)
                : m_file(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr))
            {
            }
            ~OutFile() { close(); }
            OutFile(const OutFile &) = delete;
            OutFile &operator=(const OutFile &) = delete;

            bool open() const { return m_file != INVALID_HANDLE_VALUE; }
            bool write(const void *data, uint32_t size)
            {
                DWORD done = 0;
                return WriteFile(m_file, data, size, &done, nullptr) && done == size;
            }
            bool finish()
            {
                const bool flushed = FlushFileBuffers(m_file) != 0;
                return close() && flushed;
            }

        private:
            bool close()
            {
                if (m_file == INVALID_HANDLE_VALUE)
                    return true;
                const bool closed = CloseHandle(m_file) != 0;
                m_file = INVALID_HANDLE_VALUE;
                return closed;
            }
            HANDLE m_file;
        };

        bool accessDenied(SystemError code)
        {
            return code == ERROR_ACCESS_DENIED || code == ERROR_WRITE_PROTECT || code == ERROR_PRIVILEGE_NOT_HELD;
        }
#else
        class OutFile
        {
        public:
            explicit OutFile(const fs::path &path)
                : m_file(::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644))
            {
            }
            ~OutFile() { close(); }
            OutFile(const OutFile &) = delete;
            OutFile &operator=(const OutFile &) = delete;

            bool open() const { return m_file >= 0; }
            bool write(const void *data, uint32_t size)
            {
                const auto *bytes = static_cast<const unsigned char *>(data);
                uint32_t done = 0;
                while (done < size)
                {
                    const ssize_t put = ::write(m_file, bytes + done, size - done);
                    if (put < 0 && errno == EINTR)
                        continue;
                    if (put <= 0)
                        return false;
                    done += static_cast<uint32_t>(put);
                }
                return true;
            }
            bool finish()
            {
                const bool flushed = ::fsync(m_file) == 0;
                return close() && flushed;
            }

        private:
            bool close()
            {
                if (m_file < 0)
                    return true;
                const bool closed = ::close(m_file) == 0;
                m_file = -1;
                return closed;
            }
            int m_file;
        };

        bool accessDenied(SystemError code) { return code == EACCES || code == EPERM || code == EROFS; }
#endif

        constexpr const char *kOverlayCvm = "TO7ROOT.CVM";
        constexpr uint64_t kCvmIsoOffset = 0x1800u; // CRI CVM (ROFS): the ISO 9660 image starts after the CVMH and ZONE headers
        constexpr uint32_t kMaxDirectory = 16u * 1024u * 1024u;

        struct Extent
        {
            uint64_t base = 0;  // byte offset of the volume in the image
            uint64_t limit = 0; // end of the volume in the image
            uint32_t sector = 0;
            uint32_t size = 0;
        };

        bool readExtent(const Image &disc, const Extent &extent, std::vector<unsigned char> &out, std::string &error)
        {
            const uint64_t offset = extent.base + uint64_t{extent.sector} * kSector;
            if (offset + extent.size > extent.limit)
            {
                error = "An entry points outside the image: the image is cut short or is not this disc.";
                return false;
            }
            out.resize(extent.size);
            if (extent.size && !disc.read(offset, out.data(), extent.size))
            {
                error = "The image cannot be read at sector " + std::to_string(extent.sector) + ": " +
                        systemMessage(lastSystemError()) + ".";
                return false;
            }
            return true;
        }

        // Every file of the ISO 9660 volume at `base` as path -> extent (the version ";1" dropped), as disc.py walk().
        bool walkDirectory(const Image &disc, uint64_t base, uint64_t limit, uint32_t sector, uint32_t size,
                           const std::string &prefix, std::map<std::string, Extent> &out, int depth, std::string &error)
        {
            if (depth > 16 || size > kMaxDirectory)
            {
                error = "The image's folders are not those of an ISO 9660 disc image of this game.";
                return false;
            }
            std::vector<unsigned char> data;
            if (!readExtent(disc, {base, limit, sector, size}, data, error))
                return false;
            for (size_t i = 0; i < data.size();)
            {
                const unsigned length = data[i];
                if (length == 0)
                {
                    i = (i / kSector + 1u) * kSector; // records never cross a sector; the rest of this one is padding
                    continue;
                }
                if (length < 34u || i + length > data.size() || 33u + data[i + 32u] > length)
                {
                    error = "A folder record in /" + prefix + " is damaged.";
                    return false;
                }
                const unsigned char *record = &data[i];
                i += length;
                const unsigned nameLength = record[32];
                if (nameLength == 1u && (record[33] == 0u || record[33] == 1u))
                    continue; // . and ..
                std::string name(reinterpret_cast<const char *>(record + 33), nameLength);
                name = name.substr(0, name.find(';'));
                const uint32_t entrySector = le32(record + 2);
                const uint32_t entrySize = le32(record + 10);
                if (record[25] & 2u)
                {
                    if (!walkDirectory(disc, base, limit, entrySector, entrySize, prefix + name + "/", out, depth + 1,
                                       error))
                        return false;
                }
                else
                    out[prefix + name] = {base, limit, entrySector, entrySize};
            }
            return true;
        }

        bool readVolume(const Image &disc, uint64_t base, uint64_t limit, std::map<std::string, Extent> &out,
                        std::string &error)
        {
            std::vector<unsigned char> pvd;
            if (!readExtent(disc, {base, limit, 16u, static_cast<uint32_t>(kSector)}, pvd, error))
                return false;
            if (std::memcmp(pvd.data() + 1, "CD001", 5) != 0)
            {
                error = "No ISO 9660 volume at byte " + std::to_string(base + 16u * kSector) + " of the image.";
                return false;
            }
            return walkDirectory(disc, base, limit, le32(pvd.data() + 156 + 2), le32(pvd.data() + 156 + 10), "", out, 0,
                                 error);
        }

        std::string folderMessage(const fs::path &folder, SystemError code)
        {
            if (accessDenied(code))
                return "The game's folder " + utf8(folder) + " cannot be written to (" + systemMessage(code) +
#ifdef _WIN32
                       "). Unpack the game into a folder you can write to, such as one in Documents, not into "
                       "Program Files.";
#else
                       "). Unpack the game into a folder you can write to, such as one in Documents.";
#endif
            return "The game's files cannot be written to " + utf8(folder) + ": " + systemMessage(code) + ".";
        }

        uint32_t rotl(uint32_t value, int bits) { return value << bits | value >> (32 - bits); }
    }

    const DiscFile kRetailFiles[11] = {
        {TOA_S("SYSTEM.CNF"), TOA_S("d982570ec80f4639d722844a9ab78a25d61fe2c2")},
        {TOA_S("IOPRP300.IMG"), TOA_S("13e6a7b48c3af96840c6a7f6a2bd807c504a60a3")},
        {TOA_S("IRXARC.BIN"), TOA_S("30911d45c2b971a1e9e62b2243b9212337f66626")},
        {TOA_S("CEI.IRX"), TOA_S("d8b4bf2c50ad562c7f2484457516e912fca77faa")},
        {TOA_S("PFM.IRX"), TOA_S("87371b3924bfca183ea682d60e144e0a2a5d0715")},
        {TOA_S("SDM.IRX"), TOA_S("8590d26f8038f5c161c85a6aedcff5d5fd98e238")},
        {TOA_S("OV_PDVD_BTL_US.OVL"), TOA_S("187902b1495ad7f4b61d68738c748b0bdd02430c")},
        {TOA_S("OV_PDVD_FIELD_US.OVL"), TOA_S("2d019c6db8afe9436ac38d283f20657ddc98eca3")},
        {TOA_S("OV_PDVD_SFD_US.OVL"), TOA_S("28acbd182fb42f87dfe5d9a79345a79b60bb0701")},
        {TOA_S("OV_PDVD_SKIT_US.OVL"), TOA_S("dd4d5760f7f556a18478030770e5392b47513e82")},
        {TOA_S("SLUS_213.86"), TOA_S("14433ab91a8d93a83a34cefba41b93d843912bb2"), TOA_S("2084196b15f559e3ecd8a2d30694fc273cdf9fe5")},
    };

    bool discDigestKnown(const DiscFile &file, const std::string &hex)
    {
        return hex == file.sha1 || (file.sha1Alt != nullptr && hex == file.sha1Alt);
    }

    Sha1::Sha1() : m_h{0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u} {}

    void Sha1::block(const unsigned char *p)
    {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i)
            w[i] = static_cast<uint32_t>(p[i * 4]) << 24 | static_cast<uint32_t>(p[i * 4 + 1]) << 16 |
                   static_cast<uint32_t>(p[i * 4 + 2]) << 8 | static_cast<uint32_t>(p[i * 4 + 3]);
        for (int i = 16; i < 80; ++i)
            w[i] = rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = m_h[0], b = m_h[1], c = m_h[2], d = m_h[3], e = m_h[4];
        for (int i = 0; i < 80; ++i)
        {
            uint32_t f, k;
            if (i < 20)
                f = (b & c) | (~b & d), k = 0x5A827999u;
            else if (i < 40)
                f = b ^ c ^ d, k = 0x6ED9EBA1u;
            else if (i < 60)
                f = (b & c) | (b & d) | (c & d), k = 0x8F1BBCDCu;
            else
                f = b ^ c ^ d, k = 0xCA62C1D6u;
            const uint32_t next = rotl(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = rotl(b, 30);
            b = a;
            a = next;
        }
        m_h[0] += a;
        m_h[1] += b;
        m_h[2] += c;
        m_h[3] += d;
        m_h[4] += e;
    }

    void Sha1::update(const void *data, size_t size)
    {
        const auto *bytes = static_cast<const unsigned char *>(data);
        m_length += size;
        while (size)
        {
            const size_t take = std::min(size, sizeof(m_buffer) - m_used);
            std::memcpy(m_buffer + m_used, bytes, take);
            m_used += take;
            bytes += take;
            size -= take;
            if (m_used == sizeof(m_buffer))
            {
                block(m_buffer);
                m_used = 0;
            }
        }
    }

    std::string Sha1::hex()
    {
        const uint64_t bits = m_length * 8u;
        const unsigned char pad = 0x80u;
        update(&pad, 1);
        const unsigned char zero = 0;
        while (m_used != 56u)
            update(&zero, 1);
        unsigned char length[8];
        for (int i = 0; i < 8; ++i)
            length[i] = static_cast<unsigned char>(bits >> (56 - 8 * i));
        update(length, 8);
        static const char digits[] = "0123456789abcdef";
        std::string out;
        for (const uint32_t word : m_h)
            for (int shift = 28; shift >= 0; shift -= 4)
                out += digits[(word >> shift) & 15u];
        return out;
    }

    DiscInfo inspectDisc(const fs::path &image)
    {
        DiscInfo info;
        const FileInfo file = fileInfo(image);
        if (!file.exists || file.directory)
        {
            info.error = "The file does not exist.";
            return info;
        }
        info.exists = true;
        info.size = file.size;
        const Image disc(image);
        if (!disc.open())
        {
            info.error = "Cannot open it: " + systemMessage(lastSystemError()) + ".";
            return info;
        }
        // The primary volume descriptor in sector 16.
        unsigned char pvd[kSector];
        if (!disc.read(16u * kSector, pvd, sizeof(pvd)) || pvd[0] != 1u || std::memcmp(pvd + 1, "CD001", 5) != 0)
        {
            info.error = "Not an ISO 9660 image with 2048-byte sectors (a .bin/.cue or a compressed image does not work).";
            return info;
        }
        std::string volume(reinterpret_cast<const char *>(pvd + 40), 32u);
        while (!volume.empty() && (volume.back() == ' ' || volume.back() == '\0'))
            volume.pop_back();
        info.volume = bytesToUtf8(volume);
        const unsigned char *root = pvd + 156;
        const uint32_t rootSector = le32(root + 2);
        const uint32_t rootSize = std::min<uint32_t>(le32(root + 10), 64u * 1024u);
        std::vector<unsigned char> directory(rootSize);
        if (rootSize == 0 || !disc.read(uint64_t{rootSector} * kSector, directory.data(), rootSize))
        {
            info.error = "The root folder cannot be read.";
            return info;
        }
        uint32_t cnfSector = 0;
        uint32_t cnfSize = 0;
        for (size_t offset = 0; offset + 33u < directory.size();)
        {
            const unsigned length = directory[offset];
            if (length == 0)
            {
                offset = (offset / kSector + 1u) * kSector; // records do not cross a sector
                continue;
            }
            if (length < 34u || offset + length > directory.size())
                break;
            const unsigned nameLength = directory[offset + 32u];
            std::string name(reinterpret_cast<const char *>(&directory[offset + 33u]),
                             std::min<size_t>(nameLength, length - 33u));
            for (char &ch : name)
                ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
            if (name == "SYSTEM.CNF;1" || name == "SYSTEM.CNF")
            {
                cnfSector = le32(&directory[offset + 2u]);
                cnfSize = le32(&directory[offset + 10u]);
                break;
            }
            offset += length;
        }
        if (cnfSize == 0)
        {
            info.error = "No SYSTEM.CNF: not a PlayStation 2 disc.";
            return info;
        }
        std::string cnf(std::min<uint32_t>(cnfSize, 2048u), '\0');
        if (!disc.read(uint64_t{cnfSector} * kSector, cnf.data(), static_cast<uint32_t>(cnf.size())))
        {
            info.error = "SYSTEM.CNF cannot be read.";
            return info;
        }
        // BOOT2 = cdrom0:\SLUS_213.86;1  ->  SLUS-21386
        const size_t boot = cnf.find("BOOT2");
        if (boot == std::string::npos)
        {
            info.error = "SYSTEM.CNF has no BOOT2 line: not a PlayStation 2 game.";
            return info;
        }
        const size_t lineEnd = std::min(cnf.find_first_of("\r\n", boot), cnf.size());
        std::string line = cnf.substr(boot, lineEnd - boot);
        const size_t slash = line.find_last_of("\\:");
        if (slash != std::string::npos)
            line = line.substr(slash + 1u);
        line = line.substr(0, line.find(';'));
        std::string serial;
        for (const char ch : line)
            if (std::isalnum(static_cast<unsigned char>(ch)))
                serial += static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        if (serial.size() > 4u && serial.size() <= 12u)
            serial.insert(4u, "-");
        info.serial = serial;
        if (serial.empty())
            info.error = "SYSTEM.CNF names no boot file.";
        return info;
    }

    namespace
    {
        // disc\image.stamp: the image the folder was extracted from, and the ELF it holds then (stat values only, so a
        // match needs no read). Written after every extraction; a missing, unreadable or odd stamp counts as none.
        constexpr const char *kStampName = "image.stamp";

        struct Stamp
        {
            std::string iso; // pathKey of the image
            uint64_t isoSize = 0;
            int64_t isoModifiedMs = 0;
            uint64_t elfSize = 0;
            int64_t elfModifiedMs = 0;
            std::string elfSha1;
        };

        // The image's path as the stamp keeps it: absolute, normal form; ASCII lower case on Windows (its paths ignore
        // case). A path that differs only in other letters' case just costs a content check.
        std::string pathKey(const fs::path &path)
        {
            std::error_code ec;
            const fs::path absolute = fs::absolute(path, ec);
            std::string key = utf8((ec ? path : absolute).lexically_normal());
#ifdef _WIN32
            for (char &c : key)
                if (c >= 'A' && c <= 'Z')
                    c = static_cast<char>(c - 'A' + 'a');
#endif
            return key;
        }

        bool lowerHex40(const std::string &text)
        {
            return text.size() == 40u &&
                   std::all_of(text.begin(), text.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
        }

        std::optional<Stamp> readStamp(const fs::path &outDir)
        {
            std::string error;
            const std::optional<std::string> text = readFile(outDir / kStampName, 64u * 1024u, error);
            if (!text)
                return std::nullopt;
            std::map<std::string, std::string> values;
            size_t at = 0;
            while (at < text->size())
            {
                size_t end = text->find('\n', at);
                if (end == std::string::npos)
                    end = text->size();
                const std::string line = text->substr(at, end - at);
                at = end + 1u;
                const size_t equal = line.find('=');
                if (equal != std::string::npos)
                    values[line.substr(0, equal)] = line.substr(equal + 1u);
            }
            const auto number = [&values](const char *key, uint64_t &out)
            {
                const auto it = values.find(key);
                if (it == values.end() || it->second.empty() || it->second.size() > 20u ||
                    !std::all_of(it->second.begin(), it->second.end(), [](char c) { return c >= '0' && c <= '9'; }))
                    return false;
                errno = 0;
                char *end = nullptr;
                out = std::strtoull(it->second.c_str(), &end, 10);
                return errno == 0 && end && *end == '\0';
            };
            Stamp stamp;
            uint64_t isoMs = 0, elfMs = 0;
            const auto iso = values.find("iso");
            const auto sha = values.find("elf_sha1");
            if (iso == values.end() || iso->second.empty() || sha == values.end() || !lowerHex40(sha->second) ||
                !number("iso_size", stamp.isoSize) || !number("iso_mtime_ms", isoMs) || !number("elf_size", stamp.elfSize) ||
                !number("elf_mtime_ms", elfMs))
                return std::nullopt;
            stamp.iso = iso->second;
            stamp.isoModifiedMs = static_cast<int64_t>(isoMs);
            stamp.elfModifiedMs = static_cast<int64_t>(elfMs);
            stamp.elfSha1 = sha->second;
            return stamp;
        }

        // After an extraction (every digest checked) or a content check that matched: never on its own.
        void writeStamp(const fs::path &image, const fs::path &outDir, const std::string &elfSha1, const char *bootElf)
        {
            const FileInfo iso = fileInfo(image);
            const FileInfo elf = fileInfo(outDir / bootElf);
            if (!iso.exists || !elf.exists || iso.modifiedMs < 0 || elf.modifiedMs < 0)
                return;
            const std::string text = "iso=" + pathKey(image) + "\niso_size=" + std::to_string(iso.size) +
                                     "\niso_mtime_ms=" + std::to_string(iso.modifiedMs) + "\nelf_size=" + std::to_string(elf.size) +
                                     "\nelf_mtime_ms=" + std::to_string(elf.modifiedMs) + "\nelf_sha1=" + elfSha1 + "\n";
            std::string error;
            writeFileAtomic(outDir / kStampName, text, error); // no stamp: the next check reads the files again
        }

        bool sha1OfRange(const Image &file, uint64_t offset, uint64_t size, std::string &hex)
        {
            std::vector<unsigned char> buffer(1u << 20);
            Sha1 sha;
            for (uint64_t done = 0; done < size;)
            {
                const uint32_t piece = static_cast<uint32_t>(std::min<uint64_t>(buffer.size(), size - done));
                if (!file.read(offset + done, buffer.data(), piece))
                    return false;
                sha.update(buffer.data(), piece);
                done += piece;
            }
            hex = sha.hex();
            return true;
        }

        // The SHA-1 of the image's own SLUS_213.86 (root folder).
        bool imageElfSha1(const fs::path &image, const char *bootElf, std::string &hex)
        {
            const Image disc(image);
            if (!disc.open())
                return false;
            const uint64_t imageSize = disc.size();
            std::map<std::string, Extent> root;
            std::string error;
            if (!readVolume(disc, 0, imageSize, root, error))
                return false;
            const auto it = root.find(bootElf);
            if (it == root.end())
                return false;
            const uint64_t start = it->second.base + uint64_t{it->second.sector} * kSector;
            return start + it->second.size <= it->second.limit && sha1OfRange(disc, start, it->second.size, hex);
        }

        bool fileSha1(const fs::path &path, std::string &hex)
        {
            const Image file(path);
            return file.open() && sha1OfRange(file, 0, file.size(), hex);
        }
    }

    DiscFolderState discFolderState(const fs::path &image, const fs::path &outDir, const char **why,
                                    std::span<const DiscFile> files)
    {
        const char *unused = nullptr;
        const char *&reason = why ? *why : unused;
        reason = "unreadable";
        if (files.empty())
            return DiscFolderState::Unknown;
        const char *bootElf = files.back().name;
        const FileInfo iso = fileInfo(image);
        const FileInfo elf = fileInfo(outDir / bootElf);
        if (!iso.exists || iso.directory || !elf.exists || elf.directory)
            return DiscFolderState::Unknown;
        for (const DiscFile &file : files) // a folder short of a file (an interrupted swap) is redone
            if (!fileInfo(outDir / file.name).exists)
            {
                reason = "a file is missing";
                return DiscFolderState::Stale;
            }
        const std::string key = pathKey(image);
        if (const std::optional<Stamp> stamp = readStamp(outDir);
            stamp && stamp->iso == key && stamp->isoSize == iso.size && stamp->isoModifiedMs == iso.modifiedMs &&
            stamp->elfSize == elf.size && stamp->elfModifiedMs == elf.modifiedMs)
        {
            reason = "stamp";
            return DiscFolderState::Current;
        }
        // The content check reads about 10 MB; a page that asks again for the same files gets the last answer (Stale or
        // Unknown only: Current writes the stamp, so the next check needs no read).
        static std::mutex memoMutex;
        static std::string memoKey;
        static DiscFolderState memoState = DiscFolderState::Unknown;
        const std::string memo = key + '|' + std::to_string(iso.size) + '|' + std::to_string(iso.modifiedMs) + '|' +
                                 utf8(outDir) + '|' + std::to_string(elf.size) + '|' + std::to_string(elf.modifiedMs);
        {
            std::lock_guard<std::mutex> lock(memoMutex);
            if (memo == memoKey)
            {
                reason = "same as the last check";
                return memoState;
            }
        }
        std::string fromImage, inFolder;
        DiscFolderState state = DiscFolderState::Unknown;
        if (imageElfSha1(image, bootElf, fromImage) && fileSha1(outDir / bootElf, inFolder))
        {
            // Same ELF and a known one: the folder fits this image (the other 10 files have one digest on every image
            // accepted). Anything else is extracted again, where every digest is checked.
            state = fromImage == inFolder && discDigestKnown(files.back(), inFolder)
                        ? DiscFolderState::Current
                        : DiscFolderState::Stale;
            reason = state == DiscFolderState::Current ? "content check, stamp written" : "another image's ELF";
            if (state == DiscFolderState::Current)
                writeStamp(image, outDir, inFolder, bootElf);
        }
        std::lock_guard<std::mutex> lock(memoMutex);
        memoKey = state == DiscFolderState::Current ? std::string() : memo;
        memoState = state;
        return state;
    }

    fs::path findDiscFolder(const fs::path &exeDir)
    {
        fs::path dir = exeDir;
        for (int level = 0; level < 4 && !dir.empty(); ++level)
        {
            if (fileInfo(dir / TOA_S("disc") / kBootElf).exists)
                return dir / TOA_S("disc");
            const fs::path parent = dir.parent_path();
            if (parent == dir)
                break;
            dir = parent;
        }
        return {};
    }

    ExtractResult extractDiscFiles(const fs::path &image, const fs::path &outDir, const DiscFile *files, size_t count,
                                   ExtractProgress progress, void *context, bool replace)
    {
        ExtractResult result;
        if (!files || count == 0)
        {
            result.error = "The list of disc files is empty.";
            return result;
        }
        const char *bootElf = files[count - 1].name;
        if (!replace && fileInfo(outDir / bootElf).exists)
        {
            result.ok = result.alreadyThere = true;
            return result;
        }
        const Image disc(image);
        if (!disc.open())
        {
            result.error = "The disc image cannot be opened: " + systemMessage(lastSystemError()) + ".";
            return result;
        }
        const uint64_t imageSize = disc.size();
        std::map<std::string, Extent> root;
        if (!readVolume(disc, 0, imageSize, root, result.error))
            return result;
        std::map<std::string, Extent> found;
        for (const auto &[path, extent] : root)
            if (path.find('/') == std::string::npos)
                found[path] = extent;
        const auto cvm = root.find(kOverlayCvm);
        if (cvm == root.end())
        {
            result.error = std::string(kOverlayCvm) + " is missing from the disc image.";
            return result;
        }
        const uint64_t cvmStart = uint64_t{cvm->second.sector} * kSector;
        const uint64_t cvmEnd = cvmStart + cvm->second.size;
        if (cvmEnd > imageSize)
        {
            result.error = std::string(kOverlayCvm) + " runs past the end of the image: the image is cut short.";
            return result;
        }
        std::map<std::string, Extent> overlay;
        if (!readVolume(disc, cvmStart + kCvmIsoOffset, cvmEnd, overlay, result.error))
            return result;
        for (const auto &[path, extent] : overlay)
            found[path.substr(path.rfind('/') + 1u)] = extent; // npos + 1 = 0
        for (size_t i = 0; i < count; ++i)
            if (!found.count(files[i].name))
            {
                result.error = std::string(files[i].name) + " is not on the disc image.";
                return result;
            }

        std::error_code ec;
        const bool madeFolder = !fileInfo(outDir).exists;
        fs::create_directories(outDir, ec);
        if (ec || !fileInfo(outDir).directory)
        {
            result.error = folderMessage(outDir, ec ? static_cast<SystemError>(ec.value()) : lastSystemError());
            return result;
        }
        std::vector<fs::path> partials;
        const auto removePartials = [&partials, &outDir, madeFolder]
        {
            for (const fs::path &partial : partials)
                deleteFile(partial);
            std::error_code ignored;
            if (madeFolder)
                fs::remove(outDir, ignored); // only when it is empty again
        };
        std::vector<unsigned char> buffer(1u << 20);
        std::string elfSha1;
        for (size_t i = 0; i < count; ++i)
        {
            const DiscFile &file = files[i];
            if (progress)
                progress(context, static_cast<int>(i), static_cast<int>(count), file.name);
            const Extent &extent = found[file.name];
            const uint64_t start = extent.base + uint64_t{extent.sector} * kSector;
            if (start + extent.size > extent.limit)
            {
                removePartials();
                result.error = std::string(file.name) + " points outside the image: the image is cut short or is not "
                               "this disc. Nothing was written.";
                return result;
            }
            const fs::path partial = outDir / (std::string(file.name) + ".partial");
            OutFile out(partial);
            if (!out.open())
            {
                const SystemError code = lastSystemError();
                removePartials();
                result.error = folderMessage(outDir, code);
                return result;
            }
            partials.push_back(partial);
            Sha1 sha;
            bool ok = true;
            std::string what;
            for (uint64_t done = 0; ok && done < extent.size;)
            {
                const uint32_t piece = static_cast<uint32_t>(std::min<uint64_t>(buffer.size(), extent.size - done));
                if (!disc.read(start + done, buffer.data(), piece))
                {
                    ok = false;
                    what = std::string(file.name) + " cannot be read from the disc image: " +
                           systemMessage(lastSystemError()) + ".";
                    break;
                }
                sha.update(buffer.data(), piece);
                if (!out.write(buffer.data(), piece))
                {
                    ok = false;
                    what = std::string(file.name) + " cannot be written: " + systemMessage(lastSystemError()) + ".";
                    break;
                }
                done += piece;
            }
            if (ok && !out.finish())
            {
                ok = false;
                what = std::string(file.name) + " cannot be written: " + systemMessage(lastSystemError()) + ".";
            }
            const std::string digest = ok ? sha.hex() : std::string();
            if (ok && std::strcmp(file.name, bootElf) == 0)
                elfSha1 = digest;
            if (ok && !discDigestKnown(file, digest))
            {
                ok = false;
                what = std::string(file.name) + " differs from the retail USA disc (SLUS-21386, version 1.00): the "
                       "image is another revision, modified or a bad dump.";
            }
            if (!ok)
            {
                out.finish();
                removePartials();
                result.error = what + (replace ? " The game's files from the image used before are kept: choose the "
                                                 "USA disc (SLUS-21386) or an undub made from it."
                                               : " Nothing was written.");
                return result;
            }
        }
        // All digests match: the partial files take their names. kRetailFiles ends with SLUS_213.86, which marks the
        // folder as complete for findDiscFolder, so an interrupted rename never looks like a finished folder. A file
        // already there (a folder from another image) is parked as <name>.old first and put back if any step fails, so
        // a failed swap leaves the folder as it was; the stamp goes first, so a swap cut short is checked again.
        deleteFile(outDir / kStampName);
        std::vector<char> parked(count, 0), placed(count, 0);
        for (size_t i = 0; i < count; ++i)
        {
            const fs::path target = outDir / files[i].name;
            const fs::path old = outDir / (std::string(files[i].name) + ".old");
            bool ok = true;
            if (fileInfo(target).exists)
            {
                ok = moveFile(target, old, true);
                parked[i] = ok;
            }
            if (ok)
            {
                ok = moveFile(partials[i], target, true);
                placed[i] = ok;
            }
            if (!ok)
            {
                const SystemError code = lastSystemError();
                for (size_t j = i + 1; j-- > 0;)
                {
                    const fs::path back = outDir / files[j].name;
                    if (placed[j])
                        deleteFile(back);
                    if (parked[j])
                        moveFile(outDir / (std::string(files[j].name) + ".old"), back, true);
                }
                removePartials();
                result.error = std::string(files[i].name) + " cannot be put in place in " + utf8(outDir) + ": " +
                               systemMessage(code) + "." + (replace ? " The game's files from the image used before are kept." : "");
                return result;
            }
        }
        for (size_t i = 0; i < count; ++i)
            if (parked[i])
                deleteFile(outDir / (std::string(files[i].name) + ".old"));
        if (!elfSha1.empty())
            writeStamp(image, outDir, elfSha1, bootElf);
        result.ok = true;
        return result;
    }
}
