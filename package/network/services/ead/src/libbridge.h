/*
 * Copyright (C) 2000 Lennert Buytenhek
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef _LIBBRIDGE_H
#define _LIBBRIDGE_H

#ifdef linux

int br_init(void);
void br_shutdown(void);

int br_foreach_port(const char *brname,
		    int (*iterator)(const char *br, const char *port, void *arg),
		    void *arg);

int br_foreach_bridge(int (*iterator)(const char *, void *), void *arg);

#else

static inline int br_init(void)
{
	return 0;
}

static inline void br_shutdown(void)
{
}

static inline int
br_foreach_port(const char *brname,
		    int (*iterator)(const char *br, const char *port, void *arg),
		    void *arg)
{
	return 0;
}

static inline int
br_foreach_bridge(int (*iterator)(const char *, void *), void *arg)
{
	return 0;
}

#endif

#endif
