// The pictures of the Library's World Map page (hdplaces-0101), the same on both discs: a photo for each place (128 x 96 of 128 x 128, white frame in it), the map (512 x 512, one for
// each part of the story and for the lower world) and the sheet with its frame, compass and legend (256 x 512, one a map). Known by their content, as the title's and the menu's
// pictures are (gs_tex_title.h), and made by the network with their own colours.
#pragma once
#include <algorithm>
#include <cstdint>
#include <iterator>
namespace toa::render
{
    inline constexpr uint64_t kPlacePhotos[] = { // in order
        0x027cc3fc80463373ull, 0x03cf8f1f828ed252ull, 0x07f5870d48064e74ull, 0x100f62cbd4297218ull, 0x1a2c1297312ac2f8ull, 0x258ede421922a9aeull, 0x29e9adfe984f2964ull, 0x2d43ecb4af99502dull,
        0x304e522531519c25ull, 0x318f9d08f87032f5ull, 0x3566dd0c67e26105ull, 0x3d871f4a70193b80ull, 0x3fc04afd57d75738ull, 0x47001fa427ebe97full, 0x4bc6ba3c2fd33b0eull, 0x4f1659b55ba5750cull,
        0x4fca0576908349bdull, 0x50647662aefd2e1dull, 0x53938d12c9a3101cull, 0x635737fb210c3b19ull, 0x66d84b0260016e22ull, 0x67b93fe460e5a91eull, 0x6ba215d5e2735558ull, 0x6df1798df2149ae2ull,
        0x72d5de8c7478e3e2ull, 0x7328da33c3ece34cull, 0x7a9f3c328ee52204ull, 0x8c48f848c3031e66ull, 0x8d36cce23a48ee8full, 0x9209d5496d4d2e87ull, 0x92716a072edd2608ull, 0x9604ef4c2c8e04b9ull,
        0x972da4774dafd44aull, 0x97c1744e908f4cc4ull, 0x9844ffd844464857ull, 0x99dc9a830fbf176bull, 0x9cb7e05c8a620333ull, 0x9cd105866dbd721eull, 0x9dc88d037eba9880ull, 0xa3dba8327dacce83ull,
        0xa866af9707656613ull, 0xac070b2e0e5cc6a4ull, 0xaf357035b5224fb9ull, 0xc036824d5c1fc226ull, 0xc3ba9f6f7e3810d2ull, 0xc4394a2fff9b9820ull, 0xc55f97b7ad6171e8ull, 0xc5e67ce363d3b184ull,
        0xc89ffcac1278e26bull, 0xcc875a3b4448c5d4ull, 0xcf17305ce1f3c0ecull, 0xd0544c0774c36fcaull, 0xd151d181d67c17c1ull, 0xd599b50476724744ull, 0xda18c6e27c0d3e8full, 0xda4abf6ad017d8c0ull,
        0xdf5adb7a837416d9ull, 0xe8dc888a56e4dd6cull, 0xea385b7cab714551ull, 0xf2c4ebe0ffeedd02ull, 0xfca68e366db70566ull,
    };
    static_assert(std::is_sorted(std::begin(kPlacePhotos), std::end(kPlacePhotos)));
    inline constexpr uint64_t kPlaceMaps[] = {
        0x50bc4ab458e7b710ull, 0xef12103170910a56ull, 0x380e4802ae81b5f1ull, 0x5b215076664bd04cull, 0x08b2d94a512b2071ull, 0xca08efcd0e03132cull, 0xcccd5bf38f8ec7e8ull, 0x5607ca1dfcb0fc5dull,
        0xbb8c9efa246df949ull,
    };
    inline constexpr uint64_t kPlaceSheets[] = {
        0xfe93e16dff499df4ull, 0x5b028ca484db68e8ull, 0x9a7ce35334065c69ull, 0x84b103bb52e04552ull, 0x1d8e07d1c9e8ccddull, 0x7c22a0bce0c25661ull, 0x3f930c88addbe1d2ull, 0xec405f28933460efull,
        0xf4178fd672e8fb04ull,
    };
    // Where the disc has them.
    inline constexpr const char *kPlaceFiles[] = {
        "TO7ROOT.CVM/_S_DNG01_01_PIC.TXD", "TO7ROOT.CVM/_S_DNG01_02_PIC.TXD", "TO7ROOT.CVM/_S_DNG01_PIC.TXD", "TO7ROOT.CVM/_S_DNG02_01_PIC.TXD", "TO7ROOT.CVM/_S_DNG02_PIC.TXD",
        "TO7ROOT.CVM/_S_DNG03_PIC.TXD", "TO7ROOT.CVM/_S_DNG05_01_PIC.TXD", "TO7ROOT.CVM/_S_DNG05_PIC.TXD", "TO7ROOT.CVM/_S_DNG06_01_PIC.TXD", "TO7ROOT.CVM/_S_DNG06_PIC.TXD",
        "TO7ROOT.CVM/_S_DNG07_PIC.TXD", "TO7ROOT.CVM/_S_DNG08_01_PIC.TXD", "TO7ROOT.CVM/_S_DNG08_PIC.TXD", "TO7ROOT.CVM/_S_DNG09_01_PIC.TXD", "TO7ROOT.CVM/_S_DNG09_PIC.TXD",
        "TO7ROOT.CVM/_S_DNG10_01_PIC.TXD", "TO7ROOT.CVM/_S_DNG10_02_PIC.TXD", "TO7ROOT.CVM/_S_DNG10_PIC.TXD", "TO7ROOT.CVM/_S_DNG11_01_PIC.TXD", "TO7ROOT.CVM/_S_DNG11_PIC.TXD",
        "TO7ROOT.CVM/_S_DNG12_01_PIC.TXD", "TO7ROOT.CVM/_S_DNG12_02_PIC.TXD", "TO7ROOT.CVM/_S_DNG12_03_PIC.TXD", "TO7ROOT.CVM/_S_DNG12_PIC.TXD", "TO7ROOT.CVM/_S_DNG13_01_PIC.TXD",
        "TO7ROOT.CVM/_S_DNG13_PIC.TXD", "TO7ROOT.CVM/_S_DNG14_01_PIC.TXD", "TO7ROOT.CVM/_S_DNG14_PIC.TXD", "TO7ROOT.CVM/_S_DNG15_01_PIC.TXD", "TO7ROOT.CVM/_S_DNG15_02_PIC.TXD",
        "TO7ROOT.CVM/_S_DNG15_03_PIC.TXD", "TO7ROOT.CVM/_S_DNG15_04_PIC.TXD", "TO7ROOT.CVM/_S_DNG15_PIC.TXD", "TO7ROOT.CVM/_S_DNG17_01_PIC.TXD", "TO7ROOT.CVM/_S_DNG17_02_PIC.TXD",
        "TO7ROOT.CVM/_S_DNG17_03_PIC.TXD", "TO7ROOT.CVM/_S_DNG17_PIC.TXD", "TO7ROOT.CVM/_S_DNG18_01_PIC.TXD", "TO7ROOT.CVM/_S_DNG18_PIC.TXD", "TO7ROOT.CVM/_S_DNG19_01_PIC.TXD",
        "TO7ROOT.CVM/_S_DNG19_02_PIC.TXD", "TO7ROOT.CVM/_S_DNG19_PIC.TXD", "TO7ROOT.CVM/_S_DNG22_01_PIC.TXD", "TO7ROOT.CVM/_S_DNG22_02_PIC.TXD", "TO7ROOT.CVM/_S_DNG22_03_PIC.TXD",
        "TO7ROOT.CVM/_S_DNG22_04_PIC.TXD", "TO7ROOT.CVM/_S_DNG22_05_PIC.TXD", "TO7ROOT.CVM/_S_DNG22_PIC.TXD", "TO7ROOT.CVM/_S_DNG23_01_PIC.TXD", "TO7ROOT.CVM/_S_DNG23_PIC.TXD",
        "TO7ROOT.CVM/_S_DNG24_01_PIC.TXD", "TO7ROOT.CVM/_S_DNG24_PIC.TXD", "TO7ROOT.CVM/_S_DNG25_01_PIC.TXD", "TO7ROOT.CVM/_S_DNG25_PIC.TXD", "TO7ROOT.CVM/_S_DNG26_01_PIC.TXD",
        "TO7ROOT.CVM/_S_DNG26_PIC.TXD", "TO7ROOT.CVM/_S_DNG27_01_PIC.TXD", "TO7ROOT.CVM/_S_DNG27_PIC.TXD", "TO7ROOT.CVM/_S_DNG29_01_PIC.TXD", "TO7ROOT.CVM/_S_DNG29_PIC.TXD",
        "TO7ROOT.CVM/_S_DNG30_01_PIC.TXD", "TO7ROOT.CVM/_S_DNG30_02_PIC.TXD", "TO7ROOT.CVM/_S_DNG30_PIC.TXD", "TO7ROOT.CVM/_S_DNG31_01_PIC.TXD", "TO7ROOT.CVM/_S_DNG31_PIC.TXD",
        "TO7ROOT.CVM/_S_DNG32_01_PIC.TXD", "TO7ROOT.CVM/_S_DNG32_PIC.TXD", "TO7ROOT.CVM/_S_TOWN01_PIC.TXD", "TO7ROOT.CVM/_S_TOWN02_PIC.TXD", "TO7ROOT.CVM/_S_TOWN03_PIC.TXD",
        "TO7ROOT.CVM/_S_TOWN04_PIC.TXD", "TO7ROOT.CVM/_S_TOWN05_PIC.TXD", "TO7ROOT.CVM/_S_TOWN06_PIC.TXD", "TO7ROOT.CVM/_S_TOWN07_PIC.TXD", "TO7ROOT.CVM/_S_TOWN08_PIC.TXD",
        "TO7ROOT.CVM/_S_TOWN09_PIC.TXD", "TO7ROOT.CVM/_S_TOWN10_PIC.TXD", "TO7ROOT.CVM/_S_TOWN11_PIC.TXD", "TO7ROOT.CVM/_S_TOWN12_PIC.TXD", "TO7ROOT.CVM/_S_TOWN13_PIC.TXD",
        "TO7ROOT.CVM/_S_TOWN14_PIC.TXD", "TO7ROOT.CVM/_S_TOWN15_PIC.TXD", "TO7ROOT.CVM/_S_TOWN16_PIC.TXD", "TO7ROOT.CVM/_S_TOWN17_PIC.TXD", "TO7ROOT.CVM/_S_TOWN18_PIC.TXD",
        "TO7ROOT.CVM/_S_TOWN19_PIC.TXD", "TO7ROOT.CVM/_S_TOWN20_PIC.TXD", "TO7ROOT.CVM/_S_WORLDMAP0.TXD", "TO7ROOT.CVM/_S_WORLDMAP1.TXD", "TO7ROOT.CVM/_S_WORLDMAP2.TXD",
        "TO7ROOT.CVM/_S_WORLDMAP3.TXD", "TO7ROOT.CVM/_S_WORLDMAP4.TXD", "TO7ROOT.CVM/_S_WORLDMAP5.TXD", "TO7ROOT.CVM/_S_WORLDMAPB0.TXD", "TO7ROOT.CVM/_S_WORLDMAPB1.TXD",
        "TO7ROOT.CVM/_S_WORLDMAPB2.TXD",
    };

    inline bool placePhoto(uint64_t contentHash) { return std::binary_search(std::begin(kPlacePhotos), std::end(kPlacePhotos), contentHash); }
    inline bool placeMap(uint64_t contentHash) { return std::find(std::begin(kPlaceMaps), std::end(kPlaceMaps), contentHash) != std::end(kPlaceMaps); }
    inline bool placeSheet(uint64_t contentHash) { return std::find(std::begin(kPlaceSheets), std::end(kPlaceSheets), contentHash) != std::end(kPlaceSheets); }
    inline bool placeArt(uint64_t contentHash) { return placePhoto(contentHash) || placeMap(contentHash) || placeSheet(contentHash); }
    inline bool placeArt(uint64_t contentHash, uint32_t width, uint32_t height)
    {
        return (width == 128u && height == 128u && placePhoto(contentHash)) || (width == 512u && height == 512u && placeMap(contentHash)) || (width == 256u && height == 512u && placeSheet(contentHash));
    }
    // Before the palette: texel(x, y) is the index. The photo's unused rows and the sheet's gaps are one colour.
    template <class Texel>
    bool placeCandidate(uint32_t width, uint32_t height, const Texel &texel)
    {
        const auto rest = [&](uint32_t x, uint32_t y) { return texel(x, y) == texel(width - 1u, height - 1u); };
        if (width == 128u && height == 128u)
            return rest(20u, 110u) && rest(64u, 112u) && rest(100u, 120u) && rest(10u, 125u) && rest(127u, 98u) && !(rest(30u, 30u) && rest(64u, 48u) && rest(100u, 30u));
        return width == 256u && height == 512u && rest(250u, 106u) && rest(250u, 470u) && rest(245u, 500u) && rest(223u, 40u) && rest(222u, 300u) && rest(238u, 300u) &&
               !(rest(250u, 215u) || rest(250u, 327u) || rest(100u, 100u) || rest(3u, 3u));
    }
}
