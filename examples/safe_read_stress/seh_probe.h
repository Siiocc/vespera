/* safe_read_stress - pure-C SEH helpers. */
#ifndef SAFE_READ_STRESS_SEH_PROBE_H
#define SAFE_READ_STRESS_SEH_PROBE_H

#ifdef __cplusplus
extern "C" {
#endif

unsigned long srs_host_probe(const volatile unsigned char* p);
int srs_seh_read_u32(const volatile unsigned int* p, unsigned int* out, unsigned long* out_code);

#ifdef __cplusplus
}
#endif

#endif
