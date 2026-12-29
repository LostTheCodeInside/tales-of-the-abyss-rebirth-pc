#include "runtime/ps2_save_state.h"
#include "runtime/ps2_hold.h"
#include "runtime/ps2_fast_forward.h"
#include "ps2_path3_fifo.h"

#include "ps2_error_stop.h"
#include "ps2_runtime.h"
#include "ps2x/iop/iop_subsystem.h"
#include "ps2x/iop/se_diag.h"
#include "runtime/ee_scheduler.h"
#include "runtime/gs/gs_backend_state.h"
#include "runtime/ps2_async_vif.h"
#include "runtime/ps2_button_icons.h"
#include "Kernel/Stubs/CD.h"
#include "Kernel/Stubs/SIF.h"
#include "GuestKernelMemory.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <thread>
#include <variant>

void saveVuState(VU1Interpreter &vu, ps2x::state::Writer &out);
void loadVuState(VU1Interpreter &vu, ps2x::state::Reader &in);
void saveSyscallHostState(ps2x::state::Writer &out);
void loadSyscallHostState(ps2x::state::Reader &in, uint8_t *rdram);

namespace ps2x
{
    extern std::atomic<bool> g_completedDmacPending; // ps2_memory.cpp
}

namespace ps2x::iop::detail
{
    void dropCardSave(); // iop_memcard.h
}

namespace ps2x::savestate
{
    namespace
    {
        constexpr uint64_t kMagic = 0x3145544154535832ull;
        constexpr uint32_t kVersion = 1u;

        struct Extension
        {
            std::string name;
            SaveFn save;
            LoadFn load;
        };

        struct Request
        {
            bool load = false;
            std::filesystem::path path;
            SaveOptions options;
        };

        struct Registry
        {
            std::mutex mutex;
            std::vector<Extension> extensions;
            std::optional<Request> request;
            std::filesystem::path quickSlot;
            std::string message;
            std::chrono::steady_clock::time_point messageTime{};
            float messageSeconds = 2.5f;
            uint32_t deferred = 0u;
            std::string elfDigest; // setElfDigest: the ELFC footer of saved states
        };

        std::atomic<LoadCheckFn> s_loadCheck{nullptr};
        std::atomic<FieldHookFn> s_fieldHook{nullptr};
        std::atomic<const char *(*)()> s_saveBlocker{nullptr};
        std::atomic<SaveCheckFn> s_saveCheck{nullptr};

        Registry &registry()
        {
            static Registry instance;
            return instance;
        }

        std::atomic<bool> s_requestPending{false};

        struct TimedRequest
        {
            uint64_t field = ~0ull;
            std::filesystem::path path;
        };

        TimedRequest parseTimed(const char *name)
        {
            TimedRequest result;
            const char *value = std::getenv(name);
            if (!value || !*value)
                return result;
            const std::string text(value);
            const size_t colon = text.find(':');
            if (colon == std::string::npos || colon == 0u)
                return result;
            result.field = std::strtoull(text.substr(0, colon).c_str(), nullptr, 10);
            result.path = text.substr(colon + 1u);
            return result;
        }

        TimedRequest &timedSave()
        {
            static TimedRequest request = parseTimed("PS2X_STATE_SAVE_AT");
            return request;
        }

        TimedRequest &timedLoad()
        {
            static TimedRequest request = parseTimed("PS2X_STATE_LOAD_AT");
            return request;
        }

        void post(Request request)
        {
            std::optional<Request> replaced;
            {
                Registry &r = registry();
                std::lock_guard<std::mutex> lock(r.mutex);
                replaced = std::move(r.request);
                r.request = std::move(request);
                r.deferred = 0u;
                s_requestPending.store(true, std::memory_order_release);
            }
            // A request still waiting is replaced by the newer one (as before); its owner hears that it was not written.
            if (replaced && replaced->options.done)
                replaced->options.done(false, "replaced by a newer save or load request");
        }

        void notify(const std::string &text, float seconds = 2.5f)
        {
            std::cerr << "[savestate] " << text << std::endl;
            Registry &r = registry();
            std::lock_guard<std::mutex> lock(r.mutex);
            r.message = text;
            r.messageTime = std::chrono::steady_clock::now();
            r.messageSeconds = seconds;
        }

        // The writer thread. One job at a time: the EE posts a built state only while no write runs
        // (serviceStateRequests defers a save or load until then), so it never waits for the disk. The buffer of the
        // last written state is kept (cleared, capacity kept) and handed back for the next one: no regrowth and no
        // fresh pages on the EE thread after the first save.
        class StateWriter
        {
        public:
            ~StateWriter() { stop(); }

            [[nodiscard]] bool busy() const noexcept { return m_busy.load(std::memory_order_acquire); }

            bool iconVisible() const
            {
                if (busy())
                    return true;
                std::lock_guard<std::mutex> lock(m_mutex);
                return m_lastStart != std::chrono::steady_clock::time_point{} &&
                       std::chrono::steady_clock::now() - m_lastStart < std::chrono::duration<double>(kSaveIconMinSeconds);
            }

            // The buffer to build the next state into (empty; capacity of the last state).
            std::vector<uint8_t> takeBuffer()
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                std::vector<uint8_t> buffer;
                buffer.swap(m_spare);
                buffer.clear();
                return buffer;
            }

            void submit(std::filesystem::path path, std::vector<uint8_t> data, SaveOptions options, uint64_t field)
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (!m_thread.joinable())
                    m_thread = std::thread([this] { run(); });
                m_job = Job{std::move(path), std::move(data), std::move(options), field};
                m_busy.store(true, std::memory_order_release);
                m_lastStart = std::chrono::steady_clock::now();
                m_cv.notify_all();
            }

            void flush()
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_cv.wait(lock, [this] { return !m_job && !m_busy.load(std::memory_order_acquire); });
            }

        private:
            struct Job
            {
                std::filesystem::path path;
                std::vector<uint8_t> data;
                SaveOptions options;
                uint64_t field = 0u;
            };

            void stop()
            {
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_stop = true;
                    m_cv.notify_all();
                }
                if (m_thread.joinable())
                    m_thread.join(); // a job still queued is written first (run() empties the queue before it ends)
            }

            void run()
            {
                for (;;)
                {
                    Job job;
                    {
                        std::unique_lock<std::mutex> lock(m_mutex);
                        m_cv.wait(lock, [this] { return m_job.has_value() || m_stop; });
                        if (!m_job)
                            return;
                        job = std::move(*m_job);
                        m_job.reset();
                    }
                    std::string error;
                    const bool ok = write(job, error);
                    if (ok && !job.options.quiet)
                        notify("State saved (field " + std::to_string(job.field) + ")");
                    else if (!ok)
                        notify(std::string("Save failed: ") + error);
                    if (job.options.done)
                    {
                        try
                        {
                            job.options.done(ok, error);
                        }
                        catch (const std::exception &e)
                        {
                            std::cerr << "[savestate] save callback failed: " << e.what() << std::endl;
                        }
                    }
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_spare = std::move(job.data);
                    m_busy.store(false, std::memory_order_release);
                    m_cv.notify_all();
                }
            }

            static bool write(const Job &job, std::string &error)
            {
                try
                {
                    std::error_code ec;
                    if (job.path.has_parent_path())
                        std::filesystem::create_directories(job.path.parent_path(), ec);
                    const std::filesystem::path temp = job.path.string() + ".tmp";
                    {
                        std::ofstream file(temp, std::ios::binary | std::ios::trunc);
                        file.write(reinterpret_cast<const char *>(job.data.data()), static_cast<std::streamsize>(job.data.size()));
                        file.close();
                        if (!file)
                            throw ps2x::state::Error("could not write " + temp.string());
                    }
                    std::filesystem::rename(temp, job.path, ec);
                    if (ec)
                        throw ps2x::state::Error("could not replace " + job.path.string() + ": " + ec.message());
                    return true;
                }
                catch (const std::exception &e)
                {
                    error = e.what();
                    return false;
                }
            }

            mutable std::mutex m_mutex;
            std::condition_variable m_cv;
            std::optional<Job> m_job;
            std::vector<uint8_t> m_spare;
            std::atomic<bool> m_busy{false};
            std::chrono::steady_clock::time_point m_lastStart{};
            bool m_stop = false;
            std::thread m_thread;
        };

        StateWriter &stateWriter()
        {
            static StateWriter instance;
            return instance;
        }

        template <size_t I = 0, typename V>
        void emplaceIndex(V &value, size_t index)
        {
            if constexpr (I < std::variant_size_v<V>)
            {
                if (index == I)
                    value.template emplace<I>();
                else
                    emplaceIndex<I + 1>(value, index);
            }
            else
            {
                throw ps2x::state::Error("state variant index out of range");
            }
        }
    }

    void registerSaveCheck(SaveCheckFn check)
    {
        s_saveCheck.store(check, std::memory_order_release);
    }

    void registerLoadCheck(LoadCheckFn check)
    {
        s_loadCheck.store(check, std::memory_order_release);
    }

    namespace
    {
        constexpr char kFooterTag[4] = {'E', 'L', 'F', 'C'};
        constexpr char kFooterEnd[4] = {'2', 'X', 'F', 'T'};
        constexpr size_t kDigestSize = 40u;
        constexpr size_t kFooterSize = sizeof kFooterTag + kDigestSize + sizeof kFooterEnd;

        bool digestText(const std::string &text)
        {
            if (text.size() != kDigestSize)
                return false;
            for (const char c : text)
                if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
                    return false;
            return true;
        }

        // The ELFC footer's digest of a state file; empty when it has none (or an odd one).
        std::string footerDigest(const std::vector<uint8_t> &bytes)
        {
            if (bytes.size() < kFooterSize)
                return {};
            const uint8_t *footer = bytes.data() + (bytes.size() - kFooterSize);
            if (std::memcmp(footer, kFooterTag, sizeof kFooterTag) != 0 ||
                std::memcmp(footer + sizeof kFooterTag + kDigestSize, kFooterEnd, sizeof kFooterEnd) != 0)
                return {};
            std::string digest(reinterpret_cast<const char *>(footer + sizeof kFooterTag), kDigestSize);
            return digestText(digest) ? digest : std::string();
        }
    }

    void setElfDigest(std::string sha1Hex)
    {
        Registry &r = registry();
        std::lock_guard<std::mutex> lock(r.mutex);
        r.elfDigest = digestText(sha1Hex) ? std::move(sha1Hex) : std::string();
    }

    void registerFieldHook(FieldHookFn hook)
    {
        s_fieldHook.store(hook, std::memory_order_release);
    }

    void setSaveBlocker(const char *(*reason)())
    {
        s_saveBlocker.store(reason, std::memory_order_release);
    }

    void registerExtension(std::string name, SaveFn save, LoadFn load)
    {
        Registry &r = registry();
        std::lock_guard<std::mutex> lock(r.mutex);
        for (Extension &extension : r.extensions)
        {
            if (extension.name == name)
            {
                extension.save = std::move(save);
                extension.load = std::move(load);
                return;
            }
        }
        r.extensions.push_back(Extension{std::move(name), std::move(save), std::move(load)});
    }

    void setQuickSlotPath(std::filesystem::path path)
    {
        Registry &r = registry();
        std::lock_guard<std::mutex> lock(r.mutex);
        r.quickSlot = std::move(path);
    }

    std::atomic<uint32_t> g_loadCount{0};

    uint32_t loadCount()
    {
        return g_loadCount.load(std::memory_order_acquire);
    }

    std::filesystem::path quickSlotPath()
    {
        Registry &r = registry();
        std::lock_guard<std::mutex> lock(r.mutex);
        return r.quickSlot.empty() ? std::filesystem::path("states/quick.state") : r.quickSlot;
    }

    void requestSave(std::filesystem::path path)
    {
        post(Request{false, std::move(path), {}});
    }

    void requestSave(std::filesystem::path path, SaveOptions options)
    {
        post(Request{false, std::move(path), std::move(options)});
    }

    namespace
    {
        std::atomic<bool (*)()> s_iconSource{nullptr};
        std::atomic<int64_t> s_iconSourceSince{0}; // steady ns when the source last turned true (0: false)
    }

    void setIconSource(bool (*source)())
    {
        s_iconSource.store(source, std::memory_order_release);
    }

    bool saveIconVisible()
    {
        if (stateWriter().iconVisible())
            return true;
        bool (*source)() = s_iconSource.load(std::memory_order_acquire);
        if (!source)
            return false;
        const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch()).count();
        int64_t since = s_iconSourceSince.load(std::memory_order_relaxed);
        if (source())
        {
            if (since == 0)
                s_iconSourceSince.compare_exchange_strong(since, now, std::memory_order_relaxed);
            return true;
        }
        if (since != 0 && now - since < static_cast<int64_t>(kSaveIconMinSeconds * 1e9))
            return true;
        if (since != 0)
            s_iconSourceSince.store(0, std::memory_order_relaxed);
        return false;
    }

    void flushWrites()
    {
        stateWriter().flush();
    }

    void requestLoad(std::filesystem::path path)
    {
        post(Request{true, std::move(path), {}});
    }

    void requestQuickSave()
    {
        requestSave(quickSlotPath());
    }

    void requestQuickLoad()
    {
        requestLoad(quickSlotPath());
    }

    namespace
    {
        std::mutex s_pokeMutex;
        std::vector<std::pair<uint32_t, uint32_t>> s_pokes;
        std::atomic<bool> s_pokePending{false};
    }

    void requestPoke(uint32_t address, uint32_t value)
    {
        std::lock_guard<std::mutex> lock(s_pokeMutex);
        s_pokes.emplace_back(address & PS2_RAM_MASK & ~3u, value);
        s_pokePending.store(true, std::memory_order_release);
    }

    bool overlayMessage(std::string &text, float &alpha)
    {
        Registry &r = registry();
        std::lock_guard<std::mutex> lock(r.mutex);
        if (r.message.empty())
            return false;
        const float kVisibleSeconds = r.messageSeconds;
        const float age = std::chrono::duration<float>(std::chrono::steady_clock::now() - r.messageTime).count();
        if (age >= kVisibleSeconds)
            return false;
        text = r.message;
        alpha = age < kVisibleSeconds - 0.5f ? 1.0f : (kVisibleSeconds - age) / 0.5f;
        return true;
    }
}

struct GSStateAccess
{
    template <typename Ar>
    static void serialize(GS &gs, Ar &ar)
    {
        using namespace ps2x::state;
        std::lock_guard<std::recursive_mutex> lock(gs.m_stateMutex);
        std::lock_guard<std::mutex> lifetime(gs.m_backendLifetimeMutex);
        ar.section(fourcc("GSFE"));
        fields(ar, gs.m_ctx, gs.m_prim, gs.m_primRegister, gs.m_prmodeRegister, gs.m_curR, gs.m_curG, gs.m_curB, gs.m_curA, gs.m_curQ,
               gs.m_curS, gs.m_curT, gs.m_curU, gs.m_curV, gs.m_curFog, gs.m_fogR, gs.m_fogG, gs.m_fogB, gs.m_prmodecont, gs.m_pabe,
               gs.m_scanmsk, gs.m_dimx, gs.m_dthe, gs.m_colclamp, gs.m_texa, gs.m_texclut, gs.m_bitbltbuf, gs.m_trxpos, gs.m_trxreg,
               gs.m_trxdir, gs.m_vtxQueue, gs.m_vtxCount, gs.m_vtxIndex, gs.m_lastDisplayBaseBytes, gs.m_preferredDisplaySourceFrame,
               gs.m_preferredDisplayDestFbp, gs.m_hasPreferredDisplaySource);

        ar.section(fourcc("GSVR"));
        std::vector<uint8_t> vram;
        GSBackendState backendState;
        auto *access = dynamic_cast<GSBackendStateAccess *>(gs.m_backend.get());
        if constexpr (!Ar::kLoading)
        {
            if (gs.m_backend)
            {
                gs.m_backend->Flush();
                gs.m_backend->SnapshotVram(vram);
                if (access)
                    access->ExportState(backendState);
            }
            else if (gs.m_localMemoryStorage)
            {
                vram.assign(gs.m_localMemoryStorage, gs.m_localMemoryStorage + gs.m_localMemorySize);
            }
        }
        fields(ar, vram, backendState.clut, backendState.clutCbp, backendState.cachePageBase, backendState.cacheBytes,
               backendState.transfer, backendState.transferState, backendState.localToHost, backendState.localToHostReadPos);
        if constexpr (Ar::kLoading)
        {
            if (!gs.m_localMemoryStorage || vram.size() != gs.m_localMemorySize)
                throw Error("state VRAM size does not match");
            std::memcpy(gs.m_localMemoryStorage, vram.data(), vram.size());
            ps2x::btnicons::g_vramEpoch.fetch_add(1u, std::memory_order_acq_rel); // button icons: GS memory replaced
            if (gs.m_backend)
            {
                gs.m_backend->Initialize(gs.m_localMemoryStorage, gs.m_localMemorySize);
                if (access)
                    access->ImportState(backendState);
                if (gs.m_rawGif)
                    replayRegisters(gs);
            }
        }
    }

    // A raw GIF back end (PCSX2's GS) resets its registers when it gets the state's VRAM. Games set some of them once
    // (Tales of the Abyss draws a grey screen after a load without its FRAME, TEST, ALPHA... values), so the values the
    // front end kept are sent again as one A+D packet. Transfer, vertex and SIGNAL/FINISH/LABEL registers are left
    // out; TEX0 reloads the CLUT for palette textures, as the GS's CLUT buffer is gone too.
    static void replayRegisters(GS &gs)
    {
        std::vector<std::pair<uint8_t, uint64_t>> regs;
        const auto prim = [](const GSPrimReg &p, bool withType)
        {
            return (withType ? static_cast<uint64_t>(p.type) & 7u : 0u) | (uint64_t{p.iip} << 3) | (uint64_t{p.tme} << 4) |
                   (uint64_t{p.fge} << 5) | (uint64_t{p.abe} << 6) | (uint64_t{p.aa1} << 7) | (uint64_t{p.fst} << 8) |
                   (uint64_t{p.ctxt} << 9) | (uint64_t{p.fix} << 10);
        };
        regs.emplace_back(0x1Au, uint64_t{gs.m_prmodecont});                                      // PRMODECONT
        regs.emplace_back(0x1Bu, prim(gs.m_prmodeRegister, false));                               // PRMODE
        regs.emplace_back(0x00u, prim(gs.m_primRegister, true));                                  // PRIM
        regs.emplace_back(0x1Cu, uint64_t{gs.m_texclut.cbw} | (uint64_t{gs.m_texclut.cou} << 6) |
                                     (uint64_t{gs.m_texclut.cov} << 12));                         // TEXCLUT
        regs.emplace_back(0x22u, gs.m_scanmsk);                                                   // SCANMSK
        regs.emplace_back(0x3Bu, uint64_t{gs.m_texa.ta0} | (uint64_t{gs.m_texa.aem} << 15) |
                                     (uint64_t{gs.m_texa.ta1} << 32));                            // TEXA
        regs.emplace_back(0x3Du, uint64_t{gs.m_fogR} | (uint64_t{gs.m_fogG} << 8) | (uint64_t{gs.m_fogB} << 16)); // FOGCOL
        regs.emplace_back(0x44u, gs.m_dimx);                                                      // DIMX
        regs.emplace_back(0x45u, gs.m_dthe);                                                      // DTHE
        regs.emplace_back(0x46u, gs.m_colclamp);                                                  // COLCLAMP
        regs.emplace_back(0x49u, uint64_t{gs.m_pabe});                                            // PABE
        uint32_t q;
        std::memcpy(&q, &gs.m_curQ, 4);
        regs.emplace_back(0x01u, uint64_t{gs.m_curR} | (uint64_t{gs.m_curG} << 8) | (uint64_t{gs.m_curB} << 16) | (uint64_t{gs.m_curA} << 24) |
                                     (uint64_t{q} << 32));                                        // RGBAQ: a tag with ST and XYZ alone uses the last one
        for (const int i : {1, 0}) // context 2 first: context 1's TEX0 loads the CLUT last
        {
            const GSContext &c = gs.m_ctx[i];
            const uint8_t n = static_cast<uint8_t>(i);
            regs.emplace_back(0x4Cu + n, uint64_t{c.frame.fbp & 0x1FFu} | (uint64_t{c.frame.fbw & 0x3Fu} << 16) |
                                             (uint64_t{c.frame.psm & 0x3Fu} << 24) | (uint64_t{c.frame.fbmsk} << 32)); // FRAME
            regs.emplace_back(0x4Eu + n, uint64_t{c.zbuf.zbp & 0x1FFu} | (uint64_t{c.zbuf.psm & 0xFu} << 24) |
                                             (uint64_t{c.zbuf.zmask} << 32));                     // ZBUF
            regs.emplace_back(0x40u + n, uint64_t{c.scissor.x0} | (uint64_t{c.scissor.x1} << 16) |
                                             (uint64_t{c.scissor.y0} << 32) | (uint64_t{c.scissor.y1} << 48)); // SCISSOR
            regs.emplace_back(0x18u + n, uint64_t{c.xyoffset.ofx} | (uint64_t{c.xyoffset.ofy} << 32)); // XYOFFSET
            regs.emplace_back(0x14u + n, c.tex1);                                                 // TEX1
            regs.emplace_back(0x08u + n, c.clamp);                                                // CLAMP
            regs.emplace_back(0x42u + n, c.alpha);                                                // ALPHA
            regs.emplace_back(0x47u + n, c.test);                                                 // TEST
            regs.emplace_back(0x4Au + n, c.fba);                                                  // FBA
            regs.emplace_back(0x34u + n, c.miptbp1);                                              // MIPTBP1
            regs.emplace_back(0x36u + n, c.miptbp2);                                              // MIPTBP2
            const GSTex0Reg &t = c.tex0;
            const bool palette = t.psm == 0x13u || t.psm == 0x14u || t.psm == 0x1Bu || t.psm == 0x24u || t.psm == 0x2Cu;
            regs.emplace_back(0x06u + n, uint64_t{t.tbp0 & 0x3FFFu} | (uint64_t{t.tbw & 0x3Fu} << 14) |
                                             (uint64_t{t.psm & 0x3Fu} << 20) | (uint64_t{t.tw & 0xFu} << 26) |
                                             (uint64_t{t.th & 0xFu} << 30) | (uint64_t{t.tcc & 1u} << 34) |
                                             (uint64_t{t.tfx & 3u} << 35) | (uint64_t{t.cbp & 0x3FFFu} << 37) |
                                             (uint64_t{t.cpsm & 0xFu} << 51) | (uint64_t{t.csm & 1u} << 55) |
                                             (uint64_t{t.csa & 0x1Fu} << 56) | (uint64_t{palette ? 1u : 0u} << 61)); // TEX0
        }
        std::vector<uint8_t> packet((regs.size() + 1u) * 16u);
        const uint64_t tag[2] = {regs.size() | (uint64_t{1} << 15) | (uint64_t{1} << 60), 0xEu}; // NLOOP, EOP, NREG 1: A+D
        std::memcpy(packet.data(), tag, sizeof(tag));
        for (size_t i = 0; i < regs.size(); ++i)
        {
            const uint64_t qword[2] = {regs[i].second, regs[i].first};
            std::memcpy(packet.data() + (i + 1u) * 16u, qword, sizeof(qword));
        }
        gs.m_backend->RawGif(packet.data(), static_cast<uint32_t>(packet.size()));
        gs.m_backend->Flush();
    }
};

struct PS2VfsStateAccess
{
    struct SavedDescriptor
    {
        int32_t descriptor = -1;
        std::string path;
        int64_t position = 0;

        template <typename Ar>
        void serialize(Ar &ar)
        {
            ps2x::state::fields(ar, descriptor, path, position);
        }
    };

    static void save(PS2Vfs &vfs, ps2x::state::Writer &out)
    {
        std::vector<SavedDescriptor> saved;
        int32_t next = 0;
        {
            std::lock_guard<std::mutex> lock(vfs.m_mutex);
            for (auto &[descriptor, open] : vfs.m_descriptors)
            {
                SavedDescriptor item;
                item.descriptor = descriptor;
                item.path = open.path;
                item.position = open.file ? open.file->seek(0, SEEK_CUR) : 0;
                saved.push_back(std::move(item));
            }
            next = vfs.m_nextDescriptor;
        }
        std::sort(saved.begin(), saved.end(), [](const SavedDescriptor &a, const SavedDescriptor &b)
                  { return a.descriptor < b.descriptor; });
        ps2x::state::fields(out, saved, next);
    }

    static void load(PS2Vfs &vfs, ps2x::state::Reader &in, const PS2RomDevice &rom)
    {
        std::vector<SavedDescriptor> saved;
        int32_t next = 0;
        ps2x::state::fields(in, saved, next);
        const PS2Runtime::IoPaths &paths = PS2Runtime::getIoPaths();
        const PS2VfsMounts mounts{paths.hostRoot, paths.cdRoot, paths.mcRoot};
        {
            std::lock_guard<std::mutex> lock(vfs.m_mutex);
            vfs.m_descriptors.clear();
        }
        for (const SavedDescriptor &item : saved)
        {
            int32_t opened = vfs.open(item.path, PS2_FIO_O_RDONLY, mounts, rom);
            if (opened < 0)
                opened = vfs.open(item.path, PS2_FIO_O_RDWR, mounts, rom);
            if (opened < 0)
            {
                std::cerr << "[savestate] could not reopen " << item.path << std::endl;
                continue;
            }
            std::lock_guard<std::mutex> lock(vfs.m_mutex);
            auto node = vfs.m_descriptors.extract(opened);
            node.key() = item.descriptor;
            if (node.mapped().file)
                (void)node.mapped().file->seek(item.position, SEEK_SET);
            vfs.m_descriptors.insert(std::move(node));
        }
        std::lock_guard<std::mutex> lock(vfs.m_mutex);
        vfs.m_nextDescriptor = next;
    }
};

template <typename Ar>
void serialize(Ar &ar, EeSemaphore &value)
{
    ps2x::state::fields(ar, value.id, value.count, value.maxCount, value.initCount, value.attr, value.option, value.waiters);
}

template <typename Ar>
void serialize(Ar &ar, EeEventFlag &value)
{
    ps2x::state::fields(ar, value.id, value.attr, value.option, value.initBits, value.bits, value.waiters);
}

template <typename Ar>
void serialize(Ar &ar, GuestThread &value)
{
    using namespace ps2x::state;
    fields(ar, value.id, value.context, value.entry, value.stack, value.stackSize, value.gp, value.attr, value.option, value.arg,
           value.initialPriority, value.currentPriority, value.status, value.suspendCount, value.wakeupCount, value.ownsStack,
           value.tlsBase, value.wait.reason, value.wait.resume, value.pendingResume);
    uint64_t index = value.wait.payload.index();
    field(ar, index);
    if constexpr (Ar::kLoading)
        ps2x::savestate::emplaceIndex(value.wait.payload, static_cast<size_t>(index));
    std::visit([&](auto &payload)
               { field(ar, payload); },
               value.wait.payload);
}

template <typename Ar>
void serialize(Ar &ar, PS2Memory::PendingTransfer &value)
{
    ps2x::state::fields(ar, value.fromScratchpad, value.srcAddr, value.qwc, value.chainData);
}

template <typename Ar>
void serialize(Ar &ar, PS2Memory::CodeRegion &value)
{
    ps2x::state::fields(ar, value.start, value.end, value.modified);
}

namespace
{
    struct SavedDeadline
    {
        uint64_t deadlineCycle = 0;
        int64_t hostOffsetNs = 0;
        EeEvent event{};
        uint64_t sequence = 0;
    };

    struct SavedModule
    {
        std::string name;
        uint32_t baseAddress = 0;
        uint64_t size = 0;
        bool active = false;

        template <typename Ar>
        void serialize(Ar &ar)
        {
            ps2x::state::fields(ar, name, baseAddress, size, active);
        }
    };
}

template <typename Ar>
void EeScheduler::serializeMachine(Ar &ar)
{
    using namespace ps2x::state;
    PS2Runtime &rt = m_runtime;
    PS2Memory &mem = rt.m_memory;

    ar.section(fourcc("EMEM"));
    ar.raw(mem.m_rdram, PS2_RAM_SIZE);
    ar.raw(mem.m_scratchpad, PS2_SCRATCHPAD_SIZE);
    ar.raw(mem.iop_ram, 2u * 1024u * 1024u);
    ar.raw(&mem.gs_regs, sizeof(GSRegisters));
    ar.raw(mem.m_vu0Code, PS2_VU0_CODE_SIZE);
    ar.raw(mem.m_vu0Data, PS2_VU0_DATA_SIZE);
    ar.raw(mem.m_vu1Code, PS2_VU1_CODE_SIZE);
    ar.raw(mem.m_vu1Data, PS2_VU1_DATA_SIZE);
    fields(ar, mem.m_seenGifCopy, mem.m_ioRegisters, mem.vif0_regs, mem.vif1_regs, mem.dma_regs, mem.m_tlbEntries, mem.m_path3Masked,
           mem.m_vif1PendingPath2ImageQwc, mem.m_vif1PendingPath2DirectHl, mem.m_path3MaskedFifo, mem.m_pendingGifTransfers,
           mem.m_pendingVif0Transfers, mem.m_pendingVif1Transfers, mem.m_codeRegions, mem.m_eeTimers, mem.m_eeTimerPendingCycles,
           mem.m_eeTimerEventBudget, mem.m_gifStatWritten);
    {
        std::lock_guard<std::mutex> lock(mem.m_completedDmacMutex);
        field(ar, mem.m_completedDmacCauses);
        if constexpr (Ar::kLoading)
            ps2x::g_completedDmacPending.store(true, std::memory_order_release); // the next store looks into the list
    }
    if constexpr (Ar::kLoading)
    {
        ps2x::path3::forget(&mem); // the masked FIFO's tag walk is not saved: it starts at a tag
        mem.markVU0CodeModified();
        mem.markVU1CodeModified();
    }

    ar.section(fourcc("EGS "));
    GSStateAccess::serialize(rt.m_gs, ar);

    ar.section(fourcc("EVU "));
    if constexpr (Ar::kLoading)
    {
        loadVuState(rt.m_vu0, ar);
        loadVuState(rt.m_vu1, ar);
        ps2x::asyncvif::loadTimingState(ar);
    }
    else
    {
        saveVuState(rt.m_vu0, ar);
        saveVuState(rt.m_vu1, ar);
        ps2x::asyncvif::saveTimingState(ar);
    }

    ar.section(fourcc("ERT "));
    field(ar, rt.m_cpuContext);
    {
        std::lock_guard lock(rt.m_eeKernelStateMutex);
        fields(ar, rt.m_eeExitHandlers, rt.m_eeSyscallOverrides, rt.m_eeSyscallMirrorAddresses);
        if constexpr (Ar::kLoading)
        {
            for (auto &word : rt.m_eeSyscallOverridePresence)
                word.store(0u, std::memory_order_relaxed);
            uint32_t outOfRange = 0u;
            for (const auto &[number, handler] : rt.m_eeSyscallOverrides)
            {
                (void)handler;
                const uint32_t presenceIndex = number + 256u;
                if (presenceIndex < 512u)
                    rt.m_eeSyscallOverridePresence[presenceIndex >> 6u].fetch_or(1ull << (presenceIndex & 63u), std::memory_order_acq_rel);
                else
                    ++outOfRange;
            }
            rt.m_eeSyscallOverridesOutOfRange.store(outOfRange, std::memory_order_release);
        }
    }
    {
        std::lock_guard lock(rt.m_guestHeapMutex);
        fields(ar, rt.m_guestHeapBlocks, rt.m_guestHeapBase, rt.m_guestHeapEnd, rt.m_guestHeapLimit, rt.m_guestHeapSuggestedBase,
               rt.m_guestHeapConfigured);
    }
    {
        std::lock_guard lock(rt.m_asyncCallbackStackMutex);
        fields(ar, rt.m_asyncCallbackStackFloor, rt.m_asyncCallbackStackTop);
    }
    {
        std::vector<SavedModule> modules;
        if constexpr (!Ar::kLoading)
        {
            for (const auto &module : rt.m_loadedModules)
                modules.push_back(SavedModule{module.name, module.baseAddress, module.size, module.active});
        }
        field(ar, modules);
        if constexpr (Ar::kLoading)
        {
            rt.m_loadedModules.clear();
            for (const SavedModule &module : modules)
                rt.m_loadedModules.push_back({module.name, module.baseAddress, static_cast<size_t>(module.size), module.active});
        }
    }

    ar.section(fourcc("ESCH"));
    {
        uint32_t vblankPeriod = m_vblankPeriodMicroseconds.load(std::memory_order_relaxed);
        field(ar, vblankPeriod);
        if constexpr (Ar::kLoading)
            m_vblankPeriodMicroseconds.store(vblankPeriod, std::memory_order_relaxed);
    }
    fields(ar, m_readyQueues, m_threads, m_semaphores, m_eventFlags, m_alarms, m_intcHandlers, m_dmacHandlers, m_nextThreadId,
           m_nextInvocationThreadId, m_nextSemaphoreId, m_nextEventFlagId, m_nextAlarmId, m_nextIntcHandlerId, m_nextDmacHandlerId,
           m_intcHeadOrder, m_intcTailOrder, m_dmacHeadOrder, m_dmacTailOrder, m_enabledIntcMask, m_enabledDmacMask, m_currentThreadId,
           m_rescheduleRequested, m_sharedVu0RandomValid, m_sharedVu0Random, m_timeSliceExpired, m_pendingEeTimerInterrupts,
           m_gsInterruptLatched, m_eeCycle, m_sliceEndCycle, m_eventSequence, m_cycleWaitSequence, m_invocationSequence, m_vsyncTick,
           m_vsyncFlagAddress, m_vsyncTickAddress, m_gsVSyncCallback, m_gsVSyncCallbackGp, m_gsVSyncCallbackSp, m_invocationStackTops);
    m_pacingRefTime = {};
    m_pacingCheckCycle = 0;
    {
        std::lock_guard lock(m_eventMutex);
        const auto now = std::chrono::steady_clock::now();
        std::vector<SavedDeadline> deadlines;
        if constexpr (!Ar::kLoading)
        {
            for (const ScheduledEvent &item : m_deadlines)
            {
                const int64_t offset = std::chrono::duration_cast<std::chrono::nanoseconds>(item.hostDeadline - now).count();
                deadlines.push_back(SavedDeadline{item.deadlineCycle, offset, item.event, item.sequence});
            }
        }
        fields(ar, deadlines, m_events);
        if constexpr (Ar::kLoading)
        {
            m_deadlines.clear();
            for (const SavedDeadline &item : deadlines)
            {
                const auto host = now + std::chrono::nanoseconds(std::max<int64_t>(item.hostOffsetNs, 0));
                m_deadlines.push_back(ScheduledEvent{item.deadlineCycle, host, item.event, item.sequence});
            }
            m_pendingInvocations.clear();
        }
    }
    if constexpr (Ar::kLoading)
    {
        bool legacyCallbackStacks = rt.m_asyncCallbackStackTop > ps2x::kernel_memory::kCallbackStackTop;
        for (const auto &[key, top] : m_invocationStackTops)
            legacyCallbackStacks = legacyCallbackStacks || top > ps2x::kernel_memory::kCallbackStackTop;
        if (legacyCallbackStacks)
        {
            m_invocationStackTops.clear();
            std::lock_guard lock(rt.m_asyncCallbackStackMutex);
            rt.m_asyncCallbackStackFloor = ps2x::kernel_memory::kCallbackStackFloor;
            rt.m_asyncCallbackStackTop = ps2x::kernel_memory::kCallbackStackTop;
        }
        for (auto &[id, item] : m_threads)
        {
            if (ps2x::kernel_memory::inLegacyPool(item.tlsBase, ps2x::kernel_memory::kLegacyTlsPoolBase))
                item.tlsBase = 0;
        }
        m_unwinding = false;
        m_insideInterrupt = false;
        m_deferTransfers = false;
        m_transferPending = false;
        m_checkpointPending.store(false, std::memory_order_release);
        m_debugPublishCountdown = 0u;
        for (auto &[id, item] : m_threads)
        {
            item.wait.completion = {};
            item.resumeCompletion = {};
            item.invocations.clear();
        }
        updateNextDeadline();
        std::lock_guard lock(m_snapshotMutex);
        m_snapshotDirty = true;
    }

    ar.section(fourcc("EIOP"));
    if (rt.m_iopSubsystem)
    {
        if constexpr (Ar::kLoading)
            rt.m_iopSubsystem->loadState(ar);
        else
            rt.m_iopSubsystem->saveState(ar);
    }

    ar.section(fourcc("EVFS"));
    if constexpr (Ar::kLoading)
        PS2VfsStateAccess::load(rt.m_vfs, ar, rt.m_romDevice);
    else
        PS2VfsStateAccess::save(rt.m_vfs, ar);

    ar.section(fourcc("ESTB"));
    if constexpr (Ar::kLoading)
    {
        ps2_stubs::loadCdStubState(ar);
        ps2_stubs::loadSifStubState(ar);
        loadSyscallHostState(ar, mem.m_rdram);
    }
    else
    {
        ps2_stubs::saveCdStubState(ar);
        ps2_stubs::saveSifStubState(ar);
        saveSyscallHostState(ar);
    }
}

// A save or load is waiting for the EE's next safe point (asyncvif::settleInband ends its vblank wait for it).
bool ps2xStateRequestPending() { return ps2x::savestate::s_requestPending.load(std::memory_order_acquire); }

bool ps2xGsStallActive();                       // gs/gs_frontend.cpp
void ps2xGsResetStall();                        // gs/gs_frontend.cpp
bool ps2xGsSignalQueuePending();                // ps2_memory.cpp
void ps2xGsResetSignalState();                  // ps2_memory.cpp
void ps2xGsResetAsyncReadback();                // gs/gs_threaded_backend.cpp
void ps2xSchedulerResetGsTransientState() noexcept; // Kernel/EeScheduler.cpp

// EE thread: has serviceStateRequests something to do for this field (a save, a load, a poke, the panel's hold)?
bool ps2xStateServiceWanted(uint64_t field)
{
    using namespace ps2x::savestate;
    return s_requestPending.load(std::memory_order_acquire) || s_pokePending.load(std::memory_order_acquire) ||
           timedLoad().field <= field || timedSave().field <= field || ps2x::hold::requested();
}

bool EeScheduler::serviceStateRequests()
{
    using namespace ps2x::savestate;
    if (s_pokePending.load(std::memory_order_acquire))
    {
        std::vector<std::pair<uint32_t, uint32_t>> pokes;
        {
            std::lock_guard<std::mutex> lock(s_pokeMutex);
            pokes.swap(s_pokes);
            s_pokePending.store(false, std::memory_order_release);
        }
        uint8_t *rdram = m_runtime.m_memory.getRDRAM();
        for (const auto &[address, value] : pokes)
        {
            std::memcpy(rdram + address, &value, sizeof(value));
            std::cerr << "[poke] 0x" << std::hex << address << " = 0x" << value << std::dec << " (field " << m_vsyncTick
                      << ")" << std::endl;
        }
    }
    const uint64_t field = m_vsyncTick;
    // This runs on every pass of the EE loop; the field hook once per field.
    if (const FieldHookFn hook = s_fieldHook.load(std::memory_order_acquire))
    {
        static uint64_t hookField = ~0ull;
        if (field != hookField)
        {
            hookField = field;
            hook(field, m_runtime.m_memory.getRDRAM());
        }
    }
    // [se-diag] (finding 020): twice a second look at the sound stream slots (EE 0x608320, 7 x 0x24 bytes, status in the
    // low 5 bits: 4 = waiting for an SPU2 transfer) and at the transfer high-water mark 0x5D7D08. A mark above any bank,
    // or a slot at status 4 for 30 s, fires the diagnostic once.
    {
        static uint64_t nextCheck = 0u, slotSince = 0u;
        if (field >= nextCheck)
        {
            nextCheck = field + 30u;
            const uint8_t *rdram = m_runtime.m_memory.getRDRAM();
            uint32_t mark = 0u;
            std::memcpy(&mark, rdram + TOA_A(0x5D7D08u), sizeof(mark));
            bool waiting = false;
            for (uint32_t i = 0u; i < 7u; ++i)
                waiting = waiting || (rdram[TOA_A(0x608320u) + i * 0x24u] & 0x1Fu) == 4u;
            if (!waiting)
                slotSince = 0u;
            else if (slotSince == 0u)
                slotSince = field;
            // The running transfer job (EE 0x5FDFC0: type, destination, source, size): a size above any bank is a job
            // built from a bank header that was overwritten (finding 020); caught here before the upload runs away.
            uint32_t jobSource = 0u, jobSize = 0u;
            std::memcpy(&jobSource, rdram + TOA_A(0x5FDFC8u), sizeof(jobSource));
            std::memcpy(&jobSize, rdram + TOA_A(0x5FDFCCu), sizeof(jobSize));
            if (jobSize > ps2x::iop::diag::kProgressLimit)
                ps2x::iop::diag::fire("SE transfer job size", jobSize, 0u, 0u, static_cast<uint32_t>(field), jobSource);
            else if (mark > ps2x::iop::diag::kProgressLimit)
                ps2x::iop::diag::fire("EE transfer mark", mark, 0u, 0u, static_cast<uint32_t>(field), 0u);
            else if (slotSince != 0u && field - slotSince > 30u * 60u)
                ps2x::iop::diag::fire("SE slot at status 4 for 30 s", mark, 0u, 0u, static_cast<uint32_t>(field), 0u);
        }
    }
    // The diagnostic's state goes through the ordinary request (requestSave), so it is retried until a safe point: as a
    // one-shot local request it was lost whenever the first frame had a blocker (an IOP RPC pending, as the sound
    // tick's is during the runaway), and its finish() also dropped a request of the user's.
    if (ps2x::iop::diag::takeSaveRequest())
    {
        char name[64];
        const std::time_t now = std::time(nullptr);
        std::tm local{};
#ifdef _WIN32
        localtime_s(&local, &now);
#else
        localtime_r(&now, &local);
#endif
        std::strftime(name, sizeof(name), "diag/diag-%Y%m%d-%H%M%S.state", &local);
        requestSave(std::filesystem::path(name));
    }
    std::optional<Request> request;
    bool fromTimer = false;
    if (s_requestPending.load(std::memory_order_acquire))
    {
        Registry &r = registry();
        std::lock_guard<std::mutex> lock(r.mutex);
        request = r.request;
    }
    else if (timedLoad().field <= field)
    {
        request = Request{true, timedLoad().path};
        fromTimer = true;
    }
    else if (timedSave().field <= field)
    {
        request = Request{false, timedSave().path};
        fromTimer = true;
    }
    // overlay-1212: the settings panel's hold parks the EE here once the same checks as a save pass (a save or load
    // asked for at the same time goes first).
    ps2x::hold::afterRelease(field);
    const bool holdWanted = !request && ps2x::hold::requested();
    if (!request && !holdWanted)
        return false;
    const bool loading = request && request->load;
    // A state file is still being written: a save waits for it (one job at a time), and so does a load
    // (it could read the file before the new one is in place). The EE runs on meanwhile; the request stays.
    if (request && stateWriter().busy())
        return false;

    PS2Memory &mem = m_runtime.m_memory;
    // The IOP worker thread may have effects for the EE still deferred (SIF commands, EE memory writes). Deliver them
    // now, before the safe-point checks and before the EE is serialized: saveState flushed them only when it reached
    // the IOP section, after the EE memory and scheduler had been written, so whatever they produced on the EE side
    // was missing from the file (a load then left CRI's sound manager waiting for an IOP response forever: no music;
    // the pad data written by PADMAN went the same way).
    if (m_runtime.m_iopSubsystem)
        m_runtime.m_iopSubsystem->flushPendingWork();
    std::string blocker;
    if (!m_pendingInvocations.empty())
        blocker = "pending guest invocation";
    for (const auto &[id, item] : m_threads)
    {
        if (!blocker.empty())
            break;
        if (!item.invocations.empty())
            blocker = "thread " + std::to_string(id) + " is running a handler";
        else if (item.resumeCompletion || item.wait.completion)
            blocker = "thread " + std::to_string(id) + " waits on a host completion";
    }
    if (blocker.empty() && request && !loading)
        if (const SaveCheckFn check = s_saveCheck.load(std::memory_order_acquire))
            if (const char *busy = check())
                blocker = busy;
    if (blocker.empty())
    {
        ps2x::asyncvif::sync(mem, ps2x::asyncvif::WaitSite::SaveState);
        // PS2X_MTVU_DMA_END: the state holds no deferred VIF1 DMA end; one ended here has its interrupt dispatched first.
        if (ps2x::asyncvif::finishDeferredDmaEnd(mem, true, 2u))
            blocker = "a VIF1 DMA end is being delivered";
        else if (mem.m_gifArbiter && !mem.m_gifArbiter->empty())
            blocker = "GIF arbiter has queued packets";
        // MTVU: GIF data the GS holds at a pending SIGNAL is not saved; wait (a few ms) until the game's handler clears it.
        else if (!loading && (ps2xGsStallActive() || ps2xGsSignalQueuePending()))
            blocker = "GS SIGNAL stall pending";
        // A memory card operation still running on the IOP (its completion is not in the file).
        else if (!loading && m_runtime.m_iopSubsystem && m_runtime.m_iopSubsystem->hasPendingRpc())
            blocker = "IOP RPC pending";
        else if (const auto reason = loading ? nullptr : s_saveBlocker.load(std::memory_order_acquire))
            if (const char *text = reason())
                blocker = text;
    }
    if (!blocker.empty())
    {
        if (!request)
            return false; // the panel's hold waits for the next safe point (not a save's wait)
        Registry &r = registry();
        std::lock_guard<std::mutex> lock(r.mutex);
        if (++r.deferred == 2000u)
            std::cerr << "[savestate] still waiting for a safe point: " << blocker << std::endl;
        return false;
    }

    if (holdWanted)
    {
        const std::chrono::nanoseconds parked = ps2x::hold::park(m_stopRequested, field);
        // Game time did not run: every host deadline (the next vblank's included) and the pacing anchor move by the time
        // parked, so the fields go on from where they stood instead of catching up (or re-anchoring) after the gap.
        {
            std::lock_guard<std::mutex> lock(m_eventMutex);
            for (ScheduledEvent &item : m_deadlines)
                if (item.hostDeadline != std::chrono::steady_clock::time_point{} &&
                    item.hostDeadline != std::chrono::steady_clock::time_point::max())
                    item.hostDeadline += std::chrono::duration_cast<std::chrono::steady_clock::duration>(parked);
            updateNextDeadline();
        }
        if (m_pacingRefTime != std::chrono::steady_clock::time_point{})
            m_pacingRefTime += std::chrono::duration_cast<std::chrono::steady_clock::duration>(parked);
        return true;
    }

    auto finish = [&]
    {
        if (fromTimer)
        {
            if (request->load)
                timedLoad().field = ~0ull;
            else
                timedSave().field = ~0ull;
            return;
        }
        Registry &r = registry();
        std::lock_guard<std::mutex> lock(r.mutex);
        r.request.reset();
        s_requestPending.store(false, std::memory_order_release);
    };

    const std::filesystem::path path = request->path;
    if (!request->load)
    {
        try
        {
            ps2x::state::Writer out;
            out.data() = stateWriter().takeBuffer();
            uint64_t magic = kMagic;
            uint32_t version = kVersion;
            uint64_t tick = field;
            ps2x::state::fields(out, magic, version, tick);
            serializeMachine(out);
            out.section(ps2x::state::fourcc("EEXT"));
            {
                Registry &r = registry();
                std::vector<Extension> extensions;
                {
                    std::lock_guard<std::mutex> lock(r.mutex);
                    extensions = r.extensions;
                }
                uint64_t count = extensions.size();
                ps2x::state::field(out, count);
                for (Extension &extension : extensions)
                {
                    ps2x::state::Writer blob;
                    if (extension.save)
                        extension.save(blob);
                    ps2x::state::fields(out, extension.name, blob.data());
                }
            }
            out.section(ps2x::state::fourcc("END "));
            std::vector<uint8_t> file = std::move(out.data());
            {
                Registry &r = registry();
                std::lock_guard<std::mutex> lock(r.mutex);
                if (!r.elfDigest.empty())
                {
                    file.insert(file.end(), kFooterTag, kFooterTag + sizeof kFooterTag);
                    file.insert(file.end(), r.elfDigest.begin(), r.elfDigest.end());
                    file.insert(file.end(), kFooterEnd, kFooterEnd + sizeof kFooterEnd);
                }
            }
            // The bytes are complete here (anything appended to a state belongs above this line, on the EE thread);
            // the writer thread only puts them into the file.
            stateWriter().submit(path, std::move(file), request->options, field);
        }
        catch (const std::exception &error)
        {
            notify(std::string("Save failed: ") + error.what());
            if (request->options.done)
                request->options.done(false, error.what());
        }
        finish();
        return false;
    }

    std::vector<uint8_t> bytes;
    {
        std::ifstream file(path, std::ios::binary);
        if (file)
            bytes.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }
    finish();
    if (bytes.empty())
    {
        notify("No saved state at " + path.string());
        return false;
    }
    try
    {
        ps2x::state::Reader in(bytes.data(), bytes.size());
        uint64_t magic = 0;
        uint32_t version = 0;
        uint64_t tick = 0;
        ps2x::state::fields(in, magic, version, tick);
        if (magic != kMagic || version != kVersion)
            throw ps2x::state::Error("not a compatible save state");
        // The registered check (toa: the disc image check) sees the state's EE RAM in place (no copy) before anything of
        // the machine changes. A refusal returns here with the game untouched and running (not a failed load: no stop).
        // A file too short for the EE RAM skips the check and fails in serializeMachine as before.
        if (const LoadCheckFn check = s_loadCheck.load(std::memory_order_acquire))
        {
            ps2x::state::Reader peek(bytes.data(), bytes.size());
            ps2x::state::fields(peek, magic, version, tick);
            peek.section(ps2x::state::fourcc("EMEM"));
            if (peek.remaining() >= PS2_RAM_SIZE)
            {
                char reason[512];
                reason[0] = '\0';
                const char *refused = nullptr;
                const std::string stateElf = footerDigest(bytes);
                std::string liveElf;
                {
                    Registry &r = registry();
                    std::lock_guard<std::mutex> lock(r.mutex);
                    liveElf = r.elfDigest;
                }
                const LoadCheck result =
                    check(bytes.data() + (bytes.size() - peek.remaining()), m_runtime.m_memory.getRDRAM(),
                          stateElf.empty() ? nullptr : stateElf.c_str(), liveElf.empty() ? nullptr : liveElf.c_str(),
                          reason, sizeof reason, &refused);
                reason[sizeof reason - 1u] = '\0';
                if (result == LoadCheck::Refuse)
                {
                    std::cerr << "[savestate] load refused: " << path.string() << ": " << reason << std::endl;
                    notify(refused ? refused : "Load refused", 6.0f);
                    return false;
                }
                if (reason[0])
                    std::cerr << "[savestate] " << path.string() << ": " << reason << std::endl;
            }
        }
        serializeMachine(in);
        in.section(ps2x::state::fourcc("EEXT"));
        uint64_t count = 0;
        ps2x::state::field(in, count);
        std::vector<Extension> extensions;
        {
            Registry &r = registry();
            std::lock_guard<std::mutex> lock(r.mutex);
            extensions = r.extensions;
        }
        for (uint64_t i = 0; i < count; ++i)
        {
            std::string name;
            std::vector<uint8_t> blob;
            ps2x::state::fields(in, name, blob);
            for (Extension &extension : extensions)
            {
                if (extension.name == name && extension.load)
                {
                    ps2x::state::Reader blobReader(blob.data(), blob.size());
                    extension.load(blobReader);
                }
            }
        }
        in.section(ps2x::state::fourcc("END "));
        // Transient MTVU state of the running session (not in the file; the workers were drained above): a SIGNAL stall,
        // queued SIGNAL/FINISH deliveries, interrupt serials, a deferred deadline, an async readback in progress. Left
        // in place they replayed old GIF data or kept the frame-done SIGNAL from ever arriving (F9 mid-fight froze the
        // game at 0 FPS while the music played on).
        ps2xGsResetStall();
        ps2xGsResetSignalState();
        ps2xGsResetAsyncReadback();
        ps2xSchedulerResetGsTransientState();
    }
    catch (const std::exception &error)
    {
        notify(std::string("Load failed, emulation state is undefined: ") + error.what());
        ps2x::stopOnError(m_runtime);
        requestStop();
        return true;
    }
    ps2x::ff::cancelToggle();
    ps2x::savestate::g_loadCount.fetch_add(1u, std::memory_order_acq_rel);
    publishSnapshotNow();
    notify("State loaded (field " + std::to_string(m_vsyncTick) + ")");
    ps2x::hold::noteStateLoaded();
    ps2x::iop::detail::dropCardSave();
    return true;
}
