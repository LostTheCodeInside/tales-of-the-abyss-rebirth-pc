# 001: Disc layout and the code overlays

Disc: *Tales of the Abyss* (USA), SLUS-21386, version 1.00, one DVD-5 track of 4,048,191,488 bytes. It is
Redump disc 3798 (SHA-1 `ee645c3a336cebb2a087bcbf7ef47f8d437d5533`); `tools/disc.py check` tests this.

## Files

ISO9660 with 16 files, all in the root:

| LBA | Bytes | File | Contents |
|---:|---:|---|---|
| 282 | 278,305 | `IOPRP300.IMG` | IOP replacement modules |
| 418 | 17,216 | `CEI.IRX` | IOP module |
| 427 | 21,680 | `PFM.IRX` | IOP module |
| 438 | 12,336 | `SDM.IRX` | IOP module |
| 445 | 386,048 | `IRXARC.BIN` | archive of IOP modules |
| 634 | 57 | `SYSTEM.CNF` | boots `cdrom0:\SLUS_213.86;1` |
| 635 | 784,459,776 | `TO7MOV.CVM` | 30 Sofdec movies (`.SFD`) |
| 383,672 | 141,516,800 | `TO7SE.CVM` | sound (`.SKT` 538, `.SE2` 158) |
| 452,772 | 306,843,648 | `TO7ROOT.CVM` | common data: `.TXD` 112, `.SLZ`, `.SPB`, `.BIN`, `.DAT`, the four code overlays |
| 602,598 | 640,004,096 | `TO7EV.CVM` | events (`.PAC`, `.TM2`, `.DBS`, `.RPX`, `.HAD`, `.RCP`, `.AFS`) |
| 915,100 | 537,612,288 | `TO7MAP.CVM` | maps (`.PKB` 631) |
| 1,177,606 | 264,992,768 | `TO7BTL.CVM` | battle (`.SLZ`, `.ABN`, `.BIN`, `.AFS`) |
| 1,306,997 | 623,396,864 | `TO7BGM.CVM` | music (`.ADX` 136, `.SQ`/`.HD`/`.BD`) |
| 1,611,390 | 155,394,048 | `TO7NPC.CVM` | characters (`.NPC` 991, `.KKD` 51) |
| 1,687,266 | 566,593,536 | `TO7FIELD.CVM` | field (`.PKF`, `.TXD`, `.BIN`, `.ENC`) |
| 1,963,923 | 5,077,840 | `SLUS_213.86` | main executable |

The `.CVM` files are CRI ROFS archives. Each holds a plain ISO9660 image at byte 0x1800 (after the `CVMH`
and `ZONE` headers), not scrambled, with every file in its root.

## Main executable

- ELF, entry 0x00100008, no symbols (`.symtab` is empty).
- One loadable segment at 0x00100000: 0x4D7800 bytes from the file, 0x54B880 in memory (bss up to 0x0064B880).
- Four more segments at 0x0064B880 with no file data, one per overlay and sized for it (0x84D00, 0x32880,
  0x79280, 0x53600, in overlay id order 1 to 4), and an empty one at 0x006D0580, the end of the largest.
- `.comment`: `MW MIPS C Compiler (2.4.1.01)|PlayStation2|` ([002](002-compiler.md)).

## Code overlays (`MWo3`)

`OV_PDVD_{BTL,SKIT,FIELD,SFD}_US.OVL` in `TO7ROOT.CVM`. The whole file, header included, is loaded at
0x0064B880: text starts at 0x0064B8C0, data follows it, bss follows the file. Header, little-endian:

| Offset | Field |
|---|---|
| 0x00 | magic `MWo3` |
| 0x04 | overlay id |
| 0x08 | load address, 0x0064B880 |
| 0x0C | text size |
| 0x10 | data size |
| 0x14 | bss size |
| 0x18, 0x1C | start and end of a table of pointers to 0x60-byte records in data (purpose not known yet) |
| 0x20 | name, NUL-terminated, 32 bytes |

| Id | File | Text | Data | Bss | Table entries |
|---:|---|---:|---:|---:|---:|
| 1 | `OV_PDVD_BTL_US.OVL` | 0x75540 | 0xCE80 | 0x2900 | 288 |
| 2 | `OV_PDVD_SKIT_US.OVL` | 0x29A40 | 0x8A00 | 0x400 | 25 |
| 3 | `OV_PDVD_FIELD_US.OVL` | 0x736C0 | 0x5A80 | 0x100 | 5 |
| 4 | `OV_PDVD_SFD_US.OVL` | 0x3B6C0 | 0x6300 | 0x11C00 | 0 |

Evidence:
- 0x40 + text + data is the file size for all four, and 0x40 + text + data + bss is the size of the matching
  segment in the main executable.
- With the header loaded, the `jal` targets inside an overlay land on `addiu sp, sp, -N` (BTL: 2,979 of
  5,607; SFD: 1,572 of 2,611). Without it, they mostly do not (246 and 224).
- The table entries all point into data, 0x60 bytes apart; none points into text, so they are not
  constructor lists.

All four overlays use the same addresses, so the port has to tell them apart at run time by the id in the
header at 0x0064B884.

## Middleware

RenderWare Graphics (PS2All VU1 pipeline, `.TXD`), CRI ADX 2.60, Sofdec (`.SFD`, decoded with the IPU), CRI
AFS archives, Namco SLZ compression. Sony libraries from SDK 3.0.2, built with GCC 2.96.
