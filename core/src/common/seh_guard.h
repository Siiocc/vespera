/* Vespera - SEH-guarded raw memory primitives (pure C, see seh_guard.c). */
#ifndef VESPERA_SEH_GUARD_H
#define VESPERA_SEH_GUARD_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* All functions return 1 on success, 0 if a memory fault (access violation,
 * in-page error, guard page) was caught. Other exceptions propagate. */
int vsp_seh_memcpy(void* dst, const void* src, size_t size);
/* Same as vsp_seh_memcpy, but on a caught fault also reports the exception
 * code (EXCEPTION_ACCESS_VIOLATION, EXCEPTION_GUARD_PAGE, ...) and, when the
 * exception record carries one, the faulting data address (0 otherwise). */
int vsp_seh_memcpy_ex(void* dst, const void* src, size_t size, unsigned long* out_code, uintptr_t* out_fault_addr);
int vsp_seh_read_ptr(const void* const* src, void** out_value);
int vsp_seh_exchange_ptr(void** slot, void* new_value, void** out_old);
int vsp_seh_compare_exchange_ptr(void** slot, void* new_value, void* expected, void** out_observed);

#ifdef __cplusplus
}
#endif

#endif /* VESPERA_SEH_GUARD_H */
