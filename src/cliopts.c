// SPDX-License-Identifier: MIT
/*
 * The options of setup and install: one parser and one writer.
 *
 * main.c parses both commands here, and setup's terminal test host parses its arguments here too. The writer gives options back
 * as the argument vector of a step (install, install --dry-run) or of the command setup prints, so a flag setup passes or prints
 * is one this parser reads back. Every switch has one form, --KEY=VALUE with the config key's values.
 */
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "gs_lifecycle.h"

int gs_bad(const char *fmt, ...)
{
	va_list ap;

	fprintf(stderr, "geforce-sriov: ");
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fprintf(stderr, "\nTry 'geforce-sriov --help'.\n");
	return GS_EXIT_USAGE;
}

const char *gs_opt_value(int argc, char **argv, int *i, const char *name)
{
	size_t n = strlen(name);
	const char *a = argv[*i];

	if (strncmp(a, name, n) != 0)
		return NULL;
	if (a[n] == '=')
		return a + n + 1;
	if (a[n] != '\0')
		return NULL;
	if (*i + 1 >= argc)
		return "";
	return argv[++*i];
}

int gs_parse_device(const char *v, struct gs_addr *list, unsigned int *n)
{
	struct gs_addr a;

	if (gs_addr_parse(v, &a) || a.func != 0)
		return gs_bad("--device '%s': give the GPU's full address ending in .0, for example 0000:01:00.0 (geforce-sriov status lists them)", v);
	for (unsigned int i = 0; i < *n; i++)
		if (strcmp(list[i].str, a.str) == 0)
			return gs_bad("--device %s given twice", v);
	if (*n == GS_CFG_MAX_BDFS)
		return gs_bad("at most %u --device options (%s)", GS_CFG_MAX_BDFS, v);
	list[(*n)++] = a;
	return 0;
}

#define VFS_RANGE "1 to 4 on Ampere and Ada; Blackwell up to what the GPU holds (geforce-sriov status shows it)"

/* "--vfs", "--num-vfs=8", "--max_vfs" ...: an option asking for a VF count. */
static int is_vf_count_opt(const char *a)
{
	size_t n = strcspn(a, "=");
	char name[32];

	if (strncmp(a, "--", 2) != 0 || n >= sizeof(name))
		return 0;
	memcpy(name, a, n);
	name[n] = '\0';
	return strstr(name, "vf") || strstr(name, "VF");
}

int gs_unknown_opt(const char *a, const char *cmd)
{
	if (!is_vf_count_opt(a))
		return gs_bad("%s: unknown option '%s'", cmd, a);
	if (!strcmp(cmd, "setup") || !strcmp(cmd, "install"))
		return gs_bad("%s: the VF count option is --vfs N (%s). Or change it with " GS_NEXT_SETUP ".", a, VFS_RANGE);
	return gs_bad("%s: %s takes no VF count. To change the VF count, run: " GS_NEXT_SETUP, a, cmd);
}

/* An existing file or folder, resolved once so every step reads the same one: 0 with buf filled and *dir set. */
static int existing_path(const char *opt, const char *v, char *buf, int *dir)
{
	struct stat st;

	if (!v[0] || !realpath(v, buf) || stat(buf, &st) || !(S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)))
		return gs_bad("%s '%s': no such file or folder", opt, v);
	*dir = S_ISDIR(st.st_mode);
	return 0;
}

/* --host-driver and --linux-driver (install): the .run package setup unpacked from NVIDIA's download. */
static int package_opt(const char *opt, const char *v, char *buf, const char **file)
{
	int is_dir;

	if (*file)
		return gs_bad("%s given twice", opt);
	if (existing_path(opt, v, buf, &is_dir) || is_dir)
		return gs_bad("%s: give the .run file that setup unpacked from NVIDIA's download (setup --vgpu-bundle PATH)", opt);
	*file = buf;
	return 0;
}

static const char *const ON_OFF[] = { "off", "on", NULL }, *const BOOT_GPU_OFF[] = { "boot-gpu", "off", NULL };

/*
 * --KEY=VALUE of a switch: *out is the index of v in values (the config key's values, in the order of their enum: GS_SW_*,
 * GS_DISPLAY_*, GS_DESKTOP_*) and *set is 1. The usage error when v is none of them or the switch is given twice.
 */
static int switch_opt(const char *opt, const char *v, const char *const values[], int *set, int *out)
{
	if (*set)
		return gs_bad("%s given twice", opt);
	for (int k = 0; values[k]; k++)
		if (!strcmp(v, values[k])) {
			*set = 1;
			*out = k;
			return 0;
		}
	return gs_bad("%s takes %s", opt, values == ON_OFF ? "on or off" : "boot-gpu or off");
}

/* "ADDRESS=VALUE" of a per-card option: the card's entry in o and the value, or NULL after the usage error. */
static struct gs_card_opt *card_value(struct gs_install_opts *o, const char *opt, const char *v, const char *example, const char **value)
{
	const char *eq = strchr(v, '=');
	char addr[GS_BDF_STR_SIZE + 1];
	struct gs_addr a;
	unsigned int k;

	if (!eq || (size_t)(eq - v) >= sizeof(addr)) {
		gs_bad("%s '%s': give ADDRESS=%s", opt, v, example);
		return NULL;
	}
	memcpy(addr, v, (size_t)(eq - v));
	addr[eq - v] = '\0';
	if (gs_addr_parse(addr, &a) || a.func != 0) {
		gs_bad("%s '%s': use the GPU's full address ending in .0, for example %s 0000:01:00.0=%s", opt, v, opt, example);
		return NULL;
	}
	*value = eq + 1;
	for (k = 0; k < o->ncard; k++)
		if (strcmp(o->card[k].pf.str, a.str) == 0)
			return &o->card[k];
	if (o->ncard == GS_CFG_MAX_BDFS) {
		gs_bad("at most %u GPUs can have options of their own", GS_CFG_MAX_BDFS);
		return NULL;
	}
	memset(&o->card[o->ncard], 0, sizeof(o->card[0]));
	o->card[o->ncard].pf = a;
	return &o->card[o->ncard++];
}

/* VALUE for every GPU, or ADDRESS=VALUE for one (card_value()): *c is that GPU's entry, NULL for every GPU, and *val the value. */
static int per_card(struct gs_install_opts *o, const char *opt, const char *v, const char *example, struct gs_card_opt **c,
		    const char **val)
{
	*c = NULL;
	*val = v;
	return strchr(v, '=') && !(*c = card_value(o, opt, v, example, val)) ? GS_EXIT_USAGE : 0;
}

/* The usage error when opt was given before (given) for every GPU, or for the GPU c; 0 otherwise. */
static int once(const char *opt, const struct gs_card_opt *c, int given)
{
	return given ? gs_bad("%s%s%s given twice", opt, c ? " " : "", c ? c->pf.str : "") : 0;
}

/* "T1,T2,..." (at least two vGPU type IDs) or "none" into c. */
static int vf_types_value(struct gs_card_opt *c, const char *v, const char *all)
{
	if (c->nvf_types || c->clear_vf_types)
		return gs_bad("--vf-types %s given twice", c->pf.str);
	if (!strcmp(v, "none")) {
		c->clear_vf_types = 1;
		return 0;
	}
	int trailing = *v && v[strlen(v) - 1] == ',';

	while (*v) {
		char tok[16];
		size_t n = strcspn(v, ",");
		unsigned int t;

		if (n == 0 || n >= sizeof(tok) || c->nvf_types == GS_VFS_MAX)
			break;
		memcpy(tok, v, n);
		tok[n] = '\0';
		if (gs_parse_vgpu_type(tok, &t))
			break;
		c->vf_types[c->nvf_types++] = t;
		v += n;
		if (*v == ',')
			v++;
	}
	if (*v || trailing || c->nvf_types < 2) {
		c->nvf_types = 0;
		return gs_bad("--vf-types '%s': give at least two vGPU type numbers, at most %u, separated by commas (or none)", all, GS_VFS_MAX);
	}
	return 0;
}

/* The options setup and install share. 1 when argv[*i] is one of them (0 or the usage error in *rc), 0 when it is not. */
static int shared_opt(int argc, char **argv, int *i, struct gs_install_opts *o, int *rc)
{
	static char bundle[PATH_MAX];
	const char *a = argv[*i], *v, *val;
	struct gs_card_opt *c;
	int s, set;

	*rc = 0;
	if ((v = gs_opt_value(argc, argv, i, "--device"))) {
		*rc = gs_parse_device(v, o->devices, &o->ndevices);
	} else if ((v = gs_opt_value(argc, argv, i, "--vfs"))) {
		if (!(*rc = per_card(o, "--vfs", v, "4", &c, &val)) && !(*rc = once("--vfs", c, c ? c->vfs != 0 : o->vfs != 0)) &&
		    gs_parse_vfs(val, c ? &c->vfs : &o->vfs))
			*rc = gs_bad("--vfs '%s': give a number of VFs, %s; or ADDRESS=N for one GPU", v, VFS_RANGE);
	} else if ((v = gs_opt_value(argc, argv, i, "--type"))) {
		if (!(*rc = per_card(o, "--type", v, "1521", &c, &val)) &&
		    !(*rc = once("--type", c, c ? c->type != 0 || c->clear_type : o->type != 0))) {
			if (c && strcmp(val, "default") == 0)
				c->clear_type = 1;
			else if (gs_parse_vgpu_type(val, c ? &c->type : &o->type))
				*rc = gs_bad(c ? "--type '%s': give a vGPU type number, for example 1521, or default (the GPU's default type). " GS_NEXT_SETUP
						 " lists the types each GPU offers." :
						 "--type '%s': give a vGPU type number, for example 1521; or ADDRESS=N for one GPU. " GS_NEXT_SETUP
						 " lists the types each GPU offers.", v);
		}
	} else if ((v = gs_opt_value(argc, argv, i, "--vf-types"))) {
		*rc = (c = card_value(o, "--vf-types", v, "1519,1519,1521,1521", &val)) ? vf_types_value(c, val, v) : GS_EXIT_USAGE;
	} else if ((v = gs_opt_value(argc, argv, i, "--frame-rate-cap"))) {
		if (!(c = card_value(o, "--frame-rate-cap", v, "off", &val)))
			*rc = GS_EXIT_USAGE;
		else if (!(*rc = once("--frame-rate-cap", c, c->frl.mode != 0)) && gs_frl_parse(val, &c->frl))
			*rc = gs_bad("--frame-rate-cap '%s': give default (NVIDIA's setting) or off (no cap)", v);
	} else if ((v = gs_opt_value(argc, argv, i, "--scheduler"))) {
		if (!(*rc = per_card(o, "--scheduler", v, "equal-share", &c, &val)) &&
		    !(*rc = once("--scheduler", c, c ? c->sched_set : o->sched_set))) {
			int *given = c ? &c->sched_set : &o->sched_set;

			if (c && strcmp(val, "default") == 0)
				*given = -1;
			else if (gs_sched_parse(val, c ? &c->sched.policy : &o->sched.policy))
				*rc = gs_bad(c ? "--scheduler '%s': give best-effort, equal-share, fixed-share, or default (the GPU follows --scheduler)" :
					     "--scheduler '%s': give best-effort, equal-share or fixed-share; or ADDRESS=POLICY for one GPU", v);
			else
				*given = 1;
		}
	} else if ((v = gs_opt_value(argc, argv, i, "--display"))) {
		if (!(*rc = switch_opt("--display", v, BOOT_GPU_OFF, &o->display_set, &s)))
			o->display = (enum gs_display_mode)s;
	} else if ((v = gs_opt_value(argc, argv, i, "--host-desktop"))) {
		if (!(*rc = switch_opt("--host-desktop", v, ON_OFF, &o->host_desktop_set, &s)))
			o->host_desktop = (enum gs_host_desktop)s;
	} else if ((v = gs_opt_value(argc, argv, i, "--host-cuda"))) {
		*rc = switch_opt("--host-cuda", v, ON_OFF, &o->host_cuda_set, &o->host_cuda);
	} else if ((v = gs_opt_value(argc, argv, i, "--guest-tools"))) {
		if (!(*rc = switch_opt("--guest-tools", v, ON_OFF, &o->guest_set, &s)))
			o->guest_off = s == GS_SW_OFF;
	} else if ((v = gs_opt_value(argc, argv, i, "--ari"))) {
		set = o->ov.ari != GS_SW_UNSET;
		*rc = switch_opt("--ari", v, ON_OFF, &set, &o->ov.ari);
	} else if ((v = gs_opt_value(argc, argv, i, "--msix"))) {
		set = o->ov.msix != GS_SW_UNSET;
		*rc = switch_opt("--msix", v, ON_OFF, &set, &o->ov.msix);
	} else if ((v = gs_opt_value(argc, argv, i, "--vgpu-bundle"))) {
		if (o->bundle)
			*rc = gs_bad("--vgpu-bundle given twice");
		else if (!(*rc = existing_path("--vgpu-bundle", v, bundle, &s)))
			o->bundle = bundle;
	} else if ((v = gs_opt_value(argc, argv, i, "--nvkms-source"))) {
		if (o->nvkms_source || gs_validate_abs_path(v))
			*rc = gs_bad("--nvkms-source needs one absolute path");
		o->nvkms_source = v;
	} else if (!strcmp(a, "--skip-driver")) {
		o->skip_driver = 1;
	} else if (!strcmp(a, "--accept-nvidia-license")) {
		o->accept_nvidia_license = 1;
	} else if (!strcmp(a, "--stop-display-manager")) {
		o->stop_display_manager = 1;
	} else if (!strcmp(a, "--disable-d3cold")) {
		o->disable_d3cold = 1;
	} else {
		return 0;
	}
	return 1;
}

/* install's own options (packaging and setup's mark). 1 when argv[*i] is one of them. */
static int install_opt(int argc, char **argv, int *i, struct gs_install_opts *o, int *rc)
{
	static char iso[PATH_MAX], host_driver[PATH_MAX], linux_driver[PATH_MAX];
	const char *v;
	int dir;

	*rc = 0;
	if (!strcmp(argv[*i], "--dry-run")) {
		o->dry_run = 1;
	} else if (!strcmp(argv[*i], "--from-setup")) {
		o->from_setup = 1; /* setup's mark on the install it runs */
	} else if ((v = gs_opt_value(argc, argv, i, "--host-driver"))) {
		*rc = package_opt("--host-driver", v, host_driver, &o->driver_file);
	} else if ((v = gs_opt_value(argc, argv, i, "--linux-driver"))) {
		*rc = package_opt("--linux-driver", v, linux_driver, &o->companion_file);
	} else if ((v = gs_opt_value(argc, argv, i, "--prefix"))) {
		o->prefix = v;
	} else if ((v = gs_opt_value(argc, argv, i, "--destdir"))) {
		if (!v[0])
			*rc = gs_bad("--destdir needs a path (leave it out to install on this host)");
		o->destdir = v;
	} else if ((v = gs_opt_value(argc, argv, i, "--source"))) {
		if (gs_validate_abs_path(v))
			*rc = gs_bad("--source '%s' must be a normalized absolute path", v);
		o->source = v;
	} else if ((v = gs_opt_value(argc, argv, i, "--guest-tools-iso"))) {
		if (o->guest_iso || existing_path("--guest-tools-iso", v, iso, &dir) || dir)
			*rc = gs_bad("--guest-tools-iso: give the file geforce-sriov-guest-tools-" GS_VERSION ".iso, once");
		o->guest_iso = iso;
	} else {
		return 0;
	}
	return 1;
}

/* setup's own options. 1 when argv[*i] is one of them. */
static int setup_opt(int argc, char **argv, int *i, struct gs_install_opts *o, enum gs_prompt *prompt, int *rc)
{
	const char *v;

	*rc = 0;
	if (!strcmp(argv[*i], "--no-prompt")) {
		*prompt = GS_PROMPT_OFF;
	} else if ((v = gs_opt_value(argc, argv, i, "--download"))) {
		*rc = switch_opt("--download", v, ON_OFF, &o->download_set, &o->download);
	} else {
		return 0;
	}
	return 1;
}

int gs_install_opts_parse(int argc, char **argv, int from, enum gs_opts_for who, struct gs_install_opts *o, enum gs_prompt *prompt)
{
	const char *cmd = who == GS_OPTS_SETUP ? "setup" : "install", *env = getenv("DESTDIR");
	int rc;

	memset(o, 0, sizeof(*o));
	o->ov.ari = o->ov.msix = GS_SW_UNSET;
	if (who != GS_OPTS_SETUP && env && env[0])
		o->destdir = env;
	if (prompt)
		*prompt = GS_PROMPT_AUTO;
	for (int i = from; i < argc; i++) {
		if (!shared_opt(argc, argv, &i, o, &rc) && !(who == GS_OPTS_SETUP ? setup_opt(argc, argv, &i, o, prompt, &rc) :
							       install_opt(argc, argv, &i, o, &rc)))
			return gs_unknown_opt(argv[i], cmd);
		if (rc)
			return rc;
	}
	if (o->guest_iso && o->guest_set && o->guest_off)
		return gs_bad("--guest-tools-iso and --guest-tools=off contradict each other");
	if (o->skip_driver && o->driver_file)
		return gs_bad("--host-driver and --skip-driver cannot be combined");
	/* setup accepts the license of the package it unpacks; install runs NVIDIA's installer only from NVIDIA's download. */
	if (o->accept_nvidia_license && !o->driver_file && !o->bundle && who != GS_OPTS_SETUP)
		return gs_bad("--accept-nvidia-license needs NVIDIA's download (--vgpu-bundle PATH)");
	if (o->dry_run && (o->destdir || o->prefix || o->source || o->vfs || o->type || o->ncard || o->sched_set ||
			   o->guest_set || o->guest_iso || o->from_setup ||
			   o->ov.ari != GS_SW_UNSET || o->ov.msix != GS_SW_UNSET))
		return gs_bad("install --dry-run checks the GPU, feature and package options only. Leave out the settings options\n"
			      "(--vfs, --type, --vf-types, --frame-rate-cap, --scheduler, --guest-tools*, --ari, --msix) and the packaging\n"
			      "options (--prefix, --destdir, --source), then run it again");
	return 0;
}

/* ---- the writer ----------------------------------------------------------------------------------------------------- */

static void add(struct gs_opts_argv *a, const char *arg)
{
	if (a->n < GS_OPTS_ARGV_MAX)
		a->v[a->n++] = arg;
	a->v[a->n] = NULL;
}

static void addf(struct gs_opts_argv *a, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static void addf(struct gs_opts_argv *a, const char *fmt, ...)
{
	char *at = a->text + a->used;
	size_t left = sizeof(a->text) - a->used;
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(at, left, fmt, ap);
	va_end(ap);
	if (n < 0 || (size_t)n >= left)
		return;
	a->used += (size_t)n + 1;
	add(a, at);
}

static const char *onoff(int on)
{
	return on ? "on" : "off";
}

void gs_flag_add(char *buf, size_t len, const char *arg)
{
	static const char safe[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_./=:,+@%";
	size_t n = strlen(buf);

	if (arg[0] && arg[strspn(arg, safe)] == '\0') {
		snprintf(buf + n, len - n, " %s", arg);
		return;
	}
	snprintf(buf + n, len - n, " '");
	for (; *arg; arg++) {
		n = strlen(buf);
		if (*arg == '\'')
			snprintf(buf + n, len - n, "'\\''");
		else
			snprintf(buf + n, len - n, "%c", *arg);
	}
	n = strlen(buf);
	snprintf(buf + n, len - n, "'");
}

void gs_install_opts_argv(const struct gs_install_opts *o, enum gs_opts_for who, struct gs_opts_argv *a)
{
	static const char *const display[] = { "boot-gpu", "off" };
	int settings = who != GS_OPTS_DRY_RUN;

	a->n = 0;
	a->used = 0;
	a->v[0] = NULL;
	if (who == GS_OPTS_DRY_RUN)
		add(a, "--dry-run");
	for (unsigned int i = 0; i < o->ndevices; i++)
		add(a, "--device"), add(a, o->devices[i].str);
	if (settings && o->vfs)
		add(a, "--vfs"), addf(a, "%u", o->vfs);
	if (settings && o->type)
		add(a, "--type"), addf(a, "%u", o->type);
	for (unsigned int i = 0; settings && i < o->ncard; i++) {
		const struct gs_card_opt *c = &o->card[i];

		if (c->vfs)
			add(a, "--vfs"), addf(a, "%s=%u", c->pf.str, c->vfs);
		if (c->clear_type)
			add(a, "--type"), addf(a, "%s=default", c->pf.str);
		else if (c->type)
			add(a, "--type"), addf(a, "%s=%u", c->pf.str, c->type);
		if (c->clear_vf_types) {
			add(a, "--vf-types"), addf(a, "%s=none", c->pf.str);
		} else if (c->nvf_types) {
			char list[GS_VFS_MAX * 8];
			size_t at = 0;

			for (unsigned int k = 0; k < c->nvf_types; k++)
				at += (size_t)snprintf(list + at, sizeof(list) - at, "%s%u", k ? "," : "", c->vf_types[k]);
			add(a, "--vf-types"), addf(a, "%s=%s", c->pf.str, list);
		}
		if (c->frl.mode)
			add(a, "--frame-rate-cap"), addf(a, "%s=%s", c->pf.str, gs_frl_text(&c->frl));
		if (c->sched_set)
			add(a, "--scheduler"), addf(a, "%s=%s", c->pf.str, c->sched_set < 0 ? "default" : gs_sched_text(c->sched.policy));
	}
	if (settings && o->sched_set)
		add(a, "--scheduler"), add(a, gs_sched_text(o->sched.policy));
	if (settings && o->guest_set)
		addf(a, "--guest-tools=%s", onoff(!o->guest_off));
	if (o->display_set)
		addf(a, "--display=%s", display[o->display]);
	if (o->host_cuda_set)
		addf(a, "--host-cuda=%s", onoff(o->host_cuda));
	if (o->host_desktop_set)
		addf(a, "--host-desktop=%s", onoff(o->host_desktop == GS_DESKTOP_ON));
	if (settings && o->ov.ari != GS_SW_UNSET)
		addf(a, "--ari=%s", onoff(o->ov.ari == GS_SW_ON));
	if (settings && o->ov.msix != GS_SW_UNSET)
		addf(a, "--msix=%s", onoff(o->ov.msix == GS_SW_ON));
	if (o->disable_d3cold)
		add(a, "--disable-d3cold");
	if (who != GS_OPTS_SETUP && o->driver_file)
		add(a, "--host-driver"), add(a, o->driver_file);
	if (who != GS_OPTS_SETUP && o->companion_file)
		add(a, "--linux-driver"), add(a, o->companion_file);
	if (o->nvkms_source)
		add(a, "--nvkms-source"), add(a, o->nvkms_source);
	if (o->bundle)
		add(a, "--vgpu-bundle"), add(a, o->bundle);
	if (o->skip_driver)
		add(a, "--skip-driver");
	if (settings && o->accept_nvidia_license)
		add(a, "--accept-nvidia-license");
	if (settings && o->stop_display_manager)
		add(a, "--stop-display-manager");
	if (who == GS_OPTS_SETUP && o->download_set)
		addf(a, "--download=%s", onoff(o->download));
	if (who == GS_OPTS_INSTALL && o->prefix)
		add(a, "--prefix"), add(a, o->prefix);
	if (who == GS_OPTS_INSTALL && o->guest_iso)
		add(a, "--guest-tools-iso"), add(a, o->guest_iso);
	if (who == GS_OPTS_INSTALL && o->from_setup)
		add(a, "--from-setup");
}
