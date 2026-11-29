// gs_state_regs: the GS registers a toa.exe save state keeps (section GSFE: GS front end), as the A+D packet the
// state load sends a raw GIF back end (PCSX2's GS) after its VRAM (ps2_save_state.cpp, replayRegisters). A
// PS2X_GIF_DUMP starts after the game loaded its state; registers the game set once before that are not in the
// stream, so gif_interp_replay --regs sends this packet after the dump's VRAM.
//
//   gs_state_regs <state> <out.gif>     (out: GIF qwords; also printed)
#include "runtime/gs/gs_types.h"

#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

namespace
{
struct Reader
{
    const std::vector<uint8_t> &data;
    size_t pos;
    bool ok = true;
    template <typename T>
    T Get()
    {
        T value{};
        if (pos + sizeof(T) > data.size())
            ok = false;
        else
            std::memcpy(&value, data.data() + pos, sizeof(T));
        pos += sizeof(T);
        return value;
    }
};

uint64_t PrimBits(const GSPrimReg &p, bool withType)
{
    return (withType ? static_cast<uint64_t>(p.type) & 7u : 0u) | (uint64_t{p.iip} << 3) | (uint64_t{p.tme} << 4) |
           (uint64_t{p.fge} << 5) | (uint64_t{p.abe} << 6) | (uint64_t{p.aa1} << 7) | (uint64_t{p.fst} << 8) |
           (uint64_t{p.ctxt} << 9) | (uint64_t{p.fix} << 10);
}
} // namespace

int main(int argc, char **argv)
{
    if (argc != 3)
    {
        std::fprintf(stderr, "usage: gs_state_regs <state> <out.gif>\n");
        return 2;
    }
    std::vector<uint8_t> data;
    if (std::FILE *f = std::fopen(argv[1], "rb"))
    {
        uint8_t buffer[1 << 16];
        size_t n;
        while ((n = std::fread(buffer, 1, sizeof buffer, f)) > 0)
            data.insert(data.end(), buffer, buffer + n);
        std::fclose(f);
    }
    if (data.size() < 8 || std::memcmp(data.data(), "2XSTATE1", 8) != 0)
    {
        std::fprintf(stderr, "%s: not a toa.exe save state\n", argv[1]);
        return 1;
    }
    size_t at = 0;
    for (size_t i = 8; i + 4 <= data.size(); ++i)
        if (std::memcmp(data.data() + i, "GSFE", 4) == 0)
        {
            at = i + 4;
            break;
        }
    if (!at)
    {
        std::fprintf(stderr, "%s: no GSFE section\n", argv[1]);
        return 1;
    }

    // Field order of GSStateAccess::serialize (ps2_save_state.cpp); trivially copyable fields are raw bytes.
    Reader r{data, at};
    GSContext ctx[2];
    ctx[0] = r.Get<GSContext>();
    ctx[1] = r.Get<GSContext>();
    r.Get<GSPrimReg>(); // m_prim
    const GSPrimReg primRegister = r.Get<GSPrimReg>();
    const GSPrimReg prmodeRegister = r.Get<GSPrimReg>();
    r.Get<uint8_t>(); r.Get<uint8_t>(); r.Get<uint8_t>(); r.Get<uint8_t>(); // m_curR..A
    r.Get<float>(); r.Get<float>(); r.Get<float>();                         // m_curQ, S, T
    r.Get<uint16_t>(); r.Get<uint16_t>();                                   // m_curU, V
    r.Get<uint8_t>();                                                       // m_curFog
    const uint8_t fogR = r.Get<uint8_t>(), fogG = r.Get<uint8_t>(), fogB = r.Get<uint8_t>();
    const bool prmodecont = r.Get<bool>();
    const bool pabe = r.Get<bool>();
    const uint64_t scanmsk = r.Get<uint64_t>(), dimx = r.Get<uint64_t>(), dthe = r.Get<uint64_t>(),
                   colclamp = r.Get<uint64_t>();
    const GSTexaReg texa = r.Get<GSTexaReg>();
    const GSTexClutReg texclut = r.Get<GSTexClutReg>();
    if (!r.ok)
    {
        std::fprintf(stderr, "%s: GSFE section cut short\n", argv[1]);
        return 1;
    }

    std::vector<std::pair<uint8_t, uint64_t>> regs;
    regs.emplace_back(0x1Au, uint64_t{prmodecont});
    regs.emplace_back(0x1Bu, PrimBits(prmodeRegister, false));
    regs.emplace_back(0x00u, PrimBits(primRegister, true));
    regs.emplace_back(0x1Cu, uint64_t{texclut.cbw} | (uint64_t{texclut.cou} << 6) | (uint64_t{texclut.cov} << 12));
    regs.emplace_back(0x22u, scanmsk);
    regs.emplace_back(0x3Bu, uint64_t{texa.ta0} | (uint64_t{texa.aem} << 15) | (uint64_t{texa.ta1} << 32));
    regs.emplace_back(0x3Du, uint64_t{fogR} | (uint64_t{fogG} << 8) | (uint64_t{fogB} << 16));
    regs.emplace_back(0x44u, dimx);
    regs.emplace_back(0x45u, dthe);
    regs.emplace_back(0x46u, colclamp);
    regs.emplace_back(0x49u, uint64_t{pabe});
    for (const int i : {1, 0}) // context 2 first: context 1's TEX0 loads the CLUT last
    {
        const GSContext &c = ctx[i];
        const uint8_t n = static_cast<uint8_t>(i);
        regs.emplace_back(0x4Cu + n, uint64_t{c.frame.fbp & 0x1FFu} | (uint64_t{c.frame.fbw & 0x3Fu} << 16) |
                                         (uint64_t{c.frame.psm & 0x3Fu} << 24) | (uint64_t{c.frame.fbmsk} << 32));
        regs.emplace_back(0x4Eu + n, uint64_t{c.zbuf.zbp & 0x1FFu} | (uint64_t{c.zbuf.psm & 0xFu} << 24) |
                                         (uint64_t{c.zbuf.zmask} << 32));
        regs.emplace_back(0x40u + n, uint64_t{c.scissor.x0} | (uint64_t{c.scissor.x1} << 16) |
                                         (uint64_t{c.scissor.y0} << 32) | (uint64_t{c.scissor.y1} << 48));
        regs.emplace_back(0x18u + n, uint64_t{c.xyoffset.ofx} | (uint64_t{c.xyoffset.ofy} << 32));
        regs.emplace_back(0x14u + n, c.tex1);
        regs.emplace_back(0x08u + n, c.clamp);
        regs.emplace_back(0x42u + n, c.alpha);
        regs.emplace_back(0x47u + n, c.test);
        regs.emplace_back(0x4Au + n, c.fba);
        regs.emplace_back(0x34u + n, c.miptbp1);
        regs.emplace_back(0x36u + n, c.miptbp2);
        const GSTex0Reg &t = c.tex0;
        const bool palette = t.psm == 0x13u || t.psm == 0x14u || t.psm == 0x1Bu || t.psm == 0x24u || t.psm == 0x2Cu;
        regs.emplace_back(0x06u + n, uint64_t{t.tbp0 & 0x3FFFu} | (uint64_t{t.tbw & 0x3Fu} << 14) |
                                         (uint64_t{t.psm & 0x3Fu} << 20) | (uint64_t{t.tw & 0xFu} << 26) |
                                         (uint64_t{t.th & 0xFu} << 30) | (uint64_t{t.tcc & 1u} << 34) |
                                         (uint64_t{t.tfx & 3u} << 35) | (uint64_t{t.cbp & 0x3FFFu} << 37) |
                                         (uint64_t{t.cpsm & 0xFu} << 51) | (uint64_t{t.csm & 1u} << 55) |
                                         (uint64_t{t.csa & 0x1Fu} << 56) | (uint64_t{palette ? 1u : 0u} << 61));
    }
    std::vector<uint64_t> packet;
    packet.push_back(regs.size() | (uint64_t{1} << 15) | (uint64_t{1} << 60)); // NLOOP, EOP, NREG 1
    packet.push_back(0xEu);                                                      // A+D
    for (const auto &[addr, value] : regs)
    {
        packet.push_back(value);
        packet.push_back(addr);
        std::printf("%02x %016llx\n", addr, static_cast<unsigned long long>(value));
    }
    std::FILE *out = std::fopen(argv[2], "wb");
    if (!out || std::fwrite(packet.data(), 8, packet.size(), out) != packet.size())
    {
        std::fprintf(stderr, "%s: not writable\n", argv[2]);
        return 1;
    }
    std::fclose(out);
    return 0;
}
