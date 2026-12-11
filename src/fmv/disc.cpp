#include "disc.h"

#include <array>
#include <cctype>
#include <cstring>
#include <fstream>
#include <vector>

namespace toa::fmv
{
    namespace
    {
        constexpr uint64_t kSector = 2048u;
        constexpr uint64_t kCvmImage = 0x1800u;       // the ISO9660 image inside a CVM
        constexpr uint32_t kMaxDirectory = 1u << 20u; // a root directory larger than this is not one of the game's

        uint32_t le32(const uint8_t *p)
        {
            return uint32_t(p[0]) | uint32_t(p[1]) << 8u | uint32_t(p[2]) << 16u | uint32_t(p[3]) << 24u;
        }

        bool sameName(std::string_view a, std::string_view b)
        {
            if (a.size() != b.size())
                return false;
            for (size_t i = 0; i < a.size(); ++i)
            {
                if (std::toupper(static_cast<unsigned char>(a[i])) != std::toupper(static_cast<unsigned char>(b[i])))
                    return false;
            }
            return true;
        }

        // The file `name` in the root directory of the ISO9660 volume that starts `base` bytes into the image.
        bool findInRoot(std::ifstream &in, uint64_t base, std::string_view name, DiscFile &file, std::string &error)
        {
            std::array<uint8_t, kSector> pvd{};
            in.clear();
            in.seekg(static_cast<std::streamoff>(base + 16u * kSector));
            if (!in.read(reinterpret_cast<char *>(pvd.data()), pvd.size()) || pvd[0] != 1u ||
                std::memcmp(&pvd[1], "CD001", 5u) != 0)
            {
                error = "no ISO9660 volume at offset " + std::to_string(base);
                return false;
            }
            const uint8_t *root = &pvd[156];
            const uint32_t lba = le32(root + 2);
            const uint32_t size = le32(root + 10);
            if (size == 0u || size > kMaxDirectory)
            {
                error = "bad root directory at offset " + std::to_string(base);
                return false;
            }
            std::vector<uint8_t> directory(size);
            in.seekg(static_cast<std::streamoff>(base + uint64_t(lba) * kSector));
            if (!in.read(reinterpret_cast<char *>(directory.data()), size))
            {
                error = "cannot read the root directory at offset " + std::to_string(base);
                return false;
            }
            for (uint32_t pos = 0; pos < size;)
            {
                const uint32_t length = directory[pos];
                if (length == 0u) // records do not cross sectors: the rest of this one is padding
                {
                    pos = (pos / kSector + 1u) * kSector;
                    continue;
                }
                if (length < 34u || pos + length > size)
                    break;
                const uint8_t *record = &directory[pos];
                const uint32_t nameLength = record[32];
                if (33u + nameLength <= length && (record[25] & 2u) == 0u) // not a directory
                {
                    std::string_view entry(reinterpret_cast<const char *>(record + 33), nameLength);
                    entry = entry.substr(0, entry.find(';'));
                    if (sameName(entry, name))
                    {
                        file.offset = base + uint64_t(le32(record + 2)) * kSector;
                        file.size = le32(record + 10);
                        return true;
                    }
                }
                pos += length;
            }
            error = std::string(name) + " not found";
            return false;
        }
    }

    bool findCvmFile(const std::filesystem::path &image, std::string_view cvm, std::string_view name, DiscFile &file,
                     std::string &error)
    {
        std::ifstream in(image, std::ios::binary);
        if (!in)
        {
            error = "cannot open " + std::string(reinterpret_cast<const char *>(image.u8string().c_str()));
            return false;
        }
        DiscFile archive;
        if (!findInRoot(in, 0u, cvm, archive, error) || !findInRoot(in, archive.offset + kCvmImage, name, file, error))
            return false;
        if (file.offset + file.size > archive.offset + archive.size)
        {
            error = std::string(name) + " extends past the end of " + std::string(cvm);
            return false;
        }
        return true;
    }
}
