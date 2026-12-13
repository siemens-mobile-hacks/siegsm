/* SPDX-License-Identifier: MIT */
/* The telnet codes libosmovty's vty.c uses (RFC 854, 857, 858, 1073, 1184); NuttX has no
 * <arpa/telnet.h>. */
#pragma once

#define IAC 255
#define DONT 254
#define DO 253
#define WONT 252
#define WILL 251
#define SB 250
#define SE 240

#define TELOPT_ECHO 1
#define TELOPT_SGA 3
#define TELOPT_NAWS 31
#define TELOPT_LINEMODE 34
