// n4-5: the deferred device and its render thread (render_thread.h).
#include "render_thread.h"

#include "ThreadNaming.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <system_error>
#include <thread>
#include <type_traits>
#include <vector>

namespace toa::render
{
    namespace
    {
        using Clock = std::chrono::steady_clock;

        uint64_t microsSince(Clock::time_point start)
        {
            return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
        }

        // A device object of the real device. The render thread makes and deletes it; the GS worker's proxy only
        // points at it (compute objects are made on the calling thread, see createStorageBuffer).
        struct Slot
        {
            std::unique_ptr<Texture> texture;
            std::unique_ptr<Buffer> buffer;
            std::unique_ptr<ComputePipeline> pipeline;
        };

        Texture *textureOf(Slot *slot) { return slot ? slot->texture.get() : nullptr; }

        enum class Op : uint32_t
        {
            CreateTexture,
            CreateTarget,
            CreateBuffer,
            BeginFrame,
            Draw,
            EndFrame,
            WriteTarget,
            CopyTexels,
            GsWrite,
            GsOp,
            Present,
            PresentMerged,
            Destroy,
        };

        struct Header
        {
            Op op;
            uint32_t pad;
            uint64_t bytes; // the record after the header, a multiple of 16
        };
        static_assert(sizeof(Header) == 16, "records stay 16-byte aligned");

        constexpr size_t pad16(size_t n) { return (n + 15u) & ~size_t(15); }

        struct RecCreate
        {
            Slot *slot;
            uint32_t width, height, bytes; // bytes: a buffer's size
            Format format;
            uint8_t gpuWritten, hasData;
        };
        struct RecFrame
        {
            Slot *color, *depth;
        };
        struct RecDraw
        {
            PipelineKey pipeline;
            Slot *texture, *vu;
            Rect scissor;
            DrawConstants constants;
            uint32_t vertexCount, vertexBytes;
            uint32_t chunk, first; // n5-4 part 2: vertices in the batch's chunk (index + 1, 0: none), from vertex first
        };
        struct RecWriteTarget
        {
            Slot *target;
            Rect area;
            uint32_t scale;
        };
        struct RecCopy
        {
            Slot *texture, *target;
            Rect area;
            int32_t x, y;
            uint32_t scale;
            TargetTexels how;
        };
        struct RecGsWrite
        {
            uint64_t count; // then count {offset, bytes} pairs, then each range's bytes in that order
        };
        struct RecGsOp
        {
            GsMemoryOp::Kind kind;
            Slot *image;
            GsMemoryConstants constants;
        };
        struct RecPresent
        {
            PresentFrame frame; // rgba and overlay unset: the pixels follow, the overlay is in the batch
            int32_t overlay;
            uint32_t hasRgba;
        };
        struct RecMerge
        {
            PresentMerge merge; // sources, readback and overlay unset
            Slot *sources[2];
            int32_t overlay;
        };
        struct RecDestroy
        {
            Slot *slot;
        };

        template <class R>
        R take(const uint8_t *at)
        {
            static_assert(std::is_trivially_copyable<R>::value, "records are copied as bytes");
            R r;
            std::memcpy(&r, at, sizeof r);
            return r;
        }

        template <class R>
        const uint8_t *tail(const uint8_t *body)
        {
            return body + pad16(sizeof(R));
        }

        // Grows without zero-filling (the bytes are written right away) and keeps its capacity from batch to batch.
        class Bytes
        {
        public:
            Bytes() = default;
            Bytes(Bytes &&o) noexcept : m_data(std::move(o.m_data)), m_size(o.m_size), m_capacity(o.m_capacity) { o.m_size = o.m_capacity = 0; }
            Bytes &operator=(Bytes &&o) noexcept
            {
                m_data = std::move(o.m_data);
                m_size = o.m_size;
                m_capacity = o.m_capacity;
                o.m_size = o.m_capacity = 0;
                return *this;
            }
            uint8_t *grow(size_t n)
            {
                if (n > m_capacity - m_size)
                {
                    const size_t capacity = std::max(m_capacity * 2u, std::max(m_size + n, size_t(1) << 20));
                    std::unique_ptr<uint8_t[]> data(new uint8_t[capacity]);
                    if (m_size)
                        std::memcpy(data.get(), m_data.get(), m_size);
                    m_data = std::move(data);
                    m_capacity = capacity;
                }
                uint8_t *at = m_data.get() + m_size;
                m_size += n;
                return at;
            }
            const uint8_t *data() const { return m_data.get(); }
            size_t size() const { return m_size; }
            size_t capacity() const { return m_capacity; }
            void clear()
            {
                m_size = 0;
                if (m_capacity > (size_t(64) << 20)) // a batch with a huge upload: do not keep that much
                {
                    m_data.reset();
                    m_capacity = 0;
                }
            }

        private:
            std::unique_ptr<uint8_t[]> m_data;
            size_t m_size = 0, m_capacity = 0;
        };

        // n5-4 part 2 (PS2X_NATIVE_VERTEX_SPAN): host memory the GS worker writes vertices into through beginVertices;
        // a draw's record names its chunk instead of carrying the vertices. Each batch that names a chunk holds one user
        // of it until the render thread cleared that batch; a chunk is written again only with no user.
        struct VertexChunk
        {
            std::unique_ptr<GpuVertex[]> v;
            uint32_t cap = 0, used = 0;
            std::atomic<uint32_t> users{0};
        };

        struct Batch
        {
            Bytes bytes;
            std::vector<OverlayList> overlays;
            std::vector<VertexChunk *> chunks; // the chunks its draws name (one user each)
            uint32_t presents = 0;
            void clear()
            {
                bytes.clear();
                overlays.clear();
                for (VertexChunk *c : chunks)
                    c->users.fetch_sub(1u, std::memory_order_release);
                chunks.clear();
                presents = 0;
            }
        };

        template <class R>
        uint8_t *put(Batch &batch, Op op, const R &rec, size_t extra)
        {
            static_assert(std::is_trivially_copyable<R>::value, "records are copied as bytes");
            const size_t body = pad16(sizeof(R)) + pad16(extra);
            uint8_t *at = batch.bytes.grow(sizeof(Header) + body);
            const Header header{op, 0u, body};
            std::memcpy(at, &header, sizeof header);
            std::memcpy(at + sizeof header, &rec, sizeof rec);
            return at + sizeof header + pad16(sizeof(R)); // where the extra bytes go
        }

        struct Snapshot
        {
            DeviceCounters counters;
            WaitSiteCounters sites;
            Device::PresentPhases phases;
        };

        struct Core
        {
            std::unique_ptr<Device> real; // first: destroyed last, after every slot (each proxy holds the core)

            // The producer side. Recursive: a proxy dropped inside a call (an exception) records its destroy.
            std::recursive_mutex produce;
            Batch batch;
            bool running = false; // the render thread replays; false: slots are deleted at once
            // n5-4 part 2: the vertex chunks (kept until the core goes: a queued batch may still name one), the open span.
            std::vector<std::unique_ptr<VertexChunk>> chunks;
            VertexChunk *spanChunk = nullptr;
            uint32_t spanBegin = 0, spanRoom = 0;
            bool spanOpen = false;
            std::atomic<uint64_t> vertexSpans{0}, spanBuffers{0}, spanDraws{0};

            // Shared with the render thread (m).
            std::mutex m;
            std::condition_variable work, done;
            std::deque<Batch> queue;
            std::vector<Batch> spare;
            bool busy = false, stop = false;
            uint32_t queuedPresents = 0;
            size_t queuedBytes = 0;
            Snapshot snap;
            std::string failError, presentError;
            std::atomic<bool> failed{false};
            std::atomic<int> lastPresent{static_cast<int>(PresentResult::Shown)};
            uint64_t batches = 0, bytes = 0, replayMicros = 0;
            uint64_t aheadWaits = 0, aheadMicros = 0, syncWaits = 0, syncMicros = 0;

            // The render thread's own.
            bool frameOpen = false;
            std::vector<GsMemoryRange> ranges;
            std::thread thread;
        };

        void fail(Core &core, const char *what, const std::string &error)
        {
            std::lock_guard<std::mutex> lock(core.m);
            if (core.failed.load(std::memory_order_relaxed))
                return;
            core.failError = error.empty() ? std::string(what) + " failed" : error;
            core.failed.store(true, std::memory_order_release);
            std::fprintf(stderr, "[gs] native render thread: %s failed (%s); the renderer stops at its next call\n", what,
                         core.failError.c_str());
        }

        void destroySlot(Core &core, Slot *slot)
        {
            if (!slot)
                return;
            std::lock_guard<std::recursive_mutex> lock(core.produce);
            if (!core.running)
            {
                delete slot; // the render thread is gone: nothing else uses the real device
                return;
            }
            put(core.batch, Op::Destroy, RecDestroy{slot}, 0);
        }

        class ProxyTexture final : public Texture
        {
        public:
            explicit ProxyTexture(std::shared_ptr<Core> core) : core(std::move(core)) {}
            ~ProxyTexture() override { destroySlot(*core, slot); }
            std::shared_ptr<Core> core;
            Slot *slot = nullptr;
        };

        class ProxyBuffer final : public Buffer
        {
        public:
            explicit ProxyBuffer(std::shared_ptr<Core> core) : core(std::move(core)) {}
            ~ProxyBuffer() override { destroySlot(*core, slot); }
            std::shared_ptr<Core> core;
            Slot *slot = nullptr;
        };

        class ProxyPipeline final : public ComputePipeline
        {
        public:
            explicit ProxyPipeline(std::shared_ptr<Core> core) : core(std::move(core)) {}
            ~ProxyPipeline() override { destroySlot(*core, slot); }
            std::shared_ptr<Core> core;
            Slot *slot = nullptr;
        };

        Slot *slotOf(const Texture *texture) { return texture ? static_cast<const ProxyTexture *>(texture)->slot : nullptr; }
        Slot *slotOf(const Buffer *buffer) { return buffer ? static_cast<const ProxyBuffer *>(buffer)->slot : nullptr; }

        // One batch on the real device, in order. After a failure the rest still runs where its objects exist (the GS
        // worker learns of the failure at its next call, as the renderer would have stopped).
        void replay(Core &core, Batch &batch)
        {
            Device &d = *core.real;
            const uint8_t *at = batch.bytes.data();
            const uint8_t *const end = at + batch.bytes.size();
            while (at < end)
            {
                const Header header = take<Header>(at);
                const uint8_t *body = at + sizeof(Header);
                at = body + header.bytes;
                switch (header.op)
                {
                case Op::CreateTexture:
                {
                    const auto r = take<RecCreate>(body);
                    r.slot->texture = d.createTexture(r.width, r.height, r.hasData ? tail<RecCreate>(body) : nullptr, r.gpuWritten != 0);
                    if (!r.slot->texture)
                        fail(core, "createTexture", d.error());
                    break;
                }
                case Op::CreateTarget:
                {
                    const auto r = take<RecCreate>(body);
                    r.slot->texture = d.createTarget(r.width, r.height, r.format, r.hasData ? tail<RecCreate>(body) : nullptr);
                    if (!r.slot->texture)
                        fail(core, "createTarget", d.error());
                    break;
                }
                case Op::CreateBuffer:
                {
                    const auto r = take<RecCreate>(body);
                    r.slot->buffer = d.createBuffer(r.hasData ? tail<RecCreate>(body) : nullptr, r.bytes);
                    if (!r.slot->buffer)
                        fail(core, "createBuffer", d.error());
                    break;
                }
                case Op::BeginFrame:
                {
                    const auto r = take<RecFrame>(body);
                    Texture *color = textureOf(r.color), *depth = textureOf(r.depth);
                    core.frameOpen = color && depth && d.beginFrame(*color, *depth);
                    if (color && depth && !core.frameOpen)
                        fail(core, "beginFrame", d.error());
                    break;
                }
                case Op::Draw:
                {
                    if (!core.frameOpen)
                        break;
                    const auto r = take<RecDraw>(body);
                    Draw draw;
                    draw.pipeline = r.pipeline;
                    draw.texture = textureOf(r.texture);
                    draw.scissor = r.scissor;
                    draw.constants = r.constants;
                    if (r.chunk)
                        draw.vertices = batch.chunks[r.chunk - 1u]->v.get() + r.first;
                    else
                        draw.vertices = r.vertexBytes ? reinterpret_cast<const GpuVertex *>(tail<RecDraw>(body)) : nullptr;
                    draw.vertexCount = r.vertexCount;
                    draw.vu = r.vu ? r.vu->buffer.get() : nullptr;
                    if ((r.texture && !draw.texture) || (r.vu && !draw.vu))
                        break;
                    d.draw(draw);
                    break;
                }
                case Op::EndFrame:
                    if (core.frameOpen)
                    {
                        core.frameOpen = false;
                        if (!d.endFrame())
                            fail(core, "endFrame", d.error());
                    }
                    break;
                case Op::WriteTarget:
                {
                    const auto r = take<RecWriteTarget>(body);
                    if (Texture *target = textureOf(r.target))
                        if (!d.writeTarget(*target, r.area, r.scale, tail<RecWriteTarget>(body)))
                            fail(core, "writeTarget", d.error());
                    break;
                }
                case Op::CopyTexels:
                {
                    const auto r = take<RecCopy>(body);
                    Texture *texture = textureOf(r.texture), *target = textureOf(r.target);
                    if (texture && target && !d.copyTargetToTexture(*texture, r.area, *target, r.x, r.y, r.scale, r.how))
                        fail(core, "copyTargetToTexture", d.error());
                    break;
                }
                case Op::GsWrite:
                {
                    const auto r = take<RecGsWrite>(body);
                    const uint8_t *table = tail<RecGsWrite>(body);
                    const uint8_t *data = table + pad16(static_cast<size_t>(r.count) * 8u);
                    core.ranges.resize(static_cast<size_t>(r.count));
                    for (size_t i = 0; i < core.ranges.size(); ++i)
                    {
                        uint32_t pair[2];
                        std::memcpy(pair, table + i * 8u, sizeof pair);
                        core.ranges[i].offset = pair[0];
                        core.ranges[i].bytes = pair[1];
                        core.ranges[i].host = const_cast<uint8_t *>(data); // only read by gsMemoryWrite
                        data += pair[1];
                    }
                    if (!d.gsMemoryWrite(core.ranges.data(), core.ranges.size()))
                        fail(core, "gsMemoryWrite", d.error());
                    break;
                }
                case Op::GsOp:
                {
                    const auto r = take<RecGsOp>(body);
                    GsMemoryOp op;
                    op.kind = r.kind;
                    op.image = textureOf(r.image);
                    op.constants = r.constants;
                    if (r.image && !op.image)
                        break;
                    if (!d.gsMemoryOp(op))
                        fail(core, "gsMemoryOp", d.error());
                    break;
                }
                case Op::Present:
                case Op::PresentMerged:
                {
                    PresentResult result;
                    if (header.op == Op::Present)
                    {
                        auto r = take<RecPresent>(body);
                        r.frame.rgba = r.hasRgba ? tail<RecPresent>(body) : nullptr;
                        r.frame.overlay = r.overlay >= 0 ? &batch.overlays[static_cast<size_t>(r.overlay)] : nullptr;
                        result = d.present(r.frame);
                    }
                    else
                    {
                        auto r = take<RecMerge>(body);
                        bool missing = false;
                        for (int i = 0; i < 2; ++i)
                        {
                            r.merge.circuits[i].source = textureOf(r.sources[i]);
                            missing = missing || (r.sources[i] && !r.merge.circuits[i].source);
                        }
                        if (missing)
                            break;
                        r.merge.overlay = r.overlay >= 0 ? &batch.overlays[static_cast<size_t>(r.overlay)] : nullptr;
                        result = d.presentMerged(r.merge);
                    }
                    if (result == PresentResult::Failed)
                    {
                        std::lock_guard<std::mutex> lock(core.m);
                        core.presentError = d.error();
                    }
                    core.lastPresent.store(static_cast<int>(result), std::memory_order_release);
                    break;
                }
                case Op::Destroy:
                    delete take<RecDestroy>(body).slot;
                    break;
                }
            }
        }

        void renderLoop(Core &core)
        {
            ThreadNaming::SetCurrentThreadName("NativeRender");
            std::unique_lock<std::mutex> lock(core.m);
            for (;;)
            {
                core.work.wait(lock, [&] { return core.stop || !core.queue.empty(); });
                if (core.queue.empty())
                    break; // stopped, everything replayed
                Batch batch = std::move(core.queue.front());
                core.queue.pop_front();
                core.busy = true;
                lock.unlock();
                const Clock::time_point start = Clock::now();
                try
                {
                    replay(core, batch);
                }
                catch (const std::exception &e)
                {
                    fail(core, "the render thread", e.what());
                }
                catch (...)
                {
                    fail(core, "the render thread", "an unknown exception");
                }
                const Snapshot snap{core.real->counters(), core.real->waitSites(), core.real->presentPhases()};
                const uint64_t micros = microsSince(start);
                const size_t bytes = batch.bytes.size();
                const uint32_t presents = batch.presents;
                batch.clear();
                lock.lock();
                core.snap = snap;
                core.replayMicros += micros;
                core.batches += 1u;
                core.bytes += bytes;
                core.queuedPresents -= presents;
                core.queuedBytes -= bytes;
                if (core.spare.size() < 4u)
                    core.spare.push_back(std::move(batch));
                core.busy = false;
                core.done.notify_all();
            }
        }

        class RenderThreadDevice final : public Device
        {
        public:
            RenderThreadDevice(std::shared_ptr<Core> core, uint32_t ahead) : m_core(std::move(core)), m_ahead(ahead)
            {
                Device &d = *m_core->real;
                m_description = d.description();
                m_exact = d.exactSupported();
                m_gsMemory = d.gsMemorySupported();
                m_present = d.presentSupported();
                m_merge = d.mergeSupported();
                m_texelsMean = d.texelsMeanSupported();
            }

            ~RenderThreadDevice() override
            {
                std::lock_guard<std::recursive_mutex> lock(m_core->produce);
                flush();
                {
                    std::lock_guard<std::mutex> shared(m_core->m);
                    m_core->stop = true;
                }
                m_core->work.notify_all();
                if (m_core->thread.joinable())
                    m_core->thread.join();
                m_core->running = false;
            }

            using Device::readback;

            std::string description() const override { return m_description; }
            bool exactSupported() const override { return m_exact; }
            bool texelsMeanSupported() const override { return m_texelsMean; }

            std::unique_ptr<Texture> createTexture(uint32_t width, uint32_t height, const void *rgba, bool gpuWritten) override
            {
                std::lock_guard<std::recursive_mutex> lock(m_core->produce);
                if (!ok())
                    return nullptr;
                auto texture = std::make_unique<ProxyTexture>(m_core);
                texture->width = width;
                texture->height = height;
                texture->format = Format::RGBA8;
                texture->slot = new Slot;
                const size_t bytes = rgba ? static_cast<size_t>(width) * height * 4u : 0u;
                uint8_t *data = put(m_core->batch, Op::CreateTexture,
                                    RecCreate{texture->slot, width, height, 0u, Format::RGBA8, static_cast<uint8_t>(gpuWritten ? 1 : 0),
                                              static_cast<uint8_t>(rgba ? 1 : 0)},
                                    bytes);
                if (bytes)
                    std::memcpy(data, rgba, bytes);
                recorded();
                return texture;
            }

            std::unique_ptr<Buffer> createBuffer(const void *data, uint32_t bytes) override
            {
                std::lock_guard<std::recursive_mutex> lock(m_core->produce);
                if (!ok())
                    return nullptr;
                auto buffer = std::make_unique<ProxyBuffer>(m_core);
                buffer->size = bytes;
                buffer->slot = new Slot;
                const size_t copied = data ? bytes : 0u;
                uint8_t *at = put(m_core->batch, Op::CreateBuffer,
                                  RecCreate{buffer->slot, 0u, 0u, bytes, Format::RGBA8, 0u, static_cast<uint8_t>(data ? 1 : 0)}, copied);
                if (copied)
                    std::memcpy(at, data, copied);
                recorded();
                return buffer;
            }

            std::unique_ptr<Texture> createTarget(uint32_t width, uint32_t height, Format format, const void *initial) override
            {
                std::lock_guard<std::recursive_mutex> lock(m_core->produce);
                if (!ok())
                    return nullptr;
                auto target = std::make_unique<ProxyTexture>(m_core);
                target->width = width;
                target->height = height;
                target->format = format;
                target->slot = new Slot;
                const size_t bytes = initial ? static_cast<size_t>(width) * height * 4u : 0u;
                uint8_t *data = put(m_core->batch, Op::CreateTarget,
                                    RecCreate{target->slot, width, height, 0u, format, 0u, static_cast<uint8_t>(initial ? 1 : 0)}, bytes);
                if (bytes)
                    std::memcpy(data, initial, bytes);
                recorded();
                return target;
            }

            bool beginFrame(Texture &color, Texture &depth) override
            {
                std::lock_guard<std::recursive_mutex> lock(m_core->produce);
                if (!ok())
                    return false;
                put(m_core->batch, Op::BeginFrame, RecFrame{slotOf(&color), slotOf(&depth)}, 0);
                recorded();
                return true;
            }

            void draw(const Draw &draw) override
            {
                std::lock_guard<std::recursive_mutex> lock(m_core->produce);
                if (m_core->failed.load(std::memory_order_relaxed))
                    return;
                Core &core = *m_core;
                uint32_t vertexBytes =
                    !draw.pipeline.vu1 && draw.vertices ? draw.vertexCount * static_cast<uint32_t>(sizeof(GpuVertex)) : 0u;
                uint32_t chunk = 0, first = 0;
                if (vertexBytes && core.spanOpen)
                {
                    // n5-4 part 2: vertices inside the open span are named, not copied.
                    const GpuVertex *at = core.spanChunk->v.get() + core.spanBegin;
                    if (draw.vertices >= at && draw.vertices + draw.vertexCount <= at + core.spanRoom)
                    {
                        Batch &batch = core.batch;
                        if (batch.chunks.empty() || batch.chunks.back() != core.spanChunk)
                        {
                            core.spanChunk->users.fetch_add(1u, std::memory_order_relaxed);
                            batch.chunks.push_back(core.spanChunk);
                        }
                        chunk = static_cast<uint32_t>(batch.chunks.size());
                        first = static_cast<uint32_t>(draw.vertices - core.spanChunk->v.get());
                        vertexBytes = 0;
                        core.spanDraws.fetch_add(1u, std::memory_order_relaxed);
                    }
                }
                uint8_t *data = put(core.batch, Op::Draw,
                                    RecDraw{draw.pipeline, slotOf(draw.texture), slotOf(draw.vu), draw.scissor, draw.constants,
                                            draw.vertexCount, vertexBytes, chunk, first},
                                    vertexBytes);
                if (vertexBytes)
                    std::memcpy(data, draw.vertices, vertexBytes);
                recorded();
            }

            GpuVertex *beginVertices(uint32_t minCount, uint32_t &capacity) override
            {
                std::lock_guard<std::recursive_mutex> lock(m_core->produce);
                Core &core = *m_core;
                capacity = 0;
                if (core.spanOpen || core.failed.load(std::memory_order_relaxed))
                    return nullptr;
                const uint32_t need = std::max(minCount, 1u);
                VertexChunk *c = core.spanChunk;
                if (!c || c->cap - c->used < need)
                {
                    // Another chunk: the first no batch names any more that is big enough, else a new one (a few at most;
                    // past that the caller keeps its vertices and the draws copy them, as before).
                    c = nullptr;
                    for (const auto &k : core.chunks)
                        if (k.get() != core.spanChunk && k->cap >= need && k->users.load(std::memory_order_acquire) == 0u)
                        {
                            c = k.get();
                            break;
                        }
                    if (!c && core.spanChunk && core.spanChunk->cap >= need &&
                        core.spanChunk->users.load(std::memory_order_acquire) == 0u)
                        c = core.spanChunk;
                    if (!c)
                    {
                        if (core.chunks.size() >= kMaxChunks)
                            return nullptr;
                        auto k = std::make_unique<VertexChunk>();
                        k->cap = std::max(kChunkVertices, need);
                        k->v.reset(new (std::nothrow) GpuVertex[k->cap]);
                        if (!k->v)
                            return nullptr;
                        c = k.get();
                        core.chunks.push_back(std::move(k));
                        core.spanBuffers.fetch_add(1u, std::memory_order_relaxed);
                    }
                    c->used = 0;
                    core.spanChunk = c;
                }
                core.spanOpen = true;
                core.spanBegin = c->used;
                core.spanRoom = c->cap - c->used;
                capacity = core.spanRoom;
                core.vertexSpans.fetch_add(1u, std::memory_order_relaxed);
                return c->v.get() + core.spanBegin;
            }

            void endVertices(uint32_t count) override
            {
                std::lock_guard<std::recursive_mutex> lock(m_core->produce);
                Core &core = *m_core;
                if (!core.spanOpen)
                    return;
                core.spanOpen = false;
                core.spanChunk->used = core.spanBegin + std::min(count, core.spanRoom);
            }

            bool endFrame() override
            {
                std::lock_guard<std::recursive_mutex> lock(m_core->produce);
                if (!ok())
                    return false;
                put(m_core->batch, Op::EndFrame, RecDestroy{nullptr}, 0);
                recorded();
                return true;
            }

            bool readback(Texture &target, const Rect &area, std::vector<uint8_t> &out) override
            {
                std::lock_guard<std::recursive_mutex> lock(m_core->produce);
                if (!drain())
                    return false;
                Texture *real = textureOf(slotOf(&target));
                return real && answered(m_core->real->readback(*real, area, out));
            }

            bool writeTarget(Texture &target, const Rect &area, uint32_t scale, const void *pixels) override
            {
                std::lock_guard<std::recursive_mutex> lock(m_core->produce);
                if (!ok())
                    return false;
                const uint32_t s = std::max(scale, 1u);
                const size_t w = area.x1 > area.x0 ? static_cast<size_t>(area.x1 - area.x0) / s : 0u;
                const size_t h = area.y1 > area.y0 ? static_cast<size_t>(area.y1 - area.y0) / s : 0u;
                const size_t bytes = pixels ? w * h * 4u : 0u;
                uint8_t *data = put(m_core->batch, Op::WriteTarget, RecWriteTarget{slotOf(&target), area, scale}, bytes);
                if (bytes)
                    std::memcpy(data, pixels, bytes);
                recorded();
                return true;
            }

            bool copyTargetToTexture(Texture &texture, const Rect &area, Texture &target, int32_t x, int32_t y, uint32_t scale,
                                     const TargetTexels &how) override
            {
                std::lock_guard<std::recursive_mutex> lock(m_core->produce);
                if (!ok())
                    return false;
                put(m_core->batch, Op::CopyTexels, RecCopy{slotOf(&texture), slotOf(&target), area, x, y, scale, how}, 0);
                recorded();
                return true;
            }

            // Compute (no back end has it yet): made and run on the calling thread once the render thread is idle.
            std::unique_ptr<Buffer> createStorageBuffer(const void *data, uint32_t bytes) override
            {
                std::lock_guard<std::recursive_mutex> lock(m_core->produce);
                if (!drain())
                    return nullptr;
                std::unique_ptr<Buffer> real = m_core->real->createStorageBuffer(data, bytes);
                if (!real)
                {
                    answered(false);
                    return nullptr;
                }
                auto buffer = std::make_unique<ProxyBuffer>(m_core);
                buffer->size = real->size;
                buffer->slot = new Slot;
                buffer->slot->buffer = std::move(real);
                return buffer;
            }

            std::unique_ptr<ComputePipeline> createComputePipeline(const void *code, size_t bytes, const ComputeLayout &layout) override
            {
                std::lock_guard<std::recursive_mutex> lock(m_core->produce);
                if (!drain())
                    return nullptr;
                std::unique_ptr<ComputePipeline> real = m_core->real->createComputePipeline(code, bytes, layout);
                if (!real)
                {
                    answered(false);
                    return nullptr;
                }
                auto pipeline = std::make_unique<ProxyPipeline>(m_core);
                pipeline->slot = new Slot;
                pipeline->slot->pipeline = std::move(real);
                return pipeline;
            }

            bool writeBuffer(Buffer &buffer, uint32_t offset, const void *data, uint32_t bytes) override
            {
                std::lock_guard<std::recursive_mutex> lock(m_core->produce);
                if (!drain())
                    return false;
                Slot *slot = slotOf(&buffer);
                return slot && slot->buffer && answered(m_core->real->writeBuffer(*slot->buffer, offset, data, bytes));
            }

            bool dispatch(const Dispatch &dispatch) override
            {
                std::lock_guard<std::recursive_mutex> lock(m_core->produce);
                if (!drain())
                    return false;
                std::vector<Buffer *> buffers(dispatch.bufferCount);
                for (uint32_t i = 0; i < dispatch.bufferCount; ++i)
                {
                    Slot *slot = slotOf(dispatch.buffers[i]);
                    buffers[i] = slot ? slot->buffer.get() : nullptr;
                }
                Dispatch real = dispatch;
                const auto *pipeline = static_cast<const ProxyPipeline *>(dispatch.pipeline);
                real.pipeline = pipeline && pipeline->slot ? pipeline->slot->pipeline.get() : nullptr;
                real.buffers = buffers.data();
                return answered(m_core->real->dispatch(real));
            }

            bool readBuffer(Buffer &buffer, uint32_t offset, uint32_t bytes, void *out) override
            {
                std::lock_guard<std::recursive_mutex> lock(m_core->produce);
                if (!drain())
                    return false;
                Slot *slot = slotOf(&buffer);
                return slot && slot->buffer && answered(m_core->real->readBuffer(*slot->buffer, offset, bytes, out));
            }

            bool gsMemorySupported() const override { return m_gsMemory; }

            bool gsMemoryWrite(const GsMemoryRange *ranges, size_t count) override
            {
                if (!m_gsMemory)
                    return false;
                std::lock_guard<std::recursive_mutex> lock(m_core->produce);
                if (!ok())
                    return false;
                size_t bytes = 0;
                for (size_t i = 0; i < count; ++i)
                    bytes += ranges[i].bytes;
                const size_t table = pad16(count * 8u);
                uint8_t *at = put(m_core->batch, Op::GsWrite, RecGsWrite{static_cast<uint64_t>(count)}, table + bytes);
                uint8_t *data = at + table;
                for (size_t i = 0; i < count; ++i)
                {
                    const uint32_t pair[2] = {ranges[i].offset, ranges[i].bytes};
                    std::memcpy(at + i * 8u, pair, sizeof pair);
                    if (ranges[i].bytes)
                        std::memcpy(data, ranges[i].host, ranges[i].bytes);
                    data += ranges[i].bytes;
                }
                recorded();
                return true;
            }

            bool gsMemoryRead(const GsMemoryRange *ranges, size_t count) override
            {
                if (!m_gsMemory)
                    return false;
                std::lock_guard<std::recursive_mutex> lock(m_core->produce);
                if (!drain())
                    return false;
                return answered(m_core->real->gsMemoryRead(ranges, count));
            }

            bool gsMemoryOp(const GsMemoryOp &op) override
            {
                if (!m_gsMemory)
                    return false;
                std::lock_guard<std::recursive_mutex> lock(m_core->produce);
                if (!ok())
                    return false;
                put(m_core->batch, Op::GsOp, RecGsOp{op.kind, slotOf(op.image), op.constants}, 0);
                recorded();
                return true;
            }

            const std::string &error() const override { return m_error; }

            DeviceCounters counters() const override
            {
                std::lock_guard<std::mutex> lock(m_core->m);
                DeviceCounters c = m_core->snap.counters;
                c.renderBatches = m_core->batches;
                c.renderBytes = m_core->bytes;
                c.renderReplayMicros = m_core->replayMicros;
                c.renderAheadWaits = m_core->aheadWaits;
                c.renderAheadMicros = m_core->aheadMicros;
                c.renderSyncWaits = m_core->syncWaits;
                c.renderSyncMicros = m_core->syncMicros;
                c.vertexSpans = m_core->vertexSpans.load(std::memory_order_relaxed);
                c.spanBuffers = m_core->spanBuffers.load(std::memory_order_relaxed);
                c.spanDraws = m_core->spanDraws.load(std::memory_order_relaxed);
                return c;
            }

            WaitSiteCounters waitSites() const override
            {
                std::lock_guard<std::mutex> lock(m_core->m);
                return m_core->snap.sites;
            }

            bool presentSupported() const override { return m_present; }

            bool attachPresent(const PresentWindow &window) override
            {
                std::lock_guard<std::recursive_mutex> lock(m_core->produce);
                if (!drain(false))
                    return false;
                return answered(m_core->real->attachPresent(window));
            }

            void detachPresent() override
            {
                std::lock_guard<std::recursive_mutex> lock(m_core->produce);
                drain(false);
                m_core->real->detachPresent();
                answered(true);
            }

            PresentResult present(const PresentFrame &frame) override
            {
                if (!m_present)
                    return PresentResult::Failed;
                std::lock_guard<std::recursive_mutex> lock(m_core->produce);
                const size_t bytes = frame.rgba ? static_cast<size_t>(frame.width) * frame.height * 4u : 0u;
                RecPresent r{frame, overlayIndex(frame.overlay), frame.rgba ? 1u : 0u};
                r.frame.rgba = nullptr;
                r.frame.overlay = nullptr;
                uint8_t *data = put(m_core->batch, Op::Present, r, bytes);
                if (bytes)
                    std::memcpy(data, frame.rgba, bytes);
                return presented();
            }

            bool mergeSupported() const override { return m_merge; }

            PresentResult presentMerged(const PresentMerge &merge) override
            {
                if (!m_merge)
                    return PresentResult::Failed;
                std::lock_guard<std::recursive_mutex> lock(m_core->produce);
                if (merge.readback)
                {
                    // PS2X_NATIVE_COMPARE_GPU: the merged picture comes back, so the present runs here.
                    if (!drain(false))
                        return PresentResult::Failed;
                    PresentMerge real = merge;
                    for (MergeCircuit &circuit : real.circuits)
                        if (circuit.source)
                        {
                            circuit.source = textureOf(slotOf(circuit.source));
                            if (!circuit.source)
                                return PresentResult::Failed;
                        }
                    const PresentResult result = m_core->real->presentMerged(real);
                    if (result == PresentResult::Failed)
                        m_error = m_core->real->error();
                    answered(true);
                    return result;
                }
                RecMerge r{merge, {slotOf(merge.circuits[0].source), slotOf(merge.circuits[1].source)}, overlayIndex(merge.overlay)};
                r.merge.circuits[0].source = r.merge.circuits[1].source = nullptr;
                r.merge.readback = nullptr;
                r.merge.overlay = nullptr;
                put(m_core->batch, Op::PresentMerged, r, 0);
                return presented();
            }

            PresentPhases presentPhases() const override
            {
                std::lock_guard<std::mutex> lock(m_core->m);
                return m_core->snap.phases;
            }

            // PS2X_MOVIE_UPSCALE is not carried over this thread (movieUpscaleReady stays false): one line at the first movie
            void movieUpscaleBegin() override
            {
                static bool said = false;
                if (!said)
                    said = true, std::fprintf(stderr, "[movie-upscale] off with PS2X_NATIVE_RENDER_THREAD=1: movies are shown as before (bilinear)\n");
            }

        private:
            static constexpr size_t kFlushBytes = size_t(256) << 10;    // a batch goes to the render thread at this size
            static constexpr uint32_t kChunkVertices = (4u << 20u) / sizeof(GpuVertex); // a vertex chunk: 4 MB at least
            static constexpr size_t kMaxChunks = 8;                       // vertex chunks at most
            static constexpr size_t kQueuedBytesCap = size_t(256) << 20; // the stream's bytes, at most (then the GS worker waits)

            // False with the render thread's failure once it failed (sticky).
            bool ok()
            {
                if (!m_core->failed.load(std::memory_order_acquire))
                    return true;
                std::lock_guard<std::mutex> lock(m_core->m);
                m_error = m_core->failError;
                return false;
            }

            void recorded()
            {
                if (m_core->batch.bytes.size() >= kFlushBytes)
                    flush();
            }

            // The current batch to the render thread (the GS worker waits only when the stream is over its byte cap).
            void flush()
            {
                Batch &batch = m_core->batch;
                if (!batch.bytes.size())
                    return;
                Batch next;
                {
                    std::unique_lock<std::mutex> lock(m_core->m);
                    if (!m_core->spare.empty())
                    {
                        next = std::move(m_core->spare.back());
                        m_core->spare.pop_back();
                    }
                    m_core->queuedBytes += batch.bytes.size();
                    m_core->queuedPresents += batch.presents;
                    m_core->queue.push_back(std::move(batch));
                    m_core->work.notify_one();
                    if (m_core->queuedBytes > kQueuedBytesCap)
                        waitLocked(lock, [&] { return m_core->queuedBytes <= kQueuedBytesCap / 2u || m_core->queue.empty(); },
                                   m_core->aheadWaits, m_core->aheadMicros);
                }
                batch = std::move(next);
            }

            template <class Pred>
            void waitLocked(std::unique_lock<std::mutex> &lock, Pred pred, uint64_t &waits, uint64_t &micros)
            {
                if (pred())
                    return;
                const Clock::time_point start = Clock::now();
                m_core->done.wait(lock, pred);
                waits += 1u;
                micros += microsSince(start);
            }

            // Everything recorded replayed and the render thread idle: the real device is the caller's until the next
            // record. checkFailure false: window calls run even after a renderer failure (the CPU GS still presents).
            bool drain(bool checkFailure = true)
            {
                flush();
                {
                    std::unique_lock<std::mutex> lock(m_core->m);
                    waitLocked(lock, [&] { return m_core->queue.empty() && !m_core->busy; }, m_core->syncWaits, m_core->syncMicros);
                }
                return !checkFailure || ok();
            }

            // After a call on the real device on this thread: its error and the counters.
            bool answered(bool result)
            {
                Device &d = *m_core->real;
                if (!result)
                    m_error = d.error();
                const Snapshot snap{d.counters(), d.waitSites(), d.presentPhases()};
                std::lock_guard<std::mutex> lock(m_core->m);
                m_core->snap = snap;
                return result;
            }

            int32_t overlayIndex(const OverlayList *overlay)
            {
                if (!overlay)
                    return -1;
                m_core->batch.overlays.push_back(*overlay);
                return static_cast<int32_t>(m_core->batch.overlays.size() - 1u);
            }

            // A present recorded: the batch goes, and the GS worker waits while the stream holds more than m_ahead
            // presents. The result is the last replayed present's.
            PresentResult presented()
            {
                m_core->batch.presents += 1u;
                flush();
                {
                    std::unique_lock<std::mutex> lock(m_core->m);
                    waitLocked(lock, [&] { return m_core->queuedPresents <= m_ahead; }, m_core->aheadWaits, m_core->aheadMicros);
                    const auto result = static_cast<PresentResult>(m_core->lastPresent.load(std::memory_order_acquire));
                    if (result == PresentResult::Failed)
                        m_error = m_core->presentError;
                    return result;
                }
            }

            std::shared_ptr<Core> m_core;
            const uint32_t m_ahead;
            std::string m_description, m_error;
            bool m_exact = false, m_gsMemory = false, m_present = false, m_merge = false, m_texelsMean = false;
        };
    }

    std::unique_ptr<Device> wrapRenderThread(std::unique_ptr<Device> device)
    {
        if (!device)
            return device;
        const char *aheadText = std::getenv("PS2X_NATIVE_RENDER_AHEAD");
        const uint32_t ahead = static_cast<uint32_t>(std::clamp(aheadText ? std::atoi(aheadText) : 2, 1, 3));
        auto core = std::make_shared<Core>();
        core->real = std::move(device);
        core->snap = Snapshot{core->real->counters(), core->real->waitSites(), core->real->presentPhases()};
        auto wrapper = std::make_unique<RenderThreadDevice>(core, ahead);
        try
        {
            Core *raw = core.get();
            core->running = true;
            core->thread = std::thread([raw] { renderLoop(*raw); });
        }
        catch (const std::system_error &e)
        {
            std::fprintf(stderr, "[gs] native render thread: not started (%s); the GS worker renders\n", e.what());
            core->running = false;
            wrapper.reset(); // nothing recorded yet
            return std::move(core->real);
        }
        std::fprintf(stderr, "[gs] native render thread on (PS2X_NATIVE_RENDER_THREAD=1): at most %u field(s) ahead\n", ahead);
        return wrapper;
    }
}
