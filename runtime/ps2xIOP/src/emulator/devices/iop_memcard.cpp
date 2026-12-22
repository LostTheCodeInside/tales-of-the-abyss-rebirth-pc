#include "iop_memcard.h"

#include "ps2x/iop/toasave.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint8_t kDeviceMemoryCard = 0x81u;
        constexpr uint8_t kAck = 0x2Bu;

        constexpr uint8_t kProbe = 0x11u;
        constexpr uint8_t kWriteDeleteEnd = 0x12u;
        constexpr uint8_t kSetEraseSector = 0x21u;
        constexpr uint8_t kSetWriteSector = 0x22u;
        constexpr uint8_t kSetReadSector = 0x23u;
        constexpr uint8_t kGetSpecs = 0x26u;
        constexpr uint8_t kSetTerminator = 0x27u;
        constexpr uint8_t kGetTerminator = 0x28u;
        constexpr uint8_t kWriteData = 0x42u;
        constexpr uint8_t kReadData = 0x43u;
        constexpr uint8_t kReadWriteEnd = 0x81u;
        constexpr uint8_t kEraseBlock = 0x82u;
        constexpr uint8_t kBoot = 0xBFu;
        constexpr uint8_t kAuthXor = 0xF0u;
        constexpr uint8_t kAuthReset = 0xF3u;
        constexpr uint8_t kAuthF7 = 0xF7u;

        // ---- native file access: positioned reads/writes and a flush to the disk ------------------------------------
        constexpr intptr_t kNoHandle = -1;

        std::string lastError()
        {
#if defined(_WIN32)
            return "Windows error " + std::to_string(GetLastError());
#else
            return std::strerror(errno);
#endif
        }

        intptr_t openNative(const std::filesystem::path &path)
        {
#if defined(_WIN32)
            HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                        FILE_ATTRIBUTE_NORMAL, nullptr);
            return handle == INVALID_HANDLE_VALUE ? kNoHandle : reinterpret_cast<intptr_t>(handle);
#else
            int fd;
            do
                fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
            while (fd < 0 && errno == EINTR);
            return fd < 0 ? kNoHandle : static_cast<intptr_t>(fd);
#endif
        }

        void closeNative(intptr_t handle)
        {
            if (handle == kNoHandle)
                return;
#if defined(_WIN32)
            CloseHandle(reinterpret_cast<HANDLE>(handle));
#else
            ::close(static_cast<int>(handle));
#endif
        }

        bool readAt(intptr_t handle, uint64_t offset, uint8_t *destination, size_t size)
        {
            while (size > 0u)
            {
                const size_t chunk = std::min<size_t>(size, size_t{1} << 24u);
#if defined(_WIN32)
                OVERLAPPED at{};
                at.Offset = static_cast<DWORD>(offset);
                at.OffsetHigh = static_cast<DWORD>(offset >> 32u);
                DWORD done = 0;
                if (!ReadFile(reinterpret_cast<HANDLE>(handle), destination, static_cast<DWORD>(chunk), &done, &at) || done == 0)
                    return false;
#else
                const ssize_t done = ::pread(static_cast<int>(handle), destination, chunk, static_cast<off_t>(offset));
                if (done < 0 && errno == EINTR)
                    continue;
                if (done <= 0)
                    return false;
#endif
                destination += done;
                offset += static_cast<uint64_t>(done);
                size -= static_cast<size_t>(done);
            }
            return true;
        }

        bool writeAt(intptr_t handle, uint64_t offset, const uint8_t *source, size_t size)
        {
            while (size > 0u)
            {
                const size_t chunk = std::min<size_t>(size, size_t{1} << 24u);
#if defined(_WIN32)
                OVERLAPPED at{};
                at.Offset = static_cast<DWORD>(offset);
                at.OffsetHigh = static_cast<DWORD>(offset >> 32u);
                DWORD done = 0;
                if (!WriteFile(reinterpret_cast<HANDLE>(handle), source, static_cast<DWORD>(chunk), &done, &at) || done == 0)
                    return false;
#else
                const ssize_t done = ::pwrite(static_cast<int>(handle), source, chunk, static_cast<off_t>(offset));
                if (done < 0 && errno == EINTR)
                    continue;
                if (done <= 0)
                    return false;
#endif
                source += done;
                offset += static_cast<uint64_t>(done);
                size -= static_cast<size_t>(done);
            }
            return true;
        }

        // Returns once the written data is on the disk, as far as the OS and the drive allow.
        bool syncNative(intptr_t handle)
        {
#if defined(_WIN32)
            return FlushFileBuffers(reinterpret_cast<HANDLE>(handle)) != 0;
#else
            int result;
            do
#if defined(__linux__)
                result = ::fdatasync(static_cast<int>(handle));
#else
                result = ::fsync(static_cast<int>(handle));
#endif
            while (result != 0 && errno == EINTR);
            return result == 0;
#endif
        }

        // ---- every attached card, for commitMemoryCards and the exit commit -----------------------------------------
        struct Registry
        {
            std::mutex lock;
            std::vector<VirtualMemoryCard *> cards;
        };

        Registry &registry()
        {
            static Registry *instance = new Registry(); // never destroyed: the exit commit runs during static destruction
            return *instance;
        }

        std::atomic<bool> g_anyDirty{false};
        std::atomic<bool> g_held{false}; // a save of the game runs: nothing goes to the disk until it has ended
        const char *g_commitBy = "exit"; // the last commitMemoryCards caller, for the log (under the registry lock)
        uint32_t g_commitId = 0u;

        // ---- the card worker (finishCardSaveInBackground) ----------------------------------------------------------
        std::atomic<bool> g_busy{false}; // a save's files are being written by the worker (set under the registry lock)

        struct Worker
        {
            std::mutex lock;
            std::condition_variable wake, idle;
            std::deque<std::function<void()>> tasks;
            bool started = false;
            bool running = false; // a task is being worked on
        };

        Worker &worker()
        {
            static Worker *instance = new Worker(); // never destroyed: the thread outlives static destruction
            return *instance;
        }

        void workerLoop()
        {
            Worker &w = worker();
            std::unique_lock<std::mutex> guard(w.lock);
            for (;;)
            {
                w.wake.wait(guard, [&w] { return !w.tasks.empty(); });
                std::function<void()> task = std::move(w.tasks.front());
                w.tasks.pop_front();
                w.running = true;
                guard.unlock();
                try
                {
                    task(); // a task that throws fails alone: the worker and the game go on
                }
                catch (const std::exception &error)
                {
                    std::fprintf(stderr, "[memcard] a card task failed: %s\n", error.what());
                }
                catch (...)
                {
                    std::fprintf(stderr, "[memcard] a card task failed\n");
                }
                task = nullptr;
                guard.lock();
                w.running = false;
                if (w.tasks.empty())
                    w.idle.notify_all();
            }
        }

        // PS2X_MEMCARD_SLOW_MS (tests): the worker waits this long before and after it writes the files.
        void slowForTests()
        {
            static const int ms = []
            {
                const char *value = std::getenv("PS2X_MEMCARD_SLOW_MS");
                return value ? std::clamp(std::atoi(value), 0, 10000) : 0;
            }();
            if (ms > 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        }

        std::atomic<uint32_t> g_heldWrites{0u}; // page writes of the save job that runs now

        // PS2X_MEMCARD_FAIL_WRITE=<n>[:<pages>] (tests): page write n of the first save job with that many is refused, and so are
        // the erases and writes after it, for <pages> page writes or until the job ends. 0 only logs how many a save has.
        bool refusedForTests(uint8_t command)
        {
            struct Plan
            {
                bool set = false;
                unsigned from = 0u, pages = 0u;
            };
            static const Plan plan = []
            {
                Plan p;
                if (const char *value = std::getenv("PS2X_MEMCARD_FAIL_WRITE"))
                    p.set = std::sscanf(value, "%u:%u", &p.from, &p.pages) >= 1;
                return p;
            }();
            static bool begun = false, over = false;
            if (!plan.set)
                return false;
            if (!g_held.load(std::memory_order_acquire))
            {
                over = over || begun;
                return false;
            }
            const uint32_t at = command == kSetWriteSector ? g_heldWrites.fetch_add(1u) + 1u : g_heldWrites.load();
            if (over || plan.from == 0u || at < plan.from || (plan.pages != 0u && begun && at >= plan.from + plan.pages))
                return false;
            if (!begun && command != kSetWriteSector)
                return false;
            if (!std::exchange(begun, true))
                std::fprintf(stderr, "[memcard] test: the card refuses page write %u of this save\n", at);
            return command == kSetWriteSector || command == kWriteData || command == kSetEraseSector || command == kEraseBlock ||
                   command == kWriteDeleteEnd;
        }

        void saveEndsForTests()
        {
            if (const uint32_t writes = g_heldWrites.exchange(0u); writes != 0u && std::getenv("PS2X_MEMCARD_FAIL_WRITE"))
                std::fprintf(stderr, "[memcard] test: this save had %u page writes\n", writes);
        }

        bool bufferEnabled()
        {
            static const bool enabled = []
            {
                const char *value = std::getenv("PS2X_MC_BUFFER");
                const bool on = value && *value == '1';
                if (on)
                    std::fprintf(stderr, "[memcard] PS2X_MC_BUFFER=1: card writes buffered, committed at each card "
                                         "command's result\n");
                return on;
            }();
            return enabled;
        }

        bool logCommits()
        {
            static const bool enabled = []
            {
                const char *value = std::getenv("PS2X_MEMCARD_LOG");
                return value && *value && *value != '0';
            }();
            return enabled;
        }
    }

    namespace
    {
        std::atomic<uint64_t> g_commitProgress{0u};

        // PS2X_SAVE_FORMAT=toasave: card 1 (memcards/Mcd001.ps2, the only card attached with create) is built from
        // and written back to savedata/SLUS-21386 (ps2x/iop/toasave.h). Kept here, keyed by the card, so that the
        // class layout (and every file that includes iop_memcard.h) stays as it is.
        std::mutex g_storeLock;
        std::map<const VirtualMemoryCard *, std::unique_ptr<toasave::SaveStore>> g_stores;
        // The card as the worker sees it: the image at the last hand-over (the toasave card only; empty until the first one).
        std::vector<uint8_t> g_shadow; // the worker's while g_busy, else under the card's lock
        // Both hold until a commit succeeds (the worker's while g_busy, else under the registry's lock).
        bool g_jobFailed = false;       // the changes are from a save job that failed
        std::unique_ptr<toasave::CardSave> g_waiting; // the disk refused this one
        std::string g_keepOut;          // a background save of this file failed: what the card holds of it goes to no file
        bool g_discard = false;         // the held job was given up: its end gives the card back what it held, no file is written
        uint32_t g_broken = 0u;         // CommitInfo::broken since the end of the last hold

        bool storeModeFor(const std::filesystem::path &path, bool createIfMissing)
        {
            return toasave::enabled() && createIfMissing && path.filename() == "Mcd001.ps2";
        }

        toasave::SaveStore *storeOf(const VirtualMemoryCard *card)
        {
            std::lock_guard<std::mutex> guard(g_storeLock);
            const auto it = g_stores.find(card);
            return it == g_stores.end() ? nullptr : it->second.get();
        }

        void setStore(const VirtualMemoryCard *card, std::unique_ptr<toasave::SaveStore> store)
        {
            std::lock_guard<std::mutex> guard(g_storeLock);
            if (store)
                g_stores[card] = std::move(store);
            else
                g_stores.erase(card);
        }
    }

    uint64_t memoryCardCommitProgress()
    {
        return g_commitProgress.load(std::memory_order_relaxed);
    }

    void commitMemoryCards(const char *by, uint32_t id)
    {
        if (g_busy.load(std::memory_order_acquire))
        {
            if (std::strcmp(by, "rpc") == 0)
                return; // the game goes on: the next card command hands over
            waitCardWorker();
        }
        if (g_held.load(std::memory_order_acquire) || !g_anyDirty.exchange(false, std::memory_order_acq_rel))
            return;
        Registry &all = registry();
        std::lock_guard<std::mutex> guard(all.lock);
        if (g_busy.load(std::memory_order_acquire)) // begun since the test above
        {
            g_anyDirty.store(true, std::memory_order_release);
            return;
        }
        g_commitBy = by;
        g_commitId = id;
        bool failed = false;
        for (VirtualMemoryCard *card : all.cards)
            failed |= !card->commit();
        if (failed)
            g_anyDirty.store(true, std::memory_order_release); // retried at the next hand-over
    }

    bool holdCardSave()
    {
        commitMemoryCards("save", 0u); // also waits for the worker
        Registry &all = registry();
        std::lock_guard<std::mutex> guard(all.lock);
        bool store = false;
        for (const VirtualMemoryCard *card : all.cards)
        {
            if (card->hasStore() && card->dirty())
                return false;
            store |= card->hasStore();
        }
        for (VirtualMemoryCard *card : all.cards)
            if (card->hasStore())
                card->startUndo();
        if (store)
            g_held.store(true, std::memory_order_release);
        return store;
    }

    bool cardSaveHeld()
    {
        return g_held.load(std::memory_order_acquire);
    }

    bool finishCardSave(bool jobEndedWell)
    {
        waitCardWorker();
        saveEndsForTests();
        // Under the registry's lock: a command's own commit on the IOP thread cannot take the files in between.
        Registry &all = registry();
        std::lock_guard<std::mutex> guard(all.lock);
        g_broken = 0u;
        if (std::exchange(g_discard, false) && g_held.load(std::memory_order_acquire))
        {
            for (VirtualMemoryCard *card : all.cards)
                if (card->hasStore())
                    card->undoChanges();
            g_held.store(false, std::memory_order_release);
            return false; // the job counts as failed: nothing of it is on the card or on the disk (and no later commit fails for it)
        }
        g_jobFailed = g_jobFailed || !jobEndedWell;
        if (!g_held.exchange(false, std::memory_order_acq_rel))
            return true;
        g_commitBy = "save";
        g_commitId = 1u;
        bool ok = true;
        for (VirtualMemoryCard *card : all.cards)
        {
            card->dropUndo();
            ok &= card->commit();
        }
        if (!ok)
            g_anyDirty.store(true, std::memory_order_release); // retried at the next hand-over
        return ok && g_broken == 0u;
    }

    void cardSlotIsSaved(uint32_t slot)
    {
        waitCardWorker(); // the worker sets g_keepOut and the store's state without the registry's lock
        Registry &all = registry();
        std::lock_guard<std::mutex> guard(all.lock);
        char file[32];
        std::snprintf(file, sizeof(file), "save-%03u.toasave", slot);
        if (g_keepOut != file)
            return;
        g_keepOut.clear();
        for (VirtualMemoryCard *card : all.cards)
            if (toasave::SaveStore *store = storeOf(card)) // a commit during the job may have left the new save out: one more
            {
                store->forgetRefused(file);
                card->markDirty({{0u}, {}, {}});
            }
    }

    void onCardWorker(std::function<void()> task)
    {
        Worker &w = worker();
        std::lock_guard<std::mutex> guard(w.lock);
        if (!w.started)
        {
            w.started = true;
            // Registered now, so it runs before what is older goes: the files are complete before the process ends.
            std::atexit([] { waitCardWorker(); });
            std::thread(&workerLoop).detach();
        }
        w.tasks.push_back(std::move(task));
        w.wake.notify_one();
    }

    void waitCardWorker()
    {
        Worker &w = worker();
        std::unique_lock<std::mutex> guard(w.lock);
        w.idle.wait(guard, [&w] { return w.tasks.empty() && !w.running; });
    }

    bool cardSaveBusy()
    {
        return g_busy.load(std::memory_order_acquire);
    }

    bool finishCardSaveInBackground(toasave::CardSave save)
    {
        const auto start = std::chrono::steady_clock::now();
        saveEndsForTests();
        Registry &all = registry();
        std::lock_guard<std::mutex> guard(all.lock);
        VirtualMemoryCard *card = nullptr;
        for (VirtualMemoryCard *c : all.cards)
            if (c->hasStore())
                card = c;
        if (!card || g_busy.load(std::memory_order_acquire) || !g_held.load(std::memory_order_acquire))
            return false;
        if (!card->dirty())
        {
            // The job byte also leaves "saving" for a moment when a save starts: nothing is due yet, the next poll holds again.
            g_held.store(false, std::memory_order_release);
            return true;
        }
        if (save.failed)
            card->undoChanges();
        else
            card->dropUndo();
        auto pages = std::make_shared<VirtualMemoryCard::PageCopy>(card->takeDirtyPages());
        g_busy.store(true, std::memory_order_release);
        g_held.store(false, std::memory_order_release);
        onCardWorker([card, pages, save = std::make_shared<toasave::CardSave>(std::move(save))]
                     {
                         struct Done // the save is over however this ends (also by an exception the worker catches)
                         {
                             ~Done() { g_busy.store(false, std::memory_order_release); }
                         } done;
                         bool ok = false, kept = false;
                         try
                         {
                             ok = card->writePages(*pages, *save, kept);
                         }
                         catch (const std::exception &error) // no memory, a path the system cannot name: as a disk that refuses
                         {
                             std::fprintf(stderr, "[memcard] the save was not written: %s\n", error.what());
                         }
                         catch (...)
                         {
                             std::fprintf(stderr, "[memcard] the save was not written\n");
                         }
                         if (save->failed) // the game still changes the part it left: later commits keep it out too
                             g_keepOut = save->keep;
                         if (!ok) // as a save of the player's that the disk refuses: the next commit tries again
                         {
                             g_jobFailed = save->failed;
                             g_waiting = std::make_unique<toasave::CardSave>(*save);
                             card->markDirty(*pages);
                         }
                         if (save->after)
                             save->after(ok && !kept && !save->failed, !ok && !save->failed);
                     });
        if (logCommits())
            std::fprintf(stderr, "[memcard] save handed to the worker: %zu pages, %lld us\n", pages->numbers.size(),
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(
                                                    std::chrono::steady_clock::now() - start)
                                                    .count()));
        return true;
    }

    // The changed pages, copied; they count as written from here on.
    VirtualMemoryCard::PageCopy VirtualMemoryCard::takeDirtyPages()
    {
        std::lock_guard<std::mutex> guard(m_lock);
        PageCopy copy;
        copy.numbers.reserve(m_dirtyPages);
        copy.bytes.reserve(size_t{m_dirtyPages} * kRawPageSize);
        if (g_shadow.size() != m_image.size()) // once: later commits keep it up to date
            copy.whole = m_image;
        for (uint32_t word = 0; word < m_dirty.size(); ++word)
            for (uint32_t bit = 0; m_dirty[word] != 0u && bit < 64u; ++bit)
                if ((m_dirty[word] >> bit & 1u) != 0u)
                {
                    const uint32_t page = word * 64u + bit;
                    copy.numbers.push_back(page);
                    const auto from = m_image.begin() + static_cast<std::ptrdiff_t>(uint64_t{page} * kRawPageSize);
                    copy.bytes.insert(copy.bytes.end(), from, from + kRawPageSize);
                }
        std::fill(m_dirty.begin(), m_dirty.end(), 0u);
        m_dirtyPages = 0u;
        return copy;
    }

    // The worker: no lock is held during the file work, and neither the live image nor the game's memory is read.
    bool VirtualMemoryCard::writePages(PageCopy &copy, const toasave::CardSave &save, bool &kept)
    {
        const auto start = std::chrono::steady_clock::now();
        if (!copy.whole.empty())
            g_shadow = std::move(copy.whole);
        for (size_t i = 0; i < copy.numbers.size(); ++i)
            std::memcpy(g_shadow.data() + size_t{copy.numbers[i]} * kRawPageSize, copy.bytes.data() + i * kRawPageSize, kRawPageSize);
        slowForTests();
        g_commitProgress.fetch_add(1u, std::memory_order_relaxed);
        toasave::SaveStore::CommitInfo info;
        info.background = true;
        info.failed = save.failed;
        if (save.failed)
            info.keep = save.keep;
        info.beforeFile = save.beforeFile;
        const bool stored = storeOf(this)->commit(g_shadow.data(), g_shadow.size(), info);
        kept = info.kept != 0u;
        g_commitProgress.fetch_add(1u, std::memory_order_relaxed);
        slowForTests();
        std::lock_guard<std::mutex> guard(m_lock);
        m_stats.writeCalls += info.written + info.removed;
        if (!stored)
        {
            if (m_stats.failures++ == 0u || logCommits())
                std::fprintf(stderr, "[memcard] saving to %s failed: %s - the last card changes are only in memory "
                                     "(retried); free disk space or fix the folder's write permission\n",
                             toasave::pathText(toasave::folderFor(m_path.parent_path())).c_str(), info.error.c_str());
            return false;
        }
        ++m_stats.commits;
        m_stats.pages += copy.numbers.size();
        if (logCommits())
            std::fprintf(stderr, "[memcard] commit %llu: %zu pages, toasave: %u written, %u removed, %u skipped, %lld us, by the worker\n",
                         static_cast<unsigned long long>(m_stats.commits), copy.numbers.size(), info.written, info.removed, info.skipped,
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(
                                                    std::chrono::steady_clock::now() - start)
                                                    .count()));
        return true;
    }

    void VirtualMemoryCard::startUndo()
    {
        std::lock_guard<std::mutex> guard(m_lock);
        m_undo = {};
        m_undo.seen.assign(m_dirty.size(), 0u);
        m_undo.bytes.reserve(size_t{kRawPageSize} * 4096u); // a save changes about 3000 pages: no growing in between
    }

    void VirtualMemoryCard::dropUndo()
    {
        std::lock_guard<std::mutex> guard(m_lock);
        m_undo = {};
    }

    void VirtualMemoryCard::undoChanges()
    {
        std::lock_guard<std::mutex> guard(m_lock);
        for (size_t i = 0; i < m_undo.pages.size() && !m_image.empty(); ++i)
        {
            const uint32_t page = m_undo.pages[i];
            std::memcpy(m_image.data() + size_t{page} * kRawPageSize, m_undo.bytes.data() + i * kRawPageSize, kRawPageSize);
            uint64_t &word = m_dirty[page / 64u];
            const uint64_t bit = uint64_t{1} << (page % 64u);
            m_dirtyPages -= (word & bit) != 0u; // holdCardSave: nothing was due when the job began
            word &= ~bit;
        }
        if (!m_undo.pages.empty())
            m_changedCard.store(true, std::memory_order_release);
        m_undo = {};
    }

    void VirtualMemoryCard::markDirty(const PageCopy &copy)
    {
        std::lock_guard<std::mutex> guard(m_lock);
        for (const uint32_t page : copy.numbers)
        {
            uint64_t &word = m_dirty[page / 64u];
            const uint64_t bit = uint64_t{1} << (page % 64u);
            m_dirtyPages += (word & bit) == 0u;
            word |= bit;
        }
        g_anyDirty.store(true, std::memory_order_release);
    }

    uint32_t VirtualMemoryCard::freeClusters() const
    {
        std::lock_guard<std::mutex> guard(m_lock);
        toasave::CardView card(m_image.data(), m_image.size());
        return card.parse() ? card.freeClusters() : 0u;
    }

    uint32_t cardFreeClusters()
    {
        Registry &all = registry();
        std::lock_guard<std::mutex> guard(all.lock);
        for (const VirtualMemoryCard *card : all.cards)
            if (card->hasStore())
                return card->freeClusters();
        return 0u;
    }

    bool cardSaveUnwritten()
    {
        if (g_busy.load(std::memory_order_acquire))
            return true;
        Registry &all = registry();
        std::lock_guard<std::mutex> guard(all.lock);
        for (const VirtualMemoryCard *card : all.cards)
            if (card->hasStore() && card->dirty())
                return true;
        return false;
    }

    void dropCardSave()
    {
        waitCardWorker(); // the save it writes was complete: it stays
        if (!g_held.load(std::memory_order_acquire))
            return;
        Registry &all = registry();
        std::lock_guard<std::mutex> guard(all.lock);
        for (VirtualMemoryCard *card : all.cards)
            if (card->hasStore())
                card->reopen();
        g_held.store(false, std::memory_order_release);
        g_discard = false;
        std::fprintf(stderr, "[memcard] a save state was loaded during a save: the save files stay as they were\n");
    }

    void abandonCardSave()
    {
        waitCardWorker();
        Registry &all = registry();
        std::lock_guard<std::mutex> guard(all.lock);
        // The hold stays until the job ends, so nothing the job still writes (also the system data) reaches the disk.
        g_discard = g_held.load(std::memory_order_acquire);
    }

    void endGivenUpSave(const std::string &keep)
    {
        waitCardWorker();
        Registry &all = registry();
        std::lock_guard<std::mutex> guard(all.lock);
        if (!std::exchange(g_discard, false) || !g_held.load(std::memory_order_acquire))
            return;
        // The game closes its card manager under the job and goes on with new card commands, which a longer hold would
        // keep from the disk: the card gets back what it held, the hold ends.
        for (VirtualMemoryCard *card : all.cards)
            if (card->hasStore())
                card->undoChanges();
        g_keepOut = keep; // should the job still go on, what it writes later of this file goes to no file
        g_held.store(false, std::memory_order_release);
    }

    VirtualMemoryCard::~VirtualMemoryCard()
    {
        if (hasStore())
            waitCardWorker();
        if (m_registered)
        {
            Registry &all = registry();
            std::lock_guard<std::mutex> guard(all.lock);
            all.cards.erase(std::remove(all.cards.begin(), all.cards.end(), this), all.cards.end());
        }
        std::lock_guard<std::mutex> guard(m_lock);
        (void)commitLocked();
        close();
        setStore(this, nullptr);
    }

    void VirtualMemoryCard::attach(std::filesystem::path path, bool createIfMissing)
    {
        const bool store = storeModeFor(path, createIfMissing);
        m_buffered = bufferEnabled() || store; // the store works on the in-memory image
        if (!m_buffered)
        {
            if (m_file.is_open())
                m_file.close();
            m_path = std::move(path);
            m_create = createIfMissing;
            m_opened = false;
            m_available = false;
            return;
        }
        if (hasStore())
            waitCardWorker();
        {
            std::lock_guard<std::mutex> guard(m_lock);
            (void)commitLocked();
            close();
            if (store)
            {
                const std::filesystem::path folder = toasave::folderFor(path.parent_path());
                std::fprintf(stderr, "[memcard] PS2X_SAVE_FORMAT=toasave: memory card 1 is %s (one file per save; "
                                     "%s is only read, to import it when that folder does not exist)\n",
                             toasave::pathText(folder).c_str(), toasave::pathText(path).c_str());
                setStore(this, std::make_unique<toasave::SaveStore>(folder, path));
            }
            else
                setStore(this, nullptr);
            m_path = std::move(path);
            m_create = createIfMissing;
            m_opened = false;
            m_available = false;
        }
        if (!m_registered)
        {
            static std::once_flag exitHook;
            std::call_once(exitHook, []
                           { std::atexit([]
                                         {
                                             g_anyDirty.store(true);
                                             commitMemoryCards(); }); });
            Registry &all = registry();
            std::lock_guard<std::mutex> guard(all.lock);
            all.cards.push_back(this);
            m_registered = true;
        }
    }

    void VirtualMemoryCard::reset()
    {
        m_terminator = kTerminatorReady;
        m_transferAddress = 0u;
    }

    bool VirtualMemoryCard::present()
    {
        if (!m_buffered)
        {
            if (!m_opened)
                m_available = open();
            return m_available;
        }
        std::lock_guard<std::mutex> guard(m_lock);
        if (!m_opened)
            m_available = open();
        return m_available;
    }

    void VirtualMemoryCard::close()
    {
        closeNative(m_handle);
        m_handle = kNoHandle;
        std::vector<uint8_t>().swap(m_image);
        std::vector<uint64_t>().swap(m_dirty);
        m_dirtyPages = 0u;
    }

    bool VirtualMemoryCard::open()
    {
        if (!m_buffered)
            return openUnbuffered();
        m_opened = true;
        if (m_path.empty())
            return false;
        if (toasave::SaveStore *store = storeOf(this))
        {
            m_image = store->open();
            g_shadow = m_image;
            g_jobFailed = false;
            g_waiting.reset();
            m_dirty.assign((kPageCount + 63u) / 64u, 0u);
            m_dirtyPages = 0u;
            return m_image.size() == kImageSize;
        }
        std::error_code error;
        const bool exists = std::filesystem::exists(m_path, error);
        bool created = false;
        if (!exists)
        {
            if (!m_create)
                return false;
            if (m_path.has_parent_path())
                std::filesystem::create_directories(m_path.parent_path(), error);
            std::ofstream file(m_path, std::ios::binary | std::ios::trunc);
            const std::vector<uint8_t> blank(uint64_t{kRawPageSize} * kPagesPerBlock * 64u, uint8_t{0xFFu});
            for (uint64_t written = 0; written < kImageSize; written += blank.size())
                file.write(reinterpret_cast<const char *>(blank.data()), static_cast<std::streamsize>(blank.size()));
            file.close();
            if (!file)
                return false;
            created = true;
        }
        else if (std::filesystem::file_size(m_path, error) != kImageSize)
        {
            return false;
        }
        m_handle = openNative(m_path);
        if (m_handle == kNoHandle)
        {
            std::fprintf(stderr, "[memcard] cannot open %s: %s - the card stays unavailable\n", toasave::pathText(m_path).c_str(),
                         lastError().c_str());
            return false;
        }
        m_image.assign(static_cast<size_t>(kImageSize), uint8_t{0xFFu});
        if (!readAt(m_handle, 0u, m_image.data(), m_image.size()))
        {
            std::fprintf(stderr, "[memcard] cannot read %s: %s - the card stays unavailable\n", toasave::pathText(m_path).c_str(),
                         lastError().c_str());
            close();
            return false;
        }
        m_dirty.assign((kPageCount + 63u) / 64u, 0u);
        m_dirtyPages = 0u;
        if (created)
            (void)syncNative(m_handle);
        return true;
    }

    bool VirtualMemoryCard::dirty() const noexcept
    {
        std::lock_guard<std::mutex> guard(m_lock);
        return m_dirtyPages != 0u;
    }

    VirtualMemoryCard::Stats VirtualMemoryCard::stats() const
    {
        std::lock_guard<std::mutex> guard(m_lock);
        return m_stats;
    }

    bool VirtualMemoryCard::commit()
    {
        std::lock_guard<std::mutex> guard(m_lock);
        return commitLocked();
    }

    bool VirtualMemoryCard::hasStore() const
    {
        return storeOf(this) != nullptr;
    }

    void VirtualMemoryCard::reopen()
    {
        std::lock_guard<std::mutex> guard(m_lock);
        m_undo = {};
        close();
        m_available = open();
    }

    bool VirtualMemoryCard::commitLocked()
    {
        if (m_dirtyPages == 0u || (g_held.load(std::memory_order_acquire) && storeOf(this)))
            return true;
        toasave::SaveStore *store = m_handle == kNoHandle ? storeOf(this) : nullptr;
        if (m_handle == kNoHandle && !store)
            return true;
        const auto start = std::chrono::steady_clock::now();
        if (store)
        {
            // PS2X_SAVE_FORMAT=toasave: the save directories the dirty pages changed go to their files.
            g_commitProgress.fetch_add(1u, std::memory_order_relaxed);
            toasave::SaveStore::CommitInfo info;
            if (!g_shadow.empty()) // the next hand-over brings only what changes after this commit
                for (uint32_t page = 0; page < kPageCount; ++page)
                    if ((m_dirty[page / 64u] >> (page % 64u) & 1u) != 0u)
                        std::memcpy(g_shadow.data() + size_t{page} * kRawPageSize, m_image.data() + size_t{page} * kRawPageSize, kRawPageSize);
            info.failed = g_jobFailed;
            info.keep = g_keepOut;
            if (g_waiting)
                info.beforeFile = g_waiting->beforeFile;
            const bool stored = store->commit(m_image.data(), m_image.size(), info);
            g_broken += info.broken;
            g_commitProgress.fetch_add(1u, std::memory_order_relaxed);
            m_stats.writeCalls += info.written + info.removed;
            if (!stored)
            {
                if (m_stats.failures++ == 0u || logCommits())
                    std::fprintf(stderr, "[memcard] saving to %s failed: %s - the last card changes are only in memory "
                                         "(retried); free disk space or fix the folder's write permission\n",
                                 toasave::pathText(toasave::folderFor(m_path.parent_path())).c_str(), info.error.c_str());
                return false;
            }
            g_jobFailed = false;
            if (const std::unique_ptr<toasave::CardSave> waited = std::move(g_waiting); waited && waited->late)
                waited->late();
            const size_t pages = m_dirtyPages;
            std::fill(m_dirty.begin(), m_dirty.end(), 0u);
            m_dirtyPages = 0u;
            ++m_stats.commits;
            m_stats.pages += pages;
            if (logCommits())
                std::fprintf(stderr, "[memcard] commit %llu: %zu pages, toasave: %u written, %u removed, %u skipped%s%s, "
                                     "%lld us, by %s 0x%x\n",
                             static_cast<unsigned long long>(m_stats.commits), pages, info.written, info.removed,
                             info.skipped, info.unformatted ? ", card not formatted" : "",
                             info.backupPending ? ", backup block pending" : "",
                             static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(
                                                        std::chrono::steady_clock::now() - start)
                                                        .count()),
                             g_commitBy, g_commitId);
            return true;
        }
        const auto isDirty = [this](uint32_t page) { return (m_dirty[page / 64u] >> (page % 64u) & 1u) != 0u; };
        uint64_t calls = 0u;
        bool ok = true;
        for (uint32_t page = 0u; page < kPageCount && ok;)
        {
            if (!isDirty(page))
            {
                ++page;
                continue;
            }
            uint32_t end = page + 1u;
            while (end < kPageCount && isDirty(end))
                ++end;
            const uint64_t offset = uint64_t{kRawPageSize} * page;
            ok = writeAt(m_handle, offset, m_image.data() + offset, size_t{kRawPageSize} * (end - page));
            g_commitProgress.fetch_add(1u, std::memory_order_relaxed);
            ++calls;
            page = end;
        }
        ok = ok && syncNative(m_handle);
        g_commitProgress.fetch_add(1u, std::memory_order_relaxed);
        m_stats.writeCalls += calls;
        if (!ok)
        {
            // The pages stay dirty and the next hand-over retries them.
            if (m_stats.failures++ == 0u || logCommits())
                std::fprintf(stderr, "[memcard] saving to %s failed: %s - the last card changes are only in memory "
                                     "(retried); free disk space or fix the folder's write permission\n",
                             toasave::pathText(m_path).c_str(), lastError().c_str());
            return false;
        }
        const size_t pages = m_dirtyPages;
        std::fill(m_dirty.begin(), m_dirty.end(), 0u);
        m_dirtyPages = 0u;
        ++m_stats.commits;
        m_stats.pages += pages;
        if (logCommits())
            std::fprintf(stderr, "[memcard] commit %llu: %zu pages in %llu writes + sync, %lld us, by %s 0x%x\n",
                         static_cast<unsigned long long>(m_stats.commits), pages, static_cast<unsigned long long>(calls),
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(
                                                    std::chrono::steady_clock::now() - start)
                                                    .count()),
                         g_commitBy, g_commitId);
        return true;
    }

    // ---- unbuffered path (PS2X_MC_BUFFER off): the code before the buffering, unchanged -------------------------
    bool VirtualMemoryCard::openUnbuffered()
    {
        m_opened = true;
        if (m_path.empty())
            return false;
        std::error_code error;
        const bool exists = std::filesystem::exists(m_path, error);
        if (!exists)
        {
            if (!m_create)
                return false;
            if (m_path.has_parent_path())
                std::filesystem::create_directories(m_path.parent_path(), error);
            std::ofstream created(m_path, std::ios::binary | std::ios::trunc);
            const std::vector<uint8_t> blank(uint64_t{kRawPageSize} * kPagesPerBlock * 64u, uint8_t{0xFFu});
            for (uint64_t written = 0; written < kImageSize; written += blank.size())
                created.write(reinterpret_cast<const char *>(blank.data()), static_cast<std::streamsize>(blank.size()));
            if (!created)
                return false;
        }
        else if (std::filesystem::file_size(m_path, error) != kImageSize)
        {
            return false;
        }
        m_file.open(m_path, std::ios::binary | std::ios::in | std::ios::out);
        return m_file.is_open();
    }

    void VirtualMemoryCard::readUnbuffered(uint64_t address, uint8_t *destination, size_t size)
    {
        std::fill_n(destination, size, uint8_t{0xFFu});
        if (address >= kImageSize)
            return;
        const size_t available = static_cast<size_t>(std::min<uint64_t>(size, kImageSize - address));
        m_file.clear();
        m_file.seekg(static_cast<std::streamoff>(address));
        m_file.read(reinterpret_cast<char *>(destination), static_cast<std::streamsize>(available));
    }

    void VirtualMemoryCard::writeUnbuffered(uint64_t address, const uint8_t *source, size_t size)
    {
        if (address >= kImageSize)
            return;
        const size_t available = static_cast<size_t>(std::min<uint64_t>(size, kImageSize - address));
        m_file.clear();
        m_file.seekp(static_cast<std::streamoff>(address));
        m_file.write(reinterpret_cast<const char *>(source), static_cast<std::streamsize>(available));
        m_file.flush();
    }

    // ---- buffered path -------------------------------------------------------------------------------------------
    void VirtualMemoryCard::read(uint64_t address, uint8_t *destination, size_t size)
    {
        if (!m_buffered)
            return readUnbuffered(address, destination, size);
        std::fill_n(destination, size, uint8_t{0xFFu});
        std::lock_guard<std::mutex> guard(m_lock);
        if (address >= kImageSize || m_image.empty())
            return;
        const size_t available = static_cast<size_t>(std::min<uint64_t>(size, kImageSize - address));
        std::memcpy(destination, m_image.data() + address, available);
    }

    // source == nullptr writes 0xFF (an erased block).
    void VirtualMemoryCard::write(uint64_t address, const uint8_t *source, size_t size)
    {
        if (!m_buffered)
            return writeUnbuffered(address, source, size);
        std::lock_guard<std::mutex> guard(m_lock);
        if (address >= kImageSize || m_image.empty() || size == 0u)
            return;
        const size_t available = static_cast<size_t>(std::min<uint64_t>(size, kImageSize - address));
        const uint32_t first = static_cast<uint32_t>(address / kRawPageSize);
        const uint32_t last = static_cast<uint32_t>((address + available - 1u) / kRawPageSize);
        if (!m_undo.seen.empty() && g_held.load(std::memory_order_acquire))
            for (uint32_t page = first; page <= last; ++page)
            {
                const uint64_t bit = uint64_t{1} << (page % 64u);
                if ((m_undo.seen[page / 64u] & bit) != 0u)
                    continue;
                m_undo.seen[page / 64u] |= bit;
                m_undo.pages.push_back(page);
                const auto from = m_image.begin() + static_cast<std::ptrdiff_t>(uint64_t{page} * kRawPageSize);
                m_undo.bytes.insert(m_undo.bytes.end(), from, from + kRawPageSize);
            }
        if (source)
            std::memcpy(m_image.data() + address, source, available);
        else
            std::fill_n(m_image.data() + address, available, uint8_t{0xFFu});
        for (uint32_t page = first; page <= last; ++page)
        {
            uint64_t &word = m_dirty[page / 64u];
            const uint64_t bit = uint64_t{1} << (page % 64u);
            if ((word & bit) == 0u)
            {
                word |= bit;
                ++m_dirtyPages;
            }
        }
        g_anyDirty.store(true, std::memory_order_release);
    }

    void VirtualMemoryCard::eraseBlock(uint64_t address)
    {
        if (!m_buffered)
        {
            const std::vector<uint8_t> blank(uint64_t{kRawPageSize} * kPagesPerBlock, uint8_t{0xFFu});
            writeUnbuffered(address, blank.data(), blank.size());
            return;
        }
        write(address, nullptr, size_t{kRawPageSize} * kPagesPerBlock);
    }

    size_t VirtualMemoryCard::transfer(const std::vector<uint8_t> &command, std::vector<uint8_t> &response)
    {
        if (command.size() < 2u || command[0] != kDeviceMemoryCard || !present())
            return 0u;

        if (m_changedCard.exchange(false, std::memory_order_acq_rel))
            m_terminator = 0xFFu; // what a card says that was put in just now

        size_t cursor = 2u;
        auto next = [&]() -> uint8_t
        { return cursor < command.size() ? command[cursor++] : uint8_t{0u}; };

        std::vector<uint8_t> out{0x00u, 0x00u};
        auto acknowledge = [&](size_t length)
        {
            while (out.size() + 2u < length)
                out.push_back(0x00u);
            out.push_back(kAck);
            out.push_back(m_terminator);
        };

        if (refusedForTests(command[1])) // neither acknowledged nor done
        {
            std::fill(response.begin(), response.end(), uint8_t{0u});
            return command.size();
        }

        switch (command[1])
        {
        case kProbe:
        case kWriteDeleteEnd:
        case kReadWriteEnd:
            acknowledge(4u);
            break;
        case kSetEraseSector:
        case kSetWriteSector:
        case kSetReadSector:
        {
            std::array<uint8_t, 4> bytes{};
            for (uint8_t &byte : bytes)
                byte = next();
            (void)next();
            const uint32_t sector = bytes[0] | (bytes[1] << 8u) | (bytes[2] << 16u) | (static_cast<uint32_t>(bytes[3]) << 24u);
            m_transferAddress = uint64_t{kRawPageSize} * sector;
            acknowledge(9u);
            break;
        }
        case kGetSpecs:
        {
            const std::array<uint8_t, 8> specs{static_cast<uint8_t>(kPageSize), static_cast<uint8_t>(kPageSize >> 8u),
                                               static_cast<uint8_t>(kPagesPerBlock), static_cast<uint8_t>(kPagesPerBlock >> 8u),
                                               static_cast<uint8_t>(kPageCount), static_cast<uint8_t>(kPageCount >> 8u),
                                               static_cast<uint8_t>(kPageCount >> 16u), static_cast<uint8_t>(kPageCount >> 24u)};
            uint8_t checksum = 0u;
            out.push_back(kAck);
            for (const uint8_t byte : specs)
            {
                out.push_back(byte);
                checksum ^= byte;
            }
            out.push_back(checksum);
            out.push_back(m_terminator);
            break;
        }
        case kSetTerminator:
            m_terminator = next();
            out.push_back(0x00u);
            out.push_back(kAck);
            out.push_back(m_terminator);
            break;
        case kGetTerminator:
            out.push_back(kAck);
            out.push_back(m_terminator);
            out.push_back(m_terminator);
            break;
        case kWriteData:
        {
            const uint8_t length = next();
            std::vector<uint8_t> data(length);
            uint8_t checksum = 0u;
            for (uint8_t &byte : data)
            {
                byte = next();
                checksum ^= byte;
            }
            write(m_transferAddress, data.data(), data.size());
            m_transferAddress += length;
            out.push_back(0x00u);
            out.push_back(kAck);
            out.insert(out.end(), length, uint8_t{0x00u});
            out.push_back(checksum);
            out.push_back(m_terminator);
            break;
        }
        case kReadData:
        {
            const uint8_t length = next();
            std::vector<uint8_t> data(length);
            read(m_transferAddress, data.data(), data.size());
            m_transferAddress += length;
            uint8_t checksum = 0u;
            for (const uint8_t byte : data)
                checksum ^= byte;
            out.push_back(0x00u);
            out.push_back(kAck);
            out.insert(out.end(), data.begin(), data.end());
            out.push_back(checksum);
            out.push_back(m_terminator);
            break;
        }
        case kEraseBlock:
            eraseBlock(m_transferAddress);
            acknowledge(4u);
            break;
        case kBoot:
        case kAuthF7:
            acknowledge(5u);
            break;
        case kAuthReset:
            m_terminator = kTerminatorReady;
            acknowledge(5u);
            break;
        case kAuthXor:
        {
            const uint8_t mode = next();
            switch (mode)
            {
            case 0x01u:
            case 0x02u:
            case 0x04u:
            case 0x0Fu:
            case 0x11u:
            case 0x13u:
            {
                uint8_t checksum = 0u;
                for (int i = 0; i < 8; ++i)
                    checksum ^= next();
                out.push_back(0x00u);
                out.push_back(kAck);
                out.insert(out.end(), 8u, uint8_t{0x00u});
                out.push_back(checksum);
                out.push_back(m_terminator);
                break;
            }
            case 0x06u:
            case 0x07u:
            case 0x0Bu:
                acknowledge(14u);
                break;
            default:
                acknowledge(5u);
                break;
            }
            break;
        }
        default:
            return 0u;
        }

        std::copy_n(out.begin(), std::min(out.size(), response.size()), response.begin());
        return out.size();
    }
}
