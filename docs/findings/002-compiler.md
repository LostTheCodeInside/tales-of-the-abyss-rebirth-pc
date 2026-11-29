# 002: The game's compiler

The game code was built with Metrowerks CodeWarrior for PlayStation 2, C/C++ compiler (`mwccps2`)
**3.0.1, a build from 44 (2003-03-25) to 103 (2004-05-28)**, with `-O4`. Real functions of the retail
executable compile to identical bytes with those builds. So matching decompilation is possible.

## Method

1. Fingerprint of the retail code (`SLUS_213.86`, 0x100000 to 0x5D0530): 7,134 function prologues, every
   frame 16-byte aligned. `ra` is saved with `sd` at the top of the frame (6,776 times) and the saved registers
   mostly with `sq` (13,037), the Metrowerks shape. A smaller group saves them with `sd` (4,073), the GCC
   shape of the Sony and middleware libraries.
2. 21 `mwccps2` builds, from 2.3.3 (2000-09-06) to 3.0.1 build 210 (2006-03-08), from decomp.me's compiler
   collection, run with wibo in a container without network.
3. C sources written for small retail functions, compiled with each build; the object code is compared with
   the retail bytes, relocated fields masked.

## Results (`-O4`)

| Retail function | Source | Identical with |
|---|---|---|
| 0x0011A930 | a C++ destructor with an empty body | 3.0 (2001-11-26) to 3.0.1 build 103 |
| 0x0020BE70 | a check on a field, a second call, return the object | **3.0.1 builds 44 to 103** (7 builds) |

```c
typedef struct T { char pad[0x18]; int f18; } T;
extern int func_00232F80(int);
extern void func_00232EC8(T *, void *);

T *func_0020BE70(T *self, void *x)
{
    if (func_00232F80(self->f18))
        func_00232EC8(self, x);
    return self;
}
```

Builds 145 and 151 differ by one instruction (`bne` against `bnel`); older builds lay out the blocks
differently.

## Notes

- The `.comment` string `MW MIPS C Compiler (2.4.1.01)` does not name the build: builds 44 to 103 write
  `(3.0.0)` into their objects. The retail string comes from another object in the link (2.4, 3.0, 3.0.1 and
  3.0.3 builds carry it).
- Not known yet: which of the seven builds, other flags, and how much of the program is library code built
  with GCC.
