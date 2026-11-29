# sse2neon

`sse2neon.h` is [DLTcollab/sse2neon](https://github.com/DLTcollab/sse2neon) v1.9.1, unchanged
(sha256 `78632498a57bf7e080e84cb8d74c47ce93b204cece77eab79de2908eb8bc92ed`). MIT, see `../licenses/sse2neon-MIT.txt`.

Used only on Apple arm64 (the CMake Apple branch). `x86shim/` holds one-line stand-ins for the x86 intrinsic headers
(`<xmmintrin.h>`, `<smmintrin.h>`, ...) so sources that include them directly compile unchanged on arm64.
