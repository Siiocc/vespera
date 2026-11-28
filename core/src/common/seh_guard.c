/*
 * Vespera - SEH-guarded raw memory primitives.
 *
 * Deliberately written in plain C: functions using __try/__except must not
 * contain C++ objects with destructors (MSVC error C2712). The C++ wrappers in
 * accessor_local.cpp / hook_manager.cpp turn the return codes into Result<T>.
 */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <string.h>

#include "seh_guard.h"

static int vsp_is_memory_fault(unsigned long code)
{
    return code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR ||
           code == EXCEPTION_GUARD_PAGE || code == EXCEPTION_DATATYPE_MISALIGNMENT;
}

int vsp_seh_memcpy(void* dst, const void* src, size_t size)
{
    __try {
        /* volatile byte loop for tiny sizes keeps the compiler from hoisting
         * the access out of the guarded region; memcpy for the rest. */
        if (size <= 16) {
            volatile unsigned char* d = (volatile unsigned char*)dst;
            const volatile unsigned char* s = (const volatile unsigned char*)src;
            size_t i;
            for (i = 0; i < size; ++i) {
                d[i] = s[i];
            }
        } else {
            memcpy(dst, src, size);
        }
        return 1;
    } __except (vsp_is_memory_fault(GetExceptionCode()) ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return 0;
    }
}

typedef struct VspFaultInfo {
    unsigned long code;
    uintptr_t address;
} VspFaultInfo;

static int vsp_capture_memory_fault(const EXCEPTION_POINTERS* info, VspFaultInfo* fault)
{
    const EXCEPTION_RECORD* rec = info->ExceptionRecord;
    if (!vsp_is_memory_fault(rec->ExceptionCode)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    fault->code = rec->ExceptionCode;
    /* AV / in-page / guard-page records: [0] = access kind, [1] = address. */
    fault->address = rec->NumberParameters >= 2 ? (uintptr_t)rec->ExceptionInformation[1] : 0;
    return EXCEPTION_EXECUTE_HANDLER;
}

static void vsp_copy_bytes(void* dst, const void* src, size_t size)
{
    if (size <= 16) {
        volatile unsigned char* d = (volatile unsigned char*)dst;
        const volatile unsigned char* s = (const volatile unsigned char*)src;
        size_t i;
        for (i = 0; i < size; ++i) {
            d[i] = s[i];
        }
    } else {
        memcpy(dst, src, size);
    }
}

int vsp_seh_memcpy_ex(void* dst, const void* src, size_t size, unsigned long* out_code, uintptr_t* out_fault_addr)
{
    VspFaultInfo fault;
    fault.code = 0;
    fault.address = 0;
    __try {
        vsp_copy_bytes(dst, src, size);
        *out_code = 0;
        *out_fault_addr = 0;
        return 1;
    } __except (vsp_capture_memory_fault(GetExceptionInformation(), &fault)) {
        *out_code = fault.code;
        *out_fault_addr = fault.address;
        return 0;
    }
}

int vsp_seh_read_ptr(const void* const* src, void** out_value)
{
    __try {
        *out_value = *(void* const volatile*)src;
        return 1;
    } __except (vsp_is_memory_fault(GetExceptionCode()) ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        *out_value = NULL;
        return 0;
    }
}

int vsp_seh_exchange_ptr(void** slot, void* new_value, void** out_old)
{
    __try {
        *out_old = InterlockedExchangePointer(slot, new_value);
        return 1;
    } __except (vsp_is_memory_fault(GetExceptionCode()) ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        *out_old = NULL;
        return 0;
    }
}

int vsp_seh_compare_exchange_ptr(void** slot, void* new_value, void* expected, void** out_observed)
{
    __try {
        *out_observed = InterlockedCompareExchangePointer(slot, new_value, expected);
        return 1;
    } __except (vsp_is_memory_fault(GetExceptionCode()) ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        *out_observed = NULL;
        return 0;
    }
}
