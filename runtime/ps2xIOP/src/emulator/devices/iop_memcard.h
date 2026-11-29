#pragma once

#include "ps2x/state_io.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <vector>

namespace ps2x::iop::detail
{
    // libmc's RPC server on the IOP (mcserv / xmcserv): every sceMc* command's result reaches the EE in its reply.
    constexpr uint32_t kMemoryCardServerSid = 0x80000400u;

    // Writes the pages the virtual memory cards changed since the last call to their files and waits until the OS
    // has them on the disk (fdatasync / FlushFileBuffers). Called before mcserv's RPC reply goes to the EE: the game
    // learns that a card command finished only from that reply, so every write it was told about is durable, with
    // one commit per card command. Cheap when nothing is dirty (one atomic load).
    // by/id: what hands over (logged with PS2X_MEMCARD_LOG): "rpc" + sid, "exit".
    void commitMemoryCards(const char *by = "exit", uint32_t id = 0u);

    // A counter that moves with every write call and sync of a card commit (thread-safe, any thread): PS2X_GS_ROBUST's
    // fatal watchdog reads it so that it does not end the process in the middle of a commit that is still going.
    uint64_t memoryCardCommitProgress();

    // PS2X_MC_BUFFER=1 (internal knob, off by default until a PC A/B): the card image lives in memory, reads come from
    // it, writes change it and mark their pages dirty, commit() puts the dirty pages in the file. A crash before the
    // commit loses only writes of a command the game was not told about yet: the file stays at the last command whose
    // result reached the EE. Off: every chunk goes to the file at once (seekp + write + flush), as before.
    class VirtualMemoryCard
    {
    public:
        VirtualMemoryCard() = default;
        ~VirtualMemoryCard();
        VirtualMemoryCard(const VirtualMemoryCard &) = delete;
        VirtualMemoryCard &operator=(const VirtualMemoryCard &) = delete;

        static constexpr uint32_t kPageSize = 512u;
        static constexpr uint32_t kSpareSize = 16u;
        static constexpr uint32_t kRawPageSize = kPageSize + kSpareSize;
        static constexpr uint32_t kPagesPerBlock = 16u;
        static constexpr uint32_t kPageCount = 0x4000u;
        static constexpr uint64_t kImageSize = uint64_t{kRawPageSize} * kPageCount;
        static constexpr uint8_t kTerminatorReady = 0x55u;

        void attach(std::filesystem::path path, bool createIfMissing);
        void reset();
        [[nodiscard]] bool present();

        size_t transfer(const std::vector<uint8_t> &command, std::vector<uint8_t> &response);

        // Dirty pages to the file + fdatasync / FlushFileBuffers. False when that failed (the pages stay dirty for
        // the next commit); true when nothing was dirty.
        bool commit();
        [[nodiscard]] bool dirty() const noexcept;
        // Counters for tests: commits that wrote pages, pages written, write calls.
        struct Stats
        {
            uint64_t commits = 0u;
            uint64_t pages = 0u;
            uint64_t writeCalls = 0u;
            uint64_t failures = 0u;
        };
        [[nodiscard]] Stats stats() const;

        template <typename Ar>
        void serialize(Ar &ar)
        {
            ps2x::state::fields(ar, m_terminator, m_transferAddress);
        }

    private:
        bool open();
        bool openUnbuffered();
        void readUnbuffered(uint64_t address, uint8_t *destination, size_t size);
        void writeUnbuffered(uint64_t address, const uint8_t *source, size_t size);
        void close();
        bool commitLocked();
        void read(uint64_t address, uint8_t *destination, size_t size);
        void write(uint64_t address, const uint8_t *source, size_t size);
        void eraseBlock(uint64_t address);

        std::filesystem::path m_path;
        bool m_create = false;
        bool m_opened = false;
        bool m_available = false;
        mutable std::mutex m_lock;          // image, dirty pages, file: the IOP thread and the exit commit
        std::vector<uint8_t> m_image;       // kImageSize bytes once open
        std::vector<uint64_t> m_dirty;      // one bit per raw page
        size_t m_dirtyPages = 0u;
        intptr_t m_handle = -1;             // POSIX fd or Windows HANDLE
        Stats m_stats{};
        bool m_registered = false;
        bool m_buffered = false; // PS2X_MC_BUFFER=1, read at attach
        std::fstream m_file;     // unbuffered path
        uint8_t m_terminator = kTerminatorReady;
        uint64_t m_transferAddress = 0u;
    };
}
