A minimal PS1 SDK for building ps1-tests' programs (work/ref/ps1-tests, MIT) with clang + ld.lld, so they run on
the PS1 layer (ps1/tests/ps1.mk ps1tests). Our own code (Unlicense): BIOS call stubs, crt0, a few libc headers,
the GTE helpers, an ELF -> PS-X EXE writer, and mips1fix.py, which puts a nop after every load in clang's
assembly (LLVM doesn't keep MIPS I load delays; its delay-slot filler is turned off, so no load is in a slot).
Only what the programs we run need is here: psn00bsdk's libgpu/libetc are not (tests that need them aren't run).
