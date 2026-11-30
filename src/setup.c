// SPDX-License-Identifier: MIT
/*
 * geforce-sriov: setup, the guided path from a clean host to a ready VF, and the way to change an installed host.
 *
 * The user runs one command. Setup reads the host (gs_plan_facts_read()), builds one plan from it and the user's flags
 * (gs_plan_build(), src/plan.c) and shows it. On a terminal one answer confirms the recommended
 * plan, or the Customize pages change any setting and the plan is built again. Without a terminal nothing is asked: the plan
 * and its changes are shown and nothing changes (exit 3) unless --no-prompt was given. With --no-prompt the plan runs when
 * every input is on hand. Either way an input that is not on hand refuses, naming the flags that would let it run.
 *
 * The steps are the same for a first install and for a change: install --dry-run, install (a selection or setting change
 * from the installed copy), the single activation transaction, check, each as a child process of this binary. Setup ends by
 * naming the guest drivers of each selected card and the command that repeats the run without questions.
 *
 * NVIDIA's license is a separate step of its own: only the typed word yes, or --accept-nvidia-license, accepts it. The
 * version question and the display-manager consent are asked once and need a yes; --no-prompt never gives them.
 */
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

#include "gs_bundle.h"
#include "gs_cardview.h"
#include "gs_guesttools.h"
#include "gs_inputs.h"
#include "gs_lifecycle.h"
#include "gs_internal.h"
#include "gs_vm.h"
#include "gs_plan.h"

/* Resolved path of this binary, so every step runs the same file. */
static int self_path(char *out, size_t len)
{
	char buf[GS_PATH_MAX];

	if (!realpath("/proc/self/exe", buf)) {
		fprintf(stderr, "setup: cannot resolve this binary: %s\n", strerror(errno));
		return -1;
	}
	gs_copy(out, len, buf);
	return 0;
}

/* 1 when self is the installed copy: geforce-sriov-driver sits beside it, as install lays it out. */
static int installed_copy(const char *self)
{
	char dir[GS_PATH_MAX], p[GS_PATH_MAX], *slash;

	gs_copy(dir, sizeof(dir), self);
	slash = strrchr(dir, '/');
	if (!slash)
		return 0;
	*slash = '\0';
	return !gs_pathf(p, sizeof(p), "%s/geforce-sriov-driver", dir) && gs_exists(p);
}

/* The program word of a command printed before geforce-sriov is installed: the file that is running, not a name that is not on PATH yet. */
static const char *program_word(const char *self)
{
	return installed_copy(self) ? "geforce-sriov" : self;
}

/* One step of this binary, run as a child; its exit status, or GS_EXIT_FAIL when it cannot run. */
#define STEP_MAX_ARGS (2 + 10 * GS_CFG_MAX_BDFS + 64)

/* What a step does, in the words a person reads above its output. */
static const char *step_title(const char *cmd, const char *const extra[])
{
	static const char *const titles[][2] = { { "install", "Installing" }, { "rebuild", "Building NVIDIA's driver" },
						 { "activate", "Starting the VFs" }, { "check", "Checking the VFs" } };

	if (strcmp(cmd, "install") == 0 && extra && extra[0] && strcmp(extra[0], "--dry-run") == 0)
		return "Checking this host";
	for (size_t k = 0; k < sizeof(titles) / sizeof(titles[0]); k++)
		if (strcmp(cmd, titles[k][0]) == 0)
			return titles[k][1];
	return cmd;
}

static int step(const struct gs_host *h, const char *self, const char *cmd, const char *const extra[])
{
	const char *argv[STEP_MAX_ARGS];
	unsigned int n = 0, k;
	int r;

	argv[n++] = self;
	argv[n++] = cmd;
	for (k = 0; extra && extra[k] && n < STEP_MAX_ARGS - 1; k++)
		argv[n++] = extra[k];
	argv[n] = NULL;
	printf("\n== %s\n", step_title(cmd, extra));
	fflush(stdout);
	r = h->run(argv);
	if (r < 0) {
		fprintf(stderr, "setup: cannot run %s: %s\n", cmd, strerror(-r));
		return GS_EXIT_FAIL;
	}
	return r;
}

/*
 * The checks before install, as `install --dry-run` runs them. o: this run's options, whose selection, features and build
 * inputs are judged as install will use them (NULL: none). The child reads /etc/geforce-sriov/config as install does.
 */
static int step_preflight(const struct gs_host *h, const char *self, const struct gs_install_opts *o)
{
	struct gs_install_opts none;
	struct gs_opts_argv a;

	if (!o) {
		memset(&none, 0, sizeof(none));
		none.ov.ari = none.ov.msix = GS_SW_UNSET;
		o = &none;
	}
	gs_install_opts_argv(o, GS_OPTS_DRY_RUN, &a);
	return step(h, self, "install", a.v);
}

/* What the guest tools ISO carries of NVIDIA's, once this run has built or checked it: lin and win are their versions, "" for none. */
static char gt_on_disc[2][32];

/* The guest drivers, the same for every GPU. */
static void guest_drivers(void)
{
	size_t count;
	const struct gs_confirmed_version *rows = gs_confirmed_versions(&count);

	printf("\nGuest drivers (every GPU):\n");
	if (gt_on_disc[0][0] || gt_on_disc[1][0]) {
		printf("  On the guest tools ISO: %s%s%s%s%s. The guest tools install it and set the driver option they need.\n",
		       gt_on_disc[0][0] ? "Linux " : "", gt_on_disc[0], gt_on_disc[0][0] && gt_on_disc[1][0] ? ", " : "",
		       gt_on_disc[1][0] ? "Windows " : "", gt_on_disc[1]);
		printf("  More: " GS_DOCS_URL "vms.md#guests\n");
		return;
	}
	for (size_t k = 0; k < count; k++) {
		if (!rows[k].guest)
			continue;
		/* With one block the line needs no qualifier. */
		if (count > 1)
			printf("  %s (with host driver %s)\n", rows[k].guest, rows[k].host);
		else
			printf("  %s\n", rows[k].guest);
	}
	printf("  These are the versions this release supports. Any guest driver from the same vGPU software release as the host driver works.\n"
	       "  The guest tools set the driver option they need.\n"
	       "  More: " GS_DOCS_URL "vms.md#guests\n");
}

static void guest_iso_step(void);

/* How to give a VM a vGPU: vm attach does it; with several GPUs it takes the first one with a free VF unless --device names one. */
static void vm_steps(const struct gs_host *h, const struct gs_config *cfg)
{
	struct gs_vm_card cards[GS_CFG_MAX_BDFS];
	unsigned int n = cfg && cfg->nbdfs ? gs_vm_cards(h, cfg, cards, GS_CFG_MAX_BDFS) : 0;

	printf("\nCreate a VM: use the q35 machine type (and OVMF firmware for Windows), stop it, then run:\n"
	       "  sudo geforce-sriov vm attach VM\n");
	if (n > 1)
		printf("  It takes the first GPU with a free VF. To pick the GPU, add one of:\n");
	for (unsigned int i = 0; n > 1 && i < n; i++)
		printf("    --device %s  %s\n", cards[i].pf.str, cards[i].entry ? cards[i].entry->name : "GPU");
	printf("  It adds a VF and inserts the guest tools ISO. Run the guest tools in the VM.\n"
	       "  More: " GS_DOCS_URL "vms.md#create-a-vm\n");
}

/* Ends every phase: the guest tools ISO with NVIDIA's guest drivers, what the guests need (the same for every GPU) and how a VM gets a VF. */
static void closing(const struct gs_host *h, const struct gs_config *cfg)
{
	guest_iso_step();
	/* Proxmox's own unit that enables the VFs at boot, before the package sets their count: told, never changed; asked once. */
	gs_pve_sriov_print(h, cfg, "\n", "WARN ", "");
	guest_drivers();
	vm_steps(h, cfg);
}

/* A config the parser refuses: what is wrong (err names the file and the line), and the way on. */
static int config_refused(const char *err)
{
	fprintf(stderr, "setup: %s\nNothing changed. Fix the config file, then run: sudo geforce-sriov setup\n", err);
	return GS_EXIT_REFUSED;
}

/* ---- reading answers ------------------------------------------------------------------------------------------------ */

/* One answer line from fd, without surrounding blanks; -1 at the end of input. */
static int read_answer(int fd, char *buf, size_t len)
{
	size_t n = 0, start = 0;
	ssize_t r;
	char c;

	for (;;) {
		r = read(fd, &c, 1);
		if (r < 0 && errno == EINTR)
			continue;
		if (r != 1 || c == '\n')
			break;
		if (n + 1 < len)
			buf[n++] = c;
	}
	if (r != 1 && n == 0)
		return -1;
	while (n && (buf[n - 1] == ' ' || buf[n - 1] == '\t' || buf[n - 1] == '\r'))
		n--;
	buf[n] = '\0';
	while (buf[start] == ' ' || buf[start] == '\t')
		start++;
	memmove(buf, buf + start, n - start + 1);
	return 0;
}

/* The prompt: the answer line is shown when it was piped, so the transcript reads as asked. */
static int prompt(const struct gs_setup_host *s, const char *flag, char *buf, size_t len)
{
	printf("> ");
	fflush(stdout);
	if (read_answer(s->in, buf, len) == 0) {
		/* Piped answers are not echoed by a terminal: show each one, so the transcript reads as asked. */
		if (!isatty(s->in))
			printf("%s\n", buf);
		return 0;
	}
	printf("\n");
	if (flag)
		fprintf(stderr, "setup: end of input. Nothing changed. Use %s instead.\n", flag);
	return -1;
}

/* One question and its hint; -1 at the end of input, with what to give instead when flag is not NULL. */
static int ask(const struct gs_setup_host *s, const char *question, const char *hint, const char *flag, char *buf,
	       size_t len)
{
	printf("\n%s\n  %s\n", question, hint);
	return prompt(s, flag, buf, len);
}


/* def: the answer of an empty line (1 yes, 0 no). 1 yes, 0 no, -1 end of input. */
static int ask_default(const struct gs_setup_host *s, const char *question, const char *hint, const char *flag, int def)
{
	char a[64];

	for (;;) {
		if (ask(s, question, hint, flag, a, sizeof(a)))
			return -1;
		if (!a[0])
			return def;
		if (strcasecmp(a, "y") == 0 || strcasecmp(a, "yes") == 0)
			return 1;
		if (strcasecmp(a, "n") == 0 || strcasecmp(a, "no") == 0)
			return 0;
		printf("  answer yes or no\n");
	}
}

/* 1 yes, 0 no or an empty answer, -1 at the end of input. */
static int ask_default_no(const struct gs_setup_host *s, const char *question, const char *hint, const char *flag)
{
	return ask_default(s, question, hint, flag, 0);
}

/*
 * A Customize question about a setting: def is its current value, which an empty answer keeps, and the brackets show it.
 * 1 yes, 0 no, -1 end of input.
 */
static int ask_setting(const struct gs_setup_host *s, const char *question, const char *hint, const char *flag, int def)
{
	char q[256];

	snprintf(q, sizeof(q), "%s %s", question, def ? "[Y/n]" : "[y/N]");
	return ask_default(s, q, hint, flag, def);
}

/*
 * A numbered question. Each option has a label and the words that also pick it (comma separated, lower case). def is the
 * option an empty answer takes (1-based), 0 for none: then an empty answer asks again. *choice is 1-based. 0, or -1 at the
 * end of input.
 */
struct menu_opt {
	const char *label;
	const char *words;
};

static int word_in(const char *list, const char *word)
{
	size_t n = strlen(word);

	for (const char *p = list; p && *p;) {
		size_t k = strcspn(p, ",");

		if (k == n && strncasecmp(p, word, n) == 0)
			return 1;
		p += k + (p[k] == ',');
	}
	return 0;
}

static int ask_menu(const struct gs_setup_host *s, const struct menu_opt *opts, unsigned int n, unsigned int def,
		    const char *flag, unsigned int *choice)
{
	char a[64], range[48];

	printf("\n");
	for (unsigned int i = 0; i < n; i++)
		printf("  %u) %s\n", i + 1, opts[i].label);
	if (n == 2)
		snprintf(range, sizeof(range), "1 or 2");
	else
		snprintf(range, sizeof(range), "1, 2 or %u", n);
	for (;;) {
		if (prompt(s, flag, a, sizeof(a)))
			return -1;
		if (!a[0] && def) {
			*choice = def;
			return 0;
		}
		if (a[0] >= '1' && a[0] <= '9' && !a[1] && (unsigned int)(a[0] - '0') <= n) {
			*choice = (unsigned int)(a[0] - '0');
			return 0;
		}
		for (unsigned int i = 0; a[0] && i < n; i++)
			if (word_in(opts[i].words, a)) {
				*choice = i + 1;
				return 0;
			}
		printf("  answer %s\n", range);
	}
}

/* "all", "N" or "N,M,...": 0 with chosen[] set; -1 for anything else. */
static int parse_choice(const char *ans, unsigned int n, int *chosen)
{
	const char *p = ans;
	unsigned int i, count = 0;

	memset(chosen, 0, n * sizeof(chosen[0]));
	if (strcasecmp(ans, "all") == 0) {
		for (i = 0; i < n; i++)
			chosen[i] = 1, count++;
		return count ? 0 : -1;
	}
	for (;;) {
		unsigned long v;
		char *end;

		while (*p == ' ')
			p++;
		if (*p < '0' || *p > '9')
			return -1;
		errno = 0;
		v = strtoul(p, &end, 10);
		if (errno || v < 1 || v > n || chosen[v - 1])
			return -1;
		chosen[v - 1] = 1;
		for (p = end; *p == ' '; p++)
			;
		if (!*p)
			return 0;
		if (*p++ != ',')
			return -1;
	}
}

/*
 * An existing absolute path, asked until one is given: 1 with its real path in out (PATH_MAX),
 * 0 for the answer `none` when allow_none is set (and for Enter when it is 2: none is the bracketed default), -1 at the end of
 * input or for the answer q.
 */
static int ask_path(const struct gs_setup_host *s, const char *question, const char *hint, int allow_none, char *out)
{
	char path[PATH_MAX];

	for (;;) {
		if (ask(s, question, hint, NULL, path, sizeof(path)))
			return -1;
		if ((allow_none && strcasecmp(path, "none") == 0) || (allow_none == 2 && !path[0]))
			return 0;
		if (strcasecmp(path, "q") == 0)
			return -1;
		if (!path[0])
			printf("  give an absolute path%s\n", allow_none ? ", or none" : "");
		else if (path[0] != '/')
			printf("  %s is not an absolute path; start it with /\n", path);
		else if (!realpath(path, out))
			printf("  %s does not exist\n", path);
		else
			return 1;
	}
}

/*
 * The D3cold consent for the laptop GPUs among the selection sel (nsel GPUs), unless the config
 * already has it (have): *flag is --disable-d3cold, given, or set by a yes to the question that
 * follows the notice (asked when s has input). 0 to go on; GS_EXIT_USAGE for the flag without a
 * laptop GPU; GS_EXIT_REFUSED, nothing changed, on a no, without a question, or at the end of
 * input. Each says why.
 */
static int ask_d3cold(const struct gs_setup_host *s, const struct gs_addr *sel, unsigned int nsel, int have, int *flag)
{
	struct gs_addr laptops[GS_CFG_MAX_BDFS];
	unsigned int n = gs_laptop_gpus(s->h->sys, sel, nsel, laptops);
	char list[GS_CFG_MAX_BDFS * (GS_BDF_STR_SIZE + 2)] = "", question[sizeof(list) + 80], why[GS_D3COLD_WHY_SIZE];
	int r;

	if (*flag && !n)
		return gs_d3cold_usage();
	if (!n || *flag || have)
		return 0;
	printf("\n");
	gs_d3cold_notice(stdout);
	if (s->in >= 0) {
		for (unsigned int i = 0; i < n; i++) {
			if (i)
				strcat(list, ", ");
			strcat(list, laptops[i].str);
		}
		snprintf(question, sizeof(question), "Keep the laptop GPU %s powered while VMs use it? [y/N]", list);
		r = ask_default_no(s, question,
				   "A laptop GPU that powers off when idle loses its VFs. Yes costs battery.\n"
				   "  No: setup stops and changes nothing.", NULL);
		if (r < 0) {
			fprintf(stderr, "setup: end of input. Nothing changed. Use --disable-d3cold for a non-interactive run.\n");
			return GS_EXIT_REFUSED;
		}
		printf("  = %s\n", r ? "--disable-d3cold" : "no --disable-d3cold");
		if (r) {
			*flag = 1;
			return 0;
		}
		/* The notice follows a no too, then why setup stops. */
		printf("\n");
		gs_d3cold_notice(stdout);
	}
	fflush(stdout);
	gs_d3cold_why(why, sizeof(why), laptops, n, sel, nsel, "");
	fprintf(stderr, "geforce-sriov: refused, nothing changed: %s\n", why);
	return GS_EXIT_REFUSED;
}


/* The row of the host version the selected input names when a block has it, else the first row. */
static const struct gs_confirmed_version *input_row(const struct gs_install_opts *a)
{
	size_t count;
	const struct gs_confirmed_version *rows = gs_confirmed_versions(&count);
	char version[64];

	if (!gs_install_version_named(a, version, sizeof(version)))
		for (size_t i = 0; i < count; i++)
			if (strcmp(rows[i].host, version) == 0)
				return &rows[i];
	return &rows[0];
}

/* ---- the screens ---------------------------------------------------------------------------------------------------- */

static const char *input_name[GS_PIN_COUNT] = { "NVIDIA's vGPU software download", "NVIDIA's vGPU software download", "NVIDIA's public kernel module source" };

static void render_host(const struct gs_plan_facts *f, const struct gs_plan *p)
{
	struct utsname u;

	printf("\nThis host\n\n");
	for (unsigned int i = 0; i < f->ncards; i++) {
		const struct gs_device *e = f->cards[i].card.entry;

		printf("  GPU      %s  %s (%s)%s\n", f->cards[i].card.pf.str, e ? e->name : "unknown", e ? gs_generation_name(e->generation) : "?",
		       f->cards[i].boot ? "   boot display" : "");
	}
	if (!f->ncards)
		printf("  GPU      none found\n");
	if (uname(&u) == 0)
		printf("  Kernel   %s\n", u.release);
	printf("  Driver   ");
	if (!p->in[GS_PIN_HOST_RUN].needed)
		printf("NVIDIA's vGPU host driver is on this host\n");
	else if (p->in[GS_PIN_HOST_RUN].how == GS_HOW_ASK)
		printf("NVIDIA's vGPU software download was not found; setup asks for it after you proceed\n");
	else
		printf("NVIDIA's vGPU host driver %s, from NVIDIA's vGPU software download\n", f->bundle_ver[GS_BUNDLE_HOST]);
}

/* One row of the plan: label, value, and what it means; with several GPUs a GPU's row names it. */
static void plan_row(const char *label, const char *value, const char *pf, const char *why)
{
	printf("  %-16s %-16s %s%s%s\n", label, value, pf ? pf : "", pf ? ": " : "", why);
}

/* The VF count and the vGPU type of each selected GPU, in one row format for every GPU. */
static void card_rows(const struct gs_plan *p)
{
	for (unsigned int i = 0; i < p->ncards; i++) {
		const struct gs_plan_card *c = &p->card[i];
		char n[16], why[96];

		snprintf(n, sizeof(n), "%u", c->vfs);
		if (c->vfs == 1)
			snprintf(why, sizeof(why), "one VM uses this GPU");
		else
			snprintf(why, sizeof(why), "up to %u VMs share this GPU, one VF each", c->vfs);
		plan_row("VFs per GPU", n, p->ncards > 1 ? c->pf.str : NULL, c->vfs_cut[0] ? c->vfs_cut : c->vfs_note[0] ? c->vfs_note : why);
	}
	for (unsigned int i = 0; i < p->ncards; i++) {
		const struct gs_plan_card *c = &p->card[i];
		char list[GS_VFS_MAX * 12] = "";
		int differ = 0;

		for (unsigned int k = 0; k < c->nvf_types && k < GS_VFS_MAX; k++) {
			differ |= c->vf_types[k] != c->vf_types[0];
			snprintf(list + strlen(list), sizeof(list) - strlen(list), "%s%u", k ? ", " : "", c->vf_types[k]);
		}
		/* A card whose VFs take different types shows each, in VF order, not the type of its first VF. */
		if (differ) {
			char why[sizeof(list) + 64];

			snprintf(why, sizeof(why), "one type per VF, in VF order: %s", list);
			plan_row("vGPU types", "mixed sizes", p->ncards > 1 ? c->pf.str : NULL, why);
		} else {
			char why[96];

			/* A type no key chose is the card's default (D167), which follows its VF count. */
			if (c->type && !c->type_set)
				snprintf(why, sizeof(why), "the default type for %u VF%s; what vm attach gives each VM", c->vfs, c->vfs == 1 ? "" : "s");
			else
				snprintf(why, sizeof(why), "what vm attach gives each VM");
			plan_row("vGPU type", c->type_label, p->ncards > 1 ? c->pf.str : NULL, why);
		}
	}
	for (unsigned int i = 0; i < p->ncards; i++) {
		const struct gs_plan_card *c = &p->card[i];
		char name[16];

		gs_sched_describe(&c->sched, name, sizeof(name));
		plan_row("vGPU scheduler", name, p->ncards > 1 ? c->pf.str : NULL,
			 c->sched.policy == GS_SCHED_EQUAL_SHARE ? "every running VM gets the same share; no frame-rate cap" :
			 c->sched.policy == GS_SCHED_FIXED_SHARE ? "every VM gets the share its vGPU type sets; no frame-rate cap" :
								   "NVIDIA's default: a busy VM may use time the others leave");
	}
}

static const char *onoff(int v)
{
	return v ? "on" : "off";
}

/* The warning for a selected boot display GPU with the host display off (D147), before any confirmation; prog: program_word(). */
static void host_screen_rows(const struct gs_plan_facts *f, const struct gs_plan *p, const char *root, const char *prog)
{
	for (unsigned int i = 0; i < f->ncards; i++) {
		char text[1024], *line, *save = NULL;
		int selected = 0;

		for (unsigned int j = 0; j < p->ncards; j++)
			selected |= strcmp(p->card[j].pf.str, f->cards[i].card.pf.str) == 0;
		if (!selected || !gs_boot_display_off_text(p->display, &f->cards[i].card, gs_proxmox_host(root), prog, text, sizeof(text)))
			continue;
		for (line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
			printf("  %-16s %s\n", line == text ? "Host screen" : "", line);
	}
}

/* The host display's memory against the VFs of the plan, each VF counted as one VM of its type (D172): a warning row, never a refusal. */
static void desk_rows(const struct gs_plan_facts *f, const struct gs_plan *p, const struct gs_host *h)
{
	struct gs_config cfg;
	char path[GS_PATH_MAX], line[2048], *xml;
	size_t len;

	if (!p->display_on || gs_pathf(path, sizeof(path), "%s%s", h->root ? h->root : "", GS_VGPU_CONFIG) ||
	    gs_read_whole(path, &xml, &len, 64u << 20))
		return;
	memset(&cfg, 0, sizeof(cfg));
	cfg.display = p->display;
	cfg.host_desktop = p->desktop_on ? GS_DESKTOP_ON : GS_DESKTOP_OFF;
	for (unsigned int j = 0; j < p->ncards; j++) {
		const struct gs_plan_card *pc = &p->card[j];
		unsigned int types[GS_VFS_MAX], n = pc->vfs < GS_VFS_MAX ? pc->vfs : GS_VFS_MAX;
		struct gs_desk_need need;

		for (unsigned int k = 0; k < n; k++)
			types[k] = k < pc->nvf_types ? pc->vf_types[k] : pc->type;
		for (unsigned int i = 0; i < f->ncards; i++) {
			if (strcmp(f->cards[i].card.pf.str, pc->pf.str) != 0)
				continue;
			gs_desk_need_read(h, &cfg, &f->cards[i].card, xml, &need);
			if (gs_desk_mem_line(&pc->pf, &need, xml, types, n, line, sizeof(line)))
				printf("  %-16s %s\n", "Warning", line);
		}
	}
	free(xml);
}

static void render_plan(const struct gs_plan_facts *f, const struct gs_plan *p, const struct gs_host *h, const char *prog, const char *title)
{
	char list[96];
	int boot = 0;

	printf("\n%s\n\n", title);
	for (unsigned int i = 0; i < p->left_out; i++)
		printf("  Left out         %s: not selected\n", p->left_out_pf[i].str);
	card_rows(p);
	/* A set-up host whose GPU runs NVIDIA's driver but whose memory nvidia-smi could not read: said once, as no type size is checked then. */
	for (unsigned int i = 0; f->installed_kind == GS_INSTALLED_050 && i < f->ncards; i++) {
		const struct gs_card *c = &f->cards[i].card;

		for (unsigned int j = 0; j < p->ncards; j++)
			if (!strcmp(p->card[j].pf.str, c->pf.str) && !strcmp(c->driver, "nvidia") && !c->fb_total_mib && c->mem_unread[0])
				printf("  %-16s %s: could not read the GPU's memory with nvidia-smi: %s; type sizes were not checked\n", "Note", c->pf.str,
				       c->mem_unread);
	}
	for (unsigned int i = 0; i < p->ncards; i++)
		boot |= p->card[i].boot;
	plan_row("Host console", onoff(p->display_on), NULL,
		 p->display_on ? "the monitor on this GPU keeps showing the host" : boot ? "turned off" : "no selected GPU drives a monitor at boot");
	plan_row("Host desktop", onoff(p->desktop_on), NULL,
		 p->desktop_on ? "NVIDIA's graphics libraries draw the host's desktop" : "the host's graphical desktop does not use the GPU");
	if (p->display_on)
		printf("  %-16s %s\n  %-16s %s\n", "Note", GS_HOST_DISPLAY_NOTICE, "", GS_HOST_DISPLAY_MEMORY);
	desk_rows(f, p, h);
	host_screen_rows(f, p, h->root, prog);
	plan_row("Host CUDA", onoff(p->host_cuda), NULL, "CUDA programs on the host itself");
	if (p->host_cuda) {
		printf("  %-16s %s\n", "Note", GS_HOST_CUDA_NOTICE);
		/* D182: host CUDA does not run on a GPU under equal or fixed share. */
		for (unsigned int i = 0; i < p->ncards; i++) {
			char line[400];

			if (gs_sched_host_cuda_warning(&p->card[i].sched, p->card[i].pf.str, line, sizeof(line)))
				printf("  %-16s %s\n", "Warning", line);
		}
	}
	plan_row("Guest tools", onoff(!p->guest_tools_off), NULL,
		 p->guest_tools_off ? "vm attach inserts no ISO" : "an ISO with setup tools for each VM; vm attach inserts it");
	if (p->guest_lin.how || p->guest_win.how) {
		char v[96];

		snprintf(v, sizeof(v), "%s%s%s%s%s", p->guest_lin.how ? "Linux " : "", p->guest_lin.version, p->guest_lin.how && p->guest_win.how ? ", " : "",
			 p->guest_win.how ? "Windows " : "", p->guest_win.version);
		printf("  %-16s with NVIDIA's guest drivers %s, built on this host from your files\n", "", v);
	}
	if (f->bundle[0])
		printf("  NVIDIA files     NVIDIA vGPU software for Linux KVM: %s (host %s, Linux guest %s, Windows guest %s)\n", f->bundle,
		       f->bundle_ver[GS_BUNDLE_HOST], f->bundle_ver[GS_BUNDLE_LINUX], f->bundle_ver[GS_BUNDLE_WINDOWS]);
	plan_row("vGPU type list", "filtered", NULL, "each GPU gets its own list: the types that fit its memory, each count scaled to it");
	/* A selected GPU whose memory setup cannot read (no NVIDIA driver serves it yet): the table waits for the first boot's activation. */
	for (unsigned int i = 0, said = 0; !said && i < f->ncards; i++)
		for (unsigned int j = 0; !said && j < p->ncards; j++)
			if (!strcmp(p->card[j].pf.str, f->cards[i].card.pf.str) && !f->cards[i].mem_mib) {
				printf("  %-16s the vGPU type table is written at the first boot, from each card's memory\n", "");
				said = 1;
			}
	list[0] = '\0';
	for (int k = 0; k < GS_PIN_COUNT; k++) {
		if (!p->in[k].needed || p->in[k].how != GS_HOW_FETCH)
			continue;
		if (!list[0])
			printf("  Downloads        from NVIDIA's public archive, checked against recorded SHA-256 sums:\n");
		{
			const struct gs_confirmed_version *row = &gs_confirmed_versions(&(size_t){ 0 })[0];
			char desc[160];

			gs_nvkms_describe(row, desc, sizeof(desc));
			printf("                     %s\n", desc);
		}
		list[0] = 'x';
	}
	/* The vGPU host driver has its own row above; the Linux driver package comes from the same download. */
	for (int k = GS_PIN_COMPANION; k < GS_PIN_COUNT; k++)
		if (p->in[k].needed && p->in[k].how == GS_HOW_ASK && !(k == GS_PIN_COMPANION && p->in[GS_PIN_HOST_RUN].how == GS_HOW_ASK))
			printf("  Needs            %s: setup asks for it after you proceed\n", input_name[k]);
	if (f->bundle_skipped[0])
		printf("  Skipped          %s\n", f->bundle_skipped);
}

/* ---- Customize ------------------------------------------------------------------------------------------------------ */

/* The state of one interactive run: the host's facts, the flags so far (the user's and the answers), and the plan built from them. */
struct run {
	const struct gs_setup_host *s;
	const char *self, *path;
	struct gs_plan_facts *f;
	struct gs_install_opts flags;
	struct gs_plan p;
	char fetchdir[GS_PATH_MAX];
	char package_new[GS_PATH_MAX]; /* the installed file this package's build differs in; "" when it is the installed build */
	char from_bundle[GS_BUNDLE_PARTS][GS_PATH_MAX]; /* the download's files this run took (in fetchdir for a zip); "" when not taken */
	char bundle_sha[GS_BUNDLE_PARTS][65];
};

/* The plan from the facts and flags so far. */
static int rebuild(struct run *r)
{
	return gs_plan_build(r->f, &r->flags, &r->p);
}

static struct gs_card_opt *card_flag(struct run *r, const struct gs_addr *pf)
{
	for (unsigned int i = 0; i < r->flags.ncard; i++)
		if (strcmp(r->flags.card[i].pf.str, pf->str) == 0)
			return &r->flags.card[i];
	if (r->flags.ncard == GS_CFG_MAX_BDFS)
		return NULL;
	memset(&r->flags.card[r->flags.ncard], 0, sizeof(r->flags.card[0]));
	r->flags.card[r->flags.ncard].pf = *pf;
	return &r->flags.card[r->flags.ncard++];
}

static void set_devices(struct run *r)
{
	r->flags.ndevices = 0;
	for (unsigned int i = 0; i < r->p.ncards; i++)
		r->flags.devices[r->flags.ndevices++] = r->p.card[i].pf;
}

/*
 * The cards the config already selects join the selection a --device flag names: the config's cards first, in its order, then
 * the cards it does not select, so a run that names a selected card writes the same bdfs line.
 */
static void keep_selected(struct run *r)
{
	const struct gs_config *cfg = &r->f->cfg;
	struct gs_addr named[GS_CFG_MAX_BDFS];
	unsigned int n = r->flags.ndevices;

	memcpy(named, r->flags.devices, n * sizeof(named[0]));
	r->flags.ndevices = 0;
	for (unsigned int i = 0; i < cfg->nbdfs && r->flags.ndevices < GS_CFG_MAX_BDFS; i++)
		r->flags.devices[r->flags.ndevices++] = cfg->bdfs[i];
	for (unsigned int k = 0; k < n && r->flags.ndevices < GS_CFG_MAX_BDFS; k++) {
		unsigned int i = 0;

		while (i < cfg->nbdfs && strcmp(named[k].str, cfg->bdfs[i].str))
			i++;
		if (i == cfg->nbdfs)
			r->flags.devices[r->flags.ndevices++] = named[k];
	}
}

/* P2: which GPUs serve VMs. */
static int page_cards(struct run *r)
{
	const struct gs_setup_host *s = r->s;
	const struct gs_plan_facts *f = r->f;
	int chosen[GS_CFG_MAX_BDFS];
	char ans[256], hint[160];

	if (f->ncards < 2)
		return 0;
	printf("\nWhich GPUs should serve VMs?\n");
	for (unsigned int i = 0; i < f->ncards; i++) {
		const struct gs_device *e = f->cards[i].card.entry;

		printf("  %u) %s  %s (%s)%s\n", i + 1, f->cards[i].card.pf.str, e ? e->name : "unknown", e ? gs_generation_name(e->generation) : "?",
		       f->cards[i].boot ? "  boot display" : "");
	}
	snprintf(hint, sizeof(hint), "Answer all, a number, or numbers separated by commas. Enter keeps the current selection.");
	for (;;) {
		if (ask(s, "GPUs", hint, "--device ADDRESS", ans, sizeof(ans)))
			return -1;
		if (!ans[0])
			return 0;
		if (parse_choice(ans, f->ncards, chosen) == 0)
			break;
		printf("  answer all, or numbers from 1 to %u\n", f->ncards);
	}
	r->flags.ndevices = 0;
	for (unsigned int i = 0; i < f->ncards; i++)
		if (chosen[i])
			r->flags.devices[r->flags.ndevices++] = f->cards[i].card.pf;
	return 0;
}

/* A number from 1 to max, the word (NULL: none) for 0, or an empty answer for def. 0 with *out; -1 at the end of input. */
static int ask_number(const struct gs_setup_host *s, const char *question, const char *hint, unsigned int def, unsigned int max,
		      const char *word, const char *flag, unsigned int *out)
{
	char ans[32], q[1024];

	for (;;) {
		char *end;
		unsigned long v;

		snprintf(q, sizeof(q), "%s [%u]", question, def);
		if (ask(s, q, hint, flag, ans, sizeof(ans)))
			return -1;
		if (!ans[0]) {
			*out = def;
			return 0;
		}
		if (word && strcmp(ans, word) == 0) {
			*out = 0;
			return 0;
		}
		v = strtoul(ans, &end, 10);
		if (!*end && ans[0] >= '0' && ans[0] <= '9' && v >= 1 && v <= max) {
			*out = (unsigned int)v;
			return 0;
		}
		printf("  answer a number from 1 to %u%s%s\n", max, word ? " or " : "", word ? word : "");
	}
}

/* The VF count of plan card i: asked, put into the flags, the plan built again. 0, or -1 at the end of input. */
static int ask_card_vfs(struct run *r, unsigned int i)
{
	const struct gs_plan_card *c = &r->p.card[i];
	char q[200], hint[640], flag[80];
	unsigned int v;
	struct gs_card_opt *o;

	snprintf(q, sizeof(q), "How many VMs should share this GPU (VFs)?");
	snprintf(hint, sizeof(hint), "Each VF is one virtual GPU for one VM. This GPU supports 1 to %u.", c->vfs_max ? c->vfs_max : GS_DEFAULT_VFS);
	snprintf(flag, sizeof(flag), "--vfs %s=N", c->pf.str);
	if (ask_number(r->s, q, hint, c->vfs, c->vfs_max ? c->vfs_max : GS_DEFAULT_VFS, NULL, flag, &v))
		return -1;
	if (v != c->vfs && (o = card_flag(r, &c->pf)))
		o->vfs = v;
	rebuild(r);
	c = &r->p.card[i];
	if (c->fit[0])
		printf("\n  %s\n", c->fit);
	return 0;
}

/* The inspected card of plan card c, with the type table the facts read; NULL when the facts have no such card. */
static const struct gs_card *fact_card(const struct run *r, const struct gs_plan_card *c)
{
	for (unsigned int k = 0; k < r->f->ncards; k++)
		if (strcmp(r->f->cards[k].card.pf.str, c->pf.str) == 0)
			return &r->f->cards[k].card;
	return NULL;
}

/* The flags of the cards at the end of the list that say nothing (a card the page looked at and left as it is) are dropped. */
static void trim_card_flags(struct run *r)
{
	while (r->flags.ncard) {
		const struct gs_card_opt *c = &r->flags.card[r->flags.ncard - 1];

		if (c->vfs || c->type || c->clear_type || c->nvf_types || c->clear_vf_types || c->frl.mode || c->sched_set)
			break;
		r->flags.ncard--;
	}
}

/*
 * 1 when the VF count of plan card c is one the user chose (a flag or answer of this run, or the config's vfs keys): the plan then
 * refuses a type that holds fewer VFs (gs_card_type_refusal()) instead of lowering the count, so the type question offers only
 * the types that hold it.
 */
static int card_vfs_chosen(const struct run *r, const struct gs_plan_card *c)
{
	for (unsigned int k = 0; k < r->flags.ncard; k++)
		if (strcmp(r->flags.card[k].pf.str, c->pf.str) == 0 && r->flags.card[k].vfs)
			return 1;
	return r->flags.vfs || gs_config_vfs_is_set(&r->f->cfg, c->pf.str);
}

/* The vGPU type of every VF of plan card i: one of the types the card fits once its list is known. 0, or -1 at the end of input. */
static int ask_card_type(struct run *r, unsigned int i, int own_page)
{
	const struct gs_plan_card *c = &r->p.card[i];
	const struct gs_card *fc = fact_card(r, c);
	char q[200], hint[1024], flag[80], list[512], fits[64];
	const char *more = !own_page
		? "\n  To give each VF its own size, run sudo geforce-sriov setup again and choose \"Change the VFs and vGPU types of one card\"." : "";
	unsigned int t, need = card_vfs_chosen(r, c) ? c->vfs : 0;
	struct gs_card_opt *o;

	snprintf(q, sizeof(q), "How much video memory should each VM get (vGPU type)?");
	if (need)
		snprintf(fits, sizeof(fits), "Sizes this GPU fits for %u VF%s", need, need == 1 ? "" : "s");
	else
		snprintf(fits, sizeof(fits), "Sizes this GPU fits");
	list[0] = '\0';
	if (fc)
		gs_card_type_list(fc, need, list, sizeof(list));
	if (list[0])
		snprintf(hint, sizeof(hint), "Every VF of this GPU gets the same size. %s: %s.\n"
			 "  Enter the type number of one, or press Enter for %s.%s", fits, list, c->type_label, more);
	else if (r->f->installed_kind == GS_INSTALLED_050 && fc && strcmp(fc->driver, "nvidia") == 0)
		/* Set up, and NVIDIA's driver runs on the card: activation's reading of the list, or nvidia-smi's of the memory, failed. */
		snprintf(hint, sizeof(hint), "Press Enter for %s. This GPU's list of sizes cannot be read now: NVIDIA's driver runs on it, and nvidia-smi\n"
			 "  gave neither its vGPU types nor its memory (%s%s%s).%s", c->type_label, fc->mem_unread[0] ? fc->mem_unread : "`nvidia-smi -i ",
			 fc->mem_unread[0] ? "" : c->pf.str, fc->mem_unread[0] ? "" : " --query-gpu=memory.total --format=csv` shows why", more);
	else
		snprintf(hint, sizeof(hint), "Press Enter for %s. The list of sizes appears after the %s boot;\n"
			 "  run sudo geforce-sriov setup then to choose another.%s", c->type_label,
			 r->f->installed_kind == GS_INSTALLED_NONE ? "first" : "next", more);
	/* A type a key chose can go back to the default type (D167: the largest that lets every VF of the card run at once). */
	if (c->type_set)
		snprintf(hint + strlen(hint), sizeof(hint) - strlen(hint), "\n  Answer default for the default type: the largest that lets every VF run at once.");
	snprintf(flag, sizeof(flag), c->type_set ? "--type %s=N|default" : "--type %s=N", c->pf.str);
	for (;;) {
		int was_refused = r->p.refused;
		struct gs_card_opt saved;

		if (ask_number(r->s, q, hint, c->type, GS_VGPU_TYPE_MAX, c->type_set ? "default" : NULL, flag, &t))
			return -1;
		if (t && t != c->type && list[0] && !gs_card_type_offered(fc, t, need)) {
			printf("  type %u does not fit %s. %s: %s.\n", t, need ? "that many VFs on this GPU" : "this GPU", fits, list);
			continue;
		}
		if (t == c->type || !(o = card_flag(r, &c->pf)))
			break;
		/* The plan is the rule: a type it refuses is said, and the question is asked again with nothing changed. */
		saved = *o;
		o->type = t;
		o->clear_type = !t;
		rebuild(r);
		if (!r->p.refused || was_refused)
			return 0;
		fputs(r->p.refusal, stdout);
		printf("\n");
		*o = saved;
		trim_card_flags(r);
		rebuild(r);
		c = &r->p.card[i];
	}
	rebuild(r);
	return 0;
}

/*
 * The scheduler of plan card i (src/scheduler.c): NVIDIA's RmPVMRL is per GPU. Enter keeps it; an answer equal to the host's
 * scheduler on a card without its own key changes nothing. 0, or -1 at the end of input.
 */
static int ask_card_sched(struct run *r, unsigned int i)
{
	const struct gs_plan_card *c = &r->p.card[i];
	char q[120], hint[640], flag[80], ans[32];
	unsigned char policy;
	struct gs_card_opt *o;

	snprintf(q, sizeof(q), "vGPU scheduler for this GPU? [%s]", gs_sched_text(c->sched.policy));
	snprintf(hint, sizeof(hint), "best-effort  NVIDIA's default: a busy VM may use time the others leave; NVIDIA's frame-rate cap applies\n"
		 "  equal-share  every running VM gets the same share; no frame-rate cap, as NVIDIA does\n"
		 "  fixed-share  every VM gets the share its vGPU type sets; no frame-rate cap, as NVIDIA does\n"
		 "  %s", c->sched_now ? "No VF of this GPU has a vGPU type, so a change applies now and stays for later boots."
				     : "A change takes effect at the next boot.");
	snprintf(flag, sizeof(flag), "--scheduler %s=best-effort|equal-share|fixed-share", c->pf.str);
	for (;;) {
		int was_refused = r->p.refused;
		struct gs_card_opt saved;

		if (ask(r->s, q, hint, flag, ans, sizeof(ans)))
			return -1;
		if (!ans[0] || (gs_sched_parse(ans, &policy) == 0 && policy == c->sched.policy))
			break;
		if (gs_sched_parse(ans, &policy)) {
			printf("  answer best-effort, equal-share or fixed-share\n");
			continue;
		}
		if (!(o = card_flag(r, &c->pf)))
			break;
		saved = *o;
		o->sched_set = 1;
		memset(&o->sched, 0, sizeof(o->sched));
		o->sched.policy = policy;
		/* A cap "off" belongs to best effort only: a share has no cap, so the card's cap setting goes back to NVIDIA's. */
		if (policy != GS_SCHED_BEST_EFFORT && c->frl.mode == GS_FRL_OFF)
			o->frl.mode = GS_FRL_DEFAULT;
		/* The plan is the rule (D177: a share and the host display on one GPU): a scheduler it refuses is said, and asked again. */
		rebuild(r);
		if (!r->p.refused || was_refused)
			return 0;
		fputs(r->p.refusal, stdout);
		*o = saved;
		trim_card_flags(r);
		rebuild(r);
		c = &r->p.card[i];
	}
	rebuild(r);
	return 0;
}

/*
 * The frame-rate cap of plan card i's VMs under best effort: NVIDIA's limiter holds a presenting guest at 60 FPS (src/frl.c). The
 * shares have no cap, so setup asks this only on a best effort card. 0, or -1 at the end of input.
 */
static int ask_card_frl(struct run *r, unsigned int i)
{
	const struct gs_plan_card *c = &r->p.card[i];
	char q[80], flag[80], ans[32];
	struct gs_frl f;
	struct gs_card_opt *o;

	snprintf(q, sizeof(q), "Frame-rate cap for VMs on this GPU? [%s]", gs_frl_text(&c->frl));
	snprintf(flag, sizeof(flag), "--frame-rate-cap %s=default|off", c->pf.str);
	for (;;) {
		if (ask(r->s, q, "default  NVIDIA's 60 FPS cap\n  off      no cap", flag, ans, sizeof(ans)))
			return -1;
		if (!ans[0])
			break;
		if (gs_frl_parse(ans, &f) == 0) {
			if ((f.mode == GS_FRL_OFF) != (c->frl.mode == GS_FRL_OFF) && (o = card_flag(r, &c->pf)))
				o->frl = f;
			break;
		}
		printf("  answer default or off\n");
	}
	rebuild(r);
	return 0;
}

/* Every other selected GPU takes the first one's VF count, vGPU type and frame-rate cap. */
static void same_for_all(struct run *r)
{
	const struct gs_plan_card *a = &r->p.card[0];

	for (unsigned int j = 1; j < r->p.ncards; j++) {
		const struct gs_plan_card *c = &r->p.card[j];
		int frl = a->frl.mode != c->frl.mode;
		int sched = a->sched_own != c->sched_own || a->sched.policy != c->sched.policy;
		struct gs_card_opt *o;

		if ((a->vfs == c->vfs && a->type == c->type && !frl && !sched) || !(o = card_flag(r, &c->pf)))
			continue;
		if (a->vfs != c->vfs)
			o->vfs = a->vfs;
		if (a->type != c->type)
			o->type = a->type;
		if (frl)
			o->frl = a->frl.mode ? a->frl : (struct gs_frl){ .mode = GS_FRL_DEFAULT };
		if (sched) {
			o->sched_set = a->sched_own ? 1 : -1;
			o->sched = a->sched_own ? a->sched : (struct gs_sched){ 0 };
		}
	}
	rebuild(r);
}

/*
 * P3: the VF count, the vGPU type, the scheduler and the frame-rate cap of each selected GPU. GPUs of one model can share one set
 * of answers: then the questions are asked once and apply to every selected GPU.
 */
static int page_per_card(struct run *r)
{
	int same = r->p.ncards > 1, alike = 1;

	for (unsigned int i = 0; i < r->p.ncards; i++) {
		const struct gs_plan_card *a = &r->p.card[0], *c = &r->p.card[i];

		same &= c->entry && c->entry == a->entry;
		/* Enter keeps the settings: yes only while every GPU has the first one's settings now. */
		alike &= c->vfs == a->vfs && c->type == a->type && c->nvf_types == a->nvf_types && c->frl.mode == a->frl.mode &&
			 c->sched.policy == a->sched.policy;
	}
	if (same && (same = ask_setting(r->s, "Use the same settings for every GPU?",
					"Yes: the questions below are asked once and apply to every selected GPU.", NULL, alike)) < 0)
		return -1;
	for (unsigned int i = 0; i < r->p.ncards; i++) {
		const struct gs_plan_card *c = &r->p.card[i];

		if (!c->entry)
			continue;
		if (same)
			printf("\nEvery selected GPU  %s (%s)\n", c->entry->name, gs_generation_name(c->entry->generation));
		else
			printf("\nGPU %s  %s (%s)\n", c->pf.str, c->entry->name, gs_generation_name(c->entry->generation));
		if (ask_card_vfs(r, i) || ask_card_type(r, i, 0) || ask_card_sched(r, i) ||
		    (r->p.card[i].sched.policy == GS_SCHED_BEST_EFFORT && ask_card_frl(r, i)))
			return -1;
		if (same) {
			same_for_all(r);
			break;
		}
	}
	return 0;
}

/* ---- the card page: one card's view and its VF count, type and per-VF types ----------------------------------------------- */

/* The VM files of this host: the setup host's root, "" on the live host. */
static void vm_users_of(const struct gs_setup_host *s, struct gs_vm_users *vm)
{
	gs_vm_users_read(s->h->root ? s->h->root : "", vm);
}

/* The view of plan card i as installed (the installed settings, the facts the plan was built from); 0, or -1 when the facts have no such card. */
static int view_of(const struct run *r, unsigned int i, const struct gs_vm_users *vm, struct gs_card_view *v)
{
	for (unsigned int k = 0; k < r->f->ncards; k++)
		if (strcmp(r->f->cards[k].card.pf.str, r->p.card[i].pf.str) == 0) {
			gs_card_view_read(r->s->h, &r->f->cfg, &r->f->cards[k].card, vm->read ? vm : NULL, v);
			return 0;
		}
	return -1;
}

/* A list of type IDs, "1519,1519,1521": 0 with n and ids, -1 on anything else. */
static int parse_type_list(const char *s, unsigned int *ids, unsigned int *n)
{
	*n = 0;
	while (*s) {
		char tok[16];
		size_t len = strcspn(s, ", ");

		if (!len || len >= sizeof(tok) || *n == GS_VFS_MAX)
			return -1;
		memcpy(tok, s, len);
		tok[len] = '\0';
		if (gs_parse_vgpu_type(tok, &ids[*n]))
			return -1;
		(*n)++;
		s += len;
		while (*s == ',' || *s == ' ')
			s++;
	}
	return *n ? 0 : -1;
}

/* A type for each VF of plan card i, on a card whose row offers mixed sizes. 0, or -1 at the end of input. */
static int ask_card_mixed(struct run *r, unsigned int i)
{
	const struct gs_plan_card *c = &r->p.card[i];
	struct gs_card_opt *o;
	char q[200], hint[400], ans[160];
	int y;

	/* Mixed sizes are refused on a card the host uses (gs_card_mixed()): the question would offer only a refusal. */
	if (c->vfs < 2 || r->p.host_cuda || (c->boot && r->p.display == GS_DISPLAY_BOOT_GPU))
		return 0;
	snprintf(q, sizeof(q), "Give each VF its own vGPU type? [%s]", c->nvf_types ? "Y/n" : "y/N");
	y = ask_default(r->s, q, "Mixed sizes: one VF can be larger than the next. The sizes must add up to what the GPU's memory holds.",
			"--vf-types ADDRESS=ID,ID,... or --vf-types ADDRESS=none", c->nvf_types ? 1 : 0);
	if (y < 0)
		return -1;
	if (!y) {
		if (c->nvf_types && (o = card_flag(r, &c->pf))) {
			o->clear_vf_types = 1;
			rebuild(r);
		}
		return 0;
	}
	for (;;) {
		unsigned int ids[GS_VFS_MAX], n, k;
		char def[GS_VFS_MAX * 6] = "";
		struct gs_card_opt saved;

		c = &r->p.card[i];
		for (k = 0; k < c->vfs && k < GS_VFS_MAX; k++)
			snprintf(def + strlen(def), sizeof(def) - strlen(def), "%s%u", k ? "," : "", c->nvf_types && k < c->nvf_types ? c->vf_types[k] : c->type);
		snprintf(hint, sizeof(hint), "One vGPU type ID for each VF, in VF order, separated by commas. Enter keeps %s.", def);
		snprintf(q, sizeof(q), "Type of each VF? [%s]", def);
		if (ask(r->s, q, hint, "--vf-types ADDRESS=ID,ID,...", ans, sizeof(ans)))
			return -1;
		if (!ans[0])
			gs_copy(ans, sizeof(ans), def);
		if (parse_type_list(ans, ids, &n) || n < 2) {
			printf("  answer at least two type IDs separated by commas\n");
			continue;
		}
		if (!(o = card_flag(r, &c->pf)))
			return 0;
		saved = *o;
		o->clear_vf_types = 0;
		o->nvf_types = n;
		memcpy(o->vf_types, ids, sizeof(ids[0]) * n);
		o->vfs = n;
		rebuild(r);
		if (r->p.refused) {
			fputs(r->p.refusal, stdout);
			printf("\n");
			*o = saved;
			trim_card_flags(r);
			rebuild(r);
			continue;
		}
		return 0;
	}
}

/*
 * The card page of an installed host: pick a card, see it with its VMs and problems, then change its VF count, its vGPU type and
 * its per-VF types. A change that activation applies at once (type, per-VF types) is not offered while a VM runs on the card, or
 * while it is unknown which VMs do; a VF count only writes the settings and is always offered. 0, or -1 at the end of input.
 */
static int page_card(struct run *r)
{
	unsigned int n = r->p.ncards, pick = 0, i;
	struct gs_vm_users *vm = calloc(1, sizeof(*vm));
	struct gs_card_view *v = calloc(1, sizeof(*v));
	char who[512];
	int running, rc = 0;

	if (!vm || !v) {
		free(vm);
		free(v);
		return -1;
	}
	if (n > 1) {
		unsigned int num;

		printf("\nWhich GPU?\n");
		for (i = 0; i < n; i++)
			printf("  %u) %s  %s (%s)\n", i + 1, r->p.card[i].pf.str, r->p.card[i].entry ? r->p.card[i].entry->name : "unknown",
			       r->p.card[i].entry ? gs_generation_name(r->p.card[i].entry->generation) : "?");
		if (ask_number(r->s, "GPU number", "Enter the number of the GPU to change.", 1, n, NULL, NULL, &num)) {
			rc = -1;
			goto out;
		}
		pick = num - 1;
	}
	if (!r->p.card[pick].entry)
		goto out;
	vm_users_of(r->s, vm);
	if (view_of(r, pick, vm, v))
		goto out;
	gs_card_view_page(v);
	running = gs_card_view_running(v, who, sizeof(who));
	if (running > 0)
		printf("\nA VM is running on this GPU: %s. The type and the per-VF types can be changed after it stops; the VF count can be\n"
		       "changed now.\n", who);
	else if (running < 0)
		printf("\nWhich VMs use this GPU is unknown (cannot read %s). The type and the per-VF types need a GPU with no VM, so\n"
		       "they are not offered; the VF count can be changed now.\n", v->unreadable);
	if (ask_card_vfs(r, pick))
		rc = -1;
	else if (running == 0 && (ask_card_type(r, pick, 1) || ask_card_mixed(r, pick)))
		rc = -1;
out:
	free(vm);
	free(v);
	return rc;
}

/* The plan of the installed settings: no flags. */
static void installed_plan(const struct run *r, struct gs_plan *base)
{
	struct gs_install_opts none;

	memset(&none, 0, sizeof(none));
	none.ov.ari = none.ov.msix = GS_SW_UNSET;
	gs_plan_build(r->f, &none, base);
}

/*
 * An installed host: a change that activation applies at once (the type, the per-VF types) is refused while a VM
 * runs on the card, or while it is unknown which VMs do. A VF count only writes the settings and is never refused for that. The
 * installed settings are the plan with no flags. 0, or GS_EXIT_REFUSED with the cards and VMs named and nothing changed.
 */
static int guard_immediate(struct run *r)
{
	struct gs_plan base;
	struct gs_vm_users *vm;
	int refused = 0;

	if (r->f->installed_kind != GS_INSTALLED_050)
		return 0;
	installed_plan(r, &base);
	vm = calloc(1, sizeof(*vm));
	if (!vm)
		return GS_EXIT_FAIL;
	vm_users_of(r->s, vm);
	for (unsigned int i = 0; i < r->p.ncards; i++) {
		const struct gs_plan_card *a = &r->p.card[i], *b = NULL;
		struct gs_card_view *v;
		char who[512];
		const char *what;
		int running;

		for (unsigned int k = 0; k < base.ncards; k++)
			if (strcmp(base.card[k].pf.str, a->pf.str) == 0)
				b = &base.card[k];
		if (!b || !a->entry)
			continue;
		what = a->type != b->type ? "the vGPU type" :
		       a->nvf_types != b->nvf_types || memcmp(a->vf_types, b->vf_types, sizeof(a->vf_types)) != 0 ? "the per-VF vGPU types" : NULL;
		if (!what)
			continue;
		if (!(v = calloc(1, sizeof(*v))))
			continue;
		if (view_of(r, i, vm, v) == 0) {
			running = gs_card_view_running(v, who, sizeof(who));
			if (running > 0)
				fprintf(stderr, "Cannot change %s of %s now: these VMs are running on it: %s.\n", what, a->pf.str, who);
			else if (running < 0)
				fprintf(stderr, "Cannot change %s of %s now: which VMs use it is unknown (cannot read %s).\n", what, a->pf.str,
					v->unreadable);
			refused |= running != 0;
		}
		free(v);
	}
	free(vm);
	if (refused)
		fprintf(stderr, "Nothing changed. Stop them, then run: sudo geforce-sriov setup\n");
	return refused ? GS_EXIT_REFUSED : 0;
}

/* After the cost of a change: the VMs that use each card the change touches, from the installed view. */
static void print_vm_impact(const struct run *r)
{
	struct gs_install_opts none;
	struct gs_plan base;
	struct gs_vm_users *vm;

	if (r->f->installed_kind != GS_INSTALLED_050)
		return;
	memset(&none, 0, sizeof(none));
	none.ov.ari = none.ov.msix = GS_SW_UNSET;
	gs_plan_build(r->f, &none, &base);
	vm = calloc(1, sizeof(*vm));
	if (!vm)
		return;
	vm_users_of(r->s, vm);
	for (unsigned int i = 0; i < r->p.ncards; i++) {
		const struct gs_plan_card *a = &r->p.card[i], *b = NULL;
		struct gs_card_view *v;

		for (unsigned int k = 0; k < base.ncards; k++)
			if (strcmp(base.card[k].pf.str, a->pf.str) == 0)
				b = &base.card[k];
		if (!b || !a->entry || (a->vfs == b->vfs && a->type == b->type && a->nvf_types == b->nvf_types &&
					memcmp(a->vf_types, b->vf_types, sizeof(a->vf_types)) == 0))
			continue;
		if (!(v = calloc(1, sizeof(*v))))
			continue;
		if (view_of(r, i, vm, v) == 0) {
			if (v->users_unknown) {
				printf("  - Which VMs use %s is unknown (cannot read %s): stop every VM that uses its VFs first.\n", a->pf.str, v->unreadable);
			} else if (v->nuser) {
				printf("  - VMs that use %s:", a->pf.str);
				unsigned int shown = 0;

				for (unsigned int k = 0; k < v->nuser; k++) {
					const struct gs_vf_user *u = &v->user[k];
					int dup = 0;

					if (u->mapping[0] && !u->holds)
						for (unsigned int j = 0; j < k; j++)
							dup |= strcmp(v->user[j].vmid, u->vmid) == 0 && strcmp(v->user[j].mapping, u->mapping) == 0;
					if (dup)
						continue;
					if (u->mapping[0] && !u->holds)
						printf("%s %s (%s, mapping %s)", shown++ ? "," : "", u->vmid, u->running ? "running" : "stopped", u->mapping);
					else
						printf("%s %s (%s, VF %s)", shown++ ? "," : "", u->vmid, u->running ? "running" : "stopped", u->vf);
				}
				printf("\n");
			} else if (vm->read) {
				printf("  - No VM uses %s.\n", a->pf.str);
			}
		}
		free(v);
	}
	free(vm);
}

/* P4: host console, host desktop and host CUDA. */
static int page_features(struct run *r)
{
	const struct gs_setup_host *s = r->s;
	const struct gs_plan *p = &r->p;
	int boot = 0, y;

	for (unsigned int i = 0; i < p->ncards; i++)
		boot |= p->card[i].boot;
	if (boot) {
		/* Installed: what the build draws now. Fresh: off, as on NVIDIA's vGPU host (D147), unless --display asks for it. */
		int on = p->display_on;

		y = ask_setting(s, "Show the host console on this GPU's monitor?",
				"Needs the Linux driver package from NVIDIA's vGPU software download, and NVIDIA's public kernel source, which setup downloads or finds. Answer n and the host console is not drawn by NVIDIA's driver.\n"
				"  " GS_HOST_DISPLAY_NOTICE " " GS_HOST_DISPLAY_MEMORY,
				"--display=boot-gpu or --display=off", on);
		if (y < 0)
			return -1;
		/*
		 * Only a changed answer is a flag: an unchanged one keeps the installed build and needs no input again. The desktop draws on
		 * the host console, so turning the console off turns it off too.
		 */
		if (y != on) {
			r->flags.display_set = 1;
			r->flags.display = y ? GS_DISPLAY_BOOT_GPU : GS_DISPLAY_OFF;
			if (!y && p->desktop == GS_DESKTOP_ON) {
				r->flags.host_desktop_set = 1;
				r->flags.host_desktop = GS_DESKTOP_OFF;
			}
		}
		rebuild(r);
		p = &r->p;
	}
	if (p->display_on) {
		y = ask_setting(s, "Draw the host desktop with the GPU?",
				"Installs NVIDIA's graphics libraries and programs where NVIDIA's installer puts them. A file of another package is set aside and put back by uninstall.",
				"--host-desktop=on or --host-desktop=off", p->desktop_on);
		if (y < 0)
			return -1;
		if (y != p->desktop_on) {
			r->flags.host_desktop_set = 1;
			r->flags.host_desktop = y ? GS_DESKTOP_ON : GS_DESKTOP_OFF;
		}
		rebuild(r);
		p = &r->p;
	}
	y = ask_setting(s, "Build NVIDIA's CUDA support for the host too?",
			"Lets CUDA programs run on the host itself. Needs the Linux driver package from NVIDIA's vGPU software download.\n  " GS_HOST_CUDA_NOTICE,
			"--host-cuda=on or --host-cuda=off", p->host_cuda);
	if (y < 0)
		return -1;
	if (y != p->host_cuda) {
		int was_refused = p->refused, set = r->flags.host_cuda_set, was = r->flags.host_cuda;

		r->flags.host_cuda_set = 1;
		r->flags.host_cuda = y;
		/* The plan is the rule (D182: host CUDA needs a best effort GPU): an answer it refuses is said, and the setting stays. */
		rebuild(r);
		if (r->p.refused && !was_refused) {
			fputs(r->p.refusal, stdout);
			r->flags.host_cuda_set = set;
			r->flags.host_cuda = was;
		}
	}
	rebuild(r);
	return 0;
}

/* The guest tools ISO: the same question on every host. */
static int page_guest_tools(struct run *r)
{
	int on = !r->p.guest_tools_off;
	int y = ask_setting(r->s, "Put the guest tools ISO on this host?",
			    r->p.guest_lin.how || r->p.guest_win.how ?
				    "It holds the setup tools you run inside each VM, and NVIDIA's guest drivers from your files: setup builds it on this host.\n"
				    "  vm attach inserts it into the VM's CD drive, and the guest tools install the driver." :
				    "It holds the setup tools you run inside each VM. vm attach inserts it into the VM's CD drive.\n"
				    "  You install NVIDIA's guest driver yourself.",
			    "--guest-tools=on or --guest-tools=off", on);

	if (y < 0)
		return -1;
	if (y != on) {
		r->flags.guest_set = 1;
		r->flags.guest_off = !y;
	}
	rebuild(r);
	return 0;
}

/* P7: the settings few people need. */
static int page_advanced(struct run *r)
{
	const struct gs_setup_host *s = r->s;
	int y, on;

	y = ask_default_no(s, "Show advanced settings? [y/N]",
			   "Low-level PCIe switches for Ampere and Ada cards. A Blackwell card shows ARI and MSI-X itself, so they do not change it. "
			   "Most hosts never need them.", NULL);
	if (y <= 0)
		return y;
	on = r->p.ari != GS_SW_OFF;
	y = ask_setting(s, on ? "Keep ARI on?" : "Turn ARI on?", "Lets the PCIe bridge reach the GPU's extra VFs. Leave it on unless a host check says otherwise.",
			"--ari=on or --ari=off", on);
	if (y < 0)
		return -1;
	if (y != on)
		r->flags.ov.ari = y ? GS_SW_ON : GS_SW_OFF;
	on = r->p.msix != GS_SW_OFF;
	y = ask_setting(s, on ? "Keep MSI-X on?" : "Turn MSI-X on?", "Turns on the GPU's interrupts for VFs. Leave it on unless a host check says otherwise.",
			"--msix=on or --msix=off", on);
	if (y < 0)
		return -1;
	if (y != on)
		r->flags.ov.msix = y ? GS_SW_ON : GS_SW_OFF;
	rebuild(r);
	return 0;
}

/* P8: the download, when NVIDIA's public kernel module source is missing and setup can fetch it. */
static int page_downloads(struct run *r)
{
	char desc[200];
	int y;
	const struct gs_plan_input_fact *in = &r->f->in[GS_PIN_NVKMS];

	if (!r->p.in[GS_PIN_NVKMS].needed || !in->fetchable || in->kept)
		return 0;
	gs_nvkms_describe(input_row(&r->flags), desc, sizeof(desc));
	printf("\nSetup can download %s from NVIDIA's public archive.\n", desc);
	y = ask_default(r->s, "Download now? [Y/n]",
			"The file is checked against a recorded SHA-256 sum before it is used. Answer n to give your own copy.", "--download=on or --download=off",
			r->p.download);
	if (y < 0)
		return -1;
	r->flags.download_set = 1;
	r->flags.download = y;
	rebuild(r);
	return 0;
}

static int customize(struct run *r)
{
	printf("\nCustomize. Press Enter on any question to keep the value in brackets.\n");
	rebuild(r);
	if (page_cards(r))
		return -1;
	rebuild(r);
	if (page_per_card(r) || page_features(r) || page_guest_tools(r) || page_advanced(r) ||
	    page_downloads(r))
		return -1;
	return 0;
}

/* ---- the plan is confirmed -------------------------------------------------------------------------------------------- */

/* "\nStop here: ...", and code, for the first step that failed. */
static int stopped(const char *what, int code)
{
	printf("\nStopped: %s exited with %d.\n", what, code);
	return code;
}

/* NVIDIA's driver is loaded: its version file exists, as activation reads it. */
static int nvidia_loaded(const struct gs_host *h)
{
	char p[GS_PATH_MAX];

	return !gs_pathf(p, sizeof(p), "%s/driver/nvidia/version", h->proc) && gs_exists(p);
}

/*
 * 1 when the build record proves the installed module carries the requested features. The record is the one the setup host
 * names (s->build; the live host's on a live root), so a fixture host never reads the machine it runs on.
 */
static int features_recorded(const struct gs_setup_host *s, const struct gs_config *cfg, int display)
{
	struct gs_build b;

	if (!gs_build_identity(s->build, gs_is_live_root(s->h->sys), &b) || b.state != GS_BUILD_MATCHES)
		return 0;
	if (b.display < 0 || b.host_cuda < 0)
		return 0;
	return b.display == display && b.host_cuda == (cfg->host_cuda == GS_SW_ON);
}

/* The install step of this run, with the feature selection and the D3cold consent it should write: o as the shared writer gives it. */
static int run_install(const struct gs_setup_host *s, const char *self, const struct gs_install_opts *o, int d3cold)
{
	struct gs_install_opts run = *o;
	struct gs_opts_argv a;

	run.disable_d3cold = d3cold;
	/* NVIDIA's license is the host driver package's: without one (the driver is on the host already) install runs no installer. */
	if (!run.driver_file)
		run.accept_nvidia_license = 0;
	/* setup gives the closing instructions; install then prints none of its own. */
	run.from_setup = 1;
	gs_install_opts_argv(&run, GS_OPTS_INSTALL, &a);
	return step(s->h, self, "install", a.v);
}

/* display_consent's answer when the display manager stays running and setup leaves the activation to the next boot. */
#define DISPLAY_LEFT_FOR_BOOT (-1)

/* Set by a step that leaves the GPUs to the next boot: the run then ends by telling the reboot, not the next VM. */
static int reboot_needed;

/*
 * Setup runs display_consent only after the installation is complete. A display manager that stays running means
 * that the GPUs are not brought up in this boot. The next boot does it, before the display manager starts.
 */
static int manager_left(const char *unit)
{
	printf("\nThe install is complete. %s holds a selected GPU and was left running, so the GPUs were not brought up.\n"
	       "They start at the next boot. To start them now instead, save your work, then run:\n"
	       "  sudo systemctl stop %s\n  sudo geforce-sriov activate\n  sudo systemctl start %s\n",
	       unit, unit, unit);
	reboot_needed = 1;
	return DISPLAY_LEFT_FOR_BOOT;
}

/*
 * The programs that use the selected GPUs cannot be inspected. Boot activation inspects them the same way and
 * refuses on the same cause, so the next boot does not fix it: the install is complete, and the run fails (1,
 * as after any write) until the cause is fixed.
 */
static int not_inspected(void)
{
	printf("\nThe install is complete. The programs that use the selected GPUs could not be inspected, so the GPUs were not\n"
	       "brought up, and boot activation refuses for the same reason.\n"
	       "Next: fix the cause above, then reboot the machine.\n");
	return GS_EXIT_FAIL;
}

/*
 * The programs that use the selected GPUs, and the display-manager consent when one is active and
 * the display build is part of the selection: a plain build never touches a manager on another GPU,
 * so asking there would stop nothing. *consent is 1 only after a yes. 0 to go on;
 * GS_EXIT_FAIL when the inspection fails or is unknown; DISPLAY_LEFT_FOR_BOOT, with the way to bring the GPUs
 * up now, when the manager stays running (no question, a no, or the end of input).
 */
static int display_consent(const struct gs_setup_host *s, const struct gs_config *cfg, int *consent)
{
	struct gs_display_plan plan = { 0 };
	char question[512], hint[1024], why[128];
	const char *unit;
	int r;

	*consent = 0;
	if (gs_display_plan_build(s->h, cfg, &plan)) {
		fprintf(stderr, "setup: cannot inspect the programs that use the selected GPUs: %s\n",
			plan.reason[0] ? plan.reason : "an unreadable source");
		return not_inspected();
	}
	if (plan.inspection_unknown) {
		fprintf(stderr, "setup: cannot tell which programs use the selected GPUs: %s\n",
			plan.reason[0] ? plan.reason : "an unreadable source");
		return not_inspected();
	}
	if (!plan.manager_active)
		return 0;
	/* Asked only when the display build is part of the selection. With no selected boot display GPU the
	 * plan above finds no manager on a selected card and has already returned. */
	if (!gs_display_effective(s->h->sys, cfg, why, sizeof(why)))
		return 0;
	unit = plan.manager_unit[0] ? plan.manager_unit : "display-manager.service";
	snprintf(question, sizeof(question), "Stop %s temporarily and bring the GPUs up now? [y/N]", unit);
	snprintf(hint, sizeof(hint),
		 "This ends graphical sessions using these GPUs. Save your work first.\n"
		 "  Setup stops %s, runs the activation, and starts it again afterwards.\n"
		 "  Default is no.", unit);
	if (s->in < 0) {
		fprintf(stderr, "setup: %s holds a selected GPU. --no-prompt does not stop graphical sessions.\n", unit);
		return manager_left(unit);
	}
	r = ask_default_no(s, question, hint, NULL);
	if (r <= 0) {
		if (r < 0)
			fprintf(stderr, "setup: stopping %s needs a yes.\n", unit);
		return manager_left(unit);
	}
	*consent = 1;
	return 0;
}

/*
 * The one activation transaction, then check: the first that fails ends the run with its exit
 * status. The display-manager consent travels with it, so activation stops and restarts only the
 * manager the user agreed to.
 */
static int activate_now(const struct gs_host *h, const char *self, const struct gs_config *cfg, int consent)
{
	static const char *const boot[] = { "--boot", NULL };
	static const char *const boot_consent[] = { "--boot", "--stop-display-manager", NULL };
	int r;

	r = step(h, self, "activate", consent ? boot_consent : boot);
	if (r != GS_EXIT_OK)
		return stopped("activate", r);
	r = step(h, self, "check", NULL);
	if (r == GS_EXIT_OK)
		printf("\nDone. Every selected VF is ready.\n");
	closing(h, cfg);
	return r;
}

/*
 * A selected card that has VFs and a planned count other than the VFs it has: the count change. Activation disables no VF unless the
 * run-time path of the VF count (P9) is on, so with it off the step is the reboot, whatever holds the card.
 */
static int count_change_pending(const struct gs_setup_host *s, const struct gs_config *cfg)
{
	for (unsigned int i = 0; i < cfg->nbdfs; i++) {
		struct gs_card c;
		char why[256];

		gs_card_inspect(s->h->sys, &cfg->bdfs[i], &c);
		if (c.present && c.entry && c.numvfs && gs_card_planned_vfs(s->h, cfg, &c, why, sizeof(why)) != c.numvfs)
			return 1;
	}
	return 0;
}

/*
 * After the installation: the display consent, the activation and check. A host whose selected cards are already active gets no
 * display question: activation then writes only VF attributes (a changed vGPU type or frame-rate cap) and stops no display manager.
 */
static int finish(const struct gs_setup_host *s, const char *self, const struct gs_config *cfg)
{
	int consent = 0, r;

	if (count_change_pending(s, cfg)) {
		printf("\nThe install is complete. The new VF count needs a reboot: activation never disables VFs while the host runs.\n");
		reboot_needed = 1;
		return GS_EXIT_OK;
	}
	if (!gs_activate_settled(s->h, cfg) && (r = display_consent(s, cfg, &consent)))
		return r == DISPLAY_LEFT_FOR_BOOT ? GS_EXIT_OK : r;
	return activate_now(s->h, self, cfg, consent);
}

/* The inputs the plan fetches or still asks for, before any step: 0 with the paths in a, or GS_EXIT_REFUSED. */
static void remove_fetchdir(const char *dir)
{
	struct dirent *de;
	DIR *d;
	char p[GS_PATH_MAX];

	if (!dir[0] || !(d = opendir(dir)))
		return;
	while ((de = readdir(d)))
		if (de->d_name[0] != '.' && !gs_pathf(p, sizeof(p), "%s/%s", dir, de->d_name))
			unlink(p);
	closedir(d);
	rmdir(dir);
}

/* The folder this run downloads and unpacks into (removed when setup ends): 0, or GS_EXIT_FAIL after saying why. */
static int run_dir(struct run *r)
{
	if (r->fetchdir[0])
		return 0;
	snprintf(r->fetchdir, sizeof(r->fetchdir), "/var/tmp/geforce-sriov-fetch.XXXXXX");
	if (!mkdtemp(r->fetchdir)) {
		fprintf(stderr, "setup: cannot make a folder for the downloads: %s\n", strerror(errno));
		r->fetchdir[0] = '\0';
		return GS_EXIT_FAIL;
	}
	return 0;
}

/* One file of NVIDIA's vGPU software download, unpacked into this run's folder (a zip) or used where it is (a folder). 0, or GS_EXIT_REFUSED. */
static int take_from_bundle(struct run *r, const struct gs_bundle *b, enum gs_bundle_part part)
{
	char why[1024];

	if (r->from_bundle[part][0])
		return 0;
	if (!b->dir && run_dir(r))
		return GS_EXIT_FAIL;
	printf("%s %s from %s\n", b->dir ? "Using" : "Unpacking", gs_bundle_file_name(b, part), b->path);
	fflush(stdout);
	if (gs_bundle_extract(b, part, b->dir ? NULL : r->fetchdir, r->from_bundle[part], GS_PATH_MAX, r->bundle_sha[part], why, sizeof(why))) {
		r->from_bundle[part][0] = '\0';
		fprintf(stderr, "setup: refused, nothing changed: %s\n", why);
		return GS_EXIT_REFUSED;
	}
	return 0;
}

/*
 * NVIDIA's vGPU software download, asked once when the plan found none: it becomes --vgpu-bundle and the plan is built again with it.
 * Without the host driver to install, the answer none leaves the builds that need the Linux driver package out. 0, or GS_EXIT_REFUSED.
 */
static int ask_bundle(struct run *r)
{
	static char path[PATH_MAX];
	const struct gs_confirmed_version *row = input_row(&r->flags);
	int host = r->p.in[GS_PIN_HOST_RUN].how == GS_HOW_ASK, rc;
	struct gs_bundle b;
	char why[1024], example[256];

	if (!host && r->p.in[GS_PIN_COMPANION].how != GS_HOW_ASK)
		return GS_EXIT_OK;
	if (r->s->in < 0)
		return GS_EXIT_OK;
	printf("\nSetup needs NVIDIA's vGPU software download for Linux KVM. NVIDIA does not allow downloads without a license\n"
	       "entitlement, so setup cannot download it. Get it from the NVIDIA Licensing Portal:\n"
	       "  " GS_BUNDLE_PREFIX "%s-%s-%s.zip\n"
	       "Setup looked for it, up to three folders deep, in the current folder, your home folder and its Downloads, /root and /tmp;\n"
	       "put it in one of them to have setup find it.\n",
	       row->host, row->second ? row->second : "<version>", row->windows ? row->windows : "<version>");
	snprintf(example, sizeof(example), "an absolute path to the zip or the folder it was unpacked into%s",
		 host ? "" : ". Answer none to leave out the builds that need it");
	for (;;) {
		rc = ask_path(r->s, "Path to NVIDIA's vGPU software download? Answer q to stop.", example, !host, path);
		if (rc < 0) {
			fprintf(stderr, "setup: nothing changed. Use --vgpu-bundle PATH instead.\n");
			return GS_EXIT_REFUSED;
		}
		if (rc == 0) {
			r->flags.display_set = 1;
			r->flags.display = GS_DISPLAY_OFF;
			r->flags.host_cuda_set = 1;
			r->flags.host_cuda = 0;
			printf("  = --display=off --host-cuda=off\n");
			break;
		}
		if (!gs_bundle_open(path, &b, why, sizeof(why)))
			break;
		printf("  %s\n", why);
	}
	if (rc) {
		r->flags.bundle = path;
		gs_copy(r->f->bundle, sizeof(r->f->bundle), b.path);
		for (int k = 0; k < GS_BUNDLE_PARTS; k++)
			gs_copy(r->f->bundle_ver[k], sizeof(r->f->bundle_ver[k]), b.version[k]);
		printf("  = --vgpu-bundle %s\n", path);
	}
	if (rebuild(r)) {
		fputs(r->p.refusal, stderr);
		return GS_EXIT_REFUSED;
	}
	return GS_EXIT_OK;
}

static int gather_inputs(struct run *r, struct gs_install_opts *a)
{
	const struct gs_plan *p = &r->p;
	static char nvkms[PATH_MAX];
	const struct gs_confirmed_version *row = input_row(a);
	char why[256], desc[200];
	int rc;

	if ((rc = ask_bundle(r)))
		return rc;
	/* An answer above changes the plan the install step runs. */
	gs_plan_to_opts(p, &r->flags, a);
	/* The vGPU host driver and the Linux driver package from NVIDIA's vGPU software download. */
	if (p->in[GS_PIN_HOST_RUN].how == GS_HOW_BUNDLE || p->in[GS_PIN_COMPANION].how == GS_HOW_BUNDLE) {
		struct gs_bundle b;
		char bwhy[1024];

		if (gs_bundle_open(p->bundle, &b, bwhy, sizeof(bwhy))) {
			fprintf(stderr, "setup: refused, nothing changed: %s\n", bwhy);
			return GS_EXIT_REFUSED;
		}
		if (p->in[GS_PIN_HOST_RUN].how == GS_HOW_BUNDLE) {
			if ((rc = take_from_bundle(r, &b, GS_BUNDLE_HOST)))
				return rc;
			a->driver_file = r->from_bundle[GS_BUNDLE_HOST];
		}
		if (p->in[GS_PIN_COMPANION].how == GS_HOW_BUNDLE) {
			if ((rc = take_from_bundle(r, &b, GS_BUNDLE_LINUX)))
				return rc;
			a->companion_file = r->from_bundle[GS_BUNDLE_LINUX];
		}
	}
	/* NVIDIA's public kernel module source: downloaded, else asked for. */
	if (!p->in[GS_PIN_NVKMS].needed)
		return GS_EXIT_OK;
	if (p->in[GS_PIN_NVKMS].how == GS_HOW_FETCH) {
		if ((rc = run_dir(r)))
			return rc;
		gs_nvkms_describe(row, desc, sizeof(desc));
		printf("Downloading %s\n", desc);
		fflush(stdout);
		if (gs_nvkms_fetch(row, r->fetchdir, NULL, nvkms, why, sizeof(why)) == 0) {
			a->nvkms_source = nvkms;
			return GS_EXIT_OK;
		}
		printf("Could not download %s (%s). Nothing was installed from it.\n", desc, why);
		if (r->s->in < 0) {
			fprintf(stderr, "setup: give --nvkms-source PATH, or run setup again.\n");
			return GS_EXIT_REFUSED;
		}
	} else if (p->in[GS_PIN_NVKMS].how != GS_HOW_ASK || r->s->in < 0) {
		return GS_EXIT_OK;
	}
	snprintf(desc, sizeof(desc), "NVIDIA's open-gpu-kernel-modules source, version %s, as a directory or a tarball",
		 row->public ? row->public : "of the matching release");
	if (ask_path(r->s, "Path to NVIDIA's public kernel module source?", desc, 0, nvkms) <= 0) {
		fprintf(stderr, "setup: nothing changed. Use --nvkms-source PATH instead.\n");
		return GS_EXIT_REFUSED;
	}
	a->nvkms_source = nvkms;
	return GS_EXIT_OK;
}

/* ---- NVIDIA's guest drivers on the guest tools ISO ------------------------------------------------------------------------- */

/* The run the guest tools step works for, set once the inputs are gathered; and whether the step ran. */
static struct run *gt_run;
static int gt_done;

/* The installed guest tools and ISO (<prefix>/share/geforce-sriov), else the source folder's when this is not the installed copy. */
static void gt_paths(const struct run *r, char *iso, char *tree, size_t len)
{
	const char *root = r->s->h->root ? r->s->h->root : "", *prefix = r->flags.prefix ? r->flags.prefix : GS_DEFAULT_PREFIX;
	char dir[GS_PATH_MAX], *slash;

	gs_pathf(tree, len, "%s%s/share/geforce-sriov/" GS_GT_TREE, root, strcmp(prefix, "/") ? prefix : "");
	gs_pathf(iso, len, "%s%s/share/geforce-sriov/" GS_GT_NAME, root, strcmp(prefix, "/") ? prefix : "");
	if (gs_exists(tree) || installed_copy(r->self))
		return;
	gs_copy(dir, sizeof(dir), r->flags.source ? r->flags.source : r->self);
	if (!r->flags.source && (slash = strrchr(dir, '/')))
		*slash = '\0';
	gs_pathf(tree, len, "%s/" GS_GT_TREE, dir);
	gs_pathf(iso, len, "%s/" GS_GT_NAME, dir);
}

/*
 * After the install step (or alone, on a host where nothing else changes): the guest tools ISO built with NVIDIA's guest drivers the plan
 * names. An ISO that already carries them is kept, told by the record without unpacking the download again. Once per run; a failure is
 * said and never stops setup (the host is set up; the guest tools patch a guest driver installed by hand).
 */
static void guest_iso_step(void)
{
	struct run *r = gt_run;
	const struct gs_plan *p;
	struct gs_gt_drivers drv;
	struct gs_gt_driver *d[2];
	struct gs_config cfg;
	struct gs_bundle b;
	char why[1024], iso[GS_PATH_MAX], tree[GS_PATH_MAX], placeholder[] = "-";

	if (!r || gt_done)
		return;
	gt_done = 1;
	p = &r->p;
	/* The plan names both guest drivers from NVIDIA's download, or neither. */
	if (p->guest_tools_off || p->guest_lin.how != GS_HOW_BUNDLE)
		return;
	if (gs_config_load(r->path, &cfg, why, sizeof(why))) {
		printf("\nGuest tools: NVIDIA's guest drivers were not put on the ISO: the config cannot be read (%s).\n", why);
		return;
	}
	if (cfg.guest_tools_off)
		return;
	if (gs_bundle_open(p->bundle, &b, why, sizeof(why))) {
		printf("\nGuest tools: NVIDIA's guest drivers were not put on the ISO: %s.\n", why);
		return;
	}
	memset(&drv, 0, sizeof(drv));
	d[0] = &drv.lin, d[1] = &drv.win;
	/* What the record compares without unpacking: a zip member's size and CRC-32; a folder's file is hashed where it is. */
	for (int k = 0; k < 2; k++) {
		enum gs_bundle_part part = k ? GS_BUNDLE_WINDOWS : GS_BUNDLE_LINUX;

		gs_copy(d[k]->version, sizeof(d[k]->version), b.version[part]);
		d[k]->path = placeholder;
		if (!b.dir)
			snprintf(d[k]->zip_id, sizeof(d[k]->zip_id), "%llu:%08lx", b.m[part].size, b.m[part].crc);
		else if (take_from_bundle(r, &b, part))
			return;
		if (r->from_bundle[part][0]) {
			d[k]->path = r->from_bundle[part];
			gs_copy(d[k]->sha, sizeof(d[k]->sha), r->bundle_sha[part]);
		}
	}
	if (gs_guesttools_current(r->s->h, &cfg, &drv)) {
		printf("\nGuest tools: the ISO with NVIDIA's guest drivers is already in place.\n");
	} else {
		printf("\n");
		for (int k = 0; k < 2; k++) {
			enum gs_bundle_part part = k ? GS_BUNDLE_WINDOWS : GS_BUNDLE_LINUX;

			if (d[k]->path != placeholder)
				continue;
			if (take_from_bundle(r, &b, part))
				return;
			d[k]->path = r->from_bundle[part];
			gs_copy(d[k]->sha, sizeof(d[k]->sha), r->bundle_sha[part]);
		}
		gt_paths(r, iso, tree, sizeof(iso));
		gs_guesttools_install(r->s->h, &cfg, NULL, iso, tree, &drv);
		if (!gs_guesttools_current(r->s->h, &cfg, &drv))
			return;
	}
	gs_copy(gt_on_disc[0], sizeof(gt_on_disc[0]), drv.lin.version);
	gs_copy(gt_on_disc[1], sizeof(gt_on_disc[1]), drv.win.version);
}

/* NVIDIA's license: its own step, after the plan is confirmed and before NVIDIA's installer runs. Only the word yes accepts. 0 to go on. */
static int license_step(const struct run *r, struct gs_install_opts *a)
{
	char ans[64];

	if (!a->driver_file || a->accept_nvidia_license)
		return GS_EXIT_OK;
	if (r->s->in < 0) {
		fprintf(stderr, "setup: NVIDIA's license is not accepted. Nothing changed. Give --accept-nvidia-license to accept it.\n");
		return GS_EXIT_REFUSED;
	}
	printf("\nSetup will now run NVIDIA's installer for the vGPU host driver. Do you accept NVIDIA's license for this package?\n"
	       "  The license is the file LICENSE in the extracted package, under %s/nvidia/. Type yes to accept. Any other answer\n"
	       "  stops setup before it installs anything.\n", GS_STATE_DIR);
	if (prompt(r->s, "--accept-nvidia-license", ans, sizeof(ans)))
		return GS_EXIT_REFUSED;
	if (strcmp(ans, "yes") != 0) {
		fprintf(stderr, "setup: NVIDIA's license was not accepted. Nothing changed.\n");
		return GS_EXIT_REFUSED;
	}
	a->accept_nvidia_license = 1;
	printf("  = --accept-nvidia-license\n");
	return GS_EXIT_OK;
}

static void repeat_command(const struct run *r, const struct gs_install_opts *a, const char *prog, char *flags, size_t len);

/*
 * NVIDIA's installer must not run beside a graphical session that uses an NVIDIA GPU (gs_desktop_session). An active display manager
 * with such a session gets its own consent, asked once before install runs, because stopping it ends the graphical sessions:
 * --stop-display-manager or a typed yes. Without either nothing changes. A desktop on another GPU, or a display manager without a
 * session on an NVIDIA GPU, is not asked about: install stops nothing for it. A session no unit owns is left to install, which
 * refuses it and names the process. 0 to go on.
 */
static int display_stop_step(const struct run *r, struct gs_install_opts *a)
{
	const struct gs_host *h = r->s->h;
	char unit[256], why[GS_PATH_MAX + 64], hint[640], cmd[GS_PLAN_FLAGS_MAX], who[96];
	struct gs_install_opts used = *a;
	int active;

	if (!a->driver_file || a->stop_display_manager || !r->p.in[GS_PIN_HOST_RUN].needed ||
	    !gs_desktop_session(h->sys, h->proc, NULL, who, sizeof(who)))
		return GS_EXIT_OK;
	gs_display_manager(h, unit, sizeof(unit), &active, why, sizeof(why));
	if (!active)
		return GS_EXIT_OK;
	if (r->s->in >= 0) {
		snprintf(hint, sizeof(hint),
			 "NVIDIA's installer does not run beside a graphical session on an NVIDIA GPU (%s). This ends graphical sessions. Save your work first.\n"
			 "  Setup stops %s for the installer and starts it again afterwards. Default is no.", who, unit);
		printf("\n");
		if (ask_default_no(r->s, "Stop the display manager for NVIDIA's installer? [y/N]", hint, "--stop-display-manager") > 0) {
			a->stop_display_manager = 1;
			printf("  = --stop-display-manager\n");
			return GS_EXIT_OK;
		}
	}
	used.stop_display_manager = 1;
	repeat_command(r, &used, program_word(r->self), cmd, sizeof(cmd));
	fprintf(stderr, "setup: NVIDIA's installer cannot run while %s is running, so this step needs it stopped. Nothing changed.\n"
		"Your answers are kept in this command. Run it to continue (it stops %s for the install and starts it again):\n  sudo %s\n"
		"Or stop %s yourself and run `sudo %s setup` again.\n", unit, unit, cmd, unit, program_word(r->self));
	return GS_EXIT_REFUSED;
}

/*
 * A kept input's path: the copy the driver step keeps for a later build, GS_INPUTS_DIR/NAME/<file name of the given path>, when it
 * is there; else the path as given. The printed command then stays valid when the downloads folder or the file moves.
 */
static const char *kept_or_given(const char *name, const char *given, char *buf, size_t len)
{
	const char *slash;

	if (!given)
		return NULL;
	slash = strrchr(given, '/');
	if (!gs_pathf(buf, len, "%s/%s/%s", GS_INPUTS_DIR, name, slash ? slash + 1 : given) && gs_exists(buf))
		return buf;
	return given;
}

/* The command that repeats this run without questions; a holds the inputs and consents the run used. */
static void repeat_command(const struct run *r, const struct gs_install_opts *a, const char *prog, char *flags, size_t len)
{
	char nvk[GS_PATH_MAX];
	struct gs_install_opts base = r->flags;
	struct gs_plan *p = malloc(sizeof(*p));

	if (!p) {
		flags[0] = '\0';
		return;
	}
	*p = r->p;
	/* The files setup took from NVIDIA's download are not named: the command names the download. */
	base.stop_display_manager = a->stop_display_manager;
	p->accept_license = a->accept_nvidia_license;
	base.nvkms_source = kept_or_given("nvkms", a->nvkms_source, nvk, sizeof(nvk));
	p->in[GS_PIN_NVKMS].path[0] = '\0';
	if (p->in[GS_PIN_NVKMS].how == GS_HOW_FETCH)
		p->in[GS_PIN_NVKMS].how = GS_HOW_FLAG;
	gs_plan_flags(p, &base, flags, len);
	free(p);
	/* gs_plan_flags names the installed program; before the install the command is the file the user ran. */
	if (strcmp(prog, "geforce-sriov") != 0 && strncmp(flags, "geforce-sriov ", 14) == 0) {
		char *tail = strdup(flags + 13);

		if (tail) {
			snprintf(flags, len, "%s%s", prog, tail);
			free(tail);
		}
	}
}

/* The printed command, and the closing words of a run that repeats on a clean host. */
static void print_repeat(const struct run *r, const struct gs_install_opts *a)
{
	char flags[GS_PLAN_FLAGS_MAX];

	repeat_command(r, a, "geforce-sriov", flags, sizeof(flags));
	printf("\nTo repeat this setup without questions, run:\n  sudo %s\n", flags);
}

/* ---- the steps ---------------------------------------------------------------------------------------------------------- */

/* A host with a config: install or migrate what the request needs, then activate. */
static int installed_host(struct run *r, const struct gs_install_opts *o)
{
	const struct gs_setup_host *s = r->s;
	const struct gs_host *h = s->h;
	const char *self = r->self;
	struct gs_config cfg;
	char err[512], why[256];
	int rc, ready = 0, need_install, consent_new, display, d3cold;

	if (gs_config_load(r->path, &cfg, err, sizeof(err)))
		return config_refused(err);
	/*
	 * The D3cold consent first: activation refuses a laptop GPU without it, and install writes it.
	 * Given by flag or by a yes, it is part of this run's installation.
	 */
	d3cold = o->disable_d3cold;
	if ((rc = ask_d3cold(s, cfg.bdfs, cfg.nbdfs, cfg.d3cold_off, &d3cold)))
		return rc;
	consent_new = d3cold && !cfg.d3cold_off;

	rc = step(h, self, "check", NULL);
	if (rc == GS_EXIT_OK) {
		ready = 1;
	} else if (rc != GS_EXIT_FAIL) {
		printf("\nStopped: check refused (exit %d). Nothing changed.\n", rc);
		return rc;
	}
	display = gs_display_effective(h->sys, &cfg, why, sizeof(why));
	need_install = !ready || r->package_new[0] || !features_recorded(s, &cfg, display) ||
		       (o->display_set && o->display != cfg.display) ||
		       (o->host_cuda_set && (cfg.host_cuda == GS_SW_ON) != o->host_cuda) ||
		       (o->host_desktop_set && o->host_desktop != cfg.host_desktop) ||
		       (o->vfs && o->vfs != cfg.vfs) || o->ncard || o->sched_set || o->guest_set ||
		       o->ndevices || o->type || o->companion_file ||
		       (o->ov.ari != GS_SW_UNSET && o->ov.ari != cfg.ari) ||
		       (o->ov.msix != GS_SW_UNSET && o->ov.msix != cfg.msix);
	if (!need_install) {
		/* Only the config changes: NVIDIA's files and the runtime state stay as they are. */
		if (consent_new) {
			struct gs_install_opts cfgonly = *o;

			/* The installed copy copies no files and refuses --skip-driver; the source folder's install skips the driver step with it. */
			cfgonly.skip_driver = !installed_copy(self);
			if ((rc = run_install(s, self, &cfgonly, 1)))
				return rc;
		}
		printf("\nEvery selected VF is ready. Nothing to bring up.\n");
		closing(h, &cfg);
		return GS_EXIT_OK;
	}
	/*
	 * The installed copy copies no files: its install takes a change of the selection only. When the run changes none, what
	 * is left is the driver build (rebuild) and the activation, which it runs itself.
	 */
	if (need_install && installed_copy(self)) {
		char bad[256];

		if (!gs_installed_copy_takes(o, &cfg, bad, sizeof(bad), NULL, 0) && !bad[0]) {
			if (!features_recorded(s, &cfg, display) && (rc = step(h, self, "rebuild", NULL)))
				return stopped("rebuild", rc);
			return finish(s, self, &cfg);
		}
	}
	rc = step_preflight(h, self, o);
	if (rc != GS_EXIT_OK) {
		printf("\nStopped: fix what the checks above name, then run setup again. Nothing changed.\n");
		return rc;
	}
	if ((rc = license_step(r, (struct gs_install_opts *)o)) ||
	    (rc = display_stop_step(r, (struct gs_install_opts *)o)))
		return rc;
	if ((rc = run_install(s, self, o, consent_new)))
		return rc;
	if (gs_config_load(r->path, &cfg, err, sizeof(err)))
		return config_refused(err);
	/*
	 * A stale running core is not made current by installing. When the VFs of this boot are up and activation would load no module
	 * (gs_activate_in_place(): a module of the new build in the old core can hang the host), activation applies the settings now and
	 * only the new module waits for the reboot; otherwise the GPUs start at the next boot.
	 */
	if (gs_loaded_not_installed(h->sys, s->build)) {
		reboot_needed = 1;
		if (!gs_activate_in_place(h, &cfg)) {
			printf("\nThe install is complete. The nvidia module that is running is not the installed build, so the GPUs were\n"
			       "not brought up. They start at the next boot.\n");
			return GS_EXIT_OK;
		}
		printf("\nThe nvidia module that is running is not the installed build; the next boot loads it. The VFs of this boot\n"
		       "are up, so activation applies the settings now.\n");
	}
	return finish(s, self, &cfg);
}

/* A host with no config: the checks before install, install, then the first activation when it can run. */
static int first_install(struct run *r, struct gs_install_opts *a)
{
	const struct gs_setup_host *s = r->s;
	const struct gs_host *h = s->h;
	const char *self = r->self;
	struct gs_config cfg;
	char err[512];
	int rc;

	rc = step_preflight(h, self, a);
	if (rc != GS_EXIT_OK) {
		printf("\nStopped: fix what the checks above name, then run setup again. Nothing changed.\n");
		return rc;
	}
	if ((rc = license_step(r, a)) || (rc = display_stop_step(r, a)))
		return rc;
	if ((rc = run_install(s, self, a, a->disable_d3cold)))
		return rc;
	if (gs_config_load(r->path, &cfg, err, sizeof(err)))
		return config_refused(err);
	/*
	 * The livepatch must load before NVIDIA's modules: with nvidia already loaded in this boot, only the early unit at the next
	 * boot can do that. When the VFs of this boot are already up and activation would load no module (setup again after an
	 * uninstall without a reboot), activation applies the settings now and the next boot loads the new build.
	 */
	if (nvidia_loaded(h)) {
		reboot_needed = 1;
		if (!gs_activate_in_place(h, &cfg)) {
			printf("\nThe install is complete. NVIDIA's driver is already loaded in this boot, so geforce-sriov's kernel module cannot\n"
			       "load before it and the GPUs were not brought up. They start at the next boot; later boots need no extra step.\n");
			return GS_EXIT_OK;
		}
		printf("\nNVIDIA's driver was already loaded in this boot and the VFs are up, so activation applies the settings now.\n"
		       "The next boot loads the installed build.\n");
	}
	return finish(s, self, &cfg);
}

/* The question the common path ends in: proceed, customize or cancel; a host that is set up also offers one card's page. 1 proceed, 0 customize, 2 one card, -1 cancel or end of input. */
static int confirm(struct run *r, const char *title, int installed)
{
	struct menu_opt first[3] = { { "Proceed with this plan (default, just press Enter)", "proceed,p,y,yes" }, { "Customize the plan", "customize,customize,c" },
				     { "Cancel, change nothing", "cancel,q,n,no" } };
	struct menu_opt keep[4] = { { r->package_new[0] ? "Keep these settings, install this build and check that every VF is ready (default, just press Enter)" :
						       "Keep these settings and check that every VF is ready (default, just press Enter)", "keep,k,y,yes" },
				    { "Change settings", "change,c" }, { "Change the VFs and vGPU types of one card", "card,g" },
				    { "Cancel, change nothing", "cancel,q,n,no" } };
	unsigned int c;

	(void)title;
	if (ask_menu(r->s, installed ? keep : first, installed ? 4 : 3, 1, "--no-prompt with the flags of the plan", &c))
		return -1;
	if (installed)
		return c == 1 ? 1 : c == 2 ? 0 : c == 3 ? 2 : -1;
	return c == 1 ? 1 : c == 2 ? 0 : -1;
}

/* The table of the selected cards, as status prints it: their settings, VMs and problems. */
static void print_card_table(const struct run *r)
{
	struct gs_vm_users *vm = calloc(1, sizeof(*vm));
	struct gs_card_view *views = calloc(r->p.ncards ? r->p.ncards : 1, sizeof(*views));
	unsigned int n = 0;

	if (vm && views) {
		vm_users_of(r->s, vm);
		for (unsigned int i = 0; i < r->p.ncards; i++)
			if (r->p.card[i].entry && view_of(r, i, vm, &views[n]) == 0)
				n++;
		printf("\n");
		gs_card_view_table(views, n, vm->read);
	}
	free(views);
	free(vm);
}

static void print_changes(const struct run *r, const struct gs_plan *before)
{
	struct gs_plan_change rows[24];
	unsigned int n = gs_plan_changes(before, &r->p, rows, 24);

	if (!n)
		return;
	printf("\nThis change needs:\n");
	for (unsigned int i = 0; i < n; i++) {
		printf("  - %s\n", rows[i].what);
		if (rows[i].why)
			printf("    applies after a reboot: %s\n", rows[i].why);
	}
}

/* A package of this version with another build than the installed one is installed again over it; the plan says so. */
static void print_package_note(const struct run *r)
{
	if (r->package_new[0])
		printf("\nThis package is another build of geforce-sriov %s than the installed one (%s differs).\n"
		       "Setup installs this build.\n", GS_VERSION, r->package_new);
}

/* The interactive part: the screens until the user proceeds. 0 to go on, GS_EXIT_REFUSED when the user cancels or the input ends. */
static int dialog(struct run *r, struct gs_plan *current)
{
	int installed = r->f->installed_kind == GS_INSTALLED_050;
	int first_screen = 1;
	struct gs_plan before = *current;

	for (;;) {
		int rc, v;

		rc = rebuild(r);
		if (rc) {
			if (r->p.refusal[0])
				fputs(r->p.refusal, stderr);
			return GS_EXIT_REFUSED;
		}
		if (r->p.d3cold_ask) {
			set_devices(r);
			if ((rc = ask_d3cold(r->s, r->flags.devices, r->flags.ndevices, 0, &r->flags.disable_d3cold)))
				return rc;
			rebuild(r);
		}
		if (installed && first_screen && r->p.kind == GS_PLAN_NONE) {
			printf("\nThis host is set up (geforce-sriov %s). Current settings\n\n", GS_VERSION);
			for (unsigned int i = 0; i < r->p.ncards; i++) {
				const struct gs_plan_card *pc = &r->p.card[i];

				printf("  GPU %s  %s (%s)   %u VFs, %s\n", pc->pf.str, pc->entry ? pc->entry->name : "unknown",
				       pc->entry ? gs_generation_name(pc->entry->generation) : "?", pc->vfs, pc->type_label);
			}
			printf("  Host console %s, host desktop %s, host CUDA %s\n", onoff(r->p.display_on), onoff(r->p.desktop_on), onoff(r->p.host_cuda));
			print_card_table(r);
			print_package_note(r);
			v = confirm(r, "", 1);
			first_screen = 0;
			if (v == 1)
				return GS_EXIT_OK;
			if (v < 0) {
				printf("\nNothing changed.\n");
				return GS_EXIT_REFUSED;
			}
			if (v == 2 ? page_card(r) : customize(r))
				return GS_EXIT_REFUSED;
			continue;
		}
		if (first_screen && !installed)
			render_host(r->f, &r->p);
		render_plan(r->f, &r->p, r->s->h, program_word(r->self), first_screen && !installed ? "Recommended plan" : "Your plan");
		if (installed) {
			print_changes(r, &before);
			print_package_note(r);
			print_vm_impact(r);
		}
		else if (r->p.kind == GS_PLAN_FIRST)
			printf("\n  This takes a few minutes. Setup tells you at the end whether a reboot is needed.\n");
		first_screen = 0;
		v = confirm(r, "", 0);
		if (v == 1)
			return GS_EXIT_OK;
		if (v < 0) {
			printf("\nNothing changed.\n");
			return GS_EXIT_REFUSED;
		}
		if (customize(r))
			return GS_EXIT_REFUSED;
	}
}

static int setup_flow(const struct gs_setup_host *s, const struct gs_install_opts *o)
{
	const char *path = s->config ? s->config : gs_config_path();
	int rc;
	char self[GS_PATH_MAX], bindir[GS_PATH_MAX], older[512], fixes[1024];
	const char *root = s->h->root ? s->h->root : "";
	struct run *r = calloc(1, sizeof(*r));
	struct gs_install_opts a;
	struct gs_plan current;

	if (!r)
		return GS_EXIT_FAIL;
	if (s->self) {
		gs_copy(self, sizeof(self), s->self);
	} else if (self_path(self, sizeof(self))) {
		free(r);
		return GS_EXIT_FAIL;
	}
	printf("geforce-sriov %s setup\n", GS_VERSION);
	if (s->in >= 0)
		printf("\nLooking at this host (GPUs, NVIDIA files). Nothing changes until you confirm.\n");
	gs_pathf(bindir, sizeof(bindir), "%s/bin", o->prefix ? o->prefix : GS_DEFAULT_PREFIX);
	if (gs_other_install(root, bindir, older, sizeof(older), fixes, sizeof(fixes))) {
		gs_other_install_refusal(older, fixes);
		free(r);
		return GS_EXIT_REFUSED;
	}
	r->s = s;
	r->self = self;
	r->path = path;
	r->flags = *o;
	r->f = calloc(1, sizeof(*r->f));
	if (!r->f) {
		free(r);
		return GS_EXIT_FAIL;
	}
	gs_plan_facts_read(s, o, r->f);
	/* The source folder of another build of this version installs again; the installed copy is the installed build. */
	if (r->f->installed_kind == GS_INSTALLED_050 && !installed_copy(self)) {
		char src[GS_PATH_MAX], *slash;

		gs_copy(src, sizeof(src), o->source ? o->source : self);
		if (!o->source && (slash = strrchr(src, '/')))
			*slash = '\0';
		gs_package_differs(root, src, o->prefix ? o->prefix : GS_DEFAULT_PREFIX, r->package_new, sizeof(r->package_new));
	}
	if (gs_exists(path)) {
		/*
		 * A config the parser refuses is not replaced by defaults, which would plan and write over settings nobody read:
		 * the same message and refusal as install.
		 */
		char err[512];

		if (gs_config_load(path, &r->f->cfg, err, sizeof(err))) {
			rc = config_refused(err);
			goto out;
		}
	}
	/* --device limits what this run changes: a card that is already selected stays selected, with its settings (the card page can still deselect one). */
	if (r->f->installed_kind == GS_INSTALLED_050 && r->flags.ndevices)
		keep_selected(r);
	if (r->f->installed_kind == GS_INSTALLED_050 && !s->config && getenv(GS_CONFIG_ENV) && getenv(GS_CONFIG_ENV)[0] &&
	    strcmp(getenv(GS_CONFIG_ENV), GS_CONFIG_PATH) != 0) {
		fprintf(stderr, "setup: %s is set to another file, but setup's steps and the boot units read only %s (the units' ConditionPathExists is fixed).\n"
			"Nothing changed. Run `unset %s`, then run setup again, or copy that file to %s.\n", GS_CONFIG_ENV, GS_CONFIG_PATH,
			GS_CONFIG_ENV, GS_CONFIG_PATH);
		rc = GS_EXIT_REFUSED;
		goto out;
	}

	if (r->f->installed_kind != GS_INSTALLED_050)
		printf("This host is not set up.\n");

	/* The same-version change of a flag run on an installed host that names GPUs: exactly what the plan says. */
	rc = rebuild(r);
	current = r->p;
	if (r->f->installed_kind == GS_INSTALLED_050)
		installed_plan(r, &current);
	if (s->in >= 0) {
		if ((rc = dialog(r, &current)))
			goto out;
	} else {
		/* Nobody to ask: select the one GPU, refuse what needs an answer. */
		if (r->p.ncards == 1 && !o->ndevices && r->f->installed_kind == GS_INSTALLED_NONE && !r->f->more)
			printf("Using the only supported GPU, %s.\n", r->p.card[0].pf.str);
		if (!r->f->ncards && !o->ndevices && !r->f->more && r->f->installed_kind == GS_INSTALLED_NONE)
			printf("No NVIDIA GPU was found; the checks that follow name what is missing.\n");
		{
			struct gs_addr sel[GS_CFG_MAX_BDFS];

			for (unsigned int i = 0; i < r->p.ncards; i++)
				sel[i] = r->p.card[i].pf;
			if ((rc = ask_d3cold(s, sel, r->p.ncards, r->f->cfg.d3cold_off, &r->flags.disable_d3cold)))
				goto out;
		}
		rc = rebuild(r);
		if (r->p.refused && !r->p.needs_only) {
			fputs(r->p.refusal, stderr);
			rc = GS_EXIT_REFUSED;
			goto out;
		}
		if (r->f->installed_kind == GS_INSTALLED_050) {
			if (s->plan_only)
				render_plan(r->f, &r->p, s->h, program_word(r->self), "Your plan");
			print_changes(r, &current);
			print_package_note(r);
		} else if (!r->p.needs_only) {
			/* The plan of a first install, also with --no-prompt: its log then names each GPU's type and scheduler. */
			render_host(r->f, &r->p);
			render_plan(r->f, &r->p, s->h, program_word(r->self), s->plan_only ? "Recommended plan" : "Your plan");
		}
		/* Nobody confirmed the plan: show it and stop, unless --no-prompt asked for it to run. A missing input refuses below. */
		if (s->plan_only && !r->p.needs_only) {
			printf("\nNothing changed. Run setup on a terminal, or add --no-prompt to apply.\n");
			rc = GS_EXIT_REFUSED;
			goto out;
		}
	}
	if ((rc = guard_immediate(r)))
		goto out;
	gs_plan_to_opts(&r->p, &r->flags, &a);
	if ((rc = gather_inputs(r, &a)))
		goto out;
	gt_run = r;
	if (r->f->installed_kind == GS_INSTALLED_050) {
		rc = installed_host(r, &a);
	} else {
		if (r->p.refused && r->p.needs_only && s->in < 0) {
			/* The checks still run, so they name what is missing, then the flags that would let the run go on. */
			rc = step_preflight(s->h, self, &a);
			printf("\nStopped: fix what the checks above name, then run setup again. Nothing changed.\n");
			printf("To continue, add: %s\n(or run setup on a terminal to be asked)\n", r->p.needs);
			if (rc == GS_EXIT_OK)
				rc = GS_EXIT_REFUSED;
			goto out;
		}
		rc = first_install(r, &a);
	}
	if (rc == GS_EXIT_OK)
		guest_iso_step();
	if (rc == GS_EXIT_OK && r->p.ncards)
		print_repeat(r, &a);
	/* The last lines a person reads: the report for later, then the next step. */
	if (rc == GS_EXIT_OK)
		printf("\nLater, after your first VM runs, please share a compatibility report: sudo geforce-sriov report\n"
		       "\nNext: %s, then run: sudo geforce-sriov vm attach VM\n", reboot_needed ? "reboot" : "stop a VM");
out:
	gt_run = NULL;
	remove_fetchdir(r->fetchdir);
	free(r->f);
	free(r);
	return rc;
}

int gs_setup(const struct gs_setup_host *s, const struct gs_install_opts *o)
{
	reboot_needed = 0;
	gt_done = 0;
	memset(gt_on_disc, 0, sizeof(gt_on_disc));
	return setup_flow(s, o);
}

/* NVIDIA's kernel tree where the preflight looks for it, or its vGPU userspace where install looks. */
static int driver_present(void)
{
	static const char *const libs[] = { "/usr/lib/x86_64-linux-gnu", "/usr/lib64", "/usr/lib" };
	const char *src = gs_nvidia_source_default();
	char p[GS_PATH_MAX], prefix[48];

	if (!gs_pathf(p, sizeof(p), "%s/nvidia/nv-kernel.o_binary", src) && gs_exists(p))
		return 1;
	if (!gs_pathf(p, sizeof(p), "%s/kernel/nvidia/nv-kernel.o_binary", src) && gs_exists(p))
		return 1;
	/* Any plugin of the admitted release: the version is read from the file name, never from a list. */
	snprintf(prefix, sizeof(prefix), "libnvidia-vgpu.so.%d.", GS_HOST_MAJOR);
	for (size_t i = 0; i < sizeof(libs) / sizeof(libs[0]); i++) {
		struct dirent *de;
		DIR *d = opendir(libs[i]);
		int found = 0;

		while (d && (de = readdir(d)))
			found |= strncmp(de->d_name, prefix, strlen(prefix)) == 0;
		if (d)
			closedir(d);
		if (found)
			return 1;
	}
	return 0;
}

void gs_setup_prompt(struct gs_setup_host *s, enum gs_prompt prompt, int tty)
{
	int ask = prompt == GS_PROMPT_AUTO && tty;

	s->in = ask ? STDIN_FILENO : -1;
	s->plan_only = prompt == GS_PROMPT_AUTO && !tty;
}

int gs_cmd_setup(const struct gs_install_opts *o, enum gs_prompt prompt)
{
	struct gs_setup_host s = { &gs_host_live, -1, driver_present(), NULL, NULL, NULL, NULL, 0 };

	gs_setup_prompt(&s, prompt, isatty(STDIN_FILENO) && isatty(STDOUT_FILENO));
	return gs_setup(&s, o);
}
