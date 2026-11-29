// SPDX-License-Identifier: MIT
/* geforce-sriov: command-line entry point. */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "gs_lifecycle.h"
#include "gs_vm.h"

/*
 * The help: a short map of the commands (`geforce-sriov --help`), one page per command (`geforce-sriov COMMAND --help`) and
 * every page with the advanced options (`--help-all`). A command marked hidden works and has a page, but the map leaves it out:
 * the boot units and setup run it, or it is for tests and packaging.
 */
struct page {
	const char *name, *summary, *text, *advanced;
	int hidden;
};

static const struct page pages[] = {
	{ "setup", "guided install and change of settings (start here)",
	  "Usage: sudo geforce-sriov setup [OPTIONS]\n"
	  "Looks at this host, shows a plan and changes nothing until you confirm. Without a terminal it shows the plan and\n"
	  "changes nothing unless --no-prompt is given. On a host that is set up, it changes the settings of the selected GPUs.\n"
	  "Every option is also a question of the plan's Customize page.\n"
	  "  --device ADDRESS          use this GPU (repeat for more GPUs); geforce-sriov status lists the addresses\n"
	  "  --vfs [ADDRESS=]N         VMs that can share each GPU, or one GPU (default 4); the default vGPU type follows\n"
	  "                            the VF count\n"
	  "  --type [ADDRESS=]N        the vGPU type number of every GPU or of one (default: the largest Q (CUDA) type that lets\n"
	  "                            all of the GPU's VFs run at the same time); setup lists the types each GPU offers.\n"
	  "                            ADDRESS=default gives one GPU its default type again\n"
	  "  --vf-types ADDRESS=T1,T2,...|none  a vGPU type for each VF of one GPU (mixed sizes)\n"
	  "  --frame-rate-cap ADDRESS=default|off  the frame-rate cap of the VMs on one GPU under best-effort: default is\n"
	  "                            NVIDIA's 60 FPS, off removes it (equal-share and fixed-share have none)\n"
	  "  --scheduler [ADDRESS=]best-effort|equal-share|fixed-share  how VMs share a GPU, for every GPU or one: best-effort\n"
	  "                            (NVIDIA's default) keeps NVIDIA's frame-rate cap; equal-share and fixed-share have no cap,\n"
	  "                            as NVIDIA does. Applied now on a GPU with no typed VF, else at the next boot.\n"
	  "                            equal-share and fixed-share are refused on a GPU that shows the host display\n"
	  "  --display=boot-gpu|off    the host console: off (default, as on NVIDIA's vGPU host), or boot-gpu, which shows\n"
	  "                            it on the boot GPU only.\n"
	  "                            NVIDIA does not officially support a host display on a vGPU card\n"
	  "  --host-cuda=on|off        let CUDA programs run on the host too (default off); NVIDIA does not officially\n"
	  "                            support host CUDA on a vGPU card\n"
	  "  --guest-tools=on|off      put the guest tools ISO on this host (default on)\n"
	  "  --vgpu-bundle PATH        NVIDIA's vGPU software for Linux KVM (the NVIDIA-GRID-Linux-KVM-*.zip or its folder):\n"
	  "                            the host driver, the Linux driver package and the guest drivers for the guest tools ISO;\n"
	  "                            setup finds it in the current folder, your home folder and Downloads without this option\n"
	  "  --accept-nvidia-license   accept the license of NVIDIA's vGPU host driver package without asking\n"
	  "  --disable-d3cold          laptop GPUs: keep the GPU powered, so it does not lose its VFs\n"
	  "  --stop-display-manager    stop the display manager while NVIDIA's installer runs, then start it again\n"
	  "  --no-prompt               ask nothing and apply: take the defaults and the options given\n"
	  "Example: sudo geforce-sriov setup --device 0000:01:00.0 --vfs 2\n",
	  "  --download=on|off         fetch NVIDIA's public kernel module source for the host console (default on with\n"
	  "                            questions)\n"
	  "  --host-desktop=on|off     NVIDIA's graphics libraries for the host desktop (default off; on needs\n"
	  "                            --display=boot-gpu); NVIDIA does not officially support a host desktop on a vGPU card\n"
	  "  --ari=on|off, --msix=on|off  ARI and MSI-X for Ampere and Ada cards, which hide both on their VFs; a Blackwell\n"
	  "                            card shows both itself, so they do not change it. Leave them on unless a host check\n"
	  "                            says otherwise\n"
	  "  --nvkms-source PATH       NVIDIA's public kernel module source (folder or tarball) for the host console; setup\n"
	  "                            downloads it\n"
	  "  --skip-driver             leave NVIDIA's files alone: you build and install NVIDIA's driver yourself\n",
	  0 },
	{ "status", "show each GPU, its VFs and the next step",
	  "Usage: geforce-sriov status [--device ADDRESS]...\n"
	  "Shows each supported GPU, whether it is set up, its VFs, and the next step. Run it with sudo for every check.\n",
	  "  --sysfs-root DIR, --config FILE  read another sysfs tree or config (for tests)\n", 0 },
	{ "check", "confirm every VF is ready before you start a VM",
	  "Usage: geforce-sriov check [--device ADDRESS]...\n"
	  "Exit status 0 when every VF of the selected GPUs is ready for a VM.\n",
	  "  --daemon-ready  also check that the VFs are ready for nvidia-vgpud (its drop-in runs this)\n", 0 },
	{ "vm", "give a VM a VF, take it away, check a VM",
	  "Usage: geforce-sriov vm list\n"
	  "       geforce-sriov vm check VM\n"
	  "       sudo geforce-sriov vm attach VM [--device ADDRESS] [--vf ADDRESS] [--no-guest-tools]\n"
	  "       geforce-sriov vm attach [VM] --print\n"
	  "       sudo geforce-sriov vm detach VM [--device ADDRESS] [--vf ADDRESS]\n"
	  "       sudo geforce-sriov vm guest-tools VM [--detach]\n"
	  "VM is a Proxmox VMID or name, a libvirt domain name, or \"pid N\" for a plain QEMU process (vm list shows each).\n"
	  "  list             the VMs that use a VF of a selected GPU\n"
	  "  check VM         look for problems with the VM's VF on the host side\n"
	  "  attach VM        give a stopped VM a free VF and insert the guest tools ISO into its CD drive; keeps a backup of the\n"
	  "                   VM config and prints the command that restores it. The VM gets the VF's vGPU type (the card's\n"
	  "                   type, or the VF's own from --vf-types); change it with sudo geforce-sriov setup\n"
	  "  detach VM        take the VF away from a stopped VM\n"
	  "  guest-tools VM   insert the guest tools ISO into the VM's CD drive (--detach takes it out)\n"
	  "  --device ADDRESS the GPU to take the VF from\n"
	  "  --vf ADDRESS     this VF\n"
	  "  --print          print the attachment lines and change nothing: for VM, its manager's lines; without a VM, the\n"
	  "                   lines of each VM manager on this host and the plain QEMU lines. They name the VF an attach would take\n"
	  "  --no-guest-tools attach without the guest tools ISO\n"
	  "Example: sudo geforce-sriov vm attach 100\n",
	  NULL, 0 },
	{ "report", "write a compatibility report to share",
	  "Usage: geforce-sriov report [--out FILE]\n"
	  "Collects what a compatibility report needs, removes private details and prints one block to paste into the form:\n"
	  "  " GS_REPORT_FORM_URL "\n"
	  "Run it with sudo for the kernel log and every check.\n"
	  "  --out FILE  write the block to FILE instead of printing it\n",
	  "  --sysfs-root DIR, --config FILE  read another sysfs tree or config (for tests)\n", 0 },
	{ "rebuild", "build NVIDIA's modules again for a kernel",
	  "Usage: sudo geforce-sriov rebuild [--kernel RELEASE]\n"
	  "Builds NVIDIA's modules with geforce-sriov's changes again, from the files the install kept. A kernel update\n"
	  "runs it by itself.\n"
	  "  --kernel RELEASE  for this kernel (as /lib/modules names it) instead of the running one\n",
	  NULL, 0 },
	{ "uninstall", "remove geforce-sriov and restore NVIDIA's files",
	  "Usage: sudo geforce-sriov uninstall [--unload [--stop-display-manager]]\n"
	  "Removes geforce-sriov and puts NVIDIA's own files back. The GPUs keep their state until the next reboot.\n"
	  "  --unload                 also unload the modules now (no VM may use a VF)\n"
	  "  --stop-display-manager   stop the display manager for that, then start it again\n",
	  NULL, 0 },
	{ "activate", "bring the VFs up now (the boot does this for you)",
	  "Usage: sudo geforce-sriov activate [--dry-run] [--clear-lock] [--stop-display-manager]\n"
	  "Brings the VFs of every selected GPU up now. Each boot does this; run it after a failed activation.\n"
	  "  --dry-run               show what it would do, change nothing\n"
	  "  --clear-lock            after an activation that did not finish: once the machine was powered off and on\n"
	  "                          (not a reboot), clear the activation lock; then run activate again\n"
	  "  --stop-display-manager  stop the display manager when it holds a selected GPU, then start it again\n",
	  "  --boot          the boot unit's mode: never asks\n"
	  "  --before-daemons  the boot's first unit: --boot up to the VFs and the type table, before NVIDIA's vGPU daemons\n"
	  "  --after-daemons   the boot's finish unit: --boot from NVIDIA's vGPU daemons on\n", 1 },
	{ "devices", "list the GPUs geforce-sriov supports",
	  "Usage: geforce-sriov devices\n"
	  "Lists the GPUs geforce-sriov supports (geforce-sriov status shows the ones on this host).\n",
	  NULL, 1 },
	{ "install", "install from options, without questions (setup runs it)",
	  "Usage: sudo geforce-sriov install [setup's options except --no-prompt and --download]\n"
	  "       geforce-sriov install --dry-run [--device ADDRESS]... [feature and package options]\n"
	  "       geforce-sriov install --destdir DIR [--prefix PATH] [--source DIR]\n"
	  "The install step setup runs. --dry-run runs setup's checks and changes nothing; --destdir stages the files for\n"
	  "a package (make install DESTDIR=DIR uses it). On a host that is set up, change settings with setup.\n"
	  "  --prefix PATH, --source DIR  where the program goes, and the built tree to take it from\n"
	  "  --guest-tools-iso FILE       place this guest tools ISO instead of the one the package carries\n"
	  "  --host-driver FILE, --linux-driver FILE  the .run files setup unpacked from NVIDIA's download (setup passes them)\n",
	  NULL, 1 },
	{ "retype", "repair a VF; without VF, the frame-rate cap keeper (its unit runs it)",
	  "Usage: sudo geforce-sriov retype [VF]\n"
	  "With VF: fixes a VF whose VM fails to start with \"Cannot attach gpu\": stop the VM first.\n"
	  "Without VF: on a GPU whose frame-rate cap is off, sets the vGPU type and turns the cap off again on each VF whose Proxmox VM\n"
	  "stopped. The keeper unit runs it; on other GPUs it does nothing.\n",
	  NULL, 1 },
	{ "livepatch", "load the boot module (the boot units run it)",
	  "Usage: sudo geforce-sriov livepatch [--load-driver]\n"
	  "Loads the geforce-sriov module early in the boot. The boot units run it.\n"
	  "  --load-driver  then wait for udev and load NVIDIA's driver (the activate unit's first step)\n",
	  "  --config FILE, --sysfs-root DIR  another config or sysfs tree (for tests)\n", 1 },
};

#define NPAGES (sizeof(pages) / sizeof(pages[0]))
#define EXIT_LINE                                                                                                                    \
	"Exit status: 0 ok, 1 failed, 2 wrong usage, 3 refused (nothing changed), 4 busy (another geforce-sriov command is\n"        \
	"running), 5 an earlier activation did not finish (see geforce-sriov status).\n"

static const struct page *page_of(const char *name)
{
	for (size_t i = 0; i < NPAGES; i++)
		if (!strcmp(pages[i].name, name))
			return &pages[i];
	return NULL;
}

static void usage(FILE *f, int all)
{
	fprintf(f, "geforce-sriov %s: share one GeForce GPU between VMs (SR-IOV vGPU).\n"
		   "Start here: sudo geforce-sriov setup\n\nCommands:\n", GS_VERSION);
	for (size_t i = 0; i < NPAGES; i++)
		if (all || !pages[i].hidden)
			fprintf(f, "  %-10s %s\n", pages[i].name, pages[i].summary);
	if (!all) {
		fprintf(f, "\nRun geforce-sriov COMMAND --help for its options, geforce-sriov --help-all for every command and option.\n" EXIT_LINE);
		return;
	}
	for (size_t i = 0; i < NPAGES; i++)
		fprintf(f, "\n== %s\n%s%s%s", pages[i].name, pages[i].text, pages[i].advanced ? "Advanced:\n" : "",
			pages[i].advanced ? pages[i].advanced : "");
	fprintf(f, "\n" EXIT_LINE);
}

static int print_page(const struct page *p)
{
	printf("%s%s", p->text, p->advanced ? "Advanced (geforce-sriov --help-all):\n" : "");
	if (p->advanced)
		printf("%s", p->advanced);
	return GS_EXIT_OK;
}

/*
 * A command that changes this host, run without root: refused before anything is read, with the command to run. The vm commands
 * name their subcommand; attach also has a way to see the lines without root.
 */
static int need_root(int argc, char **argv)
{
	char again[2048] = "";
	int vm = !strcmp(argv[1], "vm");

	if (geteuid() == 0)
		return 0;
	for (int i = 1; i < argc; i++)
		gs_flag_add(again, sizeof(again), argv[i]);
	fprintf(stderr, "geforce-sriov: %s%s%s needs root. Run: sudo geforce-sriov%s%s\n", argv[1], vm ? " " : "", vm ? argv[2] : "", again,
		vm && !strcmp(argv[2], "attach") ? "\n(or add --print to see the lines without changing the VM)" : "");
	return GS_EXIT_REFUSED;
}

/* --sysfs-root DIR: an existing directory to read instead of /sys (status, report, livepatch; for tests). */
static int sysroot_opt(const char *v, const char **out)
{
	struct stat st;

	if (gs_validate_abs_path(v) || stat(v, &st) || !S_ISDIR(st.st_mode))
		return gs_bad("--sysfs-root '%s' must be an existing normalized absolute directory", v);
	*out = v;
	return 0;
}

static int config_opt(const char *v, const char **out)
{
	if (!v[0])
		return gs_bad("--config needs a file");
	*out = v;
	return 0;
}

/* --device when check, --dry-run, --boot, --clear-lock and --stop-display-manager when activate. */
static int parse_vgpu_opts(int argc, char **argv, struct gs_activate_opts *o, int activate)
{
	int r;

	memset(o, 0, sizeof(*o));
	for (int i = 2; i < argc; i++) {
		const char *v;

		if (activate && gs_opt_value(argc, argv, &i, "--device")) {
			return gs_bad("activate starts every selected GPU and takes no --device. To change which GPUs are selected, run: "
				      GS_NEXT_SETUP);
		} else if (!activate && (v = gs_opt_value(argc, argv, &i, "--device"))) {
			if ((r = gs_parse_device(v, o->devices, &o->ndevices)))
				return r;
		} else if (activate && !strcmp(argv[i], "--dry-run")) {
			o->dry_run = 1;
		} else if (activate && !strcmp(argv[i], "--boot")) {
			o->boot = 1;
		} else if (activate && (!strcmp(argv[i], "--before-daemons") || !strcmp(argv[i], "--after-daemons"))) {
			if (o->stage)
				return gs_bad("give --before-daemons or --after-daemons once");
			o->boot = 1;
			o->stage = argv[i][2] == 'b' ? GS_STAGE_ENABLE : GS_STAGE_FINISH;
		} else if (activate && !strcmp(argv[i], "--clear-lock")) {
			o->clear_guard = 1;
		} else if (activate && !strcmp(argv[i], "--stop-display-manager")) {
			o->stop_display_manager = 1;
		} else if (!activate && !strcmp(argv[i], "--daemon-ready")) {
			o->daemon_ready = 1;
		} else {
			return gs_unknown_opt(argv[i], argv[1]);
		}
	}
	if (o->clear_guard && argc != 3)
		return gs_bad("--clear-lock takes no other option");
	return 0;
}

/* livepatch [--load-driver] [--config FILE] [--sysfs-root DIR]: loads the module, then optionally nvidia. */
static int parse_livepatch_opts(int argc, char **argv, struct gs_livepatch_opts *o)
{
	memset(o, 0, sizeof(*o));
	for (int i = 2; i < argc; i++) {
		const char *v;
		int r = 0;

		if (!strcmp(argv[i], "--load-driver"))
			o->load_driver = 1;
		else if ((v = gs_opt_value(argc, argv, &i, "--config")))
			r = config_opt(v, &o->config_path);
		else if ((v = gs_opt_value(argc, argv, &i, "--sysfs-root")))
			r = sysroot_opt(v, &o->sysroot);
		else
			return gs_unknown_opt(argv[i], "livepatch");
		if (r)
			return r;
	}
	return 0;
}

/* status and report: --device (status) or --out (report), and the test seams --sysfs-root and --config. */
static int parse_diag_opts(int argc, char **argv, struct gs_diag_opts *d, struct gs_report_opts *rep)
{
	const char **sysroot = d ? &d->sysroot : &rep->sysroot, **config = d ? &d->config_path : &rep->config_path;

	for (int i = 2; i < argc; i++) {
		const char *v;
		int r;

		if (d && (v = gs_opt_value(argc, argv, &i, "--device")))
			r = gs_parse_device(v, d->devices, &d->ndevices);
		else if (rep && (v = gs_opt_value(argc, argv, &i, "--out")))
			r = v[0] ? (rep->out_path = v, 0) : gs_bad("--out needs a file");
		else if ((v = gs_opt_value(argc, argv, &i, "--sysfs-root")))
			r = sysroot_opt(v, sysroot);
		else if ((v = gs_opt_value(argc, argv, &i, "--config")))
			r = config_opt(v, config);
		else
			return gs_unknown_opt(argv[i], argv[1]);
		if (r)
			return r;
	}
	return 0;
}

/* Mutating commands never take a diagnostic root or config: they act on this host and its config. */
static int reject_diag_opts(int argc, char **argv)
{
	for (int i = 2; i < argc; i++)
		if (!strncmp(argv[i], "--sysfs-root", 12) || !strncmp(argv[i], "--config", 8))
			return gs_bad("%s is for status and report only; %s acts on this host and its config", argv[i], argv[1]);
	return 0;
}

/* vm list | check VM | attach VM | detach VM [--device ADDRESS] [--vf ADDRESS] [--print] [--no-guest-tools]; vm guest-tools VM [--detach] */
static int vm_main(int argc, char **argv)
{
	static const char *const subs[] = { "list", "check", "attach", "detach", "guest-tools", NULL };
	struct gs_vm_opts o;
	static struct gs_addr dev[1]; /* o.card and o.vf outlive this call: the caller may keep o */
	struct gs_addr a;
	unsigned int ndev = 0;
	static char vf[GS_BDF_STR_SIZE];
	const char *sub, *v;
	int known = 0, r;

	for (int k = 0; argc >= 3 && subs[k]; k++)
		known |= !strcmp(argv[2], subs[k]);
	if (!known)
		return gs_bad("vm: give a subcommand: list, check, attach, detach or guest-tools");
	sub = argv[2];
	memset(&o, 0, sizeof(o));
	for (int i = 3; i < argc; i++) {
		if ((v = gs_opt_value(argc, argv, &i, "--device"))) {
			if (ndev)
				return gs_bad("vm takes one --device");
			if ((r = gs_parse_device(v, dev, &ndev)))
				return r;
			o.card = dev[0].str;
		} else if ((v = gs_opt_value(argc, argv, &i, "--vf"))) {
			if (gs_addr_parse(v, &a))
				return gs_bad("--vf '%s': give the VF's full address, for example 0000:01:00.4 (geforce-sriov status lists them)", v);
			snprintf(vf, sizeof(vf), "%s", a.str);
			o.vf = vf;
		} else if (!strcmp(argv[i], "--print") && !strcmp(sub, "attach")) {
			o.print = 1;
		} else if (!strcmp(argv[i], "--no-guest-tools") && !strcmp(sub, "attach")) {
			o.no_guest_tools = 1;
		} else if (!strcmp(argv[i], "--detach") && !strcmp(sub, "guest-tools")) {
			o.detach = 1;
		} else if (argv[i][0] != '-' && !o.ref && strcmp(sub, "list")) {
			o.ref = argv[i];
		} else {
			return gs_bad("vm %s: unknown option '%s'", sub, argv[i]);
		}
	}
	if ((!strcmp(sub, "list") || !strcmp(sub, "check") || !strcmp(sub, "guest-tools")) && (o.card || o.vf))
		return gs_bad("vm %s takes %s", sub, !strcmp(sub, "list") ? "no option" : !strcmp(sub, "check") ? "only a VM" : "a VM and --detach");
	/* Before the config is read: a missing VM is a usage error, not a selection problem. */
	if (strcmp(sub, "list") && !o.ref && !(o.print && !strcmp(sub, "attach")))
		return gs_bad("vm %s needs a VM (see geforce-sriov vm list)%s", sub, strcmp(sub, "attach") ? "" : ", or --print for the lines");
	if (strcmp(sub, "list") && strcmp(sub, "check") && !o.print && (r = need_root(argc, argv)))
		return r;
	return gs_cmd_vm(sub, &o);
}

/* install: live installs need root; --dry-run and a staged install (--destdir or DESTDIR) do not. */
static int install_main(int argc, char **argv)
{
	struct gs_install_opts o;
	int r;

	if ((r = gs_install_opts_parse(argc, argv, 2, GS_OPTS_INSTALL, &o, NULL)))
		return r;
	if (!o.dry_run && !o.destdir && (r = need_root(argc, argv)))
		return r;
	return gs_cmd_install(&o);
}

static int setup_main(int argc, char **argv)
{
	struct gs_install_opts o;
	enum gs_prompt prompt;
	const char *env = getenv("DESTDIR");
	int r;

	if ((r = gs_install_opts_parse(argc, argv, 2, GS_OPTS_SETUP, &o, &prompt)))
		return r;
	if (env && env[0]) {
		fprintf(stderr, "geforce-sriov: refused, nothing changed: setup sets up this host. To stage the files for a package,\n"
				"run: make install DESTDIR=DIR\n");
		return GS_EXIT_REFUSED;
	}
	if ((r = need_root(argc, argv)))
		return r;
	return gs_cmd_setup(&o, prompt);
}

static int rebuild_main(int argc, char **argv)
{
	const char *release = NULL;

	for (int i = 2; i < argc; i++) {
		const char *v = gs_opt_value(argc, argv, &i, "--kernel");

		if (!v)
			return gs_unknown_opt(argv[i], "rebuild");
		if (release)
			return gs_bad("--kernel given twice");
		if (!v[0] || strchr(v, '/') || !strcmp(v, ".") || !strcmp(v, ".."))
			return gs_bad("--kernel '%s': give a kernel release as /lib/modules names it", v);
		release = v;
	}
	return need_root(argc, argv) ? GS_EXIT_REFUSED : gs_cmd_rebuild(release);
}

static int uninstall_main(int argc, char **argv)
{
	int unload = 0, stop_dm = 0;

	for (int i = 2; i < argc; i++) {
		if (!strcmp(argv[i], "--unload"))
			unload = 1;
		else if (!strcmp(argv[i], "--stop-display-manager"))
			stop_dm = 1;
		else
			return gs_unknown_opt(argv[i], "uninstall");
	}
	return need_root(argc, argv) ? GS_EXIT_REFUSED : gs_cmd_uninstall(unload, stop_dm);
}

int main(int argc, char **argv)
{
	const struct page *page;
	const char *cmd;
	int r;

	/*
	 * The CLI waits for its own children. A caller that ignores SIGCHLD passes that on through exec,
	 * and the kernel would then reap each child before the CLI could read its exit status.
	 */
	signal(SIGCHLD, SIG_DFL);

	if (argc < 2) {
		usage(stderr, 0);
		return GS_EXIT_USAGE;
	}
	cmd = argv[1];
	for (int i = 1; i < argc; i++)
		if (!strcmp(argv[i], "--help-all")) {
			usage(stdout, 1);
			return GS_EXIT_OK;
		}
	if (!strcmp(cmd, "--help") || !strcmp(cmd, "-h") || !strcmp(cmd, "help")) {
		if (argc > 2 && (page = page_of(argv[2])))
			return print_page(page);
		usage(stdout, 0);
		return GS_EXIT_OK;
	}
	if (!strcmp(cmd, "--version") || !strcmp(cmd, "version")) {
		printf("geforce-sriov %s\n", GS_VERSION);
		return GS_EXIT_OK;
	}
	if (!(page = page_of(cmd))) {
		if (!strcmp(cmd, "guest-tools") || !strcmp(cmd, "attach") || !strcmp(cmd, "detach"))
			return gs_bad("unknown command '%s'. Did you mean: geforce-sriov vm %s VM?", cmd, cmd);
		return gs_bad("unknown command '%s'", cmd);
	}
	for (int i = 2; i < argc; i++)
		if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h"))
			return print_page(page);

	if (!strcmp(cmd, "devices")) {
		if (argc > 2)
			return gs_unknown_opt(argv[2], cmd);
		return gs_cmd_devices();
	}
	if (!strcmp(cmd, "status")) {
		struct gs_diag_opts o;

		memset(&o, 0, sizeof(o));
		return (r = parse_diag_opts(argc, argv, &o, NULL)) ? r : gs_cmd_status(&o);
	}
	if (!strcmp(cmd, "report")) {
		struct gs_report_opts o;

		memset(&o, 0, sizeof(o));
		return (r = parse_diag_opts(argc, argv, NULL, &o)) ? r : gs_cmd_report(&o);
	}
	if (!strcmp(cmd, "check")) {
		struct gs_activate_opts o;

		return (r = parse_vgpu_opts(argc, argv, &o, 0)) ? r : gs_cmd_check(&o);
	}
	if (!strcmp(cmd, "vm"))
		return vm_main(argc, argv);
	if (!strcmp(cmd, "livepatch")) {
		struct gs_livepatch_opts o;

		if ((r = parse_livepatch_opts(argc, argv, &o)) || (r = need_root(argc, argv)))
			return r;
		return gs_cmd_livepatch(&o);
	}

	if ((r = reject_diag_opts(argc, argv)))
		return r;
	if (!strcmp(cmd, "install"))
		return install_main(argc, argv);
	if (!strcmp(cmd, "setup"))
		return setup_main(argc, argv);
	if (!strcmp(cmd, "activate")) {
		struct gs_activate_opts o;

		if ((r = parse_vgpu_opts(argc, argv, &o, 1)) || (!o.dry_run && (r = need_root(argc, argv))))
			return r;
		return gs_cmd_activate(&o);
	}
	if (!strcmp(cmd, "retype")) {
		if (argc > 3 || (argc == 3 && argv[2][0] == '-'))
			return gs_bad("retype takes at most one VF address, for example: sudo geforce-sriov retype 0000:01:00.4");
		if ((r = need_root(argc, argv)))
			return r;
		return argc == 3 ? gs_cmd_repair_vf(argv[2]) : gs_cmd_retype();
	}
	if (!strcmp(cmd, "rebuild"))
		return rebuild_main(argc, argv);
	return uninstall_main(argc, argv);
}
