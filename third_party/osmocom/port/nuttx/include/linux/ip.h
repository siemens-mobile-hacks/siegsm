/* SPDX-License-Identifier: MIT */
/* libosmo-gprs's slhc.h includes <linux/ip.h> for struct iphdr; NuttX has the same layout. */
#pragma once
#include <netinet/in.h>
#include <netinet/ip.h>
#include <stdint.h>

typedef uint8_t __u8;
typedef uint16_t __u16;
typedef uint32_t __u32;
typedef uint16_t __sum16;
