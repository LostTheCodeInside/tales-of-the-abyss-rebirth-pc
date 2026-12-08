#include "util.h"

#include <bcrypt.h>
#include <shlobj.h>

#include <cstdio>
#include <memory>
#include <vector>

namespace toa
{
    std::wstring widen(std::string_view utf8)
    {
        if (utf8.empty())
            return {};
        const int length = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
        std::wstring wide(static_cast<size_t>(length), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), length);
        return wide;
    }

    std::string narrow(std::wstring_view wide)
    {
        if (wide.empty())
            return {};
        const int length =
            WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
        std::string text(static_cast<size_t>(length), '\0');
        WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), text.data(), length, nullptr, nullptr);
        return text;
    }

    std::string utf8(const fs::path &path) { return narrow(path.native()); }

    fs::path pathFromUtf8(std::string_view text) { return fs::path(widen(text)); }

    std::string bytesToUtf8(std::string_view bytes)
    {
        if (bytes.empty())
            return {};
        const int size = static_cast<int>(bytes.size());
        int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), size, nullptr, 0);
        if (length > 0)
            return std::string(bytes);
        length = MultiByteToWideChar(CP_ACP, 0, bytes.data(), size, nullptr, 0);
        std::wstring wide(static_cast<size_t>(length), L'\0');
        MultiByteToWideChar(CP_ACP, 0, bytes.data(), size, wide.data(), length);
        return narrow(wide);
    }

    SystemError lastSystemError() { return GetLastError(); }

    bool validUtf8(std::string_view text)
    {
        return text.empty() || MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()),
                                                   nullptr, 0) > 0;
    }

    bool moveFile(const fs::path &from, const fs::path &to, bool replace)
    {
        return MoveFileExW(from.c_str(), to.c_str(), (replace ? MOVEFILE_REPLACE_EXISTING : 0) | MOVEFILE_WRITE_THROUGH) != 0;
    }

    bool deleteFile(const fs::path &path) { return DeleteFileW(path.c_str()) != 0; }

    std::string systemMessage(DWORD code)
    {
        wchar_t *buffer = nullptr;
        const DWORD length = FormatMessageW(
            FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code,
            0, reinterpret_cast<wchar_t *>(&buffer), 0, nullptr);
        std::wstring text = length ? std::wstring(buffer, length) : L"error " + std::to_wstring(code);
        LocalFree(buffer);
        while (!text.empty() && (text.back() == L'\n' || text.back() == L'\r' || text.back() == L' ' || text.back() == L'.'))
            text.pop_back();
        return narrow(text);
    }

    fs::path exeDirectory()
    {
        std::wstring buffer(MAX_PATH, L'\0');
        for (;;)
        {
            const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
            if (length == 0)
                return {};
            if (length < buffer.size())
            {
                buffer.resize(length);
                return fs::path(buffer).parent_path();
            }
            buffer.resize(buffer.size() * 2u);
        }
    }

    fs::path knownFolder(const GUID &id)
    {
        PWSTR path = nullptr;
        fs::path result;
        if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &path)))
            result = path;
        CoTaskMemFree(path);
        return result;
    }

    FileInfo fileInfo(const fs::path &path)
    {
        FileInfo info;
        WIN32_FILE_ATTRIBUTE_DATA data{};
        if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data))
            return info;
        info.exists = true;
        info.directory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        info.size = (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
        const uint64_t ticks =
            (static_cast<uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32) | data.ftLastWriteTime.dwLowDateTime;
        info.modifiedMs = static_cast<int64_t>((ticks - 116444736000000000ull) / 10000ull);
        return info;
    }

    namespace
    {
        struct HandleCloser
        {
            void operator()(HANDLE handle) const
            {
                if (handle && handle != INVALID_HANDLE_VALUE)
                    CloseHandle(handle);
            }
        };
        using UniqueHandle = std::unique_ptr<void, HandleCloser>;

        UniqueHandle openRead(const fs::path &path)
        {
            HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                        OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
            return UniqueHandle(handle == INVALID_HANDLE_VALUE ? nullptr : handle);
        }

        UniqueHandle openWrite(const fs::path &path)
        {
            HANDLE handle =
                CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            return UniqueHandle(handle == INVALID_HANDLE_VALUE ? nullptr : handle);
        }

        std::string describe(const fs::path &path, DWORD code) { return utf8(path) + ": " + systemMessage(code); }

        BCRYPT_ALG_HANDLE sha256Algorithm()
        {
            static BCRYPT_ALG_HANDLE algorithm = []
            {
                BCRYPT_ALG_HANDLE handle = nullptr;
                if (BCryptOpenAlgorithmProvider(&handle, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0)
                    handle = nullptr;
                return handle;
            }();
            return algorithm;
        }
    }

    bool writeFileAtomic(const fs::path &path, std::string_view data, std::string &error)
    {
        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
        fs::path temporary = path;
        temporary += L".tmp";
        {
            UniqueHandle file = openWrite(temporary);
            if (!file)
            {
                error = describe(temporary, GetLastError());
                return false;
            }
            DWORD written = 0;
            if (!WriteFile(file.get(), data.data(), static_cast<DWORD>(data.size()), &written, nullptr) ||
                written != data.size() || !FlushFileBuffers(file.get()))
            {
                error = describe(temporary, GetLastError());
                file.reset();
                DeleteFileW(temporary.c_str());
                return false;
            }
        }
        if (!MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        {
            error = describe(path, GetLastError());
            DeleteFileW(temporary.c_str());
            return false;
        }
        return true;
    }

    std::optional<std::string> readFile(const fs::path &path, uint64_t limit, std::string &error)
    {
        UniqueHandle file = openRead(path);
        if (!file)
        {
            error = describe(path, GetLastError());
            return std::nullopt;
        }
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(file.get(), &size) || static_cast<uint64_t>(size.QuadPart) > limit)
        {
            error = utf8(path) + ": larger than " + std::to_string(limit) + " bytes";
            return std::nullopt;
        }
        std::string data(static_cast<size_t>(size.QuadPart), '\0');
        DWORD read = 0;
        if (!data.empty() && (!ReadFile(file.get(), data.data(), static_cast<DWORD>(data.size()), &read, nullptr) ||
                              read != data.size()))
        {
            error = describe(path, GetLastError());
            return std::nullopt;
        }
        return data;
    }

    Sha256::Sha256()
    {
        BCRYPT_HASH_HANDLE hash = nullptr;
        if (BCRYPT_ALG_HANDLE algorithm = sha256Algorithm();
            algorithm && BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) == 0)
            m_hash = hash;
    }

    Sha256::~Sha256()
    {
        if (m_hash)
            BCryptDestroyHash(static_cast<BCRYPT_HASH_HANDLE>(m_hash));
    }

    void Sha256::update(const void *data, size_t size)
    {
        if (m_hash && size)
            BCryptHashData(static_cast<BCRYPT_HASH_HANDLE>(m_hash), static_cast<PUCHAR>(const_cast<void *>(data)),
                           static_cast<ULONG>(size), 0);
    }

    std::string Sha256::hex()
    {
        unsigned char digest[32] = {};
        if (!m_hash || BCryptFinishHash(static_cast<BCRYPT_HASH_HANDLE>(m_hash), digest, sizeof(digest), 0) != 0)
            return {};
        static const char digits[] = "0123456789abcdef";
        std::string text;
        for (unsigned char byte : digest)
        {
            text += digits[byte >> 4];
            text += digits[byte & 15];
        }
        return text;
    }

    std::optional<std::string> hashFile(const fs::path &path, std::string &error, uint64_t *size)
    {
        UniqueHandle file = openRead(path);
        if (!file)
        {
            error = describe(path, GetLastError());
            return std::nullopt;
        }
        Sha256 hash;
        if (!hash.ok())
        {
            error = "SHA-256 is not available (CNG)";
            return std::nullopt;
        }
        std::vector<char> buffer(1u << 20);
        uint64_t total = 0;
        for (;;)
        {
            DWORD read = 0;
            if (!ReadFile(file.get(), buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr))
            {
                error = describe(path, GetLastError());
                return std::nullopt;
            }
            if (read == 0)
                break;
            hash.update(buffer.data(), read);
            total += read;
        }
        if (size)
            *size = total;
        return hash.hex();
    }

    std::optional<std::string> copyVerified(const fs::path &source, const fs::path &target, std::string &error)
    {
        std::error_code ec;
        fs::create_directories(target.parent_path(), ec);
        UniqueHandle in = openRead(source);
        if (!in)
        {
            error = describe(source, GetLastError());
            return std::nullopt;
        }
        UniqueHandle out = openWrite(target);
        if (!out)
        {
            error = describe(target, GetLastError());
            return std::nullopt;
        }
        Sha256 hash;
        std::vector<char> buffer(1u << 20);
        for (;;)
        {
            DWORD read = 0;
            if (!ReadFile(in.get(), buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr))
            {
                error = describe(source, GetLastError());
                return std::nullopt;
            }
            if (read == 0)
                break;
            hash.update(buffer.data(), read);
            DWORD written = 0;
            if (!WriteFile(out.get(), buffer.data(), read, &written, nullptr) || written != read)
            {
                error = describe(target, GetLastError());
                return std::nullopt;
            }
        }
        if (!FlushFileBuffers(out.get()))
        {
            error = describe(target, GetLastError());
            return std::nullopt;
        }
        out.reset();
        const std::string expected = hash.hex();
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
        // The name must stay one level below directory once Windows has normalised it.
        std::error_code ec;
        const fs::path parent = fs::weakly_canonical(directory, ec);
        const fs::path resolved = fs::weakly_canonical(child, ec);
        if (ec || resolved.parent_path() != parent)
            return std::nullopt;
        return child;
    }

    std::string timestampName()
    {
        SYSTEMTIME now{};
        GetLocalTime(&now);
        char text[32];
        std::snprintf(text, sizeof(text), "%04u-%02u-%02u_%02u-%02u-%02u", now.wYear, now.wMonth, now.wDay, now.wHour,
                      now.wMinute, now.wSecond);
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
