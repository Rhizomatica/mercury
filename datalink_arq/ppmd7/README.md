# ppmd7 -- vendored from the LZMA SDK 23.01

`Ppmd.h Ppmd7.h Ppmd7.c Ppmd7Enc.c Ppmd7Dec.c` and the headers they need
(`7zTypes.h Compiler.h CpuArch.h CpuArch.c Precomp.h`), unmodified, from the
LZMA SDK 23.01 (https://www.7-zip.org/a/lzma2301.7z, `C/`).

Licence: public domain.  "LZMA SDK is written and placed in the public domain
by Igor Pavlov"; its PPMd is "based on PPMd var.H (2001): Dmitry Shkarin :
Public domain" (DOC/lzma-sdk.txt, and the file headers).  The SDK says it is
compatible with inclusion in GPL code.

Used by `../car_ppmd.c`, the carousel's payload-compression backend.
