/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Minimal fdt_region interface, matching U-Boot boot/fdt_region.c
 * (which is dual-licensed GPL-2.0+ OR BSD-2-Clause).
 */
#ifndef _FDT_REGION_H
#define _FDT_REGION_H

#include <stdbool.h>

struct fdt_region {
	int offset;
	int size;
};

/* Flags for fdt_find_regions() */
#define FDT_REG_ADD_STRING_TAB		(1 << 0)
#define FDT_REG_SUPERNODES		(1 << 1)
#define FDT_REG_DIRECT_SUBNODES		(1 << 2)
#define FDT_REG_ALL_SUBNODES		(1 << 3)
#define FDT_REG_ADD_MEM_RSVMAP		(1 << 4)

/* What an fdt part is (node, property, value) */
#define FDT_IS_NODE			(1 << 0)
#define FDT_IS_PROP			(1 << 1)
#define FDT_IS_VALUE			(1 << 2)
#define FDT_IS_COMPAT			(1 << 3)
#define FDT_NODE_HAS_PROP		(1 << 4)
#define FDT_ANY_GLOBAL			(FDT_IS_NODE | FDT_IS_PROP | \
					 FDT_IS_VALUE | FDT_IS_COMPAT)
#define FDT_IS_ANY			0x1f

#define FDT_MAX_DEPTH			32

enum want_t {
	WANT_NOTHING,
	WANT_NODES_ONLY,
	WANT_NODES_AND_PROPS,
	WANT_ALL_NODES_AND_PROPS
};

struct fdt_subnode_stack {
	int offset;
	enum want_t want;
	int included;
};

struct fdt_region_ptrs {
	int depth;
	int done;
	enum want_t want;
	char *end;
	int nextoffset;
};

struct fdt_region_state {
	struct fdt_subnode_stack stack[FDT_MAX_DEPTH];
	struct fdt_region *region;
	int count;
	const void *fdt;
	int max_regions;
	int can_merge;
	int start;
	bool have_node;
	struct fdt_region_ptrs ptrs;
};

int fdt_find_regions(const void *fdt, char * const inc[], int inc_count,
		     char * const exc_prop[], int exc_prop_count,
		     struct fdt_region region[], int max_regions,
		     char *path, int path_len, int add_string_tab);

int fdt_first_region(const void *fdt,
		     int (*h_include)(void *priv, const void *fdt, int offset,
				      int type, const char *data, int size),
		     void *priv, struct fdt_region *region,
		     char *path, int path_len, int flags,
		     struct fdt_region_state *info);

int fdt_next_region(const void *fdt,
		    int (*h_include)(void *priv, const void *fdt, int offset,
				     int type, const char *data, int size),
		    void *priv, struct fdt_region *region,
		    char *path, int path_len, int flags,
		    struct fdt_region_state *info);

int fdt_add_alias_regions(const void *fdt, struct fdt_region *region, int count,
			  int max_regions, struct fdt_region_state *info);

#endif /* _FDT_REGION_H */
