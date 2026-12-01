/* SPDX-License-Identifier: GPL-2.0 */

#ifndef __TAG_PASW_H
#define __TAG_PASW_H

#include <linux/etherdevice.h>
#include <linux/types.h>

/* MODULE_ALIAS_DSA_TAG_DRIVER relies on ${PROTO} + ${PROTO}_VALUE
 * both being defined. */
#define DSA_TAG_PROTO_PASW_PQ_VALUE 9999
#define DSA_TAG_PROTO_PASW_PQ DSA_TAG_PROTO_PASW_PQ_VALUE

#define ETH_P_PASW_PQ_FROM_CPU 0x9998
#define ETH_P_PASW_PQ_TO_CPU   0x9999

#define PASW_TAG_PQ_FROM_CPU_LEN  5
#define PASW_TAG_PQ_TO_CPU_LEN   16

/* Byte offsets in the To CPU tag */
#define PASW_TAG_PQ_TO_CPU_PORT    2
#define PASW_TAG_PQ_TO_CPU_REASON  3	/* 16 bits */
#define PASW_TAG_PQ_TO_CPU_FLAGS   5	/* BIT(0): PTP, BIT(1): valid timestamp */
#define PASW_TAG_PQ_TO_CPU_TS_NS   6	/* 32 bits, LE */
#define PASW_TAG_PQ_TO_CPU_TS_SEC 10	/* 48 bits, LE */

#define PASW_NR_RESERVED_MC 0x20

/* The switch sends the IEEE reserved groups, 01:80:C2:00:00:00-1F, to
 * the CPU only.
 */
static inline bool pasw_is_reserved_mc(const u8 *addr)
{
	static const u8 mask[ETH_ALEN] = { 0xff, 0xff, 0xff, 0xff, 0xff,
					   (u8)~(PASW_NR_RESERVED_MC - 1) };

	return ether_addr_equal_masked(addr, eth_reserved_addr_base, mask);
}

#endif	/* __TAG_PASW_H */
