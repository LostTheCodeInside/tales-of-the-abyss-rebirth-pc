// The Japanese release (SLPS-25586, VER 1.05): the JP value of every USA guest address, text and recompiled
// function the host code names (region.h). Written by jp-disc-1213 region_gen.py from the USA->JP function map
// (byte-pattern match with relocations masked, call votes, data address pairs) and reviewed hand entries;
// a USA value without an entry stops the build (TOA_A / TOA_S throw in a constant evaluation).
#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>
#undef TOA_REGION_NAME
#undef TOA_A
#undef TOA_S
#undef TOA_SW
#undef TOA_SDK_INC
#undef TOA_EE_NATIVE_GEN_DECL
#undef TOA_EE_NATIVE_GEN
#undef TOA_REGION_DEFAULTS
#undef TOA_CHEATS_INC
#undef TOA_CHEATS_CRC_GUARD
#undef TOA_CHEATS_ENV_GUARD
#undef TOA_CHEATS_ENV_SET
#undef TOA_CHEATS_ENV_RELOAD
#undef TOA_CHEATS_JP_KEYS
#undef TOA_CHEATS_JP_KEY_OK
#define TOA_REGION_NAME "Japan"
#define TOA_A(x) (::toa_region_jp::address(x))
#define TOA_S(s) (::toa_region_jp::text(s))
#define TOA_SW(s) (::toa_region_jp::textw(s))
#define TOA_SDK_INC "sdk_functions_jp.inc"
#define TOA_EE_NATIVE_GEN_DECL "../generated-jp/ee_native/ee_native_gen_decl.inc"
#define TOA_EE_NATIVE_GEN "../generated-jp/ee_native/ee_native_gen.inc"
// cheats-jp: the JP built-in list, and the CRC guard of the player's .pnach files (src/cheats_crc_jp.cpp): a file
// is used only when it names the Japanese disc's CRC AA5EC3A3 (file name, gametitle [CRC] or crc= line).
#define TOA_CHEATS_INC "cheats_builtin_jp.inc"
bool toaCheatsCrcOk(const std::filesystem::path &path, std::string &why);
void toaCheatsEnvSet(const std::vector<std::string> &files);
std::vector<std::string> toaCheatsReload(const std::vector<std::string> &files);
#define TOA_CHEATS_CRC_GUARD(p, w) if (!toaCheatsCrcOk((p), (w))) return std::nullopt;
#define TOA_CHEATS_ENV_GUARD(p) if (std::string why_; !toaCheatsCrcOk(std::filesystem::path(p), why_)) { std::fprintf(stderr, "[cheats] refused %s: %s\n", (p).c_str(), why_.c_str()); continue; }
#define TOA_CHEATS_ENV_SET(f) toaCheatsEnvSet(f);
#define TOA_CHEATS_ENV_RELOAD(f) toaCheatsReload(f)
#define TOA_CHEATS_JP_KEYS {"Cheats", "BuiltinJP", ""}, {"Cheats", "FilesJP", ""},
#define TOA_CHEATS_JP_KEY_OK(k) || (k) == "BuiltinJP" || (k) == "FilesJP"
// Defaults of the JP program (main.cpp applySettings, before the toa.ini keys are read): a feature not yet proven
// on the JP release ignores its toa.ini key and stays off; the environment (a test run) still sets it.
// World map music fix (TOA_WM_MUSIC_FIX): addresses mapped, the story stretch / script variables read on USA only.
#define TOA_REGION_DEFAULTS \
    if (!environment("TOA_WM_MUSIC_FIX")) /* world map music fix: story stretch read on USA only */ \
        setEnvironment("TOA_WM_MUSIC_FIX", "0");

namespace toa_region_jp
{
    struct AddressPair
    {
        uint32_t usa, jp;
    };
    inline constexpr AddressPair kAddresses[] = {
        {0x005D780Cu, 0x005D99D4u}, // autosave / Continue
        {0x005D7A30u, 0x005D9BF8u}, // widescreen: the texture raster (RenderStateSet 0x1A6518 / JP 0x1B4838)
        {0x00615300u, 0x0064C1C0u}, // autosave / Continue
        {0x00615660u, 0x0064C530u}, // autosave / Continue
        {0x005D68ACu, 0x005D7780u}, // autosave / Continue
        {0x005D8010u, 0x005D9918u}, // autosave / Continue
        {0x005F4FBCu, 0x005F78BCu}, // autosave / Continue
        {0x005E60DCu, 0x005E89ECu}, // autosave / Continue
        {0x00350ED0u, 0x002D3460u}, // autosave / Continue
        {0x00350B80u, 0x002D3100u}, // autosave / Continue
        {0x00383F60u, 0x00306184u}, // autosave / Continue
        {0x00383F74u, 0x00306198u}, // autosave / Continue
        {0x00383FB0u, 0x003061D4u}, // autosave / Continue
        {0x00646D90u, 0x00628210u}, // autosave / Continue
        {0x005D3820u, 0x005D50D0u}, // autosave / Continue
        {0x00647614u, 0x00628A94u}, // autosave / Continue
        {0x00646E30u, 0x006282B0u}, // autosave / Continue
        {0x006475ACu, 0x00628A2Cu}, // autosave / Continue
        {0x00646F84u, 0x00628404u}, // autosave / Continue
        {0x00647030u, 0x006284B0u}, // autosave / Continue
        {0x006470D0u, 0x00628550u}, // autosave / Continue
        {0x00363EF0u, 0x002E6580u}, // autosave / Continue
        {0x006179A0u, 0x005F8DF0u}, // autosave / Continue
        {0x005E8C58u, 0x005EB568u}, // autosave / Continue
        {0x00199550u, 0x001A7870u}, // autosave / Continue
        {0x001992A8u, 0x001A75C8u}, // autosave / Continue
        {0x00199650u, 0x001A7970u}, // autosave / Continue
        {0x00198470u, 0x001A6790u}, // autosave / Continue
        {0x00198580u, 0x001A68A0u}, // autosave / Continue
        {0x00198510u, 0x001A6830u}, // autosave / Continue
        {0x0064A2C4u, 0x0062BB14u}, // autosave / Continue
        {0x002B12B0u, 0x0034C0D0u}, // autosave / Continue
        {0x002B1240u, 0x0034C060u}, // autosave / Continue
        {0x00328010u, 0x003C6F00u}, // autosave / Continue
        {0x00005AC0u, 0x000059F8u}, // gp offset of the bound texture raster
        // Battle subtitles
        {0x0011A450u, 0x00128770u},
        {0x002A1560u, 0x002AF710u},
        {0x002A16E0u, 0x002AF890u},
        {0x002A2F40u, 0x002B1100u},
        {0x002A3420u, 0x002B15E0u},
        {0x002A4610u, 0x002B27D0u},
        {0x002A4680u, 0x002B2840u},
        {0x002A4720u, 0x002B28E0u},
        {0x002A53F0u, 0x002B35B0u},
        {0x002A62A0u, 0x002B4460u},
        {0x002A6500u, 0x002B46C0u},
        {0x002A6560u, 0x002B4720u},
        {0x002ABCA0u, 0x003468E0u},
        {0x002D96B0u, 0x00374460u},
        {0x003687D0u, 0x002EAE60u},
        {0x005D86E0u, 0x005DA840u},
        {0x005E8C48u, 0x005EB558u},
        {0x00615148u, 0x0064C008u},
        {0x0067B500u, 0x0067DBB0u},
        {0x0067B5A0u, 0x0067DC50u},
        {0x0067D310u, 0x0067FB90u},
        {0x0067D360u, 0x0067FBE0u},
        {0x006AC8A8u, 0x006AEF58u},
        {0x00100008u, 0x00100008u}, // crt0 entry, same
        {0x00111E10u, 0x00111E10u}, // sceCdRead, SDK at the same address (find_sdk on SLPS_255.86)
        {0x00117AB0u, 0x00125E90u}, // fuzzy84 src/skip_intro.cpp
        {0x00118530u, 0x00126870u}, // reloc src/se_bank_guard.cpp
        {0x0011A270u, 0x00128590u}, // manual src/cutscene_skip.cpp (Game_Frame, map/main.csv)
        {0x0011A288u, 0x001285A8u}, // reloc src/field60.cpp
        {0x0011A2ACu, 0x001285CCu}, // reloc src/cutscene_skip.cpp
        {0x0011A2B8u, 0x001285D8u}, // reloc src/cutscene_skip.cpp
        {0x0011DA70u, 0x0012BD90u}, // reloc src/cutscene_skip.cpp
        {0x0011FE80u, 0x0012E1A0u}, // reloc tools/gen_local.py
        {0x00189B78u, 0x00197E98u}, // same tools/gen_local.py
        {0x00189C40u, 0x00197F60u}, // reloc tools/gen_local.py
        {0x0018A918u, 0x00198C38u}, // same tools/gen_local.py
        {0x0018B440u, 0x00199760u}, // reloc tools/gen_local.py
        {0x0018BAF0u, 0x00199E10u}, // same tools/gen_local.py
        {0x00167428u, 0x00175748u}, // window sky: atomic render callback
        {0x00209F70u, 0x00218290u}, // return from the field's sorted draw
        {0x0018F768u, 0x0019DA88u}, // reloc tools/gen_local.py
        {0x0018F830u, 0x0019DB50u}, // same tools/gen_local.py
        {0x0018F930u, 0x0019DC50u}, // order src/widescreen.h
        {0x0018F958u, 0x0019DC78u}, // order src/widescreen.h
        {0x0018FD90u, 0x0019E0B0u}, // same src/widescreen.h
        {0x00193658u, 0x001A1978u}, // reloc src/widescreen.h
        {0x00193D70u, 0x001A2090u}, // reloc src/widescreen.h
        {0x001941F8u, 0x001A2518u}, // order src/widescreen.h
        {0x00194218u, 0x001A2538u}, // order src/widescreen.h
        {0x00194270u, 0x001A2590u}, // reloc src/widescreen.h
        {0x00194358u, 0x001A2678u}, // reloc src/widescreen.h
        {0x001961B0u, 0x001A44D0u}, // reloc tools/gen_local.py
        {0x0019A8A8u, 0x001A8BC8u}, // reloc tools/gen_local.py
        {0x0019AAC0u, 0x001A8DE0u}, // reloc tools/gen_local.py
        {0x001A4430u, 0x001B2750u}, // reloc src/field60.cpp
        {0x001A4508u, 0x001B2828u}, // idle kick loop pc (in-func reloc)
        {0x001B1E28u, 0x001C0148u}, // same src/widescreen.h
        {0x001BACF0u, 0x001C9010u}, // reloc src/widescreen.h
        {0x001BAE58u, 0x001C9178u}, // reloc src/widescreen.h
        {0x001BB008u, 0x001C9328u}, // reloc src/widescreen.h
        {0x001BB398u, 0x001C96B8u}, // reloc src/widescreen.h
        {0x001BB730u, 0x001C9A50u}, // reloc src/widescreen.h
        {0x001BB9B8u, 0x001C9CD8u}, // reloc src/widescreen.h
        {0x001BBC68u, 0x001C9F88u}, // reloc src/widescreen.h
        {0x001BBEF0u, 0x001CA210u}, // reloc src/widescreen.h
        {0x001BC2A0u, 0x001CA5C0u}, // reloc src/widescreen.h
        {0x001BC650u, 0x001CA970u}, // reloc src/widescreen.h
        {0x001BC910u, 0x001CAC30u}, // reloc src/widescreen.h
        {0x001BCBE0u, 0x001CAF00u}, // reloc src/widescreen.h
        {0x001A78FCu, 0x001B5C1Cu}, // map src/wide_rooms.h (return address in sub_001A75B8, same code)
        {0x001BCE98u, 0x001CB1B8u}, // map src/wide_rooms.h (camera constants, same code)
        {0x001DACD0u, 0x001E8FF0u}, // reloc tools/gen_local.py
        {0x001E0668u, 0x001EE988u}, // reloc src/fast_load.cpp
        {0x001E0958u, 0x001EEC78u}, // order src/fast_load.cpp
        {0x001E2170u, 0x001F0490u}, // reloc src/cri_audio/cri_audio.cpp
        {0x001E21A8u, 0x001F04C8u}, // order src/cri_audio/cri_audio.cpp
        {0x001E21C0u, 0x001F04E0u}, // order src/cri_audio/cri_audio.cpp
        {0x001E21D8u, 0x001F04F8u}, // order src/cri_audio/cri_audio.cpp
        {0x001E21F0u, 0x001F0510u}, // order src/cri_audio/cri_audio.cpp
        {0x001E2208u, 0x001F0528u}, // order src/cri_audio/cri_audio.cpp
        {0x001E2220u, 0x001F0540u}, // order src/cri_audio/cri_audio.cpp
        {0x001E2238u, 0x001F0558u}, // gap src/cri_audio/cri_audio.cpp
        {0x001E2250u, 0x001F0570u}, // gap src/cri_audio/cri_audio.cpp
        {0x001E2268u, 0x001F0588u}, // gap src/cri_audio/cri_audio.cpp
        {0x001E2280u, 0x001F05A0u}, // calls src/cri_audio/cri_audio.cpp
        {0x001E2298u, 0x001F05B8u}, // calls src/cri_audio/cri_audio.cpp
        {0x001E22B8u, 0x001F05D8u}, // calls src/cri_audio/cri_audio.cpp
        {0x001E22D0u, 0x001F05F0u}, // reloc src/cri_audio/cri_audio.cpp
        {0x001E2308u, 0x001F0628u}, // gap src/cri_audio/cri_audio.cpp
        {0x001E2320u, 0x001F0640u}, // gap src/cri_audio/cri_audio.cpp
        {0x001E2338u, 0x001F0658u}, // calls src/cri_audio/cri_audio.cpp
        {0x001E2350u, 0x001F0670u}, // calls src/cri_audio/cri_audio.cpp
        {0x001E2368u, 0x001F0688u}, // calls src/cri_audio/cri_audio.cpp
        {0x001E2380u, 0x001F06A0u}, // calls src/cri_audio/cri_audio.cpp
        {0x001E2398u, 0x001F06B8u}, // reloc src/cri_audio/cri_audio.cpp
        {0x001E23B0u, 0x001F06D0u}, // reloc src/cri_audio/cri_audio.cpp
        {0x001E23E8u, 0x001F0708u}, // calls src/cri_audio/cri_audio.cpp
        {0x001E2400u, 0x001F0720u}, // gap src/cri_audio/cri_audio.cpp
        {0x001E2418u, 0x001F0738u}, // calls src/cri_audio/cri_audio.cpp
        {0x001E2430u, 0x001F0750u}, // calls src/cri_audio/cri_audio.cpp
        {0x001E2448u, 0x001F0768u}, // gap src/cri_audio/cri_audio.cpp
        {0x001E2460u, 0x001F0780u}, // calls src/cri_audio/cri_audio.cpp
        {0x001E2478u, 0x001F0798u}, // calls src/cri_audio/cri_audio.cpp
        {0x001E2490u, 0x001F07B0u}, // calls src/cri_audio/cri_audio.cpp
        {0x001E24A8u, 0x001F07C8u}, // gap src/cri_audio/cri_audio.cpp
        {0x001E24C0u, 0x001F07E0u}, // gap src/cri_audio/cri_audio.cpp
        {0x001E24D8u, 0x001F07F8u}, // gap src/cri_audio/cri_audio.cpp
        {0x001E24F0u, 0x001F0810u}, // gap src/cri_audio/cri_audio.cpp
        {0x001E2508u, 0x001F0828u}, // gap src/cri_audio/cri_audio.cpp
        {0x001E2520u, 0x001F0840u}, // order src/cri_audio/cri_audio.cpp
        {0x001E2548u, 0x001F0868u}, // gap src/cri_audio/cri_audio.cpp
        {0x001E2560u, 0x001F0880u}, // gap src/cri_audio/cri_audio.cpp
        {0x001E9C08u, 0x001F7F28u}, // order src/cri_audio/rna_native.cpp
        {0x001E9DF8u, 0x001F8118u}, // order src/cri_audio/rna_native.cpp
        {0x001E9F28u, 0x001F8248u}, // order src/cri_audio/rna_native.cpp
        {0x001EAB78u, 0x001F8E98u}, // order src/cri_audio/rna_native.cpp
        {0x001EB928u, 0x001F9C48u}, // reloc src/cri_audio/rna_native.cpp
        {0x001F9878u, 0x00207B98u}, // reloc src/cri_audio/cri_audio.cpp
        {0x001F9BE8u, 0x00207F08u}, // reloc src/cri_audio/cri_audio.cpp
        {0x001FA7C0u, 0x00208AE0u}, // order src/cri_audio/cri_audio.cpp
        {0x00200648u, 0x0020E968u}, // same src/cri_audio/cri_audio.cpp
        {0x002006A8u, 0x0020E9C8u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00200A18u, 0x0020ED38u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00200CE8u, 0x0020F008u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00200E80u, 0x0020F1A0u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00200EF0u, 0x0020F210u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00200F58u, 0x0020F278u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00200FA8u, 0x0020F2C8u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00200FF8u, 0x0020F318u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00201000u, 0x0020F320u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00201090u, 0x0020F3B0u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00201118u, 0x0020F438u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00201140u, 0x0020F460u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00201200u, 0x0020F520u}, // reloc src/cri_audio/cri_audio.cpp
        {0x002015A0u, 0x0020F8C0u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00201688u, 0x0020F9A8u}, // reloc src/cri_audio/cri_audio.cpp
        {0x002016D0u, 0x0020F9F0u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00201730u, 0x0020FA50u}, // reloc src/cri_audio/cri_audio.cpp
        {0x002017C8u, 0x0020FAE8u}, // reloc src/cri_audio/cri_audio.cpp
        {0x002017F8u, 0x0020FB18u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00201828u, 0x0020FB48u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00201920u, 0x0020FC40u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00201958u, 0x0020FC78u}, // reloc src/cri_audio/cri_audio.cpp
        {0x002019C0u, 0x0020FCE0u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00201BE0u, 0x0020FF00u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00201C88u, 0x0020FFA8u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00201CD0u, 0x0020FFF0u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00201D00u, 0x00210020u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00201D78u, 0x00210098u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00201DB8u, 0x002100D8u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00201E08u, 0x00210128u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00201E38u, 0x00210158u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00201ED0u, 0x002101F0u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00201F00u, 0x00210220u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00201F30u, 0x00210250u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00201F68u, 0x00210288u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00201F98u, 0x002102B8u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00202058u, 0x00210378u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00203128u, 0x00211448u}, // order src/cri_audio/rna_native.cpp
        {0x00204CC0u, 0x00212FE0u}, // reloc src/cri_audio/cri_audio.cpp
        {0x00209760u, 0x00217A80u}, // reloc src/field60.cpp
        {0x0020A6A0u, 0x002189C0u}, // reloc src/field60.cpp
        {0x00214A90u, 0x00222DE0u}, // reloc src/field60.cpp
        {0x002113E0u, 0x0021F730u}, // reloc src/field60.cpp (camera follow)
        {0x00215910u, 0x00223C60u}, // reloc src/cutscene_skip.cpp
        {0x00215A30u, 0x00223D80u}, // reloc src/cutscene_skip.cpp
        {0x00216A80u, 0x00224DD0u}, // reloc src/autosave_card.cpp
        {0x00217380u, 0x002256D0u}, // reloc src/fast_load.cpp
        {0x0021C320u, 0x0022A670u}, // reloc src/field60.cpp
        {0x0022D2E0u, 0x0023B5F0u}, // reloc tools/gen_local.py
        {0x002301B0u, 0x0023E4C0u}, // Grade add src/mult_cheats.cpp
        {0x00233048u, 0x00241358u}, // same tools/gen_local.py
        {0x00260AC0u, 0x0026EB60u}, // manual src/cutscene_skip.cpp (native 0x40F, map/main.csv)
        {0x00269D94u, 0x00277E30u}, // reloc src/autosave_card.cpp
        {0x0026DBA0u, 0x0027BDF0u}, // reloc src/field60.cpp
        {0x0026DBC0u, 0x0027BE10u}, // reloc src/field60.cpp
        {0x0026DBE0u, 0x0027BE30u}, // reloc src/field60.cpp
        {0x0026DC20u, 0x0027BE70u}, // reloc src/field60.cpp
        {0x00281D28u, 0x0028FF18u}, // same src/ee_native.cpp
        {0x00281D30u, 0x0028FF20u}, // same src/ee_native.cpp
        {0x00281D40u, 0x0028FF30u}, // same src/ee_native.cpp
        {0x00281D4Cu, 0x0028FF3Cu}, // same src/ee_native.cpp
        {0x00281D70u, 0x0028FF60u}, // same src/ee_native.cpp
        {0x00281D7Cu, 0x0028FF6Cu}, // same src/ee_native.cpp
        {0x00281D84u, 0x0028FF74u}, // same src/ee_native.cpp
        {0x00281D98u, 0x0028FF88u}, // same src/ee_native.cpp
        {0x00281DACu, 0x0028FF9Cu}, // same src/ee_native.cpp
        {0x00281DB4u, 0x0028FFA4u}, // same src/ee_native.cpp
        {0x00281DD0u, 0x0028FFC0u}, // same src/ee_native.cpp
        {0x00281EE0u, 0x002900D0u}, // same src/ee_native.cpp
        {0x00281EE4u, 0x002900D4u}, // same src/ee_native.cpp
        {0x00281EF0u, 0x002900E0u}, // same src/ee_native.cpp
        {0x00281F10u, 0x00290100u}, // same src/ee_native.cpp
        {0x00281F1Cu, 0x0029010Cu}, // same src/ee_native.cpp
        {0x00281F30u, 0x00290120u}, // same src/ee_native.cpp
        {0x00281F38u, 0x00290128u}, // same src/ee_native.cpp
        {0x00281F40u, 0x00290130u}, // same src/ee_native.cpp
        {0x00281F54u, 0x00290144u}, // same src/ee_native.cpp
        {0x00281F7Cu, 0x0029016Cu}, // same src/ee_native.cpp
        {0x00281F98u, 0x00290188u}, // same src/ee_native.cpp
        {0x00289C40u, 0x00297E30u}, // arte use src/mult_cheats.cpp
        {0x0028B570u, 0x00299760u}, // src/extra_artes.cpp
        {0x0028DBB0u, 0x0029BDA0u}, // same src/field60.cpp
        {0x0028DDB0u, 0x0029BFA0u}, // reloc src/field60.cpp
        {0x0028E3E0u, 0x0029C5D0u}, // reloc src/npc_unstick.cpp
        {0x0028EC00u, 0x0029CDF0u}, // reloc src/field60.cpp
        {0x0028FED0u, 0x0029E0C0u}, // same src/field60.cpp
        {0x00291F10u, 0x002A0100u}, // reloc tools/gen_local.py
        {0x00291F80u, 0x002A0170u}, // reloc src/ee_native.cpp
        {0x00291FB0u, 0x002A01A0u}, // reloc src/ee_native.cpp
        {0x00291FB8u, 0x002A01A8u}, // reloc src/ee_native.cpp
        {0x002920A4u, 0x002A0294u}, // reloc src/ee_native.cpp
        {0x002920E4u, 0x002A02D4u}, // reloc src/ee_native.cpp
        {0x002920FCu, 0x002A02ECu}, // reloc src/ee_native.cpp
        {0x00292110u, 0x002A0300u}, // reloc src/ee_native.cpp
        {0x00292118u, 0x002A0308u}, // reloc src/ee_native.cpp
        {0x0029213Cu, 0x002A032Cu}, // reloc src/ee_native.cpp
        {0x00292150u, 0x002A0340u}, // same src/ee_native.cpp
        {0x002921ACu, 0x002A039Cu}, // same src/ee_native.cpp
        {0x00292208u, 0x002A03F8u}, // same src/ee_native.cpp
        {0x00292220u, 0x002A0410u}, // same src/ee_native.cpp
        {0x00292228u, 0x002A0418u}, // same src/ee_native.cpp
        {0x002929C0u, 0x002A0BB0u}, // same tools/gen_local.py
        {0x002930C0u, 0x002A12B0u}, // reloc tools/gen_local.py
        {0x00293630u, 0x002A1820u}, // title menu and Grade Shop
        {0x00293820u, 0x002A1A10u}, // title menu and Grade Shop
        {0x00294390u, 0x002A2580u}, // title menu and Grade Shop
        {0x002A25D8u, 0x002B0788u}, // reloc src/widescreen.h
        {0x002A25E8u, 0x002B0798u}, // reloc src/widescreen.h
        {0x002A25F8u, 0x002B07A8u}, // reloc src/widescreen.h
        {0x002A505Cu, 0x002B321Cu}, // reloc src/widescreen.h
        {0x002ADBC0u, 0x00348800u}, // reloc src/fmv/sofdec.cpp
        {0x002B0450u, 0x002C4140u}, // title menu and Grade Shop
        {0x002B1380u, 0x0034C1A0u}, // title menu and Grade Shop
        {0x002B13D0u, 0x0034C1F0u}, // title menu and Grade Shop
        {0x002B1CA0u, 0x0034CAC0u}, // title menu and Grade Shop
        {0x002B2A10u, 0x0034D7C0u}, // title menu and Grade Shop
        {0x002B3424u, 0x0034E1E4u}, // title menu and Grade Shop
        {0x002B49A8u, 0x0034F768u}, // reloc src/widescreen.h
        {0x002B5F40u, 0x00350D00u}, // reloc src/widescreen.h
        {0x002BB140u, 0x00355F00u}, // symbol contact src/mult_cheats.cpp
        {0x002BD660u, 0x00358420u}, // reloc src/field60.cpp
        {0x002C26F0u, 0x0035D4B0u}, // reloc src/field60.cpp
        {0x002C2970u, 0x0035D730u}, // reloc src/field60.cpp
        {0x002C8240u, 0x00363000u}, // reloc src/fast_load.cpp
        {0x002D07A0u, 0x0036B560u}, // reloc src/se_bank_ready.cpp
        {0x002E0470u, 0x0037B220u}, // card rescan
        {0x002E06D0u, 0x0037B480u}, // card close
        {0x002E07F0u, 0x0037B5A0u}, // card open
        {0x002E0860u, 0x0037B610u}, // reloc src/fast_load.cpp
        {0x002E08DCu, 0x0037B68Cu}, // last nop after the card tick
        {0x002E2850u, 0x0037D5C0u}, // save block builder
        {0x00316C30u, 0x003B3C70u}, // reloc src/field60.cpp
        {0x00316DE0u, 0x003B3E20u}, // reloc src/field60.cpp
        {0x0032AFE0u, 0x00117F90u}, // reloc src/ee_native.cpp
        {0x0032AFF0u, 0x00117FA0u}, // reloc src/ee_native.cpp
        {0x0032B00Cu, 0x00117FBCu}, // reloc src/ee_native.cpp
        {0x0032B040u, 0x00117FF0u}, // reloc src/ee_native.cpp
        {0x0032B0B4u, 0x00118064u}, // reloc src/ee_native.cpp
        {0x0032B0B8u, 0x00118068u}, // reloc src/ee_native.cpp
        {0x0032B0D0u, 0x00118080u}, // reloc src/ee_native.cpp
        {0x0032B0E8u, 0x00118098u}, // reloc src/ee_native.cpp
        {0x0032B134u, 0x001180E4u}, // reloc src/ee_native.cpp
        {0x0032B140u, 0x001180F0u}, // reloc src/ee_native.cpp
        {0x0032B150u, 0x00118100u}, // reloc src/ee_native.cpp
        {0x0032B15Cu, 0x0011810Cu}, // reloc src/ee_native.cpp
        {0x0032B164u, 0x00118114u}, // reloc src/ee_native.cpp
        {0x0032B180u, 0x00118130u}, // reloc src/ee_native.cpp
        {0x0032B1E8u, 0x00118198u}, // reloc src/ee_native.cpp
        {0x0032B1ECu, 0x0011819Cu}, // reloc src/ee_native.cpp
        {0x0032B1F8u, 0x001181A8u}, // reloc src/ee_native.cpp
        {0x0032B204u, 0x001181B4u}, // reloc src/ee_native.cpp
        {0x0032B21Cu, 0x001181CCu}, // reloc src/ee_native.cpp
        {0x0032B268u, 0x00118218u}, // reloc src/ee_native.cpp
        {0x0032B274u, 0x00118224u}, // reloc src/ee_native.cpp
        {0x0032B27Cu, 0x0011822Cu}, // reloc src/ee_native.cpp
        {0x0032B2DCu, 0x0011828Cu}, // reloc src/ee_native.cpp
        {0x0032B2F0u, 0x001182A0u}, // reloc src/ee_native.cpp
        {0x0032B2F8u, 0x001182A8u}, // reloc src/ee_native.cpp
        {0x0032B300u, 0x001182B0u}, // reloc src/ee_native.cpp
        {0x0032B334u, 0x001182E4u}, // reloc src/ee_native.cpp
        {0x0032BBF0u, 0x00118BA0u}, // reloc src/fast_load.cpp
        {0x0032BCE0u, 0x00118C90u}, // reloc src/se_bank_guard.cpp
        {0x0032DB8Cu, 0x0011AB3Cu}, // reloc src/widescreen.h
        {0x0032DEF0u, 0x0011AEA0u}, // reloc src/widescreen.h
        {0x0032E058u, 0x0011B008u}, // reloc src/widescreen.h
        {0x0032E140u, 0x0011B0F0u}, // reloc src/field60.cpp
        {0x0032FBB0u, 0x0011CB60u}, // reloc src/widescreen.h
        {0x00330490u, 0x0011D440u}, // manual src/cutscene_skip.cpp (pad builder, map/main.csv)
        {0x00334EB0u, 0x00121E60u}, // title menu and Grade Shop
        {0x00334F10u, 0x00121EC0u}, // title menu and Grade Shop
        {0x00335100u, 0x00122150u}, // reloc src/se_bank_guard.cpp
        {0x00335560u, 0x001225B0u}, // same src/ee_native.cpp
        {0x00335578u, 0x001225C8u}, // same src/ee_native.cpp
        {0x003355A0u, 0x001225F0u}, // same src/ee_native.cpp
        {0x003355F4u, 0x00122644u}, // same src/ee_native.cpp
        {0x00335620u, 0x00122670u}, // same src/ee_native.cpp
        {0x00335630u, 0x00122680u}, // same src/ee_native.cpp
        {0x00335770u, 0x001227C0u}, // same src/ee_native.cpp
        {0x00335780u, 0x001227D0u}, // same src/ee_native.cpp
        {0x00335788u, 0x001227D8u}, // same src/ee_native.cpp
        {0x003357D8u, 0x00122828u}, // same src/ee_native.cpp
        {0x00335804u, 0x00122854u}, // same src/ee_native.cpp
        {0x00335810u, 0x00122860u}, // same src/ee_native.cpp
        {0x00335844u, 0x00122894u}, // same src/ee_native.cpp
        {0x00335860u, 0x001228B0u}, // same src/ee_native.cpp
        {0x00335D50u, 0x00122DA0u}, // reloc src/cutscene_skip.cpp
        {0x00336D00u, 0x00123D50u}, // reloc src/cri_audio/rna_native.cpp
        {0x00337940u, 0x00124990u}, // reloc: play main BGM, j 0x1244F0 with a2 = 0x7F (as USA j 0x3374A0)
        {0x003383F0u, 0x00125440u}, // reloc src/cutscene_skip.cpp (plays a sound effect)
        {0x0033E930u, 0x002C0AA0u}, // title menu and Grade Shop
        {0x0033F630u, 0x002C17A0u}, // reloc src/widescreen.h
        {0x0033F750u, 0x002C18C0u}, // reloc src/cutscene_skip.cpp
        {0x00340E90u, 0x002C3290u}, // title menu and Grade Shop
        {0x00341180u, 0x002C3580u}, // reloc src/save_thumb.cpp
        {0x00342F70u, 0x002C54D0u}, // src/extra_artes.cpp
        {0x00352790u, 0x002D4D10u}, // calls src/fast_load.cpp
        {0x0035C7F8u, 0x002DEE68u}, // src/extra_artes.cpp
        {0x0035E5A0u, 0x002E0C10u}, // src/extra_artes.cpp
        {0x0035E770u, 0x002E0DE0u}, // src/extra_artes.cpp
        {0x00361010u, 0x002E3640u}, // src/extra_artes.cpp
        {0x00367E80u, 0x002EA510u}, // title menu and Grade Shop
        {0x003685A0u, 0x002EAC30u}, // title menu and Grade Shop
        {0x0036D9A0u, 0x002EFFE0u}, // src/extra_artes.cpp
        {0x0036DA4Cu, 0x002F008Cu}, // src/extra_artes.cpp
        {0x0036DA80u, 0x002F00C0u}, // src/extra_artes.cpp
        {0x0037D090u, 0x002FF4A0u}, // title menu and Grade Shop
        {0x003884A0u, 0x0030A390u}, // fuzzy88 src/fast_load.cpp
        {0x003A3F20u, 0x00325B20u}, // src/extra_artes.cpp
        {0x003A90F0u, 0x0032AC30u}, // title menu and Grade Shop
        {0x003B0DF0u, 0x00332380u}, // fuzzy75 src/fast_load.cpp
        {0x003F32C8u, 0x003F89C8u}, // pair22 src/fast_load.cpp
        {0x0050C6B0u, 0x005122B0u}, // pair5 src/cri_audio/rna_native.cpp
        {0x0051EAB8u, 0x005246B8u}, // pair7 src/cri_audio/rna_native.cpp
        {0x00527808u, 0x0052D408u}, // RAM-checked: TO7SE.CVM row
        {0x00527850u, 0x0052D450u}, // RAM-checked: TO7NPC.CVM row
        {0x00527898u, 0x0052D498u}, // RAM-checked: TO7MOV.CVM row
        {0x005278E0u, 0x0052D4E0u}, // RAM-checked: TO7MAP.CVM row
        {0x00527928u, 0x0052D528u}, // RAM-checked: TO7FIELD.CVM row
        {0x00527970u, 0x0052D570u}, // RAM-checked: TO7EV.CVM row
        {0x005279B8u, 0x0052D5B8u}, // RAM-checked: TO7BTL.CVM row
        {0x00527A00u, 0x0052D600u}, // RAM-checked: TO7BGM.CVM row
        {0x00527A48u, 0x0052D648u}, // RAM-checked: TO7ROOT.CVM row
        {0x0052D590u, 0x00533190u}, // pair1 src/cri_audio/rna_native.cpp
        {0x0052E530u, 0x00534130u}, // pair55 src/cri_audio/rna_native.cpp
        {0x0052E538u, 0x00534138u}, // pair48 src/cri_audio/rna_native.cpp
        {0x00530990u, 0x00536590u}, // pair3 src/cri_audio/rna_native.cpp
        {0x00567F70u, 0x00567750u}, // src/side_quests.cpp (title table; 0x3171C0 / 0x3B4200 load it - 4)
        {0x005B0000u, 0x00570000u}, // manual src/ee_native.cpp
        {0x005D0BD0u, 0x005D2B50u}, // pair2 src/field60.cpp
        {0x005D54B4u, 0x005D7594u}, // pair1 src/overlays.cpp
        {0x005D65BCu, 0x005D86FCu}, // pair15 src/fast_load.cpp
        {0x005D6570u, 0x005D86B0u}, // gp src/wide_rooms.h (TEST_1 value, in sub_001A75B8)
        {0x005D66ECu, 0x005D8A20u}, // pair src/cutscene_skip.cpp (movie skip byte, addr_pairs gp)
        {0x005D66F0u, 0x005D8A24u}, // the movie that plays (skit_player), beside its skip byte
        {0x005D68CCu, 0x005D77A4u}, // pair4 wm_music.cpp main BGM ADX id
        {0x005D7B70u, 0x005D9D38u}, // achievements.cpp, item table object (its word is read by the same functions)
        {0x005D7808u, 0x005D99D0u}, // pair1003 src/fast_load.cpp
        {0x005D7834u, 0x005D99FCu}, // interp(5D782C..5D7848) src/skip_intro.cpp
        {0x005D7838u, 0x005D9A00u}, // interp(5D782C..5D7848) src/skip_intro.cpp
        {0x005D783Cu, 0x005D9A04u}, // interp(5D782C..5D7848) src/skip_intro.cpp
        {0x005D7990u, 0x005D9B58u}, // pair1325 src/widescreen.h
        {0x005D79ACu, 0x005D9B74u}, // pair36 src/widescreen.h
        {0x005D79B0u, 0x005D9B78u}, // pair49 src/widescreen.h
        {0x005D79E0u, 0x005D9BA8u}, // pair16 src/wide_rooms.h
        {0x005D79E4u, 0x005D9BACu}, // pair20 src/wide_rooms.h
        {0x005D79FCu, 0x005D9BC4u}, // pair22 src/wide_rooms.h
        {0x005D7AE0u, 0x005D9CA8u}, // pair17 src/fast_load.cpp
        {0x005D7B00u, 0x005D9CC8u}, // pair src/field60.cpp (camera follow: got there, eye)
        {0x005D7B04u, 0x005D9CCCu}, // pair src/field60.cpp (camera follow: got there, aim)
        {0x005F4F70u, 0x005F7870u}, // pair src/field60.cpp (camera follow: eye)
        {0x005F4F80u, 0x005F7880u}, // pair src/field60.cpp (camera follow: aim)
        {0x005D7AE4u, 0x005D9CACu}, // pair src/cutscene_skip.cpp (field map object, addr_pairs gp)
        {0x005D7B10u, 0x005D9CD8u}, // pair9 src/side_quests.cpp (map table pointer)
        {0x005D7BC0u, 0x005D9D88u}, // pair5 src/field60.cpp
        {0x005D7C64u, 0x005DA3B0u}, // title menu and Grade Shop
        {0x005D7D08u, 0x005DA488u}, // pair7 runtime/ps2xRuntime/src/lib/ps2_save_state.cpp
        {0x005D7D4Cu, 0x005DA4CCu}, // pair9 src/overlays.cpp
        {0x005D7E78u, 0x005DA5F8u}, // gp src/cutscene_skip.cpp (free sound requests)
        {0x005D802Cu, 0x005D9934u}, // pair833 src/widescreen.h
        {0x005D8070u, 0x005D9978u}, // pair33 src/field60.cpp
        {0x005D8074u, 0x005D997Cu}, // pair33 src/field60.cpp
        {0x005D8078u, 0x005D9980u}, // pair src/cutscene_skip.cpp (pad table pointer, addr_pairs gp)
        {0x005D9008u, 0x005DB140u}, // pair4927 src/field60.cpp
        {0x005E5400u, 0x005E7D10u}, // title menu and Grade Shop
        {0x005E5880u, 0x005E8190u}, // heat haze, src/widescreen.h
        {0x005E8C28u, 0x005EB538u}, // pair682 src/widescreen.h
        {0x005F4FC0u, 0x005F78C0u}, // pair38 wm_music.cpp script variable table pointer
        {0x005FDFC8u, 0x00634E88u}, // pair1 runtime/ps2xRuntime/src/lib/ps2_save_state.cpp
        {0x005FDFCCu, 0x00634E8Cu}, // pair1 runtime/ps2xRuntime/src/lib/ps2_save_state.cpp
        {0x005FE000u, 0x00634EC0u}, // pair4 runtime/ps2xIOP/src/emulator/services/iop_rpc.cpp
        {0x00608320u, 0x0063F1E0u}, // pair13 src/fast_load.cpp
        {0x0061550Cu, 0x0064C3CCu}, // interp(615320..615544) src/fast_load.cpp
        {0x00615670u, 0x0064C540u}, // title menu and Grade Shop
        {0x00617860u, 0x005E7C60u}, // hilo src/cutscene_skip.cpp (sound effect slots)
        {0x00638A00u, 0x00619E80u}, // pair15 src/save_thumb.cpp
        {0x00638A04u, 0x00619E84u}, // pair src/cutscene_skip.cpp (camp menu flag, addr_pairs hilo btl/field)
        {0x0064B880u, 0x0064E000u}, // manual src/overlays.cpp
        {0x0064B884u, 0x0064E004u}, // manual src/se_bank_guard.cpp
        {0x0064D7B0u, 0x0064FE50u}, // src/l2_switch.cpp
        {0x006523D8u, 0x00654BD8u}, // BTL RwV3dTransformPoint return (jal 0x19DC50 at 0x654BD0, as USA jal 0x18F930)
        {0x0065A76Cu, 0x0065CFCCu}, // BTL arte call src/mult_cheats.cpp
        {0x0065B0B0u, 0x0065D830u}, // ovl-sfd src/fmv/sofdec.cpp
        {0x0065B630u, 0x0065DDB0u}, // ovl-sfd src/fmv/sofdec.cpp
        {0x0065BE50u, 0x0065E5D0u}, // ovl-sfd src/fmv/sofdec.cpp
        {0x0065C008u, 0x0065E788u}, // ovl-sfd src/fmv/sofdec.cpp
        {0x0065C928u, 0x0065F0A8u}, // ovl-sfd src/fmv/sofdec.cpp
        {0x0065CAD0u, 0x0065F330u}, // src/l2_switch.cpp
        {0x0065CAE0u, 0x0065F340u}, // src/l2_switch.cpp
        {0x0065CB80u, 0x0065F300u}, // ovl-sfd src/fmv/sofdec.cpp
        {0x0065D240u, 0x0065F9C0u}, // ovl-sfd src/fmv/sofdec.cpp
        {0x0065D5F8u, 0x0065FD78u}, // ovl-sfd src/fmv/sofdec.cpp
        {0x0065DE50u, 0x006605D0u}, // ovl-sfd src/fmv/sofdec.cpp
        {0x0065F318u, 0x00661A98u}, // ovl-sfd src/fmv/sofdec.cpp
        {0x006656B0u, 0x00667DF0u}, // src/extra_artes.cpp
        {0x00665810u, 0x00667F50u}, // src/extra_artes.cpp
        {0x006716E0u, 0x00673EB0u}, // src/l2_switch.cpp
        {0x00671750u, 0x00673F30u}, // src/l2_switch.cpp
        {0x00679980u, 0x0067BDC0u}, // ovl-field src/field60.cpp
        {0x0067C7F0u, 0x0067EF40u}, // src/l2_switch.cpp
        {0x0067CD40u, 0x0067F560u}, // src/l2_switch.cpp
        {0x00685FF0u, 0x006883F0u}, // ovl-field src/field60.cpp
        {0x006875B0u, 0x00689D30u}, // manual src/fmv/sofdec.cpp
        {0x006885E4u, 0x0068A9A4u}, // manual src/field60.cpp
        {0x0068A8D0u, 0x0068CC90u}, // manual src/field60.cpp (ship / Albiore step, jal 0x6BDB30 at 0x68CC88)
        {0x0068CE60u, 0x0068F220u}, // manual src/field60.cpp (ship / Albiore step, jal 0x6BDB30 at 0x68F218)
        {0x0068DED8u, 0x00690838u}, // ovl-btl src/se_bank_guard.cpp
        {0x006951A0u, 0x00697AD8u}, // BTL Grade call src/mult_cheats.cpp
        {0x0069DFA0u, 0x006A0290u}, // ovl-field src/field60.cpp
        {0x00682A10u, 0x00684E50u}, // ovl-field src/field60.cpp (the world map camera on foot)
        {0x00694230u, 0x00696510u}, // ovl-field src/field60.cpp (its view)
        {0x00695520u, 0x00697830u}, // ovl-field src/field60.cpp (how it follows)
        {0x006BB5D0u, 0x006BD000u}, // ovl-field src/field60.cpp (an angle towards another)
        {0x006BB9C0u, 0x006BD3F0u}, // ovl-field src/field60.cpp (a value towards another)
        {0x006A0A40u, 0x006A2D30u}, // ovl-field src/field60.cpp
        {0x006AD320u, 0x006AF9D0u}, // src/l2_switch.cpp
        {0x006BC100u, 0x006BDB30u}, // ovl-field src/field60.cpp
        {0x006D0580u, 0x006CF600u}, // manual src/overlays.cpp
        {0x8F829018u, 0x8F829058u}, // idle pattern lw v0, -0x6FE8(gp)
        {0x8F82A51Cu, 0x8F82A5E4u}, // idle pattern lw v0, -0x5AE4(gp)
        {0x8F83A518u, 0x8F83A5E0u}, // idle pattern lw v1, -0x5AE8(gp) -> -0x5A20
        {0x9382A510u, 0x9382A5D8u}, // idle pattern lbu v0, -0x5AF0(gp)
        {0x002A69C0u, 0x002B4B80u}, // dialogue log
        {0x005D16D0u, 0x005D3640u}, // dialogue log
        {0x005D1720u, 0x005D3690u}, // dialogue log
        {0x005D1680u, 0x005D35F0u}, // dialogue log
        {0x0033D550u, 0x002BF5A0u}, // dialogue log
        {0x002D87E0u, 0x00373590u}, // dialogue log
        {0x005D5020u, 0x005D6A50u}, // dialogue log
        {0x005D5080u, 0x005D6AB0u}, // achievements page
        {0x005D50E0u, 0x005D6B10u}, // achievements page
        {0x002C77E0u, 0x003625A0u}, // battle retry
        {0x00317840u, 0x003B48A0u}, // battle retry
        {0x00337FA0u, 0x00124FF0u}, // battle retry
        {0x0064D340u, 0x0064FB00u}, // battle retry
        {0x005F4EB0u, 0x005F77B0u}, // battle retry
        {0x002CDF00u, 0x00368CC0u}, // dialogue log
        {0x002CE020u, 0x00368DE0u}, // dialogue log
        {0x002CE0A0u, 0x00368E60u}, // dialogue log
        {0x0033F170u, 0x002C12E0u}, // dialogue log
        {0x0033F300u, 0x002C1470u}, // dialogue log
        {0x00349260u, 0x002CB850u}, // dialogue log
        {0x00349840u, 0x002CBE30u}, // dialogue log
        {0x00368580u, 0x002EAC10u}, // dialogue log
        {0x005E55F0u, 0x005E7F00u}, // dialogue log
        {0x00652570u, 0x00654D70u}, // battle camera shake
        {0x00652AD0u, 0x00655050u}, // dialogue log
        {0x002A4C80u, 0x002B2E40u}, // dialogue log
        {0x002A4D20u, 0x002B2EE0u}, // dialogue log
        {0x002A65D0u, 0x002B4790u}, // dialogue log
        {0x00317530u, 0x003B4570u}, // dialogue log
        {0x005E60D4u, 0x005E89E4u}, // dialogue log
        {0x0024AB30u, 0x00258BD0u}, // dialogue log
        {0x0024B180u, 0x00259220u}, // dialogue log
        {0x00250CC0u, 0x0025ED60u}, // dialogue log
        {0x002514F0u, 0x0025F590u}, // dialogue log
        {0x002E4950u, 0x00381A30u}, // dialogue log
        {0x002E4B80u, 0x00381C60u}, // dialogue log
        {0x002FF310u, 0x0039C350u}, // dialogue log
        {0x002FF8C0u, 0x0039C900u}, // dialogue log
        {0x002AB9F0u, 0x00346630u}, // dialogue log, windows of the map
        {0x002ABB00u, 0x00346740u}, // dialogue log, windows of the map
        {0x002AC2D0u, 0x00346F10u}, // dialogue log, windows of the map
        {0x002AC3C0u, 0x00347000u}, // dialogue log, windows of the map
        {0x002B4500u, 0x0034F2C0u}, // dialogue log, windows of the map
        {0x002B7B20u, 0x003528E0u}, // dialogue log, windows of the map
        {0x0031BAE0u, 0x003B87F0u}, // dialogue log, windows of the map
        {0x0031B0C0u, 0x003B7DD0u}, // skit replay and Extras page
        {0x00317A10u, 0x003B4A70u}, // idle skits (skit_fix)
        {0x00336EA0u, 0x00123EF0u}, // does a sequenced track play (skit_player)
        {0x00537BA0u, 0x0053D7A0u}, // file names of the movies (skit_player): the same names on both discs
        {0x002B0600u, 0x0034B230u}, // the staff roll's step (endroll_text)
        {0x0037FDE0u, 0x003021D0u}, // Config > Sound (sound_menu)
        {0x003801B0u, 0x003025A0u}, // Config > Sound (sound_menu)
        {0x0037F9A0u, 0x00301D90u}, // Config > Sound (sound_menu)
        {0x0037FC30u, 0x00302020u}, // Config > Sound (sound_menu)
        {0x00380130u, 0x00302520u}, // Config > Sound (sound_menu)
        {0x0037B0A0u, 0x002FD4B0u}, // Config > Sound (sound_menu)
        {0x0037E770u, 0x00300B60u}, // Config > Sound (sound_menu)
        {0x00328440u, 0x003C7330u}, // Config > Sound (sound_menu)
        {0x00346650u, 0x002C8C40u}, // Config > Sound (sound_menu)
        {0x00368530u, 0x002EABC0u}, // Config > Sound (sound_menu)
        {0x0033CF60u, 0x002BEFB0u}, // Config > Sound (sound_menu)
        {0x00551D80u, 0x0054FDB0u}, // Config > Sound (sound_menu)
        {0x00552380u, 0x005503B0u}, // Config > Sound (sound_menu)
        {0x005D6998u, 0x005D88E0u}, // Config > Sound (sound_menu)
        {0x00615C68u, 0x0064CB38u}, // Config > Sound (sound_menu)
        {0x005BAC00u, 0x00585180u}, // Config > Sound (sound_menu)
        {0x0033D4B0u, 0x002BF500u}, // skit replay and Extras page
        {0x0039CEB0u, 0x0031EB30u}, // World Map page, wide Zoom view
        {0x0039DDF0u, 0x0031FA70u},
        {0x005D4060u, 0x005D5910u},
        {0x00340910u, 0x002C2BB0u}, // skit replay and Extras page
        {0x00340CE0u, 0x002C30E0u}, // skit replay and Extras page
        {0x00342E90u, 0x002C53F0u}, // skit replay and Extras page
        {0x00343DB0u, 0x002C63A0u}, // skit replay and Extras page
        {0x003440B0u, 0x002C66A0u}, // skit replay and Extras page
        {0x003442E0u, 0x002C68D0u}, // skit replay and Extras page
        {0x00344450u, 0x002C6A40u}, // skit replay and Extras page
        {0x00346470u, 0x002C8A60u}, // skit replay and Extras page
        {0x00346560u, 0x002C8B50u}, // skit replay and Extras page
        {0x00346FA0u, 0x002C9590u}, // skit replay and Extras page
        {0x00347020u, 0x002C9610u}, // skit replay and Extras page
        {0x003470A0u, 0x002C9690u}, // skit replay and Extras page
        {0x003472B0u, 0x002C98A0u}, // skit replay and Extras page
        {0x00347E50u, 0x002CA440u}, // skit replay and Extras page
        {0x003481C0u, 0x002CA7B0u}, // skit replay and Extras page
        {0x003487F0u, 0x002CADE0u}, // skit replay and Extras page
        {0x00348820u, 0x002CAE10u}, // skit replay and Extras page
        {0x00348BF0u, 0x002CB1E0u}, // skit replay and Extras page
        {0x00348F40u, 0x002CB530u}, // skit replay and Extras page
        {0x00349100u, 0x002CB6F0u}, // skit replay and Extras page
        {0x00349180u, 0x002CB770u}, // skit replay and Extras page
        {0x0034C040u, 0x002CE630u}, // skit replay and Extras page
        {0x0034CF50u, 0x002CF540u}, // skit replay and Extras page
        {0x00350CE0u, 0x002D3270u}, // skit replay and Extras page
        {0x00350ED0u, 0x002D3460u}, // skit replay and Extras page
        {0x00361280u, 0x002E38B0u}, // skit replay and Extras page
        {0x00361A30u, 0x002E4060u}, // skit replay and Extras page
        {0x00361D30u, 0x002E4360u}, // skit replay and Extras page
        {0x00369790u, 0x002EBE20u}, // skit replay and Extras page
        {0x003BA1F0u, 0x0033E6D0u}, // skit replay and Extras page
        {0x003BA4A0u, 0x0033E980u}, // skit replay and Extras page
        {0x003BA890u, 0x0033ED70u}, // skit replay and Extras page
        {0x0053A390u, 0x00567770u}, // skit replay and Extras page
        {0x00567940u, 0x00564F60u}, // skit replay and Extras page
        {0x005D4F60u, 0x005D6990u}, // skit replay and Extras page
        {0x005D4FC0u, 0x005D69F0u}, // skit replay and Extras page
        {0x005D51A0u, 0x005D6BD0u}, // skit replay and Extras page
        {0x005E5AF0u, 0x005E8400u}, // skit replay and Extras page
        {0x003374A0u, 0x001244F0u}, // skit replay and Extras page
        {0x005D68D0u, 0x005D77A8u}, // skit replay and Extras page
        {0x002D2E90u, 0x0036DC40u}, // skit replay and Extras page
        {0x003385E0u, 0x00125630u}, // skit replay and Extras page
        {0x005D68D8u, 0x005D77B0u}, // skit replay and Extras page
        {0x005D68E0u, 0x005D77B8u}, // skit replay and Extras page
        {0x00340F50u, 0x002C3350u}, // skit replay and Extras page
        {0x00341130u, 0x002C3530u}, // skit replay and Extras page
        {0x00340E50u, 0x002C3250u}, // skit replay and Extras page
        {0x005D7A28u, 0x005D9BF0u}, // skit replay and Extras page
        {0x0020B2A0u, 0x00219620u}, // wide_hide.h: a model's update
        {0x00290060u, 0x0029E250u}, // wide_hide.h: a character's draw, slot 3 of its table
        {0x005E5960u, 0x005E8270u}, // skit replay and Extras page
        {0x00308900u, 0x003A5940u}, // widescreen.h, skits
        {0x00308D60u, 0x003A5DA0u}, // widescreen.h, skits
        {0x00313A2Cu, 0x003B0A6Cu}, // widescreen.h, skits
        {0x006165E4u, 0x0064D4B4u}, // widescreen.h, skits
        {0x00616600u, 0x0064D4D0u}, // widescreen.h, skits
        {0x006166C8u, 0x0064D598u}, // widescreen.h, skits
        {0x006166E8u, 0x0064D5B8u}, // widescreen.h, skits
        {0x001BD2A8u, 0x001CB5C8u}, // map main (28 words) src/sq_map_marks.cpp
        {0x0055E430u, 0x0055C480u}, // pair14 src/sq_map_marks.cpp town table
        {0x0055E434u, 0x0055C484u}, // pair13 src/sq_map_marks.cpp dungeon table
        {0x00660B10u, 0x00662F50u}, // map field src/field60.cpp
        {0x0066ACF0u, 0x0066D130u}, // map field (5769 words) src/sq_map_marks.cpp
        {0x00673A20u, 0x00675E60u}, // map field src/sq_map_marks.cpp
        {0x00674488u, 0x006768D0u}, // manual src/sq_map_marks.cpp return address of the call in sub_00673A20
        {0x0032B340u, 0x001182F0u}, // same (every word) src/ee_native.cpp the allocator
        {0x0032B3B0u, 0x00118360u}, // same src/ee_native.cpp
        {0x0032B430u, 0x001183E0u}, // same src/ee_native.cpp
        {0x0032B460u, 0x00118410u}, // same src/ee_native.cpp
        {0x0032B4E0u, 0x00118490u}, // same src/ee_native.cpp
        {0x0032B640u, 0x001185F0u}, // same src/ee_native.cpp
        {0x00335178u, 0x001221C8u}, // same src/ee_native.cpp return address in sub_00335100
        {0x0067F5F0u, 0x00681A30u}, // map field src/wm_tiles.cpp
        {0x006B21E0u, 0x006B4530u}, // map field src/wm_tiles.cpp
        {0x0067F7E4u, 0x00681C24u}, // manual src/ee_native.cpp return address of the call at 0x67F7DC (field)
        {0x006BA014u, 0x006BBE6Cu}, // manual src/ee_native.cpp return address of the call at 0x6BA00C (field)
        {0x0037C270u, 0x002FE680u}, // Config > Battle Difficulty (battle_difficulty)
        {0x0037C430u, 0x002FE840u}, // Config > Battle Difficulty (battle_difficulty)
        {0x0037C0A0u, 0x002FE4B0u}, // Config > Battle Difficulty (battle_difficulty)
        {0x00328060u, 0x003C6F50u}, // Config > Battle Difficulty (battle_difficulty)
        {0x00346730u, 0x002C8D20u}, // Config > Battle Difficulty (battle_difficulty)
        {0x005BA830u, 0x00584D40u}, // Config > Battle Difficulty (battle_difficulty)
        {0x00550A00u, 0x0054EA30u}, // Config > Battle Difficulty (battle_difficulty)
        {0x00551100u, 0x0054F130u}, // Config > Battle Difficulty (battle_difficulty)
        {0x005D6920u, 0x005D8868u}, // Config > Battle Difficulty (battle_difficulty)
        {0x006678F0u, 0x0066A030u}, // Chaos in a fight (battle_difficulty)
        {0x0068BF2Cu, 0x0068E8ACu}, // Chaos in a fight (battle_difficulty)
        {0x0067E650u, 0x00680ED0u}, // Chaos in a fight (battle_difficulty)
        {0x0065DCD4u, 0x00660564u}, // Chaos in a fight (battle_difficulty)
        {0x00690530u, 0x00692DE0u}, // Chaos in a fight (battle_difficulty)
        {0x00663030u, 0x00665920u}, // the allies' decisions (party_ai)
        {0x00661760u, 0x00664000u}, // the allies' decisions (party_ai)
        {0x00662B30u, 0x00665420u}, // the allies' decisions (party_ai)
        {0x0065A960u, 0x0065D1C0u}, // the allies' decisions (party_ai)
        {0x00662EA8u, 0x00665798u}, // the allies' decisions (party_ai)
        {0x005D7BA4u, 0x005D9D6Cu}, // the allies' decisions (party_ai)
        {0x005D7B70u, 0x005D9D38u}, // the allies' decisions (party_ai)
        {0x003A75E0u, 0x003290B0u}, // Chaos in a fight (battle_difficulty)
        {0x00694F58u, 0x00697878u}, // Chaos in a fight (battle_difficulty)
        {0x00100270u, 0x00100270u}, // src/ee_native.cpp
        {0x0022C1E0u, 0x0023A4F0u}, // src/ee_native.cpp
        {0x0022C1F4u, 0x0023A504u}, // src/ee_native.cpp
        {0x0022C200u, 0x0023A510u}, // src/ee_native.cpp
        {0x0022C220u, 0x0023A530u}, // src/ee_native.cpp
        {0x0022C228u, 0x0023A538u}, // src/ee_native.cpp
        {0x0022C254u, 0x0023A564u}, // src/ee_native.cpp
        {0x0022C25Cu, 0x0023A56Cu}, // src/ee_native.cpp
        {0x0022C26Cu, 0x0023A57Cu}, // src/ee_native.cpp
        {0x0022C278u, 0x0023A588u}, // src/ee_native.cpp
        {0x0022C294u, 0x0023A5A4u}, // src/ee_native.cpp
        {0x0022C2B0u, 0x0023A5C0u}, // src/ee_native.cpp
        {0x0022C2C0u, 0x0023A5D0u}, // src/ee_native.cpp
        {0x0022C2C8u, 0x0023A5D8u}, // src/ee_native.cpp
        {0x00292250u, 0x002A0440u}, // src/ee_native.cpp
        {0x002924D8u, 0x002A06C8u}, // src/ee_native.cpp
        {0x00292660u, 0x002A0850u}, // src/ee_native.cpp
        {0x002927E0u, 0x002A09D0u}, // src/ee_native.cpp
        {0x002928A4u, 0x002A0A94u}, // src/ee_native.cpp
        {0x00292928u, 0x002A0B18u}, // src/ee_native.cpp
        {0x0022CC40u, 0x0023AF50u}, // src/ee_native.cpp
        {0x0022CCA4u, 0x0023AFB4u}, // src/ee_native.cpp
        {0x0022CCB8u, 0x0023AFC8u}, // src/ee_native.cpp
        {0x0022CCC0u, 0x0023AFD0u}, // src/ee_native.cpp
        {0x0022CCC8u, 0x0023AFD8u}, // src/ee_native.cpp
        {0x0022CCE0u, 0x0023AFF0u}, // src/ee_native.cpp
        {0x0022CDBCu, 0x0023B0CCu}, // src/ee_native.cpp
        {0x0022CDC4u, 0x0023B0D4u}, // src/ee_native.cpp
        {0x0022CE0Cu, 0x0023B11Cu}, // src/ee_native.cpp
        {0x0022CE14u, 0x0023B124u}, // src/ee_native.cpp
        {0x0022CE70u, 0x0023B180u}, // src/ee_native.cpp
        {0x0022CE84u, 0x0023B194u}, // src/ee_native.cpp
        {0x0022CEC0u, 0x0023B1D0u}, // src/ee_native.cpp
        {0x00291F58u, 0x002A0148u}, // src/ee_native.cpp
        {0x00291F70u, 0x002A0160u}, // src/ee_native.cpp
        {0x0029C780u, 0x002AA950u}, // src/auto_text.cpp
        {0x0029D400u, 0x002AB5D0u}, // src/auto_text.cpp
        {0x0029DE20u, 0x002AC000u}, // src/auto_text.cpp
        {0x002A3560u, 0x002B1720u}, // src/auto_text.cpp
        {0x00346380u, 0x002C8970u}, // src/option_rows.cpp
        {0x0037B490u, 0x002FD8A0u}, // src/option_rows.cpp
        {0x0037C070u, 0x002FE480u}, // src/option_rows.cpp
        {0x0037E260u, 0x00300650u}, // src/option_rows.cpp
        {0x005D7C10u, 0x005D9DD8u}, // src/auto_text.cpp
        {0x006A53D0u, 0x006A7720u}, // src/encounters.cpp
        {0x0037AAA0u, 0x002FCEB0u}, // the goal in the camp menu (goal_tag)
        {0x0037AAE0u, 0x002FCEF0u}, // the goal in the camp menu (goal_tag)
        {0x0037AB10u, 0x002FCF20u}, // the goal in the camp menu (goal_tag)
        {0x00550350u, 0x0054E380u}, // the goal in the camp menu (goal_tag)
        {0x005504B0u, 0x0054E4E0u}, // the goal in the camp menu (goal_tag)
        {0x0055AF20u, 0x00558F70u}, // the goal in the camp menu (goal_tag)
        {0x0055C090u, 0x0055A0E0u}, // the goal in the camp menu (goal_tag)
    };
    consteval uint32_t address(uint32_t usa)
    {
        for (const AddressPair &p : kAddresses)
            if (p.usa == usa)
                return p.jp;
        throw "USA guest address without a JP entry in region_jp.h";
    }

    struct TextPair
    {
        const char *usa, *jp;
    };
    inline constexpr TextPair kTexts[] = {
        {"SLUS-21386", "SLPS-25586"},
        {"SLUS_213.86", "SLPS_255.86"},
        {"BASLUS-21386_TOA_", "BISLPS-25586_TOA_"},
        {"BASLUS-21386_TOASYS", "BISLPS-25586_TOASYS"},
        {"Tales of the Abyss (USA).iso", "Tales of the Abyss (Japan, Asia).iso"},
        {"disc", "disc-jp"},
        {"memcards", "memcards-jp"},
        {"Builtin", "BuiltinJP"},
        {"ExpMultiplier", "ExpMultiplierJP"},
        {"GaldMultiplier", "GaldMultiplierJP"},
        {"ArteUsageMultiplier", "ArteUsageMultiplierJP"},
        {"NoEncounters", "NoEncountersJP"},
        {"Files", "FilesJP"},
        {", not the USA disc (", ", not the Japanese disc ("},
        {"USA disc", "Japanese disc"}, // jp-notfound-1214: toa_jp usage + "disc image not found" text
        {"More than one USA disc image in ", "More than one Japanese disc image in "},
        {"No disc image of the USA release (", "No disc image of the Japanese release ("},
        {"\n\nChoose your Tales of the Abyss disc image (USA, ", "\n\nChoose your Tales of the Abyss disc image (Japan, "},
        {"Put your Tales of the Abyss disc image (USA, ", "Put your Tales of the Abyss disc image (Japan, "},
        {"SYSTEM.CNF", "SYSTEM.CNF"},
        {"d982570ec80f4639d722844a9ab78a25d61fe2c2", "d982570ec80f4639d722844a9ab78a25d61fe2c2"},
        {"IOPRP300.IMG", "IOPRP300.IMG"},
        {"IRXARC.BIN", "IRXARC.BIN"},
        {"CEI.IRX", "CEI.IRX"},
        {"PFM.IRX", "PFM.IRX"},
        {"SDM.IRX", "SDM.IRX"},
        {"13e6a7b48c3af96840c6a7f6a2bd807c504a60a3", "13e6a7b48c3af96840c6a7f6a2bd807c504a60a3"},
        {"30911d45c2b971a1e9e62b2243b9212337f66626", "30911d45c2b971a1e9e62b2243b9212337f66626"},
        {"d8b4bf2c50ad562c7f2484457516e912fca77faa", "187595b9c6432cdb7ea7c0847f3f20d22058e428"},
        {"87371b3924bfca183ea682d60e144e0a2a5d0715", "2fa3e83a11bf0582ed8319257b2994cd0b9315e1"},
        {"8590d26f8038f5c161c85a6aedcff5d5fd98e238", "081fdadeffd4ac9d9b00a6decbe232f1d3459e96"},
        {"OV_PDVD_BTL_US.OVL", "OV_PDVD_BTL.OVL"},
        {"OV_PDVD_FIELD_US.OVL", "OV_PDVD_FIELD.OVL"},
        {"OV_PDVD_SFD_US.OVL", "OV_PDVD_SFD.OVL"},
        {"OV_PDVD_SKIT_US.OVL", "OV_PDVD_SKIT.OVL"},
        {"187902b1495ad7f4b61d68738c748b0bdd02430c", "7c144f542721ab1f136448e7d33507e972fa8d6d"},
        {"2d019c6db8afe9436ac38d283f20657ddc98eca3", "9178be4cf6bc92705b11d1cddb2c9d97e5a7d233"},
        {"28acbd182fb42f87dfe5d9a79345a79b60bb0701", "2f7598a940dd3cec9d3a2bd053a761ef2164c2e9"},
        {"dd4d5760f7f556a18478030770e5392b47513e82", "54e7d9922ae853bbd0a08c3d38ff31453717dc90"},
        {"14433ab91a8d93a83a34cefba41b93d843912bb2", "2d49d09817f38849273cbbf899a8387ebc808fd8"},
        {"2084196b15f559e3ecd8a2d30694fc273cdf9fe5", ""},
    };
    struct WideTextPair
    {
        const wchar_t *usa, *jp;
    };
    inline constexpr WideTextPair kWideTexts[] = {
        {L"Choose your Tales of the Abyss disc image (USA, SLUS-21386)", L"Choose your Tales of the Abyss disc image (Japan, SLPS-25586)"},
    };
    template <typename C> consteval bool same(const C *a, const C *b)
    {
        while (*a != 0 && *a == *b)
            ++a, ++b;
        return *a == *b;
    }
    consteval const char *text(const char *usa)
    {
        for (const TextPair &p : kTexts)
            if (same(p.usa, usa))
                return p.jp;
        throw "USA text without a JP entry in region_jp.h";
    }
    consteval const wchar_t *textw(const wchar_t *usa)
    {
        for (const WideTextPair &p : kWideTexts)
            if (same(p.usa, usa))
                return p.jp;
        throw "USA text without a JP entry in region_jp.h";
    }
}

// The recompiled functions the host code names, by their USA names.
#define sub_002D96B0_0x2d96b0 sub_00374460_0x374460
#define sub_002A6500_0x2a6500 sub_002B46C0_0x2b46c0
#define sub_002A4680_0x2a4680 sub_002B2840_0x2b2840
#define sub_00117AB0_0x117ab0 sub_00125E90_0x125e90
#define sub_00118530_0x118530 sub_00126870_0x126870
#define sub_0011A270_0x11a270 sub_00128590_0x128590
#define sub_0011DA70_0x11da70 sub_0012BD90_0x12bd90
#define sub_0018F930_0x18f930 sub_0019DC50_0x19dc50
#define sub_0018FD90_0x18fd90 sub_0019E0B0_0x19e0b0
#define sub_00193658_0x193658 sub_001A1978_0x1a1978
#define sub_00193D70_0x193d70 sub_001A2090_0x1a2090
#define sub_001941F8_0x1941f8 sub_001A2518_0x1a2518
#define sub_00194218_0x194218 sub_001A2538_0x1a2538
#define sub_00194270_0x194270 sub_001A2590_0x1a2590
#define sub_00194358_0x194358 sub_001A2678_0x1a2678
#define sub_001B1E28_0x1b1e28 sub_001C0148_0x1c0148
#define sub_001BACF0_0x1bacf0 sub_001C9010_0x1c9010
#define sub_001BAE58_0x1bae58 sub_001C9178_0x1c9178
#define sub_001BB008_0x1bb008 sub_001C9328_0x1c9328
#define sub_001BB398_0x1bb398 sub_001C96B8_0x1c96b8
#define sub_001BB730_0x1bb730 sub_001C9A50_0x1c9a50
#define sub_001BB9B8_0x1bb9b8 sub_001C9CD8_0x1c9cd8
#define sub_001BBC68_0x1bbc68 sub_001C9F88_0x1c9f88
#define sub_001BBEF0_0x1bbef0 sub_001CA210_0x1ca210
#define sub_001BC2A0_0x1bc2a0 sub_001CA5C0_0x1ca5c0
#define sub_001BC650_0x1bc650 sub_001CA970_0x1ca970
#define sub_001BC910_0x1bc910 sub_001CAC30_0x1cac30
#define sub_001BCBE0_0x1bcbe0 sub_001CAF00_0x1caf00
#define sub_001BCE98_0x1bce98 sub_001CB1B8_0x1cb1b8
#define sub_001E0958_0x1e0958 sub_001EEC78_0x1eec78
#define sub_00215910_0x215910 sub_00223C60_0x223c60
#define sub_00217380_0x217380 sub_002256D0_0x2256d0
#define sub_0021C320_0x21c320 sub_0022A670_0x22a670
// no JP function for sub_00244550: left out (region_lint stops the build if code uses it)
#define sub_002301B0_0x2301b0 sub_0023E4C0_0x23e4c0
#define sub_00289C40_0x289c40 sub_00297E30_0x297e30
#define sub_002BB140_0x2bb140 sub_00355F00_0x355f00
#define sub_00260AC0_0x260ac0 sub_0026EB60_0x26eb60
#define sub_00281D28 sub_0028FF18
#define sub_00281D28_0x281d28 sub_0028FF18_0x28ff18
#define sub_00281EE0_0x281ee0 sub_002900D0_0x2900d0
#define sub_00281EE0 sub_002900D0
#define sub_0028DDB0_0x28ddb0 sub_0029BFA0_0x29bfa0
#define sub_0028EC00_0x28ec00 sub_0029CDF0_0x29cdf0
#define sub_0028FED0_0x28fed0 sub_0029E0C0_0x29e0c0
#define sub_00291F80 sub_002A0170
#define sub_00291F80_0x291f80 sub_002A0170_0x2a0170
#define sub_00292150 sub_002A0340
#define sub_00292150_0x292150 sub_002A0340_0x2a0340
#define sub_002C8240_0x2c8240 sub_00363000_0x363000
#define sub_002D07A0_0x2d07a0 sub_0036B560_0x36b560
#define sub_002E0860_0x2e0860 sub_0037B610_0x37b610
#define sub_0032AFE0_0x32afe0 sub_00117F90_0x117f90
#define sub_0032AFE0 sub_00117F90
#define sub_0032BBF0_0x32bbf0 sub_00118BA0_0x118ba0
#define sub_0032DEF0_0x32def0 sub_0011AEA0_0x11aea0
#define sub_0032E140_0x32e140 sub_0011B0F0_0x11b0f0
#define sub_00330490_0x330490 sub_0011D440_0x11d440
#define sub_00335100_0x335100 sub_00122150_0x122150
#define sub_00335560_0x335560 sub_001225B0_0x1225b0
#define sub_00335D50_0x335d50 sub_00122DA0_0x122da0
#define sub_00335560 sub_001225B0
#define sub_00337940_0x337940 sub_00124990_0x124990
#define sub_003383F0_0x3383f0 sub_00125440_0x125440
#define sub_0033F630_0x33f630 sub_002C17A0_0x2c17a0
#define sub_0033F750_0x33f750 sub_002C18C0_0x2c18c0
#define sub_00341180_0x341180 sub_002C3580_0x2c3580
#define sub_00341180 sub_002C3580
#define sub_00352790_0x352790 sub_002D4D10_0x2d4d10
#define sub_003884A0_0x3884a0 sub_0030A390_0x30a390
#define sub_003B0DF0_0x3b0df0 sub_00332380_0x332380
#define sub_002B1CA0_0x2b1ca0 sub_0034CAC0_0x34cac0
#define sub_002B12B0_0x2b12b0 sub_0034C0D0_0x34c0d0
#define sub_002B1240_0x2b1240 sub_0034C060_0x34c060
#define sub_002B2A10_0x2b2a10 sub_0034D7C0_0x34d7c0
#define sub_002B13D0_0x2b13d0 sub_0034C1F0_0x34c1f0
#define sub_002B1380_0x2b1380 sub_0034C1A0_0x34c1a0
#define sub_003A90F0_0x3a90f0 sub_0032AC30_0x32ac30
#define sub_0037D090_0x37d090 sub_002FF4A0_0x2ff4a0
#define sub_00340E90_0x340e90 sub_002C3290_0x2c3290
#define sub_0031B0C0_0x31b0c0 sub_003B7DD0_0x3b7dd0
#define sub_00317A10_0x317a10 sub_003B4A70_0x3b4a70
#define sub_00336EA0_0x336ea0 sub_00123EF0_0x123ef0
#define sub_002B0600_0x2b0600 sub_0034B230_0x34b230
#define sub_0037FDE0_0x37fde0 sub_003021D0_0x3021d0
#define sub_003801B0_0x3801b0 sub_003025A0_0x3025a0
#define sub_0037F9A0_0x37f9a0 sub_00301D90_0x301d90
#define sub_0037FC30_0x37fc30 sub_00302020_0x302020
#define sub_00380130_0x380130 sub_00302520_0x302520
#define sub_0037B0A0_0x37b0a0 sub_002FD4B0_0x2fd4b0
#define sub_0037E770_0x37e770 sub_00300B60_0x300b60
#define sub_00328440_0x328440 sub_003C7330_0x3c7330
#define sub_00340910_0x340910 sub_002C2BB0_0x2c2bb0
#define sub_00340CE0_0x340ce0 sub_002C30E0_0x2c30e0
#define sub_0034C040_0x34c040 sub_002CE630_0x2ce630
#define sub_0034CF50_0x34cf50 sub_002CF540_0x2cf540
#define sub_00369790_0x369790 sub_002EBE20_0x2ebe20
#define sub_003BA1F0_0x3ba1f0 sub_0033E6D0_0x33e6d0
#define sub_003BA4A0_0x3ba4a0 sub_0033E980_0x33e980
#define sub_003BA890_0x3ba890 sub_0033ED70_0x33ed70
#define sub_003374A0_0x3374a0 sub_001244F0_0x1244f0
#define sub_003385E0_0x3385e0 sub_00125630_0x125630
#define sub_00340F50_0x340f50 sub_002C3350_0x2c3350
#define sub_00341130_0x341130 sub_002C3530_0x2c3530
#define sub_00340E50_0x340e50 sub_002C3250_0x2c3250
#define sub_00308900_0x308900 sub_003A5940_0x3a5940
#define sub_00308D60_0x308d60 sub_003A5DA0_0x3a5da0
#define sub_0037C270_0x37c270 sub_002FE680_0x2fe680
#define sub_0037C430_0x37c430 sub_002FE840_0x2fe840
#define sub_0037C0A0_0x37c0a0 sub_002FE4B0_0x2fe4b0
#define sub_00328060_0x328060 sub_003C6F50_0x3c6f50
#define sub_0022C1E0_0x22c1e0 sub_0023A4F0_0x23a4f0
#define sub_00292250_0x292250 sub_002A0440_0x2a0440
#define sub_0022CC40_0x22cc40 sub_0023AF50_0x23af50
#define sub_0039CEB0_0x39ceb0 sub_0031EB30_0x31eb30
#define sub_0033D4B0_0x33d4b0 sub_002BF500_0x2bf500
#define sub_0033D550_0x33d550 sub_002BF5A0_0x2bf5a0
