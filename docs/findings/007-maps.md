# 007: Maps, the map change and battles

## Status (handoff)

Done (2026-11-01, Windows PC):

- `warp-test/warp.py` classifies a warp as `ok`, `battle` (mode +0x3AC turned 8; the note gives formation and
  stage), `redirect` (ended on another map, named in the note), `timeout` or `crash`. `--battles` starts battle
  formations from free roam through the battle request (below), reloading the state with `!load` between them.
  `warp-test/trace.py` prints map, mode and overlay changes of one warp with screenshots.
  `guest-watch/watch.py --reads` also catches reads.
- Results (run folders in `warp-test/state/` on the Windows PC). Speeds are low throughout because
  other sessions ran `toa.exe` at the same time.
  - Full map run before the new classes (`run-20261101-200952`): 614 maps, 597 ok, 17 timeout.
  - Those 17 again with the final classes (`run-20261101-220737`): 12 ok, 3 battle, 2 redirect. Results per map
    change from run to run.
  - Test and developer maps 0-24, 623-649 (`run-20261101-215725`): 45 ok, 7 battle (from `testmap`'s stand-ins).
  - 147 sampled formations (`run-20261101-221300`): 146 ok, 1 timeout (616: the mode write was lost on a busy
    machine; `warp.py` now repeats it, and 616 passed twice after that), 0 crash, 0 log problems, 0 new VU1 images.
- Port bug found: the SKIT overlay's frame function 0x64B900 was missing from the `ovl_skit` function map, so the
  game ended when SKIT loaded (see the list under "The map change"). Fixed (2026-11-01, `skit-hle`) and checked on
  the Linux toa (2026-11-02, below). The cause: `tools/funcmap.py` skipped at most 9 zero words back to the previous
  function's end, and an overlay's text starts with 0x40 bytes of zeros. A function right after them is taken only
  through its stack frame set-up; SKIT's first function is a leaf (`jr $ra`), so 0x64B900 stayed inside the padding
  "function" 0x64B8C0. The main executable builds 0x64B900 for every overlay (lui/addiu at 0x00119748); BTL, FIELD
  and SFD start there with a stack frame. Now a start with nothing but zeros back to its section's start is a
  function start. Of the five maps only SKIT's changed: +0x64B900, generated as `skit_sub_0064B900` in slot 16 of
  `g_ps2RecompiledFunctionTable_skit`.
  `rejected.sh` (`funcmap.py --rejected`) lists every pointer or call target a map leaves
  out, with its source and reason: no `padding` case is left; the rest are values inside functions or delay slots.
  `hle-check/overlay_targets.py` checks that each group of the main executable's references to overlay code (one
  branch of the main loop serves one overlay: SKIT's at 0x00119720-0x00119784 calls init 0x64B9B0 and exit 0x64B980
  and sets the per-frame functions 0x64B900/0x64B910/0x64B940/0x64B950 at +0x3A8/+0x3A4/+0x3A0/+0x39C) fits one
  overlay's map: it flags the old SKIT map and passes now.
- The overlay the port calls SKIT (`ov_PDVD_skit_US.ovl`, id 2) holds minigames, not the conversation skits: the
  main loop runs it in mode 0x12 (an arcade minigame: SCORE / HIGH SCORE, Start / How to play / Records / Exit;
  per-frame function 0x64B900) and mode 0x13 (casino poker; 0x670FE0, init 0x671090). The event interpreter's
  command at 0x00249360 (in 0x00248DD0) sets one of them (0x13 when its argument is 1), the old mode into +0x3AE.
  Conversation skits do not load it (the entrance hall's skit played on Windows before the fix).
- Checked on the Linux toa (2026-11-02, `hle-check/skit_probe.py`): writing mode 0x12 (old mode 0x8006 into +0x3AE)
  from `garden-bridge.state` loads SKIT and runs 0x64B900 every frame, 18 s at full speed (295 M EE cycles/s), the
  minigame's title on screen, no `missing-target` or other problem line; mode 0x13 shows the poker table. Saved
  `build/states/minigame-arcade.state` and `minigame-poker.state` (each loads straight into its screen).
  `cas_d08` from `garden-bridge.state` with warp-test's start point (0,0,0) ends in a battle 0.76 s after arrival
  in every Linux run (3 of 3); start points 500 away avoid it except +z (3 of 4), but nothing loads SKIT within 25 s,
  so what started mode 0x12 there on Windows is open.
- Checked on the Windows PC (2026-11-02, toa.exe 06:28, `hle-check/state/pc/skit-20261102-084608`): the same
  `play` run loads SKIT at 2.98 s and keeps it loaded, the minigame's title on screen, 0 problem lines.

Next:

1. Done (2026-11-02, see above): the same check on the Windows PC
   (`python tools\local\hle-check\skit_probe.py play --state build\states\garden-bridge.state --pad "2:!poke 6D2C0C 80060012" --secs 20 --exe build\bin-clang\toa.exe`).
2. Run all formations (`warp.py --battles`, about 3 h) and a full map run with the new classes (about 75 min).
3. Optional: other stages (`--stage`); visit the 35 unlisted packages (e.g. `GRA_D00`) by pointing a package-less
   id's name at them; find out whether `oCSelectWindowDebug` and the other debug classes can be opened.

`warp-test`, `guest-watch` and `boot-test` are Windows-only (Win32 debugger and `ReadProcessMemory`, `PrintWindow`).
On Linux they need another way to read the game's memory (e.g. `/proc/<pid>/mem`) and to take screenshots.

How Tales of the Abyss (USA, SLUS-21386) names its maps, changes between them and starts a battle, as far as the
port's test tools use it (`warp-test`, local). Addresses are guest (EE) addresses; `gp` is
0x005DD4F0.

## Map ids and names

A map is a number from 0 to 649. `*(gp-0x59E0)` points to a table of 650 entries of 20 bytes; the first word of an
entry points to the map's name, which is also the name of its package in `TO7MAP.CVM` (`<name>.PKB`, upper case),
the second to the name shown on arrival. Names start with an area code and a kind: `_t` town or field, `_d` dungeon,
`_i` interior. Examples:

| Id | Name | Place |
|---|---|---|
| 0 | `testmap` | a test town (see below) |
| 1-29 | `xx0_event` ... `xx3_prokion` | test maps ("Main -debug", "Battle -Debug", ...) |
| 30 | `system_01` | "System 01 -Debug" |
| 33 | `aji_d01` | Isle of Feres |
| 60 | `ani_t01e` | Engeve |
| 73 | `cap_t05` | Fabre Manor garden, Baticul |
| 98, 100, 103 | `cap_i06_00`, `cap_i06_02`, `cap_i06_05` | Fabre Manor rooms (103: Luke's room) |
| 313 | `gle_d00` | Tataroo Valley |
| 623-647 | `_aiuchi`, `_tanaka`, `_k`, ... | developer maps ("Aiuchi -Debug", ...) |
| 642 | `_custom` | "Clear Data" |
| 648 | `title` | |
| 649 | `_special_encount` | "SP Encount -Debug": some scripted battles run on it |

The world map is 8000, outside the table.

53 ids have no package on the disc: all the test maps 1-29 and the developer maps 623-647 but `_custom`. Changing to
one of them loads `testmap` instead. 35 files in `TO7MAP.CVM` have no id, among them `GRA_D00`-`GRA_D04`,
`ORG_I03_00`-`_07`, `TUN_D01E`-`TUN_D06`, `MYU_D07`, `SOU_D15` and `MAP.PKF`.

## The map change

`*(gp-0x5CE8)` points to the game's system object (0x006D2860 in every session so far). Its fields:

| Offset | Meaning |
|---|---|
| +0x3AC | mode (16 bits, 0x8000 once running): 6 field, 8 battle, 9 world map, 0x12 and 0x13 the SKIT overlay's minigames (the main loop's switch at 0x00118D30, 21 cases, table 0x00569550); +0x3AE holds the previous one |
| +0x3C4 | next map |
| +0x3C8 | change counter: the field starts a map change when it moves |
| +0x3CC, +0x3D0, +0x3D4 | start point on the next map (x, y, z, floats) |
| +0x3D8 | facing on the next map (float, degrees) |

The current map is at 0x005D7AE0 (`gp-0x5A10`); the field copies the next map there when it changes (0x002160B0).
`SetNextMap` (0x002303A0, called by the event commands at 0x002B1240-0x002B1380, by the event script's `SYSTEM_`
commands at 0x00248DD0 and others) compares the area codes of the old and new map, writes +0x3C4 and adds one to
+0x3C8. After a battle the game sets the field map again itself, so a map written during a battle is replaced.

Writing +0x3C4, the start point and +0x3C8 from outside (the pad FIFO's `!poke`) changes the map from free roam
within about a second; a start point of (0, 0, 0) lies inside most maps. What such a warp can run into:

- Enemies that see the party run at it, and some stand near the origin: from the garden, `aji_d01` (33) ends in a
  battle (formation 347 on stage 97) about a second after it loaded, every time so far. For most maps it depends on
  where the enemies happen to be: of 15 dungeons that ended in a battle in one full run, none did in a second run
  over them and 3 in a third (`cas_d08` formation 143, `kin_d03e` 413, `mir_d05` 200).
- A warp can also end on another map: `san_d06` (480) on `san_d05` (479), `myu_d05` (427) on `myu_d02` (424),
  `fon_d12` (285) on `fon_d07` (280); each in some runs only.
- The port crashes when the SKIT overlay (id 2) is loaded: seen on `cas_d08` (114) about 4 s after arrival and
  once on `testmap` (reached as `xx1_dungeon`) about 8 s after arrival. The main loop calls `*(+0x3A8)` of the
  system object every frame (0x0011A448); with SKIT loaded that is 0x0064B900, a leaf `jr $ra` after 0x40 bytes of
  nops at the start of the overlay's text, and the function map has no entry there
  (`[guest-branch:missing-target] ... target=0x64b900`): the minigame mode 0x12. Fixed in `tools/funcmap.py`
  (2026-11-01, see Status).

## Battles

A battle starts from an event command; the three that do (0x0024C070, 0x0024C2C0 and 0x0024C790, the last one
`enemy_encount`, run when an enemy on the field touches the party) call 0x00215310 with a formation, a stage and
flags. It fills the battle request `*(gp-0x5CE4)` (0x00BD0C80 in every session so far) and sets the mode to 8:

| Offset | Meaning |
|---|---|
| +0x4 | flags (an enemy contact sets 1; the battle clears it) |
| +0x8 | stage: the battle's background, 0-127 |
| +0xC | formation, 0-989 |
| +0x14 | 0x57 in the opening's scripted battles, 0 for enemy contact |

An enemy on the field carries its stage at +0x876 and its formation at +0x874 (16 bits each). The main loop then sets
the mode to 0x8008 (0x00119298) and loads the BTL overlay (id 1), which reads the request: `*(gp-0x4E10)` is the
battle's work area, whose +0x5E8 points to the formation table, +0x5EC to the formation's entry and +0x5F0 holds its
number (0x0064FB5C-0x0064FB78). A field battle keeps the current map; only some scripted ones change it to 649.

The formation table has 990 entries of 64 bytes, each starting with `BTEG`: +4 the number of enemies, +5 the number
of kinds, +0x18 the kinds' enemy ids (16 bits each). Formation 20 is the opening's training fight (with Van, against
the Training Dummy), 347 two Ligan, a Knight Replica and a Rune Replica, 3 Lesser Pan, Pan and Great Pan. The
stages are file 9 of the battle's archive (`*(work + 0x6C)`): 128 offsets, 101 of them used (stage 0 starts at
offset 0); an empty slot shows stage 0x77 (0x00651FE0). Stage 0 is a meadow, 0x27 the Fabre Manor garden, 0x61 the
ruins of `aji_d01`.

Writing a formation and a stage into the request and 8 into the mode (the old mode into +0x3AE) from free roam (the
pad FIFO's `!poke`) starts that battle at once; `warp-test --battles` does so for every formation. Of a sample of 147
formations (every 7th and a few more, on stage 0x27 from the garden state, `run-20261101-221300`) 146 started; 616
did not on a busy machine but did in two later runs. No crash, no new log problem and no VU1 code the interpreter
had to run.

## Test and developer maps

What a warp shows (`warp-test` runs `run-20261101-215725` for 0-24 and 623-649, `run-20261101-200952` for 25-30):

| Id | Name | Shown on arrival | Package | What it shows |
|---|---|---|---|---|
| 0 | `testmap` | `--------------` | 1.3 MB | a town square by a canal with stand-ins for the cast (Luke, a blonde girl in white, an old man, ...); some notice the party and run at it: a battle with formation 4, 5 or 8 on stage 0 (8: a Ribbit and three Polwigle) |
| 1-29 | `xx0_event` ... `xx3_prokion` | "Main -debug", "System text -Debug", "Battle -Debug", "Skit -Debug", "Shop -Debug", "Effect -Debug", "Sound 01-03 -Debug", "Town - 00-10 Debug", "Dungeon -Debug", "Indoor -Debug", "Field -Debug", "Character -Debug", "Monster -Debug", "Motion -Debug", "Creek & River -Debug", "Minryu -Debug", "Prokion -Debug" | none | `testmap` |
| 30 | `system_01` | "System 01 -Debug" | 84 KB | black |
| 623-647 | `_aiuchi` ... `_tanaka` | "<surname> -Debug" ("Aiuchi -Debug", ..., "Tanaka -Debug") | none (but 642) | `testmap` |
| 642 | `_custom` | "Clear Data" | 646 KB | a round paved court; the party leader is drawn as a black silhouette |
| 648 | `title` | "Title -Debug" | 2.2 MB | the title screen's 3D backdrop, without logo and menu |
| 649 | `_special_encount` | "SP Encount -Debug" | 47 KB | black |

No map select, event or battle test room is left on the disc: the developer maps' packages are gone and the test
maps all fall back to `testmap`, whose stand-ins only start ordinary battles (formations 4, 5 and 8). The executable
still names debug classes (`oCSelectWindowDebug`, `CFontDebugMenu`, `SkDebug`); whether any code path opens them is
not known. For battle tests, `warp-test --battles` starts any formation directly.
