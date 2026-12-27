# ppmd7 -- vendored from the LZMA SDK 23.01

`Ppmd.h Ppmd7.h Ppmd7.c Ppmd7Enc.c Ppmd7Dec.c` and the headers they need
(`7zTypes.h Compiler.h CpuArch.h Precomp.h`), unmodified, from the LZMA SDK
23.01 (https://www.7-zip.org/a/lzma2301.7z, `C/`).  `CpuArch.c` is left out on
purpose: nothing here calls it (CpuArch.h is macros), and it needs
`7zWindows.h` on Windows, which the mingw build then lacks.

Licence: public domain.  "LZMA SDK is written and placed in the public domain
by Igor Pavlov"; its PPMd is "based on PPMd var.H (2001): Dmitry Shkarin :
Public domain" (DOC/lzma-sdk.txt, and the file headers).  The SDK says it is
compatible with inclusion in GPL code.

Used by `../car_comp.c`, the carousel's payload-compression backend.
