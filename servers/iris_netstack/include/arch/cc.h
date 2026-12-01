/*
 * irisOS - Modern 64-bit Microkernel Operating System
 *
 * File: servers/iris_netstack/include/arch/cc.h
 * Purpose: lwIP 2.2.0 compiler & platform abstraction header for irisOS.
 *
 * Licensing: MIT License. Permissive Zone 1 server header.
 */

#ifndef IRIS_LWIP_ARCH_CC_H_
#define IRIS_LWIP_ARCH_CC_H_

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <sys/time.h>

#ifndef BYTE_ORDER
#define BYTE_ORDER LITTLE_ENDIAN
#endif

#define LWIP_NO_STDDEF_H 0
#define LWIP_NO_STDINT_H 0
#define LWIP_NO_INTTYPES_H 0
#define LWIP_NO_LIMITS_H 0
#define LWIP_NO_CTYPE_H 0

#define PACK_STRUCT_FIELD(x) x
#define PACK_STRUCT_STRUCT __attribute__((packed))
#define PACK_STRUCT_BEGIN
#define PACK_STRUCT_END

#define LWIP_PLATFORM_DIAG(x) do { } while (0)
#define LWIP_PLATFORM_ASSERT(x) do { } while (0)

#define LWIP_RAND() ((u32_t)iris_lwip_rand())

#ifdef __cplusplus
extern "C" {
#endif
uint32_t iris_lwip_rand(void);
#ifdef __cplusplus
}
#endif

#endif /* IRIS_LWIP_ARCH_CC_H_ */
