// The built-in cheat list (cheats-1211), generated from the tested RAM-data codes; cheats_list.h
// includes it as a raw string. Do not edit by hand.
R"PNACH(// Tales of the Abyss (USA) - built-in cheats of the PC port (built into toa.exe and the launcher).
// toa.exe turns on the sections named in toa.ini [Cheats] Builtin (ids below); the launcher's Cheats page writes it.
// Only codes that change game data are here; codes that patch game instructions cannot work in the recompiled port.
gametitle=Tales of the Abyss (USA) [14FE77F7]

[Misc/Max Grade]
// id: max-grade
// note: Grade 9,999,999, also in the Grade Shop.
patch=1,EE,2070F91C,extended,0098967F

[Misc/Max Gald]
// id: max-gald
// note: 9,999,999 Gald.
patch=1,EE,206D2C10,extended,0098967F

[Misc/All titles]
// id: all-titles
// note: For every character.
patch=1,EE,206D2F04,extended,003FFFFE
patch=1,EE,206D3254,extended,0003FFFE
patch=1,EE,206D35A4,extended,0000FFFE
patch=1,EE,206D38F4,extended,0000FFFE
patch=1,EE,206D3C44,extended,0003FFFE
patch=1,EE,206D3F94,extended,00007FFE

[Misc/All artes]
// id: all-artes
// note: Natalia and Tear also get one extra arte each.
patch=1,EE,206D2F9C,extended,FFFFFFFF
patch=1,EE,206D32EC,extended,FFFFFFFF
patch=1,EE,206D363C,extended,FFFFFFFF
patch=1,EE,206D398C,extended,FFFFFFFF
patch=1,EE,206D3CDC,extended,FFFFF7FF
patch=1,EE,206D402C,extended,FFFFFF7F
patch=1,EE,206D437C,extended,FFFFFFFF

[Misc/C.Core Tutti for everyone]
// id: core-tutti
patch=1,EE,406D2F80,extended,000700D4
patch=1,EE,00000079,extended,00000000

[Items/Item limit 99]
// id: item-limit-99
// note: Carry up to 99 of each item. A save made with it keeps the limit.
patch=1,EE,006D2C3E,extended,00000063

[Items/All consumables and herbs]
// id: items-consumables
// note: 15 of each.
patch=1,EE,406D2C40,extended,000A0001
patch=1,EE,0F0F0F0F,extended,00000000
patch=1,EE,106D2C68,extended,00000F0F

[Items/All food]
// id: items-food
// note: 15 of each.
patch=1,EE,006D2C73,extended,0000000F
patch=1,EE,406D2C74,extended,00090001
patch=1,EE,0F0F0F0F,extended,00000000
patch=1,EE,106D2C98,extended,00000F0F
patch=1,EE,006D2C9A,extended,0000000F

[Items/All armor]
// id: items-armor
// note: 15 of each.
patch=1,EE,406D2D90,extended,001A0001
patch=1,EE,0F0F0F0F,extended,00000000
patch=1,EE,006D2DF8,extended,0000000F

[Items/All trade goods]
// id: items-trade
// note: 15 of each.
patch=1,EE,006D2CBD,extended,0000000F
patch=1,EE,106D2CBE,extended,00000F0F
patch=1,EE,406D2CC0,extended,000F0001
patch=1,EE,0F0F0F0F,extended,00000000
patch=1,EE,006D2CFC,extended,0000000F

[Items/All doll accessories]
// id: items-dolls
// note: 15 of each.
patch=1,EE,406D2D84,extended,001A0001
patch=1,EE,0F0F0F0F,extended,00000000

[Items/All weapons]
// id: items-weapons
// note: 15 of each, without catalyst weapons and key items.
patch=1,EE,006D2CFD,extended,0000000F
patch=1,EE,106D2CFE,extended,00000F0F
patch=1,EE,406D2D00,extended,00080001
patch=1,EE,0F0F0F0F,extended,00000000
patch=1,EE,106D2D20,extended,00000F0F
patch=1,EE,006D2D22,extended,0000000F
patch=1,EE,006D2D25,extended,0000000F
patch=1,EE,406D2D28,extended,00070001
patch=1,EE,0F0F0F0F,extended,00000000
patch=1,EE,106D2D44,extended,00000F0F
patch=1,EE,406D2D48,extended,00070001
patch=1,EE,0F0F0F0F,extended,00000000
patch=1,EE,106D2D64,extended,00000F0F
patch=1,EE,006D2D66,extended,0000000F
patch=1,EE,406D2D68,extended,00060001
patch=1,EE,0F0F0F0F,extended,00000000
patch=1,EE,106D2D80,extended,00000F0F
patch=1,EE,006D2D82,extended,0000000F

[Items/All accessories]
// id: items-accessories
// note: 15 of each, without key items.
patch=1,EE,006D2DF9,extended,0000000F
patch=1,EE,106D2DFA,extended,00000F0F
patch=1,EE,406D2DFC,extended,00150001
patch=1,EE,0F0F0F0F,extended,00000000
patch=1,EE,106D2E50,extended,00000F0F
patch=1,EE,006D2E53,extended,0000000F
patch=1,EE,406D2E54,extended,00070001
patch=1,EE,0F0F0F0F,extended,00000000

[Items/All FS Chambers]
// id: items-fs-chambers
// note: 98 of each.
patch=1,EE,006D2CB9,extended,00000062
patch=1,EE,106D2CBA,extended,00006262
patch=1,EE,006D2CBC,extended,00000062

[Items/All Capacity Cores]
// id: cores-all
// note: One of each. They do not count for the Collector Book.
// choice: cores
patch=1,EE,006D2C9B,extended,00000001
patch=1,EE,406D2C9C,extended,00070001
patch=1,EE,01010101,extended,00000000
patch=1,EE,006D2CB8,extended,00000001

[Items/No Capacity Cores]
// id: cores-none
// note: Removes them, for example to open a chest that holds one.
// choice: cores
patch=1,EE,006D2C9B,extended,00000000
patch=1,EE,406D2C9C,extended,00070000
patch=1,EE,00000000,extended,00000000
patch=1,EE,006D2CB8,extended,00000000

[Battle/Overlimit gauge always full]
// id: overlimit-full
patch=1,EE,406D3210,extended,000700D4
patch=1,EE,000003E8,extended,00000000

[Battle/999,999 EXP for everyone]
// id: exp-75
// note: Level 75 at once. Turn off to gain EXP again.
// choice: exp
patch=1,EE,406D2F08,extended,000700D4
patch=1,EE,000F423F,extended,00000000

[Battle/3,000,000 EXP for everyone]
// id: exp-105
// note: Level 105 at once. Turn off to gain EXP again.
// choice: exp
patch=1,EE,406D2F08,extended,000700D4
patch=1,EE,002DC6C0,extended,00000000

[Records/Save count stays at 0]
// id: rec-saves-0
patch=1,EE,206D49B0,extended,00000000

[Records/Play time stays at 0:00]
// id: rec-playtime-0
patch=1,EE,206D2C14,extended,00000000
patch=1,EE,206D2C18,extended,00000000

[Records/Record: total play time 0]
// id: rec-total-time-0
patch=1,EE,206D49A8,extended,00000000
patch=1,EE,206D49AC,extended,00000000

[Records/Record: no damage taken]
// id: rec-damage-0
patch=1,EE,206D49D8,extended,00000000

[Records/Record: 9,999 enemies defeated]
// id: rec-kills-9999
patch=1,EE,406D4A28,extended,00070001
patch=1,EE,0000270F,extended,00000000
)PNACH"
