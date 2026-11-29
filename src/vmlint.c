// SPDX-License-Identifier: MIT
/*
 * What the VM commands know about a card and a VM: the cards as they are selected, the text that gives a VM a vGPU, and the host-side
 * lint of one VM (VM-UX-0.5.0.md 4.1, 4.3). One lint over the normalized record serves every manager: a parser that read the plain
 * `hostpci` or `managed='yes'` form as fine would be a bug of that parser, not of the rules here (tests/test_vm.c differential test).
 */
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gs_internal.h"
#include "gs_vm.h"

const char *gs_vm_level_name(enum gs_vm_level l)
{
	return l == GS_VL_OK ? "ok" : l == GS_VL_NOTE ? "NOTE" : l == GS_VL_WARN ? "WARN" : "ERROR";
}

/* ---- the cards ------------------------------------------------------------------------------------------------------------ */

unsigned int gs_vm_cards(const struct gs_host *h, const struct gs_config *cfg, struct gs_vm_card *out, unsigned int max)
{
	struct gs_activate_opts none;
	unsigned int count = 0;
	char why[768];

	memset(&none, 0, sizeof(none));
	/* The selection is read as it stands, with no refusal text: status calls this, and a diagnostic prints no other command's refusal. */
	for (unsigned int i = 0; i < cfg->nbdfs && count < max; i++) {
		struct gs_card c;
		struct gs_vgpu_card k;
		struct gs_vm_card *o = &out[count];

		gs_card_inspect(h->sys, &cfg->bdfs[i], &c);
		if (!c.present || !c.entry)
			continue;
		memset(o, 0, sizeof(*o));
		o->pf = c.pf;
		o->entry = c.entry;
		o->type = gs_card_type(cfg, &c, 0);
		o->keeper = gs_frl_keeper(cfg, c.pf.str);
		o->mixed = gs_card_mixed(cfg, &c, why, sizeof(why)) > 0;
		if (c.numvfs > 0 && !gs_vf_list(h->sys, &c.pf, c.numvfs, o->vf, why, sizeof(why)))
			o->nvf = c.numvfs < GS_VFS_MAX ? c.numvfs : GS_VFS_MAX;
		/* The types and the count activation gives the VFs: one resolver, so attach types a VF exactly as a boot would. */
		memset(&k, 0, sizeof(k));
		k.pf = c.pf;
		if (gs_vgpu_cards_plan(h, cfg, &none, &k, 1, 0, why, sizeof(why))) {
			gs_copy(o->cap_why, sizeof(o->cap_why), why);
		} else {
			o->usable = gs_vgpu_card_usable(&k, o->nvf);
			o->type = k.type;
			o->mixed = k.mixed;
			gs_copy(o->cap_why, sizeof(o->cap_why), k.cap_why);
			gs_copy(o->fit_unread, sizeof(o->fit_unread), k.fit_unread);
		}
		for (unsigned int j = 0; j < o->nvf; j++)
			o->vf_type[j] = o->usable ? k.vf_type[j] : gs_card_type(cfg, &c, j);
		count++;
	}
	return count;
}

/* The vGPU type the driver reports on the VF now; 0 when it reports none or the file cannot be read. */
unsigned int gs_vm_vf_type(const char *sys, const char *vf)
{
	char got[32];

	if (gs_read_dev_attr(sys, vf, "nvidia/current_vgpu_type", got, sizeof(got)))
		return 0;
	return (unsigned int)strtoul(got, NULL, 10);
}

int gs_vm_vf_state(const char *sys, const char *vf, char *why, size_t len)
{
	char drv[64];

	gs_dev_driver(sys, vf, drv, sizeof(drv));
	if (strcmp(drv, "nvidia")) {
		snprintf(why, len, "is bound to %s, not nvidia", drv[0] ? drv : "nothing");
		return 1;
	}
	if (!gs_vm_vf_type(sys, vf)) {
		snprintf(why, len, "has vGPU type 0, so the VM would start without a vGPU");
		return 2;
	}
	return 0;
}

/* ---- the text ------------------------------------------------------------------------------------------------------------- */

/*
 * QEMU refuses a second PCIe slot with the (chassis, slot) pair of one it already has (hw/pci/pcie_port.c pcie_chassis_add_slot, which
 * compares the slot as 8 bits), and Proxmox's own root ports set chassis and leave slot 0 (qemu-server PCI.pm print_pcie_root_port,
 * pve-q35-4.0.cfg). So the root port takes its numbers from the VF's own address: chassis the bus, slot the devfn plus 1 (1 to 255),
 * never 0, and two VFs of one host never share the pair.
 * Its place on the guest's pcie.0 is explicit: a root port without addr= takes the lowest free slot, which QEMU's default VGA (slot 1)
 * or another device of the command may claim later. q35 places its own devices at slots 0 (host bridge), 1 (VGA) and 0x1f (ICH9), and
 * devices without addr= from slot 2 upward. A place taken from the VF's address alone collides for VFs of two GPUs with the same devfn,
 * so the ports of one VM are numbered in order, as libvirt places its own: port n at slot 0x10 + n / 8, function n % 8, and the port at
 * function 0 of a slot sets multifunction=on. Numbered in order, function 0 of every slot used is taken, which the guest's bus scan needs
 * to find the other functions, and any 16 VFs of any GPUs take 0x10 and 0x11 without a collision.
 */
int gs_vm_args_pair(const char *vf, unsigned int port, char *buf, size_t len)
{
	unsigned int d, b, s, f, devfn;
	char tag[24], place[32];
	int n;

	if (!vf || sscanf(vf, "%x:%x:%x.%x", &d, &b, &s, &f) != 4 || d > 0xffff || b > 0xff || s > 0x1f || f > 7 || port >= 15 * 8)
		return -1;
	devfn = s << 3 | f;
	if (devfn == 0xff)
		return -1;
	snprintf(tag, sizeof(tag), "%04x-%02x-%02x-%x", d, b, s, f);
	if (port % 8)
		snprintf(place, sizeof(place), "addr=0x%02x.0x%x", 0x10 + port / 8, port % 8);
	else
		snprintf(place, sizeof(place), "addr=0x%02x,multifunction=on", 0x10 + port / 8);
	n = snprintf(buf, len,
		     "-device pcie-root-port,id=gs-rp-%s,bus=pcie.0,%s,chassis=%u,slot=%u "
		     "-device vfio-pci,host=%04x:%02x:%02x.%x,id=gs-vf-%s,bus=gs-rp-%s,display=off",
		     tag, place, b, devfn + 1, d, b, s, f, tag, tag);
	return n < 0 || (size_t)n >= len ? -1 : 0;
}

static void sscan_bdf(const char *vf, unsigned int *d, unsigned int *b, unsigned int *s, unsigned int *f)
{
	*d = *b = *s = *f = 0;
	sscanf(vf, "%x:%x:%x.%x", d, b, s, f);
}

/* The type the VF carries: its own one when the card runs mixed sizes, else the card's. */
static unsigned int vf_type_of(const struct gs_vm_card *c, const char *vf)
{
	for (unsigned int j = 0; j < c->nvf; j++)
		if (!strcmp(c->vf[j].str, vf))
			return c->vf_type[j];
	return c->type;
}

size_t gs_vm_attach_text(enum gs_vm_hv hv, const struct gs_vm_card *c, const char *vf, unsigned int port, char *buf, size_t len)
{
	char pair[512];
	const char *addr = vf ? vf : c->nvf ? c->vf[0].str : NULL;
	unsigned int d, b, s, f, type;
	size_t n = 0;

	buf[0] = '\0';
	if (!addr) {
		snprintf(buf, len, "%s has no VFs yet. Run `sudo geforce-sriov activate`, then print the lines again.\n", c->pf.str);
		return strlen(buf);
	}
	if (hv == GS_HV_QEMU && gs_vm_args_pair(addr, port, pair, sizeof(pair))) {
		snprintf(buf, len, "%s is not a VF address these lines can name.\n", addr);
		return strlen(buf);
	}
	type = vf_type_of(c, addr);
	if (hv == GS_HV_PROXMOX) {
		n += (size_t)snprintf(buf + n, len - n, "Proxmox VE, with the VM stopped. Use the q35 machine type (OVMF firmware for a Windows guest).\n"
				      "Turn the VM display off (vga: none) when the VF is the only GPU of the guest.\n"
				      "  `sudo geforce-sriov vm attach VM` adds this PCI device line, Proxmox's own form for an NVIDIA VF, and replaces any\n"
				      "  other attachment of a VF of ours the VM has. By hand (hostpci0, or the next number the VM does not use yet):\n"
				      "    qm set <vmid> --hostpci0 %s,mdev=nvidia-%u,pcie=1\n"
				      "  Always with mdev=: without it Proxmox binds the VF to vfio-pci, and the VF stays unusable until the machine is\n"
				      "  powered off and on.\n"
				      "  A Windows guest (ostype win*) also needs `localtime: 0` (its clock in UTC); the attach sets it, by hand: qm set <vmid> --localtime 0\n",
				      addr, type);
		if (c->keeper)
			n += (size_t)snprintf(buf + n, len - n, "%s has its frame-rate cap off, so geforce-sriov gives VF %s vGPU type %u and turns the cap off before each start "
					      "(`vm attach` does it now; after adding the line by hand, run `sudo geforce-sriov activate`).\n", c->pf.str, addr, type);
		else
			n += (size_t)snprintf(buf + n, len - n, "Proxmox gives VF %s vGPU type %u when the VM starts and takes it back when the VM stops.\n", addr, type);
		return n;
	}
	if (hv == GS_HV_LIBVIRT) {
		sscan_bdf(addr, &d, &b, &s, &f);
		n += (size_t)snprintf(buf + n, len - n, "libvirt 8.2 or later (q35 machine; OVMF firmware for a Windows guest). Unmanaged, so libvirt leaves the VF on nvidia:\n"
				      "  <hostdev mode='subsystem' type='pci' managed='no'>\n"
				      "    <source><address domain='0x%04x' bus='0x%02x' slot='0x%02x' function='0x%x'/></source>\n"
				      "    <alias name='ua-gs-%04x-%02x-%02x-%x'/>\n"
				      "  </hostdev>\n"
				      "A Windows guest also needs its clock in UTC: <clock offset='utc'/> in <domain>.\n"
				      "VF %s gets vGPU type %u when `vm attach` adds it, and again at each boot. After adding these lines by hand, "
				      "run `sudo geforce-sriov activate` to set the type now.\n",
				      d, b, s, f, d, b, s, f, addr, type);
		return n;
	}
	n += (size_t)snprintf(buf + n, len - n, "QEMU, a q35 machine; the VF behind a PCIe root port of its own:\n  %s\n"
			      "This is root port %u of the VM. The root ports of one VM are numbered in order, eight to a slot of pcie.0:\n"
			      "port 0 at addr=0x10,multifunction=on, ports 1 to 7 at addr=0x10.0x1 to 0x10.0x7, port 8 at addr=0x11,multifunction=on, and so on.\n"
			      "Give each further VF of the command the next number, so no two root ports share a place.\n"
			      "The root port's addr= is its place on pcie.0: that slot must be free in your command (no other device with that addr=);\n"
			      "otherwise move the root ports to another free slot from 0x10 to 0x1e.\n"
			      "A Windows guest also needs its clock in UTC: -rtc base=utc\n"
			      "Before QEMU starts, give VF %s its vGPU type: echo %u > /sys/bus/pci/devices/%s/nvidia/current_vgpu_type\n",
			      pair, port, addr, type, addr);
	return n;
}

/* ---- the lint ------------------------------------------------------------------------------------------------------------- */

static void say(struct gs_vm_finding *out, unsigned int *n, unsigned int max, enum gs_vm_level l, const char *fmt, ...)
	__attribute__((format(printf, 5, 6)));

static void say(struct gs_vm_finding *out, unsigned int *n, unsigned int max, enum gs_vm_level l, const char *fmt, ...)
{
	va_list ap;

	if (*n >= max)
		return;
	out[*n].level = l;
	va_start(ap, fmt);
	vsnprintf(out[*n].text, sizeof(out[*n].text), fmt, ap);
	va_end(ap);
	(*n)++;
}

static void label(const struct gs_vm *vm, const struct gs_vm_attach *a, char *buf, size_t len)
{
	if (!strcmp(vm->manager, "proxmox"))
		snprintf(buf, len, "VM %s%s%s", vm->ref, a->slot[0] ? " " : "", a->slot);
	else if (!strcmp(vm->manager, "libvirt"))
		snprintf(buf, len, "libvirt domain %s", vm->ref);
	else
		snprintf(buf, len, "QEMU %s", vm->ref);
}

static int card_of_vf(const struct gs_vm_card *cards, unsigned int nc, const char *vf)
{
	for (unsigned int i = 0; i < nc; i++)
		for (unsigned int j = 0; j < cards[i].nvf; j++)
			if (!strcmp(cards[i].vf[j].str, vf))
				return (int)i;
	return -1;
}

static const struct gs_mapping *map_named(const struct gs_mapping *maps, unsigned int nmaps, const char *name)
{
	for (unsigned int i = 0; i < nmaps; i++)
		if (!strcmp(maps[i].name, name))
			return &maps[i];
	return NULL;
}

/* 1 when the card offers type N, 0 when its creatable list is read and lacks N (list gets the offered ids), -1 when nothing can be told. */
static int type_offered(const char *sys, const struct gs_vm_card *c, unsigned int type, char *list, size_t len)
{
	list[0] = '\0';
	for (unsigned int j = 0; j < c->nvf; j++) {
		char path[GS_PATH_MAX], cur[16], *text, *line, *save = NULL;
		size_t tl;
		int found = 0, any = 0;

		if (gs_read_dev_attr(sys, c->vf[j].str, "nvidia/current_vgpu_type", cur, sizeof(cur)) || atoi(cur) != 0)
			continue;
		if (gs_pathf(path, sizeof(path), "%s/bus/pci/devices/%s/nvidia/creatable_vgpu_types", sys, c->vf[j].str) ||
		    gs_read_whole(path, &text, &tl, 1 << 16))
			continue;
		for (line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
			unsigned int id = (unsigned int)strtoul(line, NULL, 10);

			if (!id)
				continue;
			any = 1;
			found |= id == type;
			snprintf(list + strlen(list), len - strlen(list), "%s%u", list[0] ? ", " : "", id);
		}
		free(text);
		if (any)
			return found;
	}
	return -1;
}

static int vf_held_by_other(const struct gs_vm *all, unsigned int nall, const struct gs_vm *self, const char *vf, const struct gs_vm **who)
{
	for (unsigned int i = 0; i < nall; i++) {
		if (!strcmp(all[i].manager, self->manager) && !strcmp(all[i].ref, self->ref))
			continue;
		for (unsigned int j = 0; j < all[i].nat; j++) {
			const struct gs_vm_attach *a = &all[i].at[j];

			if ((a->vf[0] && !strcmp(a->vf, vf)) || (a->held[0] && !strcmp(a->held, vf))) {
				*who = &all[i];
				return 1;
			}
		}
	}
	return 0;
}

/* Another VM names a mapping that lists vf: Proxmox may hand vf to that VM at its start, whoever else holds it. */
static int vf_in_used_mapping(const struct gs_vm *all, unsigned int nall, const struct gs_vm *self, const struct gs_mapping *maps,
			      unsigned int nmaps, const char *vf, const struct gs_vm **who, const char **mapping)
{
	for (unsigned int i = 0; i < nall; i++) {
		if (!strcmp(all[i].manager, self->manager) && !strcmp(all[i].ref, self->ref))
			continue;
		for (unsigned int j = 0; j < all[i].nat; j++) {
			const struct gs_mapping *m = all[i].at[j].mapping[0] ? map_named(maps, nmaps, all[i].at[j].mapping) : NULL;

			for (unsigned int e = 0; m && e < m->nmap; e++)
				if (!strcmp(m->map[e].path, vf)) {
					*who = &all[i];
					*mapping = m->name;
					return 1;
				}
		}
	}
	return 0;
}

/* The VFs of ours that vm gives through args:, as "A, B" in buf; the number of them. */
static unsigned int args_vfs(const struct gs_vm *vm, const struct gs_vm_card *cards, unsigned int ncards, char *buf, size_t len)
{
	unsigned int k = 0;

	buf[0] = '\0';
	for (unsigned int j = 0; j < vm->nat; j++)
		if (vm->at[j].form == GS_VF_ARGS && card_of_vf(cards, ncards, vm->at[j].vf) >= 0 && strlen(buf) + 32 < len)
			snprintf(buf + strlen(buf), len - strlen(buf), "%s%s", k++ ? ", " : "", vm->at[j].vf);
	return k;
}

unsigned int gs_vm_lint(const struct gs_host *h, const struct gs_vm *vm, const struct gs_vm *all, unsigned int nall,
			const struct gs_vm_card *cards, unsigned int ncards, const struct gs_mapping *maps, unsigned int nmaps,
			struct gs_vm_finding *out, unsigned int max)
{
	unsigned int n = 0;
	int args_said = 0;

	for (unsigned int j = 0; j < vm->nat; j++) {
		const struct gs_vm_attach *a = &vm->at[j];
		char who[96];
		int ci = -1;
		const struct gs_mapping *map = NULL;
		const struct gs_vm *other;

		label(vm, a, who, sizeof(who));
		if (a->mapping[0]) {
			if (!(map = map_named(maps, nmaps, a->mapping)))
				continue;
			for (unsigned int i = 0; i < ncards && ci < 0; i++)
				for (unsigned int e = 0; e < map->nmap && ci < 0; e++)
					if (card_of_vf(&cards[i], 1, map->map[e].path) == 0)
						ci = (int)i;
		} else {
			ci = card_of_vf(cards, ncards, a->vf);
		}
		if (ci < 0)
			continue; /* not a device of ours */
		{
			const struct gs_vm_card *c = &cards[ci];
			const char *mapping = NULL;
			unsigned int want = a->type;
			int offered;
			char list[256], vfwhy[96];

			if (!strcmp(vm->manager, "proxmox") && a->pcie && !vm->q35)
				say(out, &n, max, GS_VL_ERROR, "%s has pcie=1 and the VM is not a q35 machine; Proxmox refuses to start it. Set the machine type to q35 (qm set %s --machine q35)",
				    who, vm->ref);
			switch (a->form) {
			case GS_VF_PLAIN:
				say(out, &n, max, GS_VL_ERROR,
				    "%s gives VF %s to Proxmox without mdev=. Proxmox binds it to vfio-pci, and the VF stays unusable until the machine is powered off and on. "
				    "Run `sudo geforce-sriov vm attach %s`: it writes the line with mdev=nvidia-%u",
				    who, a->vf, vm->ref, vf_type_of(c, a->vf));
				break;
			case GS_VF_KEEP:
				say(out, &n, max, GS_VL_WARN,
				    "%s uses driver=keep without mdev=. The VF stays on nvidia, but Proxmox writes type 0 to it when the VM stops and nothing sets the type at the next start. "
				    "Run `sudo geforce-sriov vm attach %s`: it writes the line with mdev=nvidia-%u",
				    who, vm->ref, vf_type_of(c, a->vf));
				break;
			case GS_VF_MAPPING:
				if (!want)
					say(out, &n, max, GS_VL_ERROR,
					    "%s gives the resource mapping %s without mdev=. Proxmox binds the VF it picks to vfio-pci, and that VF stays unusable until the machine "
					    "is powered off and on. Run `sudo geforce-sriov vm attach %s`: it replaces the mapping with a VF of %s and mdev=nvidia-%u",
					    who, a->mapping, vm->ref, c->pf.str, c->type);
				break;
			case GS_VF_MDEV:
				/* Proxmox's own form: it sets the type at the start, so type 0 now is normal; the VF must stay on nvidia. */
				if (gs_vm_vf_state(h->sys, a->vf, vfwhy, sizeof(vfwhy)) == 1)
					say(out, &n, max, GS_VL_ERROR, "%s names VF %s, which %s, so Proxmox cannot set its vGPU type. Run `sudo geforce-sriov activate`, then `sudo geforce-sriov check`",
					    who, a->vf, vfwhy);
				if (vf_in_used_mapping(all, nall, vm, maps, nmaps, a->vf, &other, &mapping))
					say(out, &n, max, GS_VL_WARN,
					    "%s gives VF %s, and VM %s names the resource mapping %s, which lists it. Proxmox may give that VF to VM %s at its start, and then this VM "
					    "cannot start while VM %s runs. Run `sudo geforce-sriov vm detach %s`, then `sudo geforce-sriov vm attach %s`: VM %s then gets a VF of its own",
					    who, a->vf, other->ref, mapping, other->ref, other->ref, other->ref, other->ref, other->ref);
				break;
			case GS_VF_ARGS: {
				char vfs[256];

				/* One finding for the VM, naming every args: device of ours. */
				if (args_said++)
					break;
				args_vfs(vm, cards, ncards, vfs, sizeof(vfs));
				say(out, &n, max, GS_VL_ERROR,
				    "VM %s gives %s through its args: line, and Proxmox sets no vGPU type for it. Remove those devices from the args: line, then run "
				    "`sudo geforce-sriov vm attach %s`: it writes Proxmox's own line (hostpci with mdev=)",
				    vm->ref, vfs, vm->ref);
				break;
			}
			case GS_VF_HOSTDEV_MANAGED:
				say(out, &n, max, GS_VL_ERROR,
				    "%s has <hostdev managed='yes'> for VF %s. libvirt then binds the VF to vfio-pci, and it stays unusable until the machine is powered off and on. "
				    "Use managed='no' (`sudo geforce-sriov vm attach %s` writes it)",
				    who, a->vf, vm->ref);
				break;
			case GS_VF_HOSTDEV_UNMANAGED:
			case GS_VF_QEMU: {
				int state = gs_vm_vf_state(h->sys, a->vf, vfwhy, sizeof(vfwhy));

				if (state)
					say(out, &n, max, state == 1 ? GS_VL_WARN : GS_VL_ERROR,
					    "%s names VF %s, which %s. Run `sudo geforce-sriov activate`, then `sudo geforce-sriov check`", who, a->vf, vfwhy);
				if (a->form == GS_VF_QEMU)
					say(out, &n, max, GS_VL_NOTE, "%s is a process no manager owns; its lines cannot be changed here", who);
				break;
			}
			}
			/* The type the VM asks for against the one the card gives. */
			if (want && (a->form == GS_VF_MDEV || a->form == GS_VF_MAPPING)) {
				offered = type_offered(h->sys, c, want, list, sizeof(list));
				if (offered == 0) {
					say(out, &n, max, GS_VL_ERROR, "%s asks for nvidia-%u, which %s does not offer now (it offers: %s). A GPU runs one vGPU size at a time: use one of those, or stop the other VMs and change the GPU's type with `sudo geforce-sriov setup`",
					    who, want, c->pf.str, list);
				} else if (!c->mixed && want != c->type) {
					say(out, &n, max, GS_VL_WARN,
					    "%s asks for nvidia-%u and the GPU %s carries type %u. A GPU runs one vGPU size at a time, so Proxmox refuses the start while the other VFs carry %u "
					    "(`vgpu type '%u' not available`). To change the type, or to give VMs different sizes, run: sudo geforce-sriov setup (choose \"Change the VFs and vGPU types of one card\")",
					    who, want, c->pf.str, c->type, c->type, want);
				} else if (c->mixed) {
					int in = 0;

					for (unsigned int k = 0; k < c->nvf; k++)
						in |= c->vf_type[k] == want;
					if (!in)
						say(out, &n, max, GS_VL_WARN, "%s asks for nvidia-%u, which no VF of %s has. To change the VF sizes, run: sudo geforce-sriov setup (choose \"Change the VFs and vGPU types of one card\")", who, want, c->pf.str);
				}
			}
			/* The same VF in another VM. */
			if (a->vf[0] && vf_held_by_other(all, nall, vm, a->vf, &other))
				say(out, &n, max, GS_VL_WARN,
				    "%s and %s %s name VF %s. Only one of them can run at a time, and when a Proxmox VM stops on a VF it writes type 0 to it, clearing the "
				    "type of the other VM. Give each VM a VF of its own (`sudo geforce-sriov vm list` shows the free VFs)",
				    who, !strcmp(other->manager, "proxmox") ? "VM" : "domain", other->ref, a->vf);
		}
	}
	return n;
}
