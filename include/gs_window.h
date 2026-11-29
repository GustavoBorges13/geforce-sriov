/* SPDX-License-Identifier: MIT */
/*
 * The bridge-window rule, one for every generation and every host (src/window.c).
 *
 * need: the address space the bus below the card's bridge asks for, from the card itself: its own BARs, the BARs of the other
 * functions on the bus, and `count` times each VF BAR size of the PF's SR-IOV capability, each aligned to its size (an SR-IOV BAR
 * to its per-VF size), as the kernel sizes and places them (Linux v6.18, drivers/pci/setup-bus.c: pbus_size_mem,
 * calculate_mem_align, calculate_memsize, __assign_resources_sorted; drivers/pci/iov.c: pci_iov_resource_size,
 * pci_sriov_resource_alignment).
 * have: the parent bridge's prefetchable and non-prefetchable window (where it starts and its size), read from the bridge.
 * fit: the BARs are placed, largest alignment first, in that window.
 * Nothing in the rule comes from the card's or the board's model: a size is read from the device, or it is unknown.
 */
#ifndef GS_WINDOW_H
#define GS_WINDOW_H

#include <stddef.h>

struct gs_card;
struct gs_addr;
struct gs_vf_bar_probe;

#define GS_WIN_FIXED_MAX 24
#define GS_WIN_VF_BARS 6
#define GS_WIN_MIB (1ull << 20)

/* One resource of the bus: its size and its alignment (the kernel's pci_resource_alignment()), in the window that holds it. */
struct gs_win_res {
	unsigned long long size, align;
	int prefetch;
};

/* One VF BAR of the PF's SR-IOV capability, per VF. */
struct gs_win_vfbar {
	int present;                 /* the BAR exists (its size is known and not zero) */
	int prefetch;
	int is64;
	unsigned long long size;     /* per VF, bytes */
	const char *source;          /* "the VF Resizable BAR capability", "the assigned VF BAR row ...", "the BAR sizing read" */
};

/* What the bus below the card's bridge asks for. */
struct gs_win_bus {
	struct gs_win_res fixed[GS_WIN_FIXED_MAX];    /* BARs of the PF and of the other functions: they always need room */
	unsigned int nfixed;
	struct gs_win_res optional[GS_WIN_FIXED_MAX]; /* expansion ROMs: the kernel adds them when it reallocates (pci_resource_is_optional) */
	unsigned int nopt;
	struct gs_win_vfbar vf[GS_WIN_VF_BARS];
	unsigned int vf_unknown;                      /* VF BAR registers whose size could not be learned: the need is not known */
};

/* The windows above, from the bridge's resource file, and the room the bridge could grow into. */
struct gs_win_have {
	unsigned long long np, pref;    /* the current windows, bytes */
	unsigned long long np_start, pref_start; /* and where they begin */
	int read_ok;                    /* the bridge's resource file was read at all */
	int np_ok, pref_ok;             /* the bridge showed that window */
	unsigned long long room_np, room_pref; /* the spare space above the bridge (its parent's window minus its children's) */
	int room_np_ok, room_pref_ok;   /* that room is known for the window; a root port sits under the host bridge, which shows none */
};

enum gs_win_verdict {
	GS_WIN_FITS,         /* the current windows hold the need */
	GS_WIN_GROWS,        /* they do not, the room above them does: a rescan grows the bridge */
	GS_WIN_GROW_UNKNOWN, /* they do not, and the room above is not readable: the rescan decides */
	GS_WIN_SHORT,        /* they do not, and nothing above them could make it hold (or growth was not allowed) */
	GS_WIN_NO_WINDOW     /* a window the need uses cannot be read */
};

/* round x up to a multiple of a (a power of two in every use; any a works) */
unsigned long long gs_win_align_up(unsigned long long x, unsigned long long a);

/*
 * What the kernel asks of the bridge for one window kind (prefetch: 1 or 0) of a bus with count VFs: pbus_size_mem() with a
 * realloc list, min_size and add_size 0, window alignment 1 MiB. 0 when nothing on the bus uses that window. This is a request,
 * not a bound: when the space above is short the kernel retries with relaxed alignment (v6.18 setup-bus.c, "requires relaxed
 * alignment rules"), and firmware windows are often plain sums. It is the number the kernel logs; whether a count fits is
 * gs_win_place() on the window the bridge has.
 */
unsigned long long gs_win_need(const struct gs_win_bus *bus, unsigned int count, int prefetch);

/*
 * Whether every resource of one window kind (BARs by their size, an SR-IOV BAR by its per-VF size, aligned naturally) is placed
 * in the window [start, start+size): largest alignment first, each at the lowest free aligned address, as the kernel assigns them.
 * 1 when nothing uses the window.
 */
int gs_win_place(const struct gs_win_bus *bus, unsigned int count, int prefetch, unsigned long long start, unsigned long long size);

/* The window the same placement needs at least, from an aligned start, in whole MiB: the space the BARs hold. 0: none. */
unsigned long long gs_win_extent(const struct gs_win_bus *bus, unsigned int count, int prefetch);

enum gs_win_verdict gs_win_verdict(const struct gs_win_bus *bus, unsigned int count, const struct gs_win_have *have, int may_grow);

/*
 * The largest count in 0..ceiling whose verdict is FITS, or GROWS when may_grow, or GROW_UNKNOWN when may_grow (a count the
 * rescan may still place). 0 when not even one VF does. *certain is 0 when a count was accepted only for the unreadable room.
 * Needs a bus whose VF BAR sizes are known (vf_unknown 0): otherwise returns ceiling and sets *certain 0.
 */
unsigned int gs_win_max_vfs(const struct gs_win_bus *bus, const struct gs_win_have *have, unsigned int ceiling, int may_grow,
			    int *certain);

/* Everything read about one card. */
struct gs_win_read {
	struct gs_win_bus bus;
	struct gs_win_have have;
	unsigned int hw_total;   /* the TotalVFs register of the SR-IOV capability; 0 when the config space did not show it */
	int config_ok;           /* the SR-IOV capability was read from the config space */
	int vf_enabled;          /* VF Enable is set: the VF BARs cannot be sized */
	int probed;              /* a VF BAR was sized by writing the BAR registers (activation only) */
	const char *why;         /* when vf_unknown: what is missing */
};

/*
 * Read the card's bus: the PF's SR-IOV capability (VF BAR registers; VF Resizable BAR capability, ID 0x24) from <pf>/config, the
 * resource files of the functions on the bus, and the parent bridge's windows. A VF BAR is sized, in this order, from the
 * VF Resizable BAR capability (its current size), from the assigned row of <pf>/resource divided by the TotalVFs register,
 * and, when asked and allowed (gs_win_probe_allow) and no VF is enabled, by the sizing the kernel itself does at enumeration:
 * all ones written to the BAR register and read back, then restored.
 */
void gs_win_read(const char *sys, const struct gs_card *c, int probe, struct gs_win_read *r);

/*
 * Activation allows the BAR sizing for its run (never a dry run, never a read-only command): gs_win_read() sizes by writing only
 * when probe is asked for and this is allowed. hook replaces the register access (tests); NULL: gs_win_probe_vf_bar().
 */
void gs_win_probe_allow(int allow);
void gs_win_probe_hook(int (*hook)(const char *config, unsigned int reg, struct gs_vf_bar_probe *out));

/* The SR-IOV and VF Resizable BAR capabilities of a config space (pure; for tests). */
struct gs_win_sriov {
	int found;
	unsigned int pos, ctrl, total_vfs, bar_reg[GS_WIN_VF_BARS];
	int rebar_has[GS_WIN_VF_BARS];
	unsigned long long rebar_size[GS_WIN_VF_BARS];
};
/* hidden: the offset of a capability the card unlinks from the chain (the device table's sriov_pos); 0: none. */
void gs_win_parse_config(const unsigned char *cfg, size_t n, unsigned int hidden, struct gs_win_sriov *out);

/* Size from the all-ones read-back of a BAR register (and its upper half for a 64-bit BAR): 0 when the BAR is not implemented. */
unsigned long long gs_win_size_from_mask(unsigned int lo, unsigned int hi, int *is64, int *prefetch);

/* The default BAR sizing: all ones to the register, read back, restored; the config path is <pf>/config. 0, or -errno. */
int gs_win_probe_vf_bar(const char *config, unsigned int reg, struct gs_vf_bar_probe *out);

/*
 * The plain sentence for a count that does not fit: what the need and the windows are, the largest count that fits, the cause
 * and the fixes. fits is that largest count (gs_win_max_vfs). Returns the length.
 */
size_t gs_win_explain(const struct gs_win_read *r, unsigned int count, unsigned int fits, char *buf, size_t len);

/* The card's own cap (gs_card_inspect): fills c->window_cap_known, window_vfs_cap and window_cap_why from a read-only reading. */
void gs_win_card_cap(const char *sys, struct gs_card *c, int probe);

/*
 * count, or the largest count the bridge window above the card pf holds when that is less (and not zero): the VF count a
 * livepatch is loaded with. Sizes the VF BARs as activation may (gs_win_probe_allow); a card whose sizes are not known keeps count.
 */
unsigned int gs_win_limit_count(const char *sys, const struct gs_addr *pf, unsigned int count);

/*
 * Keep what a rescan measured (activation, after the one rescan came up short): the largest count that fits, for pf, with the bridge
 * windows it had before the rescan. gs_win_card_cap() takes it as the cap while the room above the bridge is unreadable and the windows
 * are the same.
 */
void gs_win_remember_fit(const char *sys, const struct gs_addr *pf, unsigned long long np, unsigned long long pref, unsigned int fits);

/*
 * <dir>/resource of a bridge: the sizes of its I/O, non-prefetchable and prefetchable windows and whether it shows those; -1 when
 * it shows none (src/pci.c).
 */
int gs_bridge_windows(const char *dir, unsigned long long *io, unsigned long long *mem, unsigned long long *pref, int *have_mem,
		      int *have_pref);
/* The room above a bridge's window: its parent's window minus its siblings' windows. -1 when not determinable (src/pci.c). */
int gs_growth_room(const char *sysroot, const char *bridge_dir, int prefetch, unsigned long long *room);

#endif
