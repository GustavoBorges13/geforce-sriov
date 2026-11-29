// SPDX-License-Identifier: MIT
/*
 * Read-only PCI inspection through a sysfs root: the card and bus facts every command reads,
 * the console scan, the VF BAR sizing and the daemon admission predicate. Nothing here writes
 * to the host; activation performs the writes through struct gs_host.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/file.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gs_internal.h"
#include "gs_typetable.h"
#include "gs_window.h"

static void read_driver(const char *devdir, char *out, size_t len)
{
	char link[GS_PATH_MAX], target[GS_PATH_MAX];
	ssize_t n;
	const char *base;

	out[0] = '\0';
	if (gs_pathf(link, sizeof(link), "%s/driver", devdir))
		return;
	n = readlink(link, target, sizeof(target) - 1);
	if (n <= 0)
		return;
	target[n] = '\0';
	base = strrchr(target, '/');
	gs_copy(out, len, base ? base + 1 : target);
}

static void read_fn(const char *sysroot, const struct gs_addr *a, struct gs_fn *fn)
{
	char dir[GS_PATH_MAX], p[GS_PATH_MAX];

	memset(fn, 0, sizeof(*fn));
	fn->bdf = *a;
	if (gs_pathf(dir, sizeof(dir), "%s/bus/pci/devices/%s", sysroot, a->str))
		return;
	if (!gs_pathf(p, sizeof(p), "%s/vendor", dir))
		gs_read_hex(p, &fn->vendor);
	if (!gs_pathf(p, sizeof(p), "%s/device", dir))
		gs_read_hex(p, &fn->device);
	if (!gs_pathf(p, sizeof(p), "%s/class", dir))
		gs_read_hex(p, &fn->class_code);
	if (!gs_pathf(p, sizeof(p), "%s/physfn", dir))
		fn->is_vf = gs_exists(p);
	read_driver(dir, fn->driver, sizeof(fn->driver));
}

/* DevCap2 ARI Forwarding Supported of a bridge, from its sysfs config file; -1 when unreadable. */
static int bridge_ari_forwarding(const char *bridge_dir)
{
	unsigned char cfg[256];
	char p[GS_PATH_MAX];
	unsigned int pos, guard = 0;
	ssize_t n;
	int fd;

	if (gs_pathf(p, sizeof(p), "%s/config", bridge_dir))
		return -1;
	fd = open(p, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	n = pread(fd, cfg, sizeof(cfg), 0);
	close(fd);
	/* Unprivileged reads of sysfs config stop at 64 bytes. */
	if (n < (ssize_t)sizeof(cfg) || !(cfg[0x06] & 0x10))
		return -1;
	pos = cfg[0x34] & 0xfc;
	while (pos >= 0x40 && pos < 0xfc && guard++ < 48) {
		if (cfg[pos] == 0x10) { /* PCI Express capability */
			unsigned int devcap2;

			if (pos + 0x28 > sizeof(cfg))
				return -1;
			devcap2 = (unsigned int)cfg[pos + 0x24] | (unsigned int)cfg[pos + 0x25] << 8 |
				  (unsigned int)cfg[pos + 0x26] << 16 | (unsigned int)cfg[pos + 0x27] << 24;
			return (devcap2 >> 5) & 1;
		}
		pos = cfg[pos + 1] & 0xfc;
	}
	return -1;
}

/*
 * Is MSI-X (capability 0x11) in the PF's capability list, walked as the kernel's
 * pci_find_capability() does? -1 when <dir>/config cannot tell: unreadable, shorter than 0x40
 * bytes, ending before the walk does (unprivileged reads stop at 64 bytes), or reading all-ones
 * at its start, as a powered-off (D3cold) or lost device does: there is no list to walk then.
 */
static int msix_linked(const char *dir)
{
	unsigned char cfg[256];
	char p[GS_PATH_MAX];
	unsigned int pos, guard = 0;
	ssize_t n;
	int fd;

	if (gs_pathf(p, sizeof(p), "%s/config", dir))
		return -1;
	fd = open(p, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	n = pread(fd, cfg, sizeof(cfg), 0);
	close(fd);
	if (n < 0x40 || (cfg[0] & cfg[1] & cfg[2] & cfg[3]) == 0xff)
		return -1;
	if (!(cfg[0x06] & 0x10))
		return 0;
	pos = cfg[0x34];
	while (guard++ < 48) {
		pos &= 0xfc;
		if (pos < 0x40)
			return 0;
		if ((ssize_t)pos + 1 >= n)
			return -1;
		if (cfg[pos] == 0xff)
			return 0;
		if (cfg[pos] == 0x11)
			return 1;
		pos = cfg[pos + 1];
	}
	return 0;
}

/*
 * The TotalVFs register of the PF's own SR-IOV extended capability (ID 0x10, TotalVFs the 16-bit word at offset 0x0e), walked
 * from 0x100 as pci_find_ext_capability() does. 0 when <dir>/config cannot tell: unreadable, ending before the capability
 * (an unprivileged read stops at 256 bytes), all-ones, or no such capability.
 */
static unsigned int sriov_hw_totalvfs(const char *dir)
{
	unsigned char cfg[4096];
	char p[GS_PATH_MAX];
	unsigned int pos = 0x100, guard = 0;
	ssize_t n;
	int fd;

	if (gs_pathf(p, sizeof(p), "%s/config", dir))
		return 0;
	fd = open(p, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return 0;
	n = pread(fd, cfg, sizeof(cfg), 0);
	close(fd);
	while (n > 0 && guard++ < 96 && pos >= 0x100 && pos + 4 <= (size_t)n) {
		unsigned int hdr = (unsigned int)cfg[pos] | (unsigned int)cfg[pos + 1] << 8 | (unsigned int)cfg[pos + 2] << 16 |
				   (unsigned int)cfg[pos + 3] << 24;

		if (hdr == 0 || hdr == 0xffffffffu)
			return 0;
		if ((hdr & 0xffff) == 0x10)
			return pos + 0x10 <= (size_t)n ? (unsigned int)cfg[pos + 0x0e] | (unsigned int)cfg[pos + 0x0f] << 8 : 0;
		pos = (hdr >> 20) & 0xffc;
	}
	return 0;
}

/* <pf>/resource: is BAR0 (line 0), and is any VF BAR (lines 7-12) assigned? -1 stays when unknown. */
static void read_resources(const char *dir, struct gs_card *card)
{
	char p[GS_PATH_MAX], *data, *line, *save = NULL;
	unsigned int n = 0;
	size_t len;
	int vf = 0;

	if (gs_pathf(p, sizeof(p), "%s/resource", dir) || gs_read_whole(p, &data, &len, 1 << 14))
		return;
	for (line = strtok_r(data, "\n", &save); line && n <= 12; line = strtok_r(NULL, "\n", &save), n++) {
		unsigned long long start, end, flags;

		if (sscanf(line, "%llx %llx %llx", &start, &end, &flags) != 3)
			break;
		if (n == 0)
			card->bar0_assigned = start || end;
		else if (n >= 7)
			vf |= start || end;
		/* The card's own prefetchable BARs (lines 0-5); the upper half of a 64-bit BAR reads as zero. */
		if (n <= 5 && (start || end) && end >= start && (flags & 0x2200ull) == 0x2200ull)
			card->pf_prefetch += end - start + 1;
		if (n == 5)
			card->pf_res_ok = 1;
		if (n == 12)
			card->vf_bars_assigned = vf;
	}
	free(data);
}

int gs_card_inspect(const char *sysroot, const struct gs_addr *pf, struct gs_card *card)
{
	char dir[GS_PATH_MAX], p[GS_PATH_MAX], real[PATH_MAX], parent[PATH_MAX];
	char busname[GS_BUS_STR_SIZE];
	struct gs_fn pffn;
	DIR *d;
	struct dirent *de;
	char *slash;
	unsigned int v;
	char buf[32];

	memset(card, 0, sizeof(*card));
	card->pf = *pf;
	card->boot_vga = -1;
	card->ari_enabled = -1;
	card->bridge_ari_fwd_supported = -1;
	card->bar0_assigned = -1;
	card->vf_bars_assigned = -1;
	card->msix_linked = -1;
	if (gs_pathf(dir, sizeof(dir), "%s/bus/pci/devices/%s", sysroot, pf->str))
		return -ENAMETOOLONG;
	if (!realpath(dir, real))
		return 0;
	card->present = 1;
	read_fn(sysroot, pf, &pffn);
	card->vendor = pffn.vendor;
	card->device = pffn.device;
	card->class_code = pffn.class_code;
	card->is_vf = pffn.is_vf;
	snprintf(card->driver, sizeof(card->driver), "%s", pffn.driver);
	if (!gs_pathf(p, sizeof(p), "%s/subsystem_vendor", dir))
		gs_read_hex(p, &card->subvendor);
	if (!gs_pathf(p, sizeof(p), "%s/subsystem_device", dir))
		gs_read_hex(p, &card->subdevice);
	if (card->vendor == GS_VENDOR_NVIDIA)
		card->entry = gs_device_lookup(card->device);
	if (card->entry && gs_generation_host_totalvfs_patch(card->entry->generation))
		card->hw_totalvfs = sriov_hw_totalvfs(dir);
	if (!gs_pathf(p, sizeof(p), "%s/boot_vga", dir) && !gs_read_uint(p, &v))
		card->boot_vga = v ? 1 : 0;
	if (!gs_pathf(p, sizeof(p), "%s/sriov_totalvfs", dir) && !gs_read_uint(p, &v)) {
		card->has_sriov = 1;
		card->totalvfs = v;
		if (!gs_pathf(p, sizeof(p), "%s/sriov_numvfs", dir) && !gs_read_uint(p, &v))
			card->numvfs = v;
	}
	if (!gs_pathf(p, sizeof(p), "%s/sriov_offset", dir) && !gs_read_uint(p, &v))
		card->sriov_offset = v;
	if (!gs_pathf(p, sizeof(p), "%s/sriov_stride", dir) && !gs_read_uint(p, &v))
		card->sriov_stride = v;
	read_resources(dir, card);
	card->msix_linked = msix_linked(dir);
	if (!gs_pathf(p, sizeof(p), "%s/ari_enabled", dir) && !gs_read_uint(p, &v))
		card->ari_enabled = v ? 1 : 0;
	if (!gs_pathf(p, sizeof(p), "%s/iommu_group", dir)) {
		char target[GS_PATH_MAX];
		ssize_t n = readlink(p, target, sizeof(target) - 1);

		if (n > 0) {
			target[n] = '\0';
			slash = strrchr(target, '/');
			gs_copy(card->iommu_group, sizeof(card->iommu_group), slash ? slash + 1 : target);
		}
	}

	/* Parent of the function's device directory: a bridge function or the host bridge (pciDDDD:BB). */
	snprintf(parent, sizeof(parent), "%s", real);
	slash = strrchr(parent, '/');
	if (!slash)
		return 0;
	*slash = '\0';
	slash = strrchr(parent, '/');
	if (slash && gs_addr_parse(slash + 1, &card->bridge) == 0) {
		card->bridge_is_pci = 1;
		snprintf(card->bridge_dir, sizeof(card->bridge_dir), "%s", parent);
		snprintf(busname, sizeof(busname), "%04x:%02x", pf->domain, pf->bus);
		if (!gs_pathf(card->rescan_path, sizeof(card->rescan_path), "%s/pci_bus/%s/rescan", parent,
			      busname))
			card->rescan_present = gs_exists(card->rescan_path);
		if (!gs_pathf(p, sizeof(p), "%s/power/control", parent) &&
		    gs_read_attr(p, buf, sizeof(buf)) == 0)
			gs_copy(card->bridge_pm, sizeof(card->bridge_pm), buf);
		if (!gs_pathf(p, sizeof(p), "%s/power/runtime_status", parent) &&
		    gs_read_attr(p, buf, sizeof(buf)) == 0)
			gs_copy(card->bridge_rt, sizeof(card->bridge_rt), buf);
		card->bridge_ari_fwd_supported = bridge_ari_forwarding(parent);
	}

	/* Every function on the PF's bus: the card's own (same slot) and anything else. */
	if (gs_pathf(p, sizeof(p), "%s/bus/pci/devices", sysroot))
		return 0;
	d = opendir(p);
	if (!d)
		return 0;
	while ((de = readdir(d))) {
		struct gs_addr a;
		struct gs_fn fn;

		if (gs_addr_parse(de->d_name, &a) || a.domain != pf->domain || a.bus != pf->bus ||
		    strcmp(a.str, pf->str) == 0)
			continue;
		read_fn(sysroot, &a, &fn);
		if (fn.is_vf)
			card->nvfs_on_bus++;
		if (a.slot == pf->slot) {
			if (card->nfns < GS_MAX_BUS_FNS)
				card->fns[card->nfns++] = fn;
		} else if (!fn.is_vf && card->nothers < GS_MAX_BUS_FNS) {
			/* A VF past function 7 of an ARI bus sits in the next slot: it is the card's own, not another device on the bus. */
			card->others[card->nothers++] = fn;
		}
	}
	closedir(d);
	gs_win_card_cap(sysroot, card, 0);
	return 0;
}

/*
 * The host console and desktop, the same on every generation: the firmware framebuffer handoff, KMS and the display modules the
 * build must carry belong to the boot display GPU only, because only that card has a firmware console. The default, display=off,
 * gives no card any of them, as on NVIDIA's vGPU host; display=boot-gpu gives them to the boot display GPU. A selected card that is not
 * the boot display serves VMs only: NVIDIA's display module hangs the host GPU setup when it takes such a card (D179). An unknown
 * boot_vga is not the boot display. Activation, status and the build decision all report from this one rule.
 */
int gs_display_console(const struct gs_config *cfg, const struct gs_card *c)
{
	return cfg->display != GS_DISPLAY_OFF && c->boot_vga == 1;
}

/* A Proxmox VE host: PVE::QemuServer is installed (the test of geforce-sriov-retype.path). root: "" or NULL for the real root. */
int gs_proxmox_host(const char *root)
{
	char p[GS_PATH_MAX];

	return !gs_pathf(p, sizeof(p), "%s/usr/share/perl5/PVE/QemuServer.pm", root ? root : "") && gs_exists(p);
}

/*
 * The warning for a selected boot display GPU with the host display off (D147): what its monitor shows, how to reach the host,
 * and how to turn the display on. Four lines without a trailing newline: status prints the first and the last. prog is the program
 * word of the command in the last line (NULL: geforce-sriov). Writes them to buf and returns 1, or returns 0 when the mode or the
 * card gives no such warning. A warning only: the setup is allowed.
 */
int gs_boot_display_off_text(enum gs_display_mode mode, const struct gs_card *c, int proxmox, const char *prog, char *buf, size_t len)
{
	if (mode != GS_DISPLAY_OFF || !c->present || c->boot_vga != 1)
		return 0;
	snprintf(buf, len,
		 "%s shows the host's screen, and the host display is off for it (NVIDIA's default for a vGPU card).\n"
		 "When geforce-sriov takes this GPU at startup, the monitor goes dark or stays on the startup text. The host keeps running.\n"
		 "%s\n"
		 "To keep the screen on this GPU: sudo %s setup --display=boot-gpu. NVIDIA does not officially support a host display on a vGPU card. "
		 GS_HOST_DISPLAY_MEMORY,
		 c->pf.str,
		 proxmox ? "Reach this host over SSH or the Proxmox VE web interface (https://<this host's address>:8006)." : "Reach this host over SSH.",
		 prog ? prog : "geforce-sriov");
	return 1;
}


/* A Blackwell card's SR-IOV capability is in its standard chain: a card of such a generation that shows none cannot be used. */
static int shows_no_sriov(const struct gs_card *c)
{
	return c->entry && !gs_generation_hidden_caps(c->entry->generation) && (!c->has_sriov || c->totalvfs == 0);
}

/* Checks for `install --device` and setup's listing: the PF may legitimately be bound to nvidia. */
int gs_check_selectable(const struct gs_card *c, char *reason, size_t len)
{
	if (!c->present)
		return snprintf(reason, len, "%s: no such PCI function", c->pf.str), -1;
	if (c->pf.func != 0 || c->is_vf)
		return snprintf(reason, len, "%s: not a physical function .0", c->pf.str), -1;
	if (c->vendor != GS_VENDOR_NVIDIA || !c->entry)
		return snprintf(reason, len, "%s (%04x:%04x) is not in the device table", c->pf.str,
				c->vendor, c->device), -1;
	if (shows_no_sriov(c))
		return snprintf(reason, len, "%s: this card shows no SR-IOV capability. Run `sudo geforce-sriov report` for the full report.",
				c->pf.str), -1;
	if ((c->class_code >> 16) != 0x03)
		return snprintf(reason, len, "%s: not a display controller", c->pf.str), -1;
	if (c->driver[0] && strcmp(c->driver, "nvidia") != 0)
		return snprintf(reason, len, "%s is bound to %s; select it while it is bound to nvidia or to no driver",
				c->pf.str, c->driver), -1;
	if (c->nothers > 0)
		return snprintf(reason, len, "%s: bus shared with %s", c->pf.str, c->others[0].bdf.str), -1;
	if (!c->bridge_is_pci)
		return snprintf(reason, len, "%s: on a root bus without a PCI bridge", c->pf.str), -1;
	return 0;
}

/* ---- boot display consumers (read-only) ----------------------------------- */

static void display_refuse(struct gs_display *d, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* Keep the first reason: it names what to fix first. */
static void display_refuse(struct gs_display *d, const char *fmt, ...)
{
	va_list ap;

	if (d->refuse[0])
		return;
	va_start(ap, fmt);
	vsnprintf(d->refuse, sizeof(d->refuse), fmt, ap);
	va_end(ap);
}

/* name is prefix followed by one or more decimal digits only. */
static int name_with_number(const char *name, const char *prefix)
{
	size_t n = strlen(prefix);
	const char *p = name + n;

	if (strncmp(name, prefix, n) != 0 || !*p)
		return 0;
	for (; *p; p++)
		if (*p < '0' || *p > '9')
			return 0;
	return 1;
}

/* A platform device the kernel's sysfb creates for a firmware framebuffer (drivers/firmware/sysfb.c). */
static int is_sysfb_device(const char *name)
{
	static const char *const kinds[] = { GS_SIMPLEFB_PREFIX, "efi-framebuffer.", "vesa-framebuffer.",
					     "vga-framebuffer.", "ega-framebuffer.", "platform-framebuffer." };

	for (size_t i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++)
		if (name_with_number(name, kinds[i]))
			return 1;
	return 0;
}

static int path_under(const char *path, const char *dir)
{
	size_t n = strlen(dir);

	return strncmp(path, dir, n) == 0 && (path[n] == '/' || path[n] == '\0');
}

static const char *base_of(const char *path)
{
	const char *s = strrchr(path, '/');

	return s ? s + 1 : path;
}

/* The firmware framebuffer platform devices: only one, a simple-framebuffer child of this PF, is accepted. */
static void scan_firmware_fb(const char *sysroot, const char *pfreal, struct gs_display *d)
{
	char dir[GS_PATH_MAX], p[GS_PATH_MAX], real[PATH_MAX], parent[PATH_MAX];
	struct dirent *de;
	DIR *dd;

	if (gs_pathf(dir, sizeof(dir), "%s/bus/platform/devices", sysroot)) {
		display_refuse(d, "sysfs path too long");
		return;
	}
	dd = opendir(dir);
	if (!dd) {
		if (errno != ENOENT)
			display_refuse(d, "%s cannot be read", dir);
		return;
	}
	while ((de = readdir(dd))) {
		if (!is_sysfb_device(de->d_name))
			continue;
		if (gs_pathf(p, sizeof(p), "%s/%s", dir, de->d_name) || !realpath(p, real)) {
			display_refuse(d, "firmware framebuffer %.64s does not resolve to a device; its owner cannot be proven",
				       de->d_name);
			continue;
		}
		gs_copy(parent, sizeof(parent), real);
		*strrchr(parent, '/') = '\0';
		if (strcmp(parent, pfreal) != 0) {
			display_refuse(d, "firmware framebuffer %.64s belongs to %.64s, not to this card; which card it scans out of cannot be proven",
				       de->d_name, base_of(parent));
			continue;
		}
		if (!name_with_number(de->d_name, GS_SIMPLEFB_PREFIX)) {
			display_refuse(d, "firmware framebuffer %.64s is not a simple-framebuffer device; only simple-framebuffer is released",
				       de->d_name);
			continue;
		}
		if (d->fw[0]) {
			display_refuse(d, "more than one firmware framebuffer (%s, %.64s)", d->fw, de->d_name);
			continue;
		}
		gs_copy(d->fw, sizeof(d->fw), de->d_name);
		gs_copy(d->fw_dir, sizeof(d->fw_dir), real);
		{
			char link[GS_PATH_MAX], target[GS_PATH_MAX];
			ssize_t n;

			if (!gs_pathf(link, sizeof(link), "%s/driver", real) &&
			    (n = readlink(link, target, sizeof(target) - 1)) > 0) {
				target[n] = '\0';
				gs_copy(d->fw_driver, sizeof(d->fw_driver), base_of(target));
			}
		}
		/* simpledrm and simplefb both register the platform driver "simple-framebuffer". */
		if (d->fw_driver[0] && strcmp(d->fw_driver, "simple-framebuffer") != 0)
			display_refuse(d, "%s is bound to '%s', not to simple-framebuffer (simpledrm or simplefb)", d->fw,
				       d->fw_driver);
	}
	closedir(dd);
}

/*
 * fb and DRM devices: each must belong to the PF's own firmware framebuffer or to another PCI
 * device. One on the PF itself, on another platform device, or without a resolvable device refuses.
 */
static void scan_class(const char *sysroot, const char *cls, const char *const *prefixes, const char *pfreal,
		       struct gs_display *d)
{
	char dir[GS_PATH_MAX], p[GS_PATH_MAX], real[PATH_MAX];
	struct dirent *de;
	DIR *dd;

	if (gs_pathf(dir, sizeof(dir), "%s/class/%s", sysroot, cls)) {
		display_refuse(d, "sysfs path too long");
		return;
	}
	dd = opendir(dir);
	if (!dd) {
		if (errno != ENOENT)
			display_refuse(d, "%s cannot be read", dir);
		return;
	}
	while ((de = readdir(dd))) {
		struct gs_addr a;
		int match = 0;

		for (size_t i = 0; prefixes[i]; i++)
			match |= name_with_number(de->d_name, prefixes[i]);
		if (!match)
			continue;
		if (gs_pathf(p, sizeof(p), "%s/%s/device", dir, de->d_name) || !realpath(p, real)) {
			display_refuse(d, "%s/%.64s has no resolvable device; which card it uses cannot be told", cls,
				       de->d_name);
			continue;
		}
		if (d->fw_dir[0] && strcmp(real, d->fw_dir) == 0) {
			d->nconsumers++;
			continue;
		}
		if (path_under(real, pfreal)) {
			display_refuse(d, "%s/%.64s is on the card itself (%.64s), not on its firmware framebuffer", cls,
				       de->d_name, base_of(real));
			continue;
		}
		if (gs_addr_parse(base_of(real), &a) != 0)
			display_refuse(d, "%s/%.64s belongs to %.64s, which is not a PCI device; it may scan out of this card",
				       cls, de->d_name, base_of(real));
	}
	closedir(dd);
}

/* The legacy VGA text console (vgacon, "VGA+") uses the boot display's legacy ranges. */
static void scan_vtconsoles(const char *sysroot, struct gs_display *d)
{
	char dir[GS_PATH_MAX], p[GS_PATH_MAX], name[128];
	struct dirent *de;
	unsigned int bind;
	DIR *dd;

	if (gs_pathf(dir, sizeof(dir), "%s/class/vtconsole", sysroot)) {
		display_refuse(d, "sysfs path too long");
		return;
	}
	dd = opendir(dir);
	if (!dd) {
		if (errno != ENOENT)
			display_refuse(d, "%s cannot be read", dir);
		return;
	}
	while ((de = readdir(dd))) {
		if (!name_with_number(de->d_name, "vtcon"))
			continue;
		if (gs_pathf(p, sizeof(p), "%s/%s/name", dir, de->d_name) || gs_read_attr(p, name, sizeof(name)) ||
		    gs_pathf(p, sizeof(p), "%s/%s/bind", dir, de->d_name) || gs_read_uint(p, &bind)) {
			display_refuse(d, "vtconsole %.64s cannot be read", de->d_name);
			continue;
		}
		if (bind && strstr(name, "VGA+"))
			display_refuse(d, "the legacy VGA text console (%s) is bound", name);
	}
	closedir(dd);
}

int gs_display_inspect(const char *sysroot, const char *procroot, const struct gs_card *c, struct gs_display *d)
{
	static const char *const fb_names[] = { "fb", NULL };
	static const char *const drm_names[] = { "card", "renderD", NULL };
	char p[GS_PATH_MAX], pfreal[PATH_MAX], why[256];
	char *text;
	size_t len;

	memset(d, 0, sizeof(*d));
	if (gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s", sysroot, c->pf.str) || !realpath(p, pfreal)) {
		display_refuse(d, "%s does not resolve", c->pf.str);
		return 0;
	}
	scan_firmware_fb(sysroot, pfreal, d);
	scan_class(sysroot, "graphics", fb_names, pfreal, d);
	scan_class(sysroot, "drm", drm_names, pfreal, d);
	scan_vtconsoles(sysroot, d);
	if (gs_display_fw_state(d) == GS_FW_RELEASED && d->nconsumers)
		display_refuse(d, "%s is unbound, but %u fb/DRM device(s) of it remain", d->fw, d->nconsumers);
	if (!procroot)
		return 0;
	d->proc_checked = 1;
	if (gs_pathf(p, sizeof(p), "%s/iomem", procroot) || gs_read_whole(p, &text, &len, 1 << 22)) {
		display_refuse(d, "%s/iomem cannot be read", procroot);
	} else {
		if (gs_iomem_check(text, c->pf.str, gs_display_fw_state(d), why, sizeof(why)))
			display_refuse(d, "%s", why);
		free(text);
	}
	if (gs_pathf(p, sizeof(p), "%s/consoles", procroot) || gs_read_whole(p, &text, &len, 1 << 20)) {
		display_refuse(d, "%s/consoles cannot be read", procroot);
	} else {
		if (gs_consoles_check(text, why, sizeof(why)))
			display_refuse(d, "%s", why);
		free(text);
	}
	return 0;
}

int gs_iomem_check(const char *iomem, const char *pf, enum gs_fw_state fw, char *why, size_t len)
{
	const char *line = iomem;
	long bar = -1, bootfb = -1; /* indentation of the PF BAR and of BOOTFB being walked */
	unsigned int nboot = 0, lineno = 0;

	if (!iomem || !*iomem)
		return snprintf(why, len, "/proc/iomem is empty"), -1;
	while (*line) {
		const char *nl = strchr(line, '\n'), *sep, *name;
		size_t n = nl ? (size_t)(nl - line) : strlen(line), namelen;
		long ind = 0;

		lineno++;
		while ((size_t)ind < n && line[ind] == ' ')
			ind++;
		sep = memmem(line, n, " : ", 3);
		if (!sep)
			return snprintf(why, len, "/proc/iomem line %u cannot be parsed", lineno), -1;
		name = sep + 3;
		namelen = n - (size_t)(name - line);
		if (bootfb >= 0 && ind > bootfb) {
			if (fw != GS_FW_BOUND)
				return snprintf(why, len, "'%.*s' still holds memory inside BOOTFB of %s", (int)namelen,
						name, pf), -1;
		} else if (bar >= 0 && ind > bar) {
			bootfb = -1;
			if (namelen == 6 && memcmp(name, "BOOTFB", 6) == 0 && fw != GS_FW_NONE && !nboot) {
				nboot++;
				bootfb = ind;
			} else {
				return snprintf(why, len, "'%.*s' uses memory inside a BAR of %s", (int)namelen, name,
						pf), -1;
			}
		} else {
			bar = bootfb = -1;
			if (namelen == strlen(pf) && memcmp(name, pf, namelen) == 0) {
				/*
				 * r_show() indents at most 2 * MAX_IORES_LEVEL spaces (5 levels in older
				 * kernels): from there on children print level with their parent.
				 */
				if (ind >= 10)
					return snprintf(why, len, "a BAR of %s is nested too deep for /proc/iomem to show what uses it",
							pf), -1;
				bar = ind;
			}
		}
		if (!nl)
			break;
		line = nl + 1;
	}
	return 0;
}

int gs_consoles_check(const char *consoles, char *why, size_t len)
{
	const char *line = consoles;

	while (line && *line) {
		if (strncmp(line, "efifb", 5) == 0)
			return snprintf(why, len, "an early EFI framebuffer console (efifb, earlycon) is registered"), -1;
		line = strchr(line, '\n');
		if (line)
			line++;
	}
	return 0;
}

int gs_check_presented(const struct gs_card *c, unsigned int vfs, char *why, size_t len)
{
	if (!c->has_sriov)
		return snprintf(why, len, "%s presents no SR-IOV (sriov_totalvfs absent)", c->pf.str), -1;
	if (c->totalvfs < 1 || c->totalvfs > vfs)
		return snprintf(why, len, "%s presents sriov_totalvfs=%u, outside 1..%u (the configured vfs); a changed vfs takes effect at the next boot",
				c->pf.str, c->totalvfs, vfs), -1;
	return 0;
}

/* ---- VF BAR sizing and the bridge growth assessment (read-only) ----------- */

/* The name of the driver bdf is bound to; "" when unbound. */
static void pci_driver(const char *sys, const char *bdf, char *out, size_t len)
{
	char p[GS_PATH_MAX], target[GS_PATH_MAX];
	const char *base;
	ssize_t n;

	out[0] = '\0';
	if (gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/driver", sys, bdf))
		return;
	n = readlink(p, target, sizeof(target) - 1);
	if (n <= 0)
		return;
	target[n] = '\0';
	base = strrchr(target, '/');
	gs_copy(out, len, base ? base + 1 : target);
}

/* virtfn0..numvfs-1 of pf, each confirmed by its own physfn link back to pf. 0, or -1 with why. */
static int pci_vf_list(const char *sys, const struct gs_addr *pf, unsigned int numvfs, struct gs_addr *out,
		       char *why, size_t len)
{
	char p[GS_PATH_MAX], real[PATH_MAX];
	const char *base;

	if (numvfs > GS_VFS_MAX)
		return snprintf(why, len, "%s has %u VFs, more than %u", pf->str, numvfs, GS_VFS_MAX), -1;
	for (unsigned int i = 0; i < numvfs; i++) {
		if (gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/virtfn%u", sys, pf->str, i) || !realpath(p, real))
			return snprintf(why, len, "%s: virtfn%u is missing", pf->str, i), -1;
		base = strrchr(real, '/');
		if (gs_addr_parse(base ? base + 1 : real, &out[i]))
			return snprintf(why, len, "%s: virtfn%u names no PCI address", pf->str, i), -1;
		if (gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s/physfn", sys, out[i].str) || !realpath(p, real) ||
		    !(base = strrchr(real, '/')) || strcmp(base + 1, pf->str) != 0)
			return snprintf(why, len, "%s: the physfn link of its virtfn%u %s does not lead back to it", pf->str, i,
					out[i].str), -1;
	}
	return 0;
}

/* Bridge windows from <dir>/resource lines: 0xstart 0xend 0xflags. -1 when none could be read. */
int gs_bridge_windows(const char *dir, unsigned long long *io, unsigned long long *mem,
		      unsigned long long *pref, int *have_mem, int *have_pref)
{
	char p[GS_PATH_MAX], *data, *line, *save = NULL;
	size_t len;
	int any = 0;

	*io = *mem = *pref = 0;
	*have_mem = *have_pref = 0;
	if (gs_pathf(p, sizeof(p), "%s/resource", dir) || gs_read_whole(p, &data, &len, 65536))
		return -1;
	for (line = strtok_r(data, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		unsigned long long start, end, flags, size;

		if (sscanf(line, "0x%llx 0x%llx 0x%llx", &start, &end, &flags) != 3)
			continue;
		if (end < start || flags == 0)
			continue;
		size = end - start + 1;
		if (flags & 0x100ull) { /* IORESOURCE_IO */
			*io += size;
			any = 1;
		} else if (flags & 0x200ull) { /* IORESOURCE_MEM */
			if (flags & 0x2000ull) { /* IORESOURCE_PREFETCH */
				*pref += size;
				*have_pref = 1;
			} else {
				*mem += size;
				*have_mem = 1;
			}
			any = 1;
		}
	}
	free(data);
	return any ? 0 : -1;
}

/*
 * The spare address space above the bridge: the parent bridge's window minus what its children
 * already decode, which bounds how far a rescan can grow this bridge. -1 when not determinable.
 */
int gs_growth_room(const char *sysroot, const char *bridge_dir, int prefetch, unsigned long long *room)
{
	char p[GS_PATH_MAX], parent[PATH_MAX], real[GS_PATH_MAX], child[GS_PATH_MAX], *slash;
	unsigned long long pio, pmem, ppref, used = 0;
	struct dirent *de;
	int hmem, hpref, found = 0;
	DIR *d;

	if (!realpath(bridge_dir, real) || !(slash = strrchr(real, '/')))
		return -1;
	*slash = '\0';
	gs_copy(parent, sizeof(parent), real);
	if (gs_bridge_windows(parent, &pio, &pmem, &ppref, &hmem, &hpref) || (prefetch ? !hpref : !hmem))
		return -1;
	if (gs_pathf(p, sizeof(p), "%s/bus/pci/devices", sysroot) || !(d = opendir(p)))
		return -1;
	while ((de = readdir(d))) {
		unsigned long long cio, cmem, cpref, *window;
		char cdir[GS_PATH_MAX], creal[PATH_MAX], *cslash;
		int chm, chp;

		if (de->d_name[0] == '.' || gs_pathf(cdir, sizeof(cdir), "%s/bus/pci/devices/%s", sysroot, de->d_name) ||
		    !realpath(cdir, creal) || !(cslash = strrchr(creal, '/')) || gs_pathf(child, sizeof(child), "%s", creal))
			continue;
		*cslash = '\0';
		if (strcmp(creal, parent) != 0)
			continue;
		if (gs_bridge_windows(child, &cio, &cmem, &cpref, &chm, &chp))
			continue;
		window = prefetch ? &cpref : &cmem;
		used += *window;
		found = 1;
	}
	closedir(d);
	if (!found)
		return -1;
	*room = (prefetch ? ppref : pmem) > used ? (prefetch ? ppref : pmem) - used : 0;
	return 0;
}

int gs_resource_fit_assess(const struct gs_host *h, const struct gs_card *card, unsigned int vfs,
			   struct gs_resource_fit *fit)
{
	struct gs_win_read r;
	unsigned int ceiling = card->entry ? gs_generation_vf_ceiling(card->entry->generation) : GS_VFS_MAX;
	int certain;

	memset(fit, 0, sizeof(*fit));
	fit->vfs = vfs;
	fit->state = GS_RESOURCE_FIT_UNKNOWN;
	if (vfs < 1)
		return -1;
	gs_win_read(h->sys, card, 1, &r);
	fit->nonprefetch_need = gs_win_extent(&r.bus, vfs, 0);
	fit->prefetch_need = gs_win_extent(&r.bus, vfs, 1);
	fit->prefetch_own = card->pf_res_ok ? card->pf_prefetch : 0;
	if (!r.have.read_ok) {
		fit->source = "the bridge windows are unreadable";
	} else {
		fit->source = "the bridge's current windows";
		fit->nonprefetch_window = r.have.np;
		fit->prefetch_window = r.have.pref;
	}

	/* Already placed by the firmware or an earlier rescan: nothing has to fit, for as many VFs as the kernel shows. */
	if (card->vf_bars_assigned == 1 && vfs <= card->totalvfs) {
		fit->state = GS_RESOURCE_FIT_OK;
		fit->source = "the VF BARs are assigned on this bus";
		return 0;
	}
	if (r.bus.vf_unknown) {
		/* Owner decision 7: a card whose VF BAR sizes cannot be read proceeds with a warning that says why. */
		fit->sizes_unknown = 1;
		fit->unknown_why = r.why;
		fit->source = r.why ? r.why : "the VF BAR sizes are not known";
		fit->nonprefetch_need = fit->prefetch_need = 0;
		return 0;
	}
	fit->fits = gs_win_max_vfs(&r.bus, &r.have, ceiling, 1, &certain);
	fit->fits_known = 1;
	fit->fits_certain = certain;
	switch (gs_win_verdict(&r.bus, vfs, &r.have, 1)) {
	case GS_WIN_NO_WINDOW:
		break; /* unknown, and the caller refuses a removal it cannot size */
	case GS_WIN_FITS:
		fit->state = GS_RESOURCE_FIT_OK;
		break;
	case GS_WIN_GROWS:
		fit->state = GS_RESOURCE_FIT_OK;
		fit->source = "the bridge grows on rescan; the room above it suffices";
		break;
	case GS_WIN_GROW_UNKNOWN:
		/* A root port sits directly under the host bridge, which exposes no window: the space the kernel can reclaim is not
		 * computable here. The fit stays UNKNOWN (a warning, not a refusal) and activation judges the rescan's result, which
		 * it already does by requiring the VF BARs to be assigned before it enables a VF. */
		fit->state = GS_RESOURCE_FIT_UNKNOWN;
		fit->room_unknown = 1;
		fit->source = "the room above the bridge is not determinable (root port); the rescan decides";
		break;
	case GS_WIN_SHORT:
		fit->state = GS_RESOURCE_FIT_INSUFFICIENT;
		fit->source = "the need exceeds the bridge windows and the room above them";
		break;
	}
	return 0;
}

int gs_window_rescan_grows(const struct gs_card *card, const struct gs_resource_fit *fit)
{
	return card->present && card->entry && fit->state == GS_RESOURCE_FIT_UNKNOWN && fit->room_unknown && card->bridge_is_pci &&
	       card->rescan_present && card->nothers == 0;
}

unsigned int gs_card_slot_mask(const struct gs_card *c)
{
	unsigned int mask = 1u << c->pf.func;

	for (unsigned int i = 0; i < c->nfns; i++)
		if (!c->fns[i].is_vf && c->fns[i].bdf.func < GS_SLOT_FNS)
			mask |= 1u << c->fns[i].bdf.func;
	return mask;
}

unsigned int gs_card_geom_fns(const struct gs_card *c)
{
	/* ARI numbers functions 0-255 on the bus of a PF at function 0 of slot 0; the card shows it by its own ari_enabled or a port that forwards ARI (it came up by itself on the measured host). */
	if (c->entry && gs_generation_ari_decoding(c->entry->generation) && c->pf.slot == 0 && c->pf.func == 0 &&
	    (c->ari_enabled == 1 || c->bridge_ari_fwd_supported == 1))
		return GS_ARI_FNS;
	return GS_SLOT_FNS;
}

unsigned int gs_card_geom_mask(const struct gs_card *c)
{
	unsigned int fns = gs_card_geom_fns(c);

	if (fns == GS_SLOT_FNS)
		return gs_card_slot_mask(c);
	/* Under ARI the function number is slot * 8 + function of the same bus: every function of the bus counts, the PF's own VFs not. */
	{
		unsigned int mask = 1u << (c->pf.slot * 8 + c->pf.func);

		for (unsigned int i = 0; i < c->nfns; i++)
			if (!c->fns[i].is_vf && c->fns[i].bdf.slot * 8 + c->fns[i].bdf.func < fns)
				mask |= 1u << (c->fns[i].bdf.slot * 8 + c->fns[i].bdf.func);
		for (unsigned int i = 0; i < c->nothers; i++)
			if (!c->others[i].is_vf && c->others[i].bdf.slot * 8 + c->others[i].bdf.func < fns)
				mask |= 1u << (c->others[i].bdf.slot * 8 + c->others[i].bdf.func);
		return mask;
	}
}

enum gs_vf_geometry gs_card_vf_geometry(const struct gs_card *c, unsigned int n)
{
	return gs_vf_geometry_check_fns(n, c->sriov_offset, c->sriov_stride, gs_card_geom_mask(c), gs_card_geom_fns(c));
}

/* ---- the root port above a card (read-only) -------------------------------- */

static int rp_prefix(const char *path, const char *dir)
{
	size_t n = strlen(dir);

	return strncmp(path, dir, n) == 0 && path[n] == '/';
}

/* The function of a path component named like a PCI address; -1 when it is not one. */
static int rp_addr(const char *name, struct gs_addr *a)
{
	return gs_addr_parse(name, a) ? -1 : 0;
}

int gs_root_port_guard(const char *sysroot, const struct gs_card *card, struct gs_rp_guard *g)
{
	char p[GS_PATH_MAX], devroot[PATH_MAX], pfreal[PATH_MAX], portreal[PATH_MAX], tail[PATH_MAX];
	char *comp[8], *save = NULL, *tok;
	struct gs_fn port, other, vf, drv;
	unsigned int n = 0;
	int have_other = 0, have_vf = 0, have_drv = 0;
	struct dirent *de;
	DIR *d;

	memset(g, 0, sizeof(*g));
	g->verdict = GS_RP_UNKNOWN;
	memset(&other, 0, sizeof(other));
	memset(&vf, 0, sizeof(vf));
	memset(&drv, 0, sizeof(drv));
	if (!card->present)
		return 0;
	/* The resolved path of the PF below <sysroot>/devices: host bridge, root port, then the card (a longer path has a bridge between). */
	if (gs_pathf(p, sizeof(p), "%s/devices", sysroot) || !realpath(p, devroot) ||
	    gs_pathf(p, sizeof(p), "%s/bus/pci/devices/%s", sysroot, card->pf.str) || !realpath(p, pfreal) || !rp_prefix(pfreal, devroot))
		return 0;
	gs_copy(tail, sizeof(tail), pfreal + strlen(devroot) + 1);
	for (tok = strtok_r(tail, "/", &save); tok && n < 8; tok = strtok_r(NULL, "/", &save))
		comp[n++] = tok;
	if (n < 2 || strncmp(comp[0], "pci", 3) != 0)
		return 0;
	if (n == 2) {
		g->verdict = GS_RP_NO_PORT;
		return 0;
	}
	if (rp_addr(comp[1], &g->port))
		return 0;
	if (n > 3) {
		g->verdict = GS_RP_NESTED;
		return 0;
	}
	if (gs_pathf(portreal, sizeof(portreal), "%s/%s/%s", devroot, comp[0], comp[1]))
		return 0;
	read_fn(sysroot, &g->port, &port);
	if ((port.class_code >> 8) != 0x0604) {
		g->verdict = GS_RP_NOT_BRIDGE;
		g->cause = port;
		return 0;
	}
	if (port.driver[0] && strcmp(port.driver, "pcieport") != 0) {
		g->verdict = GS_RP_PORT_DRIVER;
		g->cause = port;
		return 0;
	}
	if (gs_pathf(p, sizeof(p), "%s/bus/pci/devices", sysroot) || !(d = opendir(p)))
		return 0;
	while ((de = readdir(d))) {
		char dir[GS_PATH_MAX], real[PATH_MAX];
		struct gs_addr a;
		struct gs_fn fn;
		int is_pf;

		if (de->d_name[0] == '.' || rp_addr(de->d_name, &a) || gs_pathf(dir, sizeof(dir), "%s/bus/pci/devices/%s", sysroot, de->d_name) ||
		    !realpath(dir, real) || !rp_prefix(real, portreal))
			continue;
		read_fn(sysroot, &a, &fn);
		is_pf = strcmp(a.str, card->pf.str) == 0;
		if (fn.is_vf) {
			if (!have_vf || strcmp(a.str, vf.bdf.str) < 0)
				vf = fn;
			have_vf = 1;
		} else if (a.domain == card->pf.domain && a.bus == card->pf.bus && a.slot == card->pf.slot) {
			int expected = !fn.driver[0] || strcmp(fn.driver, "nvidia") == 0 || (!is_pf && strcmp(fn.driver, "snd_hda_intel") == 0);

			if (!expected && (!have_drv || strcmp(a.str, drv.bdf.str) < 0)) {
				drv = fn;
				have_drv = 1;
			}
			if (g->nown < sizeof(g->own) / sizeof(g->own[0]))
				g->own[g->nown] = a;
			g->nown++;
		} else if (!have_other || strcmp(a.str, other.bdf.str) < 0) {
			other = fn;
			have_other = 1;
		}
	}
	closedir(d);
	/* Every function of the card is listed in address order, whatever the order of the directory. */
	for (unsigned int i = 0; i < g->nown && i < sizeof(g->own) / sizeof(g->own[0]); i++)
		for (unsigned int j = i + 1; j < g->nown && j < sizeof(g->own) / sizeof(g->own[0]); j++)
			if (strcmp(g->own[j].str, g->own[i].str) < 0) {
				struct gs_addr t = g->own[i];

				g->own[i] = g->own[j];
				g->own[j] = t;
			}
	if (!g->nown)
		return 0; /* the PF itself is not below the port that its path names: the tree cannot be trusted */
	if (have_other) {
		g->verdict = GS_RP_OTHER;
		g->cause = other;
	} else if (have_vf) {
		g->verdict = GS_RP_VFS;
		g->cause = vf;
	} else if (have_drv) {
		g->verdict = GS_RP_DRIVER;
		g->cause = drv;
	} else {
		g->verdict = GS_RP_ALONE;
	}
	return g->verdict == GS_RP_ALONE;
}

size_t gs_root_port_text(const struct gs_rp_guard *g, char *buf, size_t len)
{
	char reason[256] = "", fns[96] = "";
	int n;

	switch (g->verdict) {
	case GS_RP_ALONE:
		for (unsigned int i = 0; i < g->nown && i < sizeof(g->own) / sizeof(g->own[0]); i++) {
			size_t at = strlen(fns);

			snprintf(fns + at, sizeof(fns) - at, "%s%s", i ? ", " : "", g->own[i].str);
		}
		n = snprintf(buf, len,
			     BAR_REMEDY ". geforce-sriov does not remove a root port: only this card's own functions (%s) sit below its root port %s. "
			     "Run `sudo geforce-sriov report` for the full report",
			     fns, g->port.str);
		return n < 0 ? 0 : (size_t)n < len ? (size_t)n : len - 1;
	case GS_RP_UNKNOWN:
		snprintf(reason, sizeof(reason), "the topology above the card cannot be read");
		break;
	case GS_RP_NO_PORT:
		snprintf(reason, sizeof(reason), "the card sits on a root bus without a bridge above it");
		break;
	case GS_RP_NESTED:
		snprintf(reason, sizeof(reason), "a bridge or switch port sits between the card and its root port %s", g->port.str);
		break;
	case GS_RP_NOT_BRIDGE:
		snprintf(reason, sizeof(reason), "the device above the card, %s (%04x:%04x), is not a PCI bridge", g->port.str, g->cause.vendor,
			 g->cause.device);
		break;
	case GS_RP_PORT_DRIVER:
		snprintf(reason, sizeof(reason), "root port %s is bound to %s", g->port.str, g->cause.driver);
		break;
	case GS_RP_VFS:
		snprintf(reason, sizeof(reason), "the card's virtual function %s exists", g->cause.bdf.str);
		break;
	case GS_RP_OTHER:
		snprintf(reason, sizeof(reason), "root port %s also carries %s (%04x:%04x), which a removal would take away", g->port.str,
			 g->cause.bdf.str, g->cause.vendor, g->cause.device);
		break;
	case GS_RP_DRIVER:
		snprintf(reason, sizeof(reason), "%s is bound to %s, not to a driver a removal expects", g->cause.bdf.str, g->cause.driver);
		break;
	}
	n = snprintf(buf, len,
		     BAR_REMEDY ". geforce-sriov does not remove a root port: %s. Run `sudo geforce-sriov report` for the full report",
		     reason);
	return n < 0 ? 0 : (size_t)n < len ? (size_t)n : len - 1;
}

/* ---- the driver of a VF ----------------------------------------------------- */

size_t gs_vf_driver_fix(const char *vf, const char *driver, char *buf, size_t len)
{
	int n;

	buf[0] = '\0';
	/* A VF with no driver is not a VF that another driver took: the VF line says it, and no cause is guessed. */
	if (!driver || !driver[0] || strcmp(driver, "nvidia") == 0)
		return 0;
	n = snprintf(buf, len,
		     "%s is bound to %s, so NVIDIA's driver cannot serve it, and only a power cycle brings it back. "
		     "If a VM's configuration or a tool gave it away, stop the VM, correct that, power the machine off and on, then run `sudo geforce-sriov activate`. "
		     "Give a VM a VF with `sudo geforce-sriov vm attach <vm>`; `geforce-sriov vm attach --print` shows the lines for your VM manager",
		     vf, driver);
	return n < 0 ? 0 : (size_t)n < len ? (size_t)n : len - 1;
}

/* ---- daemon admission (read-only) ---------------------------------------- */

/*
 * 1 while a geforce-sriov process holds the lock in h->run_dir, which activation does for its whole
 * run. The activating record is trusted only then: a record left by a killed run must not make
 * the guard invisible.
 */
static int activation_running(const struct gs_host *h)
{
	char p[GS_PATH_MAX];
	int fd, held;

	if (gs_pathf(p, sizeof(p), "%s/lock", h->run_dir))
		return 0;
	fd = open(p, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return 0;
	held = flock(fd, LOCK_EX | LOCK_NB) < 0 && errno == EWOULDBLOCK;
	close(fd);
	return held;
}

/*
 * The predicate vgpud's ExecStartPre runs through `check --daemon-ready`: every selected PF
 * presents SR-IOV with the configured count, its VF resources are assigned, and its VFs are
 * enabled with valid parent links and bound to nvidia. It deliberately does not look at the
 * vGPU types the daemons publish (they do not exist before vgpud runs) and it ignores the
 * activating marker that activate itself writes.
 */
int gs_daemon_ready(const struct gs_host *h, const struct gs_config *cfg, const struct gs_activate_opts *o)
{
	char p[GS_PATH_MAX], act[GS_PATH_MAX], why[512];
	unsigned int bad = 0;
	int activating;

	(void)o;
	if (gs_pathf(act, sizeof(act), "%s/" GS_ACTIVATING_NAME, h->run_dir))
		act[0] = '\0';
	activating = act[0] && gs_exists(act) && activation_running(h);
	/*
	 * The guard of a running activation is not persistent: activation writes it before its first
	 * change and clears it on success, and `activating` names that run (SPEC: this predicate must
	 * not reject activation's own marker). Without the marker, or with a marker that no running
	 * activation stands behind, a guard means an earlier run did not finish, and vgpud must not
	 * start.
	 */
	if (!activating && (!gs_pathf(p, sizeof(p), "%s/" GS_ATTEMPT_NAME, h->state_dir) && gs_exists(p))) {
		fprintf(stderr, "geforce-sriov: not ready: the activation lock %s is set (an earlier activation did not finish)\n",
			p);
		return GS_EXIT_REFUSED;
	}
	if (gs_selection_verify(h, cfg, NULL))
		return GS_EXIT_REFUSED;
	/* A type table the last activation could not generate: nvidia-vgpud would read NVIDIA's counts instead, which nothing sizes VMs for. */
	if (gs_type_table_refused(h->state_dir, why, sizeof(why))) {
		fprintf(stderr, "geforce-sriov: not ready: the vGPU type table could not be generated: %s\n", why);
		return GS_EXIT_REFUSED;
	}
	for (unsigned int i = 0; i < cfg->nbdfs; i++) {
		struct gs_addr vf[GS_VFS_MAX];
		struct gs_card c;
		char drv[64];

		gs_card_inspect(h->sys, &cfg->bdfs[i], &c);
		if (!c.present) {
			fprintf(stderr, "geforce-sriov: not ready: %s is missing\n", cfg->bdfs[i].str);
			bad++;
			continue;
		}
		why[0] = '\0';
		if (gs_check_presented(&c, gs_config_vfs_for(cfg, c.pf.str), why, sizeof(why))) {
			fprintf(stderr, "geforce-sriov: not ready: %s\n", why);
			bad++;
			continue;
		}
		if (c.numvfs < 1 || c.numvfs != c.totalvfs || c.numvfs > GS_VFS_MAX ||
		    pci_vf_list(h->sys, &c.pf, c.numvfs, vf, why, sizeof(why))) {
			if (!why[0])
				snprintf(why, sizeof(why), "%s has %u of %u VFs enabled", c.pf.str, c.numvfs, c.totalvfs);
			fprintf(stderr, "geforce-sriov: not ready: %s\n", why);
			bad++;
			continue;
		}
		if (c.bar0_assigned != 1 || c.vf_bars_assigned != 1) {
			fprintf(stderr, "geforce-sriov: not ready: %s: BAR0 or a VF BAR is unassigned or unreadable\n", c.pf.str);
			bad++;
			continue;
		}
		for (unsigned int j = 0; j < c.numvfs; j++) {
			pci_driver(h->sys, vf[j].str, drv, sizeof(drv));
			if (strcmp(drv, "nvidia") != 0) {
				fprintf(stderr, "geforce-sriov: not ready: VF %s of %s is bound to %s, not nvidia\n",
					vf[j].str, c.pf.str, drv[0] ? drv : "nothing");
				bad++;
				break;
			}
		}
	}
	return bad ? GS_EXIT_REFUSED : GS_EXIT_OK;
}
