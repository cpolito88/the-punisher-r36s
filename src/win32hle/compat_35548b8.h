/* punisher-port: compatibility of win32hle (pcrecomp ef3f0da) with the recomp32 headers of pcrecomp 35548b8
 * + R36S patches, which our lifting uses. The SSE state is called V128 in those headers (recomp_simd.h).
 * Included with -include in every win32hle file. */
#pragma once
#include "recomp_types.h"
#include "recomp_simd.h"
typedef V128 xmm_t;
