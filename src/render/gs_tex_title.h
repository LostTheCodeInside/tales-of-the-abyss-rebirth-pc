// The title screen through the esrgan network (title-esrgan-1224; PS2X_NATIVE_TITLE_ESRGAN: on by default with esrgan on Windows, =0 off): the logo with its lettering
// (S_TOA_LOGO.TM2) and the library behind it (TITLE.PKB).
//
// The usual rules miss them: the logo is taken for text, three of the library's textures are loaded again for every picture, two of the largest are judged from far away in the
// dark. So they are known by their content, as the world map's ground is, get their copy at any place and size (GSRenderer::knownBind), and the network's colours are put back
// (worldMapFinish). The library's paintings are soft, so they get the ground's stronger detail as well; on the logo it puts spots into the white letters. While the library is
// drawn with its copies, the soft half-size picture the game lays over it by distance is left out (GSRenderer::titleBlur; the player's choice of three looks, 12-24).
//
// Beside them the party's portraits of the battle display and the camp menu (faces-1226, BTL_FACE*.SLZ; PS2X_NATIVE_PORTRAITS=0 off): drawn at about 2 screen pixels a texel, too
// small for the class rule. The same goes for the camp menu's photos of the party (hdphotos-1227). They do not repeat, and get the network's picture with their own colours.
// The camp menu's small paintings (hdmenu-1227: the pictures and faces on the stamps, one palette each, the leather tab and its ring) go the same way; they are 4-bit pictures, and
// the start's work leaves them out, but for two in the photos' file: made when a page first shows them.
//
// And the land of the world map's small and large map (hdworld-1227; with the rest of the map's corner, gs_map_corner.h: PS2X_NATIVE_MAP_CORNER=0 off): taken for text as well.
#pragma once

#include "gs_map_corner.h"
#include "gs_tex_world.h"
#include "gs_tex_items.h"
#include "gs_tex_places.h"

#include <algorithm>
#include <initializer_list>
#include <iterator>

namespace toa::render
{
    inline bool titleTexOn()
    {
#if defined(_WIN32)
        constexpr bool kDefault = true;
#else
        constexpr bool kDefault = false; // the AI textures are offered on Windows only
#endif
        const char *v = std::getenv("PS2X_NATIVE_TITLE_ESRGAN");
        return v && *v ? *v != '0' : kDefault;
    }

    inline bool portraitsOn()
    {
        static const bool on = [] {
            const char *v = std::getenv("PS2X_NATIVE_PORTRAITS");
            return !v || *v != '0';
        }();
        return on;
    }

    // texContentHash, width, height. First the logos (a disc has one of them), then the library, then the portraits, then the menu's.
    inline constexpr size_t kTitleLogos = 2u, kTitlePictures = 13u, kTitleMenu = 76u, kTitleRepeats = 11u;
    inline constexpr WorldMapTexture kTitleTextures[] = {
        {0xad55bdef92b0e76full, 512, 512}, // the logo, USA
        {0x55c70da2e223e984ull, 512, 512}, // the logo, Japan
        // The library, the same on both discs. Not in it: the stars, the clouds' light (soft alpha) and a plain white one.
        {0x92c8815b97ab39e7ull, 512, 512}, {0x7e2630649beeedeaull, 512, 512}, {0x4405dc141c3b6f49ull, 512, 512}, {0x347e85cc7e2c6637ull, 512, 512},
        {0x8d3a110d3f850f67ull, 512, 512}, {0xa1095755a23588a5ull, 512, 512}, {0xea736c427329e190ull, 512, 512}, {0xb017f34077a5af72ull, 512, 512},
        {0x430fd7b2dd6ee8dcull, 512, 512}, {0x6b2a8751e86476d1ull, 128, 256}, {0x6b23267a84709606ull, 64, 64},
        // The portraits, the same on both discs.
        {0x17a8ea7d5057dd3full, 64, 64}, {0x23de3c6260de86ceull, 64, 64}, {0x2df6bac307e7c746ull, 64, 64}, {0x354407b94189cf2bull, 64, 64},
        {0x3ab8da3fc415ae2aull, 64, 64}, {0x40506263fff101a3ull, 128, 64}, {0x4178063d01ae57b1ull, 64, 64}, {0x5569d7c9094d56ccull, 64, 64},
        {0x556a34c8dc36652eull, 64, 64}, {0x56e5d71f4ee9d5f1ull, 64, 64}, {0x584f4876e9af99e3ull, 64, 64}, {0x5e98f7545cbf1381ull, 128, 64},
        {0x66234e9784dd9f43ull, 64, 64}, {0x68ea95775d0c73c0ull, 64, 64}, {0x6b9f1865a170415bull, 64, 64}, {0x852d03eb7fb8e816ull, 64, 64},
        {0x88b291dba67174baull, 64, 64}, {0x9a2ba2be0f8b0d0full, 64, 64}, {0xa87d906b39c6dd12ull, 64, 64}, {0xab2421272ef098c5ull, 64, 64},
        {0xab38ecc8576dfeb1ull, 64, 64}, {0xaeb57b3758068dd8ull, 128, 64}, {0xb52603b88c35c3e1ull, 64, 64}, {0xb5de57e6960fa991ull, 64, 64},
        {0xb940cc330406719aull, 64, 64}, {0xbdb93bbb70c0f383ull, 64, 64}, {0xc45741252a92f302ull, 64, 64}, {0xcd58154f7ebb0386ull, 64, 64},
        {0xd381c6ed8c2931ebull, 64, 64}, {0xf41e489afc00262dull, 64, 64}, {0xf93ab28eacc8c842ull, 128, 64}, {0xfa7a62e09065b5deull, 64, 64},
        // The party's photos in the camp menu, their white frames in them, the same on both discs (hdphotos-1227).
        {0xce3b53b5e0073477ull, 128, 128}, {0x38c3fd9619f06ae4ull, 128, 128}, {0xb8ff806d5239ebdaull, 128, 128}, {0xa973f303e0013e9bull, 128, 128},
        {0x869f58f84a928bf4ull, 128, 128}, {0xbbc41431a4440d6aull, 128, 128}, {0xb215af044bf5adb2ull, 128, 128}, {0x08c5d6cf39f1e3c6ull, 128, 128},
        // The cards of the battle menu: one sheet, a palette for each kind of picture on it (hdcards-1227).
        {0xde7d23ed188cadd1ull, 256, 256}, {0x0eff64604fb83bbfull, 256, 256}, {0x562f11d4630f13a0ull, 256, 256}, {0x4c41d2cb7888333dull, 256, 256},
        {0x7b88f01ffcd43e02ull, 256, 256}, {0xfbba84452e35be81ull, 256, 256}, {0x34e248071859db65ull, 256, 256}, {0x621798e76620a2a6ull, 256, 256},
        {0x4815e2c51d33f56eull, 256, 256}, {0x85a30ea6e27b970bull, 256, 256}, {0xbe93bdd9a75435a5ull, 256, 256},
        // The Magic Lens' card (hdlens-1227): its paper (corner, top, side, middle), its rings; then one sheet of the battle display with the palettes of
        // the frame, its ground and the six colours of the elements.
        {0x9e966c0f3611b4f0ull, 64, 64}, {0xf31000726928a614ull, 128, 32}, {0xbda7d44453554286ull, 128, 32},
        {0x9ffa6bc020b42775ull, 64, 64}, {0xf409f3321d42b8c0ull, 256, 256}, {0x2d233bdb01e2a2d1ull, 256, 256}, {0xdce8712c28346864ull, 256, 256},
        {0xe204f1b89320f7b2ull, 256, 256}, {0x561da56e9e2ad35dull, 256, 256}, {0x91914197a73d91f1ull, 256, 256}, {0x2a5265636a261326ull, 256, 256},
        {0x982ebd735d63b834ull, 256, 256},
        // The message box's name plate and tail; the notice box's corners, the cards' corners; the shop's sign, the menu's words, the save page's chart and list,
        // the field of the Strategy page (hdmenu3-1227).
        {0xc860ebf52b808a2full, 32, 32}, {0x3121f2b5786d2d53ull, 32, 32}, {0x053fef9bc1442967ull, 16, 16}, {0x6a15e977c2479a5cull, 32, 32},
        {0x239c2533de4ff0bdull, 32, 32}, {0x628143f91bf80c08ull, 128, 64}, {0xc8d920719b285f01ull, 128, 64}, {0xbbab0f60e67058c4ull, 256, 128},
        {0xce352f77174c9a66ull, 128, 128}, {0x367a9b745f9e2abeull, 128, 128}, {0x53e100c23fc050b7ull, 128, 256}, {0x4174f96a6fb84303ull, 128, 8},
        {0xb0ed934addc05b99ull, 32, 32}, {0x960ba27101b3b12aull, 16, 16}, {0x3cda7e27f291a472ull, 16, 16}, {0x051a0100721ea7feull, 256, 512}, {0x7cdf402c9bf88abaull, 256, 512},
        // The large pictures of the Status page, white frame and shadow in them, and the scribble behind an item's picture (hdleft-0101).
        {0x5f1364a78cf91c6bull, 256, 512}, {0x77f87392852b15a0ull, 256, 512}, {0x7d4ea762214e710full, 256, 512}, {0x3e5b66c2b58e8973ull, 256, 512},
        {0xdcbe455f20ae0b59ull, 256, 512}, {0x0a09d9d36a81515full, 256, 512}, {0x4fa63199463517c4ull, 256, 512}, {0x19c9fe4373dfe9d7ull, 256, 512},
        {0x9e8630a14ad80281ull, 64, 64},
        // The menu's: the stamps' pictures and faces, the tab.
        {0x5e61330b6602d84dull, 128, 128}, {0x41810d7fdd28e25aull, 128, 128}, {0xa8a4060edfa0b6a3ull, 128, 128}, {0x38c4f273257e3b44ull, 128, 128},
        {0x407062a069ae06f1ull, 128, 128}, {0x740e1ab0a442ad61ull, 128, 128}, {0xecec474ffb0d1e41ull, 128, 128}, {0xcf67436a9972e99dull, 128, 128},
        {0x669ec084637dafa2ull, 128, 128}, {0x204abcccda45337eull, 128, 128}, {0x14161e97a3bc1661ull, 128, 128}, {0x0c65e88d351e1d40ull, 128, 128},
        {0x39aa15c83ab322c4ull, 128, 128}, {0x8b56d685dbbcf2e9ull, 128, 128}, {0x2ec33c43536270bdull, 64, 32}, {0xe9a2bc245597ff40ull, 32, 8},
        // Those that repeat (kTitleRepeats): the sides and the middles of the notice box and the cards, the edges of the Synopsis page's book, the side of the
        // Magic Lens' card, the tab's ring.
        {0x77a18a2052a73f15ull, 32, 32}, {0x294e168e5355212eull, 32, 32}, {0xb247af4ff903ff11ull, 32, 32}, {0x50a96aeb608a9486ull, 16, 16},
        {0x319741f2a453e671ull, 16, 16}, {0xe730955c3de35d18ull, 32, 32}, {0x198c37bd61dd1defull, 32, 32}, {0x0957bf4ba68c7dc0ull, 128, 32},
        {0xc4a1a30d0122ffd4ull, 32, 64},
        {0xd93eafc0d7f8cea1ull, 32, 64}, {0x35ef1f61d2dcaf22ull, 32, 8},
    };
    static_assert(kTitleTextures[kTitlePictures - 1u].hash == 0x6b23267a84709606ull);
    // The Japanese disc's: the camp menu's words, the shop's sign (the USA disc's two are above), the pages' titles (the USA disc's are gs_hd_font.h's).
    inline constexpr WorldMapTexture kTitleJapan[] = {
        {0x283433fd60e50c5dull, 256, 512}, {0xd0112a0aac640940ull, 256, 512}, {0x056f25d3964c2510ull, 256, 128}, {0x623fa877d2645044ull, 128, 32}, {0x8e260aeabdb7e061ull, 64, 32},
        {0x7fbbd860abb539dcull, 128, 32}, {0xe15752688b34d2a7ull, 256, 32}, {0xf0a0065118622eaaull, 256, 32}, {0x0f2822fb5b9cfa1eull, 64, 32},
        {0x0b73148aa3459531ull, 256, 32}, {0x9935cc127e836473ull, 64, 32}, {0x8af5414e6fb27818ull, 128, 32}, {0xad2d7c50a709225aull, 64, 32},
        {0x75b58eeffe12a0b6ull, 64, 32}, {0xadb1c878e12d2badull, 128, 32}, {0xa6abb9c77314b69aull, 128, 32}, {0x0584e39ac8c62623ull, 128, 32},
        {0x1a17c8b3f7855b8full, 256, 32}, {0xb4354f4d6b70db08ull, 256, 32},
    };
    inline constexpr uint64_t kTitleUsa[] = {0x051a0100721ea7feull, 0x7cdf402c9bf88abaull, 0xbbab0f60e67058c4ull};
    inline const WorldMapTexture *titleJapan(uint64_t contentHash)
    {
        const auto *const found = std::find_if(std::begin(kTitleJapan), std::end(kTitleJapan), [&](const WorldMapTexture &t) { return t.hash == contentHash; });
        return found == std::end(kTitleJapan) ? nullptr : found;
    }
    // The port's own row label in the camp menu's Library (extras_label.h), the USA disc's and the Japanese one's, 128 x 32: on no disc, so the bake does not look for them.
    inline bool titleOwnLabel(uint64_t contentHash) { return contentHash == 0x9d35335dde01ad6dull || contentHash == 0xf438181f12ec95bbull; }
    inline const WorldMapTexture *titleEnd() { return portraitsOn() ? std::end(kTitleTextures) - kTitleMenu : std::begin(kTitleTextures) + kTitlePictures; }
    // The land, a picture for each part of the story and for the lower world, the same on both discs (TO7FIELD.CVM).
    inline constexpr WorldMapTexture kMapLand[] = {
        {0x941f8bca3f942ca2ull, 256, 256}, {0xb0c4a6878e4cef8dull, 256, 256}, {0xc0a5cd3f7591c5b5ull, 256, 256}, {0x91cfaae8045a1fd9ull, 256, 256}, {0xfab744ec97ea6764ull, 256, 256},
        {0x5277266f08f82cdfull, 256, 256}, {0x446b522c2d005644ull, 256, 256}, {0x8f964d405c4edfcaull, 256, 256}, {0x7c53dec4872420b9ull, 256, 256},
    };
    inline bool mapLand(uint64_t contentHash)
    {
        return std::any_of(std::begin(kMapLand), std::end(kMapLand), [&](const WorldMapTexture &t) { return t.hash == contentHash; });
    }
    // The enemies' pictures (the target's in the battle display, the one on the Magic Lens' card), the same on both discs, all 32 x 32, in order (hdlens-1227). The fight shows
    // one or two at a time and only those get a texture; their copies come from the disc ahead of time as the portraits' do.
    inline constexpr uint32_t kEnemySide = 32u;
    inline constexpr uint64_t kEnemyPictures[] = {
        0x004023b7f4d0ee6cull, 0x00468254abf8aa29ull, 0x00b04b1349e8c78cull, 0x01deb590ee0e6572ull, 0x022ed5454cfba1f5ull, 0x02616a5378243e58ull, 0x049d91c7c4077559ull,
        0x05ba2ea4bf71a21bull, 0x05f7a43ad90e6db2ull, 0x0630dc4e070202dcull, 0x06ef63be3d5690efull, 0x0711bf5c193a15e6ull, 0x0724e77cd245539cull, 0x07ab28d07eeaa3b5ull,
        0x07c837ebc25c7bd5ull, 0x098e5fc542da59a5ull, 0x0a4e702be29ab9b5ull, 0x0a5e397abfe7db15ull, 0x0a75593f9bcb414full, 0x0a76b411d1bd5caaull, 0x0b1269ab70cd8608ull,
        0x0b3e402219d69bfdull, 0x0b9b71dcfb6e55c4ull, 0x0ba154cd7c7ee28aull, 0x0be6ac395e6735daull, 0x0c4e52daf68df25eull, 0x0c7f70d71a24f6e5ull, 0x0cc45d71880db118ull,
        0x0d37ead5806cd05full, 0x0e1962e7c690f757ull, 0x0ee55b4938d6733dull, 0x0f2f96a422d70ab8ull, 0x0f753d16a3587c66ull, 0x1143d6c7cc6ac565ull, 0x116a639342d5dda1ull,
        0x12b426a1d81ed50aull, 0x1357c9d4a307b115ull, 0x14d81a0f44d4eb2eull, 0x17e0bd8b45bff72dull, 0x18b5d6567160c944ull, 0x193e755cb5bb7c34ull, 0x1a62d27c5a0a6b18ull,
        0x1a72704de33276d9ull, 0x1adbed987479eefdull, 0x1bd02048554dba0full, 0x1c30ab8b300bcd5full, 0x1d1c5a4d73855b87ull, 0x1d28b9353dde29ceull, 0x1db7be3b9c964027ull,
        0x1e7e20bd08c0e332ull, 0x1f28b5c5119be12cull, 0x1fa9773748295db6ull, 0x21b6ba5f62fc754full, 0x22165baa76ef24d8ull, 0x237dbe129883c32cull, 0x248b48607200843dull,
        0x2534388cd68d20bbull, 0x255d943b6bea24ebull, 0x25886a86718697f1ull, 0x26a97d2404646176ull, 0x27f32147480ff575ull, 0x280918de8b7a252bull, 0x28bce1b96435b491ull,
        0x2993d1b18b966a7eull, 0x2c21fee273f2cd23ull, 0x2c748771b52413f6ull, 0x2cfb31f42c0bdcfdull, 0x2dc6f6965599d187ull, 0x2df38a31cc169fa7ull, 0x2e9194d755e87907ull,
        0x2f5ef604eb81fa9aull, 0x300345ebcc65369bull, 0x31595cc10f0aa308ull, 0x315acf4b31bdfad0ull, 0x3251ea12f8e0a13dull, 0x33ee557a37202397ull, 0x342dce3242b71ca5ull,
        0x39669a19941dc35eull, 0x3aa4e1f94388b583ull, 0x3b69371d216e1564ull, 0x3c50cf89e74cc825ull, 0x3d4d1d909153d9b0ull, 0x3eedfb365523f9cbull, 0x3f851ba7023f6bc4ull,
        0x4005f5428948efd3ull, 0x401de8d5ac336c3bull, 0x407c0f6e2a5b9350ull, 0x4156eee56848fadfull, 0x41fb8abfe607486full, 0x45056f6a781d028cull, 0x455455e05a3e70abull,
        0x45d545c9a7fd32bdull, 0x462ac446eb1ebaa3ull, 0x46a3b86995950816ull, 0x46c4c56debaf7330ull, 0x4736be46da629861ull, 0x473af3805c588c17ull, 0x47a47014c1c0b8c6ull,
        0x47d21e6995e26e8bull, 0x47ff22099e728926ull, 0x48a7f3c9c2f087a7ull, 0x49fba02554dd2452ull, 0x4a55f78ffde466c8ull, 0x4a6c7712cc3475f6ull, 0x4c125dfd58d3d0e5ull,
        0x4c4e04b33d5f01abull, 0x4ca7c44088b05a4aull, 0x4cbbe2afc51e36e9ull, 0x4d8fbd81b6cb3976ull, 0x4de3919ea5a1d596ull, 0x4e0c30f04155dc21ull, 0x4ed605dadf4dbafdull,
        0x4f605688fedade2eull, 0x518ab41c4f448573ull, 0x5339e271e274bdf8ull, 0x543d7693c5bca68cull, 0x54d2f783b6ea6199ull, 0x570e5219578d6b1cull, 0x586087349977bbecull,
        0x58b2b06f1cf37a31ull, 0x58bfafee53da8a1bull, 0x5b19f16b4263e8b5ull, 0x5c1445b9d4a463c1ull, 0x5c7635e25177698cull, 0x5cbff53132066720ull, 0x5e3c6b5f8579adb7ull,
        0x5e776be94b1bf077ull, 0x5fa8da19fa4d911eull, 0x60365160342f90d7ull, 0x60454521555c459bull, 0x607f74c71931aa87ull, 0x6242cbfa1590a5e4ull, 0x62a4c170cbdddd05ull,
        0x62c6734492a8c6abull, 0x64a7496df6b6345full, 0x663560674b54107dull, 0x674c434590b0b124ull, 0x681c4df8dfd70fd7ull, 0x68b20dd461f0c8daull, 0x69510819cf20bde6ull,
        0x69b48e1ebfe5f505ull, 0x6b34b420dd9a88f3ull, 0x6ba33a65fd211e48ull, 0x6bc3704f5635c2e0ull, 0x6cae2088c9e7c28aull, 0x6d4db61256e0f1cdull, 0x6e909cd33bda358full,
        0x6f06bd78a9b801a9ull, 0x6f2e859bf381781cull, 0x6f58f63312c98949ull, 0x70d969f4db8632ccull, 0x727b279cd98dfeabull, 0x72836259b20bc6eaull, 0x729cc82b485ae8c0ull,
        0x732fc92cea9e431aull, 0x765cedb4c6e9dbeaull, 0x7682e59fb8161f64ull, 0x76d7938a4341fd45ull, 0x778697b3c9dc0d64ull, 0x783ae0db5f5e101aull, 0x7b8f65c833eaa9d9ull,
        0x7ca5156d168ad2e0ull, 0x7fa24fcc28418d19ull, 0x7fee88e2159fb017ull, 0x83696219a63e1177ull, 0x838d7603a09225e6ull, 0x848dd8b51174b7dbull, 0x84cb02bbb115a0abull,
        0x8510a0b099689c5aull, 0x8719419f2d16810full, 0x87b18f28c30dfe23ull, 0x87f86f5a9ebdd4c8ull, 0x88519b887bb4a250ull, 0x88e09ce66504ac9dull, 0x895451c45ae7e953ull,
        0x895c35afafd4183full, 0x8a9e258e3cd60fe0ull, 0x8c085917dc996214ull, 0x8fc1bcd1626cfae1ull, 0x9065978c7bb10d2eull, 0x90ddb6e268af5defull, 0x90e9020aa000c0b0ull,
        0x92664438ba42ade1ull, 0x942cc435acf3f887ull, 0x95b9c4b52db18922ull, 0x95e5dbd3579c68c5ull, 0x9db81b93f78295c5ull, 0x9fefbc0dcddff595ull, 0xa16f18c3c8bfb38dull,
        0xa17a90b80c1a6536ull, 0xa1d342dfc85f9774ull, 0xa5aceda804d5e5faull, 0xa6de854756de69fdull, 0xa8389dcc1357adfbull, 0xa853641be36c8b22ull, 0xaa49582391c47195ull,
        0xaaa183bd9b60a6f8ull, 0xab0166cd704e920eull, 0xae04958476884e2dull, 0xaf12261e0079afaeull, 0xb08bb6a2d1222a5aull, 0xb260dfce555a09a0ull, 0xb2aaff8fb120d127ull,
        0xb3c172b1608241bdull, 0xb4375a6ee46f8bd2ull, 0xb47c05863c465350ull, 0xb4bf775b6dab9947ull, 0xb54ed5521c25067full, 0xb5815cca72fb7e00ull, 0xb7d183cecae95de3ull,
        0xb83f8466e05280dbull, 0xb9055ab0c354c29bull, 0xb9ebca870c56b08dull, 0xbb183c94accf0a95ull, 0xbcffdc8ac6e6f346ull, 0xbe7c36ab4dc57646ull, 0xbeb4ce427da3df4cull,
        0xbfab2624e070bef2ull, 0xc0a6f756fc915e0cull, 0xc0ae0590b1070a0cull, 0xc142b31605d87942ull, 0xc166dd7855ed8a00ull, 0xc45af7ccdb151abaull, 0xc5af3e5053f8b088ull,
        0xc7947d2caf1d67deull, 0xc7d56a7ad532728bull, 0xc85267db5132f5a7ull, 0xcb38703080356411ull, 0xd1f94d472f9af60dull, 0xd20e428607fe809full, 0xd2cebbe06aadadf9ull,
        0xd39c0f54dfeb88c8ull, 0xd59213b77fe61776ull, 0xd5e0e9723a0933a3ull, 0xd76526587d66004eull, 0xd7e2c84342584081ull, 0xd81c844ceb47bcf0ull, 0xd846ef93bc725411ull,
        0xd8840970f664bcbfull, 0xd89576eb78e4f931ull, 0xd9b8a52d397019b2ull, 0xdb72dcfd16ba4c9cull, 0xdc6630b79c7b7636ull, 0xdce6f932aa74d44full, 0xde41bfa62d4b86edull,
        0xde4c4a9441a730edull, 0xdeeb28f57e75393eull, 0xdf823f0dd21d7675ull, 0xe04aa7253e792eafull, 0xe146b05122212fd1ull, 0xe2d416eee4ca6cb1ull, 0xe32da4a18972a748ull,
        0xe5f0bb9389e65fd1ull, 0xe7029636a984e92aull, 0xe7cd25844d3a07e8ull, 0xe8ff206317f968acull, 0xec77cac620115920ull, 0xede50fcd9a29a582ull, 0xef5bab0081e67d15ull,
        0xf0674f0fe256f05bull, 0xf08b6860baf2b3fdull, 0xf26f02c547bf0877ull, 0xf319711d3123fd66ull, 0xf3361fc32cd728b9ull, 0xf48480085f6ff280ull, 0xf53b548cac147124ull,
        0xf5d15fc85e739357ull, 0xf6108b80db4547b4ull, 0xf6937fbf6a1fb81aull, 0xf6be4b81b214bd84ull, 0xf7788599ade0a324ull, 0xf91b3e76020874aaull, 0xf9feed243da4a308ull,
        0xfa0a016755f8c4f3ull, 0xfc9bec6689dcc686ull, 0xfd1874a6fc8f7ec9ull, 0xfe7f7e382fcf7b4dull, 0xfedfdc0f3efdc22cull, 0xff3fe760afb9d2c7ull,
    };
    static_assert(std::is_sorted(std::begin(kEnemyPictures), std::end(kEnemyPictures)));
    inline bool enemyPicture(uint64_t contentHash) { return std::binary_search(std::begin(kEnemyPictures), std::end(kEnemyPictures), contentHash); }
    // Where the disc has them: "CVM/FILE" (forEachDiscTexture), the logo first.
    inline constexpr const char *kTitleFiles[] = {"TO7ROOT.CVM/S_TOA_LOGO.TM2", "TO7MAP.CVM/TITLE.PKB", "TO7BTL.CVM/BTL_FACE00.SLZ", "TO7BTL.CVM/BTL_FACE01.SLZ", "TO7BTL.CVM/BTL_FACE02.SLZ",
                                                 "TO7BTL.CVM/BTL_ENM.BIN", "TO7ROOT.CVM/_S_MENU.TM2", "TO7ROOT.CVM/_I_ICO.DAT", "TO7ROOT.CVM/_S_STATUS_C01.TXD", "TO7ROOT.CVM/_S_STATUS_C02.TXD",
                                                 "TO7ROOT.CVM/_S_STATUS_C03.TXD", "TO7ROOT.CVM/_S_STATUS_C04.TXD", "TO7ROOT.CVM/_S_STATUS_C05.TXD", "TO7ROOT.CVM/_S_STATUS_C06.TXD",
                                                 "TO7ROOT.CVM/_S_STATUS_C07.TXD", "TO7ROOT.CVM/_S_STATUS_C08.TXD"};

    // The same sheet with the palette of the cards' paper: grain, so made as the library is. The ground of their pictures (another palette) stays the game's: it came out in blocks.
    inline bool menuPaper(uint64_t contentHash) { return contentHash == 0x17ebe0bc0c002b4full; }

    inline bool titleLogo(uint64_t contentHash)
    {
        return std::any_of(std::begin(kTitleTextures), std::begin(kTitleTextures) + kTitleLogos, [&](const WorldMapTexture &t) { return t.hash == contentHash; });
    }
    inline bool titlePortrait(uint64_t contentHash)
    {
        return enemyPicture(contentHash) || itemArt(contentHash) || placeArt(contentHash) || titleJapan(contentHash) || titleOwnLabel(contentHash) || std::any_of(std::begin(kTitleTextures) + kTitlePictures, std::end(kTitleTextures), [&](const WorldMapTexture &t) { return t.hash == contentHash; });
    }
    // The sheet with the camp menu's large words, the USA disc's and the Japanese one's; shopRibbon: where the ribbon behind a shop's name starts on a sheet (the
    // same sheets in the shop's colours, and the shops' sign), 0xffffffff on any other.
    inline bool menuWords(uint64_t contentHash) { return contentHash == 0x7cdf402c9bf88abaull || contentHash == 0x283433fd60e50c5dull; }
    inline uint32_t shopRibbon(uint64_t contentHash)
    {
        return contentHash == 0x051a0100721ea7feull || contentHash == 0xd0112a0aac640940ull ? 288u : contentHash == 0xbbab0f60e67058c4ull || contentHash == 0x056f25d3964c2510ull ? 0u : 0xffffffffu;
    }
    // The Status page's eight: the only ones of their size and bit depth.
    inline bool titleStatus(uint64_t contentHash)
    {
        return !menuWords(contentHash) && shopRibbon(contentHash) == 0xffffffffu && std::any_of(std::begin(kTitleTextures), std::end(kTitleTextures), [&](const WorldMapTexture &t) { return t.hash == contentHash && t.width == 256u && t.height == 512u; });
    }
    inline bool titleLibrary(uint64_t contentHash) { return !titleLogo(contentHash) && !titlePortrait(contentHash) && !mapLand(contentHash); } // of a titleTexture
    inline bool titleTexture(uint64_t contentHash, uint32_t width, uint32_t height)
    {
        return std::any_of(std::begin(kTitleTextures), portraitsOn() ? std::end(kTitleTextures) : titleEnd(), [&](const WorldMapTexture &t) { return t.hash == contentHash && t.width == width && t.height == height; }) ||
               (portraitsOn() && titleJapan(contentHash) && titleJapan(contentHash)->width == width && titleJapan(contentHash)->height == height) ||
               (width == 128u && height == 32u && portraitsOn() && titleOwnLabel(contentHash)) ||
               (width == kEnemySide && height == kEnemySide && portraitsOn() && enemyPicture(contentHash)) ||
               (width == kItemSide && height == kItemSide && portraitsOn() && itemArt(contentHash)) ||
               (portraitsOn() && placeArt(contentHash, width, height)) ||
               (width == 256u && height == 256u && ((mapCornerOn() && mapLand(contentHash)) || (portraitsOn() && menuPaper(contentHash))));
    }
    inline bool titleSize(uint32_t width, uint32_t height) { return (width == 512u && height == 512u) || (width == 128u && height == 256u) || (width <= 128u && width >= 64u && height == 64u); }

    // A photo before its palette: 104 x 80 texels of 128 x 128, the rest one colour. texel(x, y): the index.
    template <class Texel>
    bool titlePhoto(uint32_t width, uint32_t height, const Texel &texel)
    {
        const auto rest = [&](uint32_t x, uint32_t y) { return texel(x, y) == texel(127u, 127u); };
        if (width == 256u && height == 512u) // the Status page's: 256 x 320
        {
            const auto below = [&](uint32_t x, uint32_t y) { return texel(x, y) == texel(255u, 511u); };
            return below(20u, 330u) && below(128u, 400u) && below(230u, 340u) && below(10u, 500u) && !(below(128u, 2u) && below(60u, 100u) && below(128u, 160u) && below(200u, 300u));
        }
        return width == 128u && height == 128u && rest(110u, 20u) && rest(120u, 60u) && rest(40u, 100u) && rest(100u, 120u) && !(rest(50u, 1u) && rest(1u, 40u) && rest(50u, 40u));
    }

    // The menu's before their palette: towns are full of 4-bit textures of these sizes, so four texels are asked first. texel(x, y): the index.
    template <class Texel>
    bool titleMenu(uint32_t width, uint32_t height, const Texel &texel)
    {
        if (width == 256u && height == 256u)
            return (texel(30u, 30u) == 14u && texel(40u, 70u) == 10u && texel(150u, 10u) == 5u && texel(20u, 108u) == 10u && texel(152u, 140u) == 2u) ||
                   (texel(48u, 20u) == 7u && texel(110u, 150u) == 9u && texel(170u, 170u) == 0u && texel(20u, 220u) == 10u && texel(200u, 240u) == 0u);
        const auto one = [&](std::initializer_list<uint32_t> known) {
            const uint32_t four = static_cast<uint32_t>(texel(width / 4u, height / 2u)) | static_cast<uint32_t>(texel(width / 2u, height / 4u)) << 4u |
                                  static_cast<uint32_t>(texel(3u * width / 4u, height / 2u)) << 8u | static_cast<uint32_t>(texel(width / 2u + 3u, height - 2u)) << 12u;
            return std::find(known.begin(), known.end(), four) != known.end();
        };
        switch (width << 16u | height)
        {
        case 16u << 16u | 16u:
            return one({0x4848u, 0x66f8u, 0x77d7u, 0xf887u, 0xff44u});
        case 32u << 16u | 8u:
            return one({0x6760u, 0x6772u});
        case 32u << 16u | 32u:
            return one({0x0eebu, 0x55ffu, 0x64f5u, 0x9f9bu, 0xb8dbu, 0xb8dfu, 0xcc79u, 0xddadu, 0xdefcu, 0xffffu});
        case 32u << 16u | 64u:
            return one({0x080au, 0xbebbu});
        case 64u << 16u | 32u:
            return one({0x0001u, 0x000eu, 0x0010u, 0x0071u, 0x0101u, 0x6083u});
        case 64u << 16u | 64u:
            return one({0x0883u, 0x81bdu, 0xd039u});
        case 128u << 16u | 8u:
            return one({0x8f8fu});
        case 128u << 16u | 32u:
            return one({0x0005u, 0x000fu, 0x0020u, 0x00f0u, 0x0100u, 0x0101u, 0x1111u, 0x626cu, 0x7ddbu, 0xea0bu});
        case 128u << 16u | 64u:
            return one({0x0050u});
        case 128u << 16u | 128u:
            return one({0x0099u, 0x1605u});
        case 128u << 16u | 256u:
            return one({0x07c9u});
        case 256u << 16u | 32u:
            return one({0x0000u, 0x0060u, 0x008fu}) && texel(0u, 0u) == texel(255u, 31u);
        case 256u << 16u | 128u:
            return one({0x0027u});
        case 256u << 16u | 512u:
            return one({0x0090u, 0x0187u});
        default:
            return false;
        }
    }

    // What was made of the network's picture: a change of it takes a new number, so that no old copy is found.
    constexpr uint64_t kTitleLogoRecipe = 0x54u, kTitleLibraryRecipe = 0x55u, kTitlePortraitRecipe = 0x56u, kMapLandRecipe = 0x57u, kMenuWordsRecipe = 0x59u;
    // How a copy is made and kept: a portrait never repeats, whatever its draw says; the menu's sides and middles do.
    inline bool titleRepeats(uint64_t contentHash)
    {
        return std::any_of(std::end(kTitleTextures) - kTitleRepeats, std::end(kTitleTextures), [&](const WorldMapTexture &t) { return t.hash == contentHash; });
    }
    inline uint8_t titleWrap(uint64_t contentHash, uint8_t wrap) { return titlePortrait(contentHash) && !titleRepeats(contentHash) ? uint8_t{0} : wrap; }
    inline uint64_t titleKey(uint64_t contentHash, uint8_t wrap)
    {
        const uint64_t recipe = menuWords(contentHash) || shopRibbon(contentHash) != 0xffffffffu ? kMenuWordsRecipe : titleLogo(contentHash) ? kTitleLogoRecipe : titlePortrait(contentHash) ? kTitlePortraitRecipe : mapLand(contentHash) ? kMapLandRecipe : kTitleLibraryRecipe;
        return contentHash ^ (0x9E3779B97F4A7C15ull * (recipe * 4u + (titleWrap(contentHash, wrap) & 3u) + 1u));
    }
}
