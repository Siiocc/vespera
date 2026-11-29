/* safe_read_stress - pure-C SEH helpers (no C++ objects, see CLAUDE.md rule 4).
 *
 * These model code *outside* Vespera: the host's own guard-page tripwire and
 * two naive reader baselines. Vespera's reads go through LocalMemoryAccessor. */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "seh_probe.h"

static int record_code(unsigned long code, unsigned long* out) {
    *out = code;
    return EXCEPTION_EXECUTE_HANDLER;
}

/* Host tripwire: touch one byte, report the exception code (0 = no fault). */
unsigned long srs_host_probe(const volatile unsigned char* p) {
    unsigned long code = 0;
    __try {
        (void)*p;
    } __except (record_code(GetExceptionCode(), &code)) {
    }
    return code;
}

/* Naive reader: dereference under SEH, nothing else. Returns 1 on success,
 * 0 on a caught fault (code in *out_code). */
int srs_seh_read_u32(const volatile unsigned int* p, unsigned int* out, unsigned long* out_code) {
    unsigned long code = 0;
    __try {
        *out = *p;
        return 1;
    } __except (record_code(GetExceptionCode(), &code)) {
    }
    *out_code = code;
    return 0;
}
