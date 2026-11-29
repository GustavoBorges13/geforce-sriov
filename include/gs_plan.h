/* SPDX-License-Identifier: MIT */
/*
 * The setup plan (src/plan.c): everything `geforce-sriov setup` decides, as data.
 *
 * gs_plan_facts_read() reads the host once (the only function here that touches it). gs_plan_build() is a pure function of
 * the facts and the user's flags: it picks the cards, the VF count and the vGPU type of each card, the host
 * features, the scheduler and the inputs, and says what still needs an answer. The screens of setup, the child
 * arguments of the install and activation steps, and the command that repeats a run without questions are all rendered
 * from one plan, so a plan survives the round trip plan -> flags -> plan (tests/test_plan_prop.c).
 *
 * The per-card rules (the VF count after the generation's ceiling, the window and the type's instances; the type of a
 * card) are not here: gs_card_vfs() and gs_card_type() of gs_lifecycle.h own them, and activate, check and status call the
 * same two functions.
 */
#ifndef GS_PLAN_H
#define GS_PLAN_H

#include "gs_lifecycle.h"

#define GS_PLAN_TEXT 1024
#define GS_PLAN_FLAGS_MAX (16 * 1024)

enum gs_installed_kind { GS_INSTALLED_NONE, GS_INSTALLED_050 };

/* An eligible card as the plan sees it: the inspected card (what the resolver reads) and its marks. */
struct gs_plan_card_fact {
	struct gs_card card;
	int boot;
	int laptop;
	unsigned mem_mib;       /* its memory.total, where setup could read it (or its table recorded it); 0: not known */
	int sched_now;          /* a scheduler change can apply now (gs_sched_idle(): nvidia loaded, no VF with a vGPU type) */
};

/* How an input is found. GS_HOW_BUNDLE: taken from NVIDIA's vGPU software download (include/gs_bundle.h) after the plan is confirmed. */
enum gs_plan_how { GS_HOW_NONE, GS_HOW_KEPT, GS_HOW_FLAG, GS_HOW_FETCH, GS_HOW_ASK, GS_HOW_BUNDLE };
enum gs_plan_input { GS_PIN_HOST_RUN, GS_PIN_COMPANION, GS_PIN_NVKMS, GS_PIN_COUNT };

struct gs_plan_input_fact {
	int kept;                   /* an earlier install kept it */
	int fetchable;              /* setup can download it (NVIDIA's public kernel module source) and a download tool is present */
};

/* Everything about the host the plan needs; filled by gs_plan_facts_read(), or by a test. */
struct gs_plan_facts {
	struct gs_plan_card_fact cards[GS_CFG_MAX_BDFS]; /* the eligible NVIDIA cards, by address */
	unsigned ncards, more;                           /* how many, and how many eligible ones did not fit */
	enum gs_installed_kind installed_kind;
	struct gs_config cfg;                            /* the installed settings (installed_kind != NONE, read leniently) */
	int driver_present;                              /* NVIDIA's kernel tree or vGPU userspace is on the host */
	struct gs_plan_input_fact in[GS_PIN_COUNT];
	/* NVIDIA's vGPU software download: --vgpu-bundle, else the newest one the scan finds that reads as NVIDIA's download; "" when none */
	char bundle[GS_PATH_MAX];
	char bundle_ver[3][32];                          /* its host, Linux guest and Windows guest versions */
	char bundle_skipped[GS_PATH_MAX + 512];          /* a download the scan found and setup cannot use, with the reason; "" when none */
	char host_refusal[GS_PATH_MAX + 1024];           /* --vgpu-bundle names no download setup can use: the reason; "" otherwise */
	int tty;                                         /* a person can be asked */
};

struct gs_plan_card {
	struct gs_addr pf;
	const struct gs_device *entry;
	int boot, laptop;
	int ada_host;           /* an Ada card with host use (gs_card_ada_host_use()): the build carries the ada-placement row */
	unsigned vfs;           /* what the card will present: the count asked for, after gs_card_vfs() */
	unsigned vfs_max;       /* the most it can present */
	char vfs_limit[256];    /* what limits vfs_max, one clause; "" when the resolver names none */
	char vfs_cut[256];      /* why vfs is below the count asked for; "" when it is not */
	int vfs_fitted;         /* vfs is the count the card's type fits (at most 4), set by setup as the card's own count (vfs.<address>) */
	char vfs_note[256];     /* what the VF count rests on when no count is chosen: the count the type fits, or why it is not known yet */
	unsigned type;          /* the vGPU type of its VFs (gs_card_type()) */
	int type_set;           /* type.<address> chose it; 0: the card's default type (gs_card_default_type()) */
	char type_label[64];    /* the type as a person reads it, gs_card_type_label(): "type 943 (3 GiB)" */
	char fit[512];          /* gs_card_fit_line(): why the card's memory shows fewer VMs than VFs, as status says it; "" when it does not */
	unsigned nvf_types;     /* vf_types.<address>: a type for each VF (mixed sizes); 0 when every VF has the card's type */
	unsigned vf_types[GS_VFS_MAX];
	int vf_types_drop;      /* the config has a vf_types key this card takes no list from, and --vf-types ADDRESS=none removes it */
	struct gs_frl frl;      /* frl.<address>: the frame-rate cap of its VFs; GS_FRL_UNSET is NVIDIA's default (the plan keeps "on" as UNSET) */
	struct gs_sched sched;  /* its scheduler (gs_config_sched_for()): its own keys, else the host's */
	int sched_own;          /* scheduler.<address> chose it */
	int sched_now;          /* the fact's sched_now: a change applies now, not at the next boot */
};

enum gs_plan_kind { GS_PLAN_FIRST, GS_PLAN_CHANGE, GS_PLAN_NONE };

/* Which settings the printed command must carry: the ones that differ from what a run without flags gives. */
struct gs_plan_emit {
	int devices, display, host_cuda, host_desktop, scheduler, ari, msix, d3cold, guest;
	int vfs[GS_CFG_MAX_BDFS], type[GS_CFG_MAX_BDFS], vf_types[GS_CFG_MAX_BDFS], frl[GS_CFG_MAX_BDFS], sched[GS_CFG_MAX_BDFS];
};

struct gs_plan_input_row {
	int needed;
	enum gs_plan_how how;
	char path[GS_PATH_MAX];   /* the file a flag names (--nvkms-source); "" otherwise */
};

/* A guest driver for the guest tools ISO: none, or the download's. */
struct gs_plan_guest_driver {
	enum gs_plan_how how;     /* GS_HOW_NONE or GS_HOW_BUNDLE */
	char version[32];
};

struct gs_plan {
	enum gs_plan_kind kind;
	/* the cards */
	struct gs_plan_card card[GS_CFG_MAX_BDFS];
	unsigned ncards;
	unsigned left_out;                /* eligible cards that are not selected */
	struct gs_addr left_out_pf[GS_CFG_MAX_BDFS];
	int sel_ambiguous;                /* several cards are eligible and no flag or setting names the ones to use */
	int needs_only;                   /* refused for no reason but answers nobody can give: the steps may run to name what is missing */
	/* host features */
	enum gs_display_mode display;     /* what is asked for (boot-gpu or off) */
	int display_on;                   /* what the build will do */
	enum gs_host_desktop desktop;
	int desktop_on;
	int host_cuda;
	int guest_tools_off;              /* the guest tools ISO is not placed on the host (guest_tools=off); on is the default */
	struct gs_sched sched;            /* the host's scheduler (scheduler=): the cards without their own key */
	int ari, msix;                    /* GS_SW_* */
	struct gs_plan_input_row in[GS_PIN_COUNT];
	int download;
	struct gs_plan_guest_driver guest_lin, guest_win; /* NVIDIA's guest drivers the guest tools ISO is built with */
	char bundle[GS_PATH_MAX];         /* the download the plan takes a file from; "" when it takes none */
	int accept_license, license_ask;  /* the NVIDIA installer runs from a .run package and the license was not accepted by flag */
	int d3cold, d3cold_ask;
	/* the run */
	unsigned prompts_needed;          /* questions before the first step, the Proceed question included, the license question not */
	int refused;                      /* a run without questions cannot go on: needs[] names the flags that would let it */
	char refusal[GS_PLAN_TEXT];
	char needs[GS_PLAN_TEXT];
	struct gs_plan_emit emit;         /* measured against a fresh host: the printed command */
	struct gs_plan_emit delta;        /* measured against the installed settings: what the steps pass; equal to emit on a host without an install */
};

/*
 * Read the host: eligible cards, installed settings, inputs (kept, and a scan for NVIDIA's download on the live host),
 * the download tool. in < 0 in s means no terminal. Never fails; what cannot be read is left as unknown.
 */
void gs_plan_facts_read(const struct gs_setup_host *s, const struct gs_install_opts *flags, struct gs_plan_facts *f);

/*
 * The plan for facts and the flags the user gave. Pure. 0 for a plan that can run (possibly after questions); -1 for a plan
 * that cannot (refused set, refusal and needs filled) -- the caller prints them when nobody can be asked, and asks when
 * somebody can. The plan is complete either way, so a screen can show it.
 */
int gs_plan_build(const struct gs_plan_facts *f, const struct gs_install_opts *flags, struct gs_plan *out);

/* The options the install, check and activation steps get: every setting of the plan, explicit. base: the user's flags for what the plan does not model (prefix, source, paths). */
void gs_plan_to_opts(const struct gs_plan *p, const struct gs_install_opts *base, struct gs_install_opts *o);
/* The options of the printed command: only what emit says, so building again from them gives the same plan. */
void gs_plan_emit_opts(const struct gs_plan *p, const struct gs_install_opts *base, struct gs_install_opts *o);
/* The command that repeats this run without questions: "geforce-sriov setup --no-prompt ...", shell quoted, ends without a newline. */
void gs_plan_flags(const struct gs_plan *p, const struct gs_install_opts *base, char *buf, size_t len);
/* The config the plan implies: cfg starts as the installed one (or defaults) and gets the plan's settings. */
void gs_plan_to_config(const struct gs_plan *p, struct gs_config *cfg);

/* Apply the setting options of o to cfg (the per-card and scheduler options). 1 when cfg changed; -1 with why on an option that cannot apply. install and the plan both call it. */
int gs_plan_apply_opts(struct gs_config *cfg, const struct gs_install_opts *o, char *why, size_t len);

/* The most VFs the card can present under the settings cfg (the VF count question's limit), and the one clause that limits it ("" when none). */
unsigned gs_plan_card_vfs_max(const struct gs_config *cfg, const struct gs_card *card, char *why, size_t len);

/* What a change costs, one row per setting that differs between before (the installed settings as a plan) and after. */
struct gs_plan_change {
	char what[200];
	unsigned cycles;        /* reboots it needs (full power off and on only for the boot GPU console, P15) */
	int stop_vms;           /* VMs of the card must be stopped */
	int step_install, step_activate;
	const char *why;        /* why the change waits for a reboot (a sentence for setup's table), NULL when it has none to give */
};
unsigned gs_plan_changes(const struct gs_plan *before, const struct gs_plan *after, struct gs_plan_change *out, unsigned max);
/* The power cycles the whole change needs: the largest of its rows. */
unsigned gs_plan_cycles(const struct gs_plan_change *rows, unsigned n);
/* 1 when two plans hold the same settings (everything a run acts on); the field that differs goes to what when not NULL. */
int gs_plan_same(const struct gs_plan *a, const struct gs_plan *b, char *what, size_t len);

#endif
