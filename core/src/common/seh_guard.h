/* Vespera - SEH-guarded raw memory primitives (pure C, see seh_guard.c). */
#ifndef VESPERA_SEH_GUARD_H
#define VESPERA_SEH_GUARD_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* All functions return 1 on success, 0 if a memory fault (access violation,
 * in-page error, guard page) was caught. Other exceptions propagate. */
int vsp_seh_memcpy(void* dst, const void* src, size_t size);
int vsp_seh_read_ptr(const void* const* src, void** out_value);
int vsp_seh_exchange_ptr(void** slot, void* new_value, void** out_old);
int vsp_seh_compare_exchange_ptr(void** slot, void* new_value, void* expected, void** out_observed);

#ifdef __cplusplus
}
#endif

#endif /* VESPERA_SEH_GUARD_H */
