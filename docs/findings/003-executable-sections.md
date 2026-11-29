# 003: Sections of the main executable

`SLUS_213.86` has one unnamed section, flagged read/write/execute, over its whole loaded image (0x00100000 to
0x005D7800). It holds EE code, VU microcode and data alike. Fed as it is, the recompiler decoded 1.9 MB of
data as one function (`sub_003F0EB0`, 3,517 unknown instructions), found 4,949 functions and took 11 minutes.

`tools/prep_elf.py` writes the same file with a section header table for these ranges; the program headers
and every loaded byte stay as they are:

| Range | Section | Evidence |
|---|---|---|
| 0x00100000-0x003C4030 | `.text` | dense code up to a function's delay slot at 0x003C402C |
| 0x003C4030-0x003C4080 | `.data` | zero padding |
| 0x003C4080-0x003EFE40 | `.vutext` | VU microcode: 15,984 VU NOPs (upper 0x000002FF, lower 0x8000033C), no EE prologue, no `jal` |
| 0x003EFE40-0x003F0078 | `.data` | the libgraph tag `PsIIlibgraph3000`, pointer tables, 0xFFFFFFFF fill |
| 0x003F0078-0x003F0350 | `.text` | Sony kernel setup code (`mtc0`, `tlbwi`) |
| 0x003F0350-0x003F06E8 | `.data` | its syscall patch table (number, kernel address) and TLB entry table |
| 0x003F06E8-0x003F15A0 | `.text` | code |
| 0x003F15A0-0x005C9000 | `.data` | data and strings: no `jr ra` in 1.9 MB; VU microcode inside DMA data (46,652 VU NOPs) |
| 0x005C9000-0x005D0540 | `.text` | functions listed by the pointer table at 0x005D0540 (likely static initialisers) |
| 0x005D0540-0x005D7800 | `.data` | that table and more data |
| 0x005D7800-0x0064B880 | `.bss` | the rest of the segment's memory size |

`.vutext` is kept out of EE function discovery by the recompiler.

## Result

With these sections the recompiler finds 7,744 functions, meets no unknown instruction and writes 92 MB of
C++ (7,747 files) in 27 seconds. A sample of the generated files compiles with MSVC against the runtime headers.

## Open

- The executable has 9,017 `jr ra`, more than the 7,744 functions found. The recompiler merges functions that
  are only reached through pointers into the function before them, and a call through such a pointer stops the
  game (the first boot stopped at 0x003403B0, a leaf function whose only reference is the word at 0x005D2088).
  `tools/funcmap.py` now gives the recompiler a function map: every pointer in the data sections, or built by a
  `lui`/`addiu` pair, whose target looks like a function start (a stack frame set-up, or the first instruction
  after a `jr`/`j`, its delay slot and padding). A false start inside a function only splits it: the recompiler
  turns branches across the split into entries of the other part.
- 3,078 indirect jumps are not resolved statically; they go through the runtime's dispatch table.
