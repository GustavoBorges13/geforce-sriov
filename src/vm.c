// SPDX-License-Identifier: MIT
/*
 * The VM readers (include/gs_vm.h): Proxmox VM configs and resource mappings. Files only, below a root; nothing is run.
 *
 * Known: the file formats are Proxmox's own. A VM is /etc/pve/qemu-server/<vmid>.conf with "key: value" lines before the first
 * "[section]" (PVE::QemuServer); a PCI mapping is a section of /etc/pve/mapping/pci.cfg, "ID" alone on a line, then indented
 * "map node=N,path=P,id=V:D,iommugroup=G,subsystem-id=SV:SD", "mdev 1" and "description T" lines (PVE::Mapping::PCI, guest-common).
 */
#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>

#include "gs_internal.h"
#include "gs_vm.h"

static const char *R(const char *root)
{
	return root ? root : "";
}

int gs_vm_norm_bdf(const char *in, char out[GS_BDF_STR_SIZE])
{
	unsigned int dom = 0, bus, dev, fn;
	char c;
	int n;

	if (sscanf(in, "%x:%x:%x.%x%c", &dom, &bus, &dev, &fn, &c) == 4 && strlen(in) > 9) {
		/* dddd:bb:dd.f */
		n = snprintf(out, GS_BDF_STR_SIZE, "%04x:%02x:%02x.%x", dom, bus, dev, fn);
	} else if (sscanf(in, "%x:%x.%x%c", &bus, &dev, &fn, &c) == 3) {
		dom = 0;
		n = snprintf(out, GS_BDF_STR_SIZE, "%04x:%02x:%02x.%x", dom, bus, dev, fn);
	} else {
		out[0] = '\0';
		return -1;
	}
	if (n < 0 || n >= (int)GS_BDF_STR_SIZE || dev > 0x1f || fn > 7 || bus > 0xff) {
		out[0] = '\0';
		return -1;
	}
	return 0;
}

/* ---- the mappings ---------------------------------------------------------------------------------------------------- */

static void map_entry(struct gs_map_entry *e, const char *text)
{
	char buf[512], *save = NULL, *tok;

	memset(e, 0, sizeof(*e));
	e->iommugroup = -1;
	gs_copy(buf, sizeof(buf), text);
	for (tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
		char *eq = strchr(tok, '=');

		if (!eq)
			continue;
		*eq++ = '\0';
		if (!strcmp(tok, "node"))
			gs_copy(e->node, sizeof(e->node), eq);
		else if (!strcmp(tok, "path"))
			gs_vm_norm_bdf(eq, e->path);
		else if (!strcmp(tok, "id"))
			gs_copy(e->id, sizeof(e->id), eq);
		else if (!strcmp(tok, "subsystem-id"))
			gs_copy(e->subsystem, sizeof(e->subsystem), eq);
		else if (!strcmp(tok, "iommugroup"))
			e->iommugroup = atoi(eq);
	}
}

void gs_mappings_free(struct gs_mapping *m, unsigned int n)
{
	for (unsigned int i = 0; i < n; i++)
		free(m[i].map);
	free(m);
}

int gs_mappings_read(const char *root, struct gs_mapping **out, unsigned int *n, char *why, size_t len)
{
	char path[GS_PATH_MAX], *data, *line, *save = NULL;
	struct gs_mapping *m = NULL;
	unsigned int count = 0, cap = 0;
	size_t dl;
	int r;

	*out = NULL;
	*n = 0;
	if (!root)
		return 0; /* NULL is no VM manager: a host built without a root never reads the live /etc/pve */
	if (why && len)
		why[0] = '\0';
	gs_pathf(path, sizeof(path), "%s/etc/pve/mapping/pci.cfg", R(root));
	if ((r = gs_read_whole(path, &data, &dl, 1 << 20))) {
		if (r == -ENOENT)
			return 0;
		if (why)
			gs_copy(why, len, path);
		return -1;
	}
	for (line = strtok_r(data, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		char *p = line;

		if (!*p || *p == '#')
			continue;
		if (*p != ' ' && *p != '\t') {
			char *e = p + strlen(p);

			while (e > p && isspace((unsigned char)e[-1]))
				*--e = '\0';
			if (count == cap) {
				struct gs_mapping *g = realloc(m, (cap = cap ? cap * 2 : 8) * sizeof(*m));

				if (!g) {
					gs_mappings_free(m, count);
					free(data);
					return -1;
				}
				m = g;
			}
			memset(&m[count], 0, sizeof(m[count]));
			gs_copy(m[count].name, sizeof(m[count].name), !strncmp(p, "pci:", 4) ? p + 4 + strspn(p + 4, " \t") : p);
			count++;
			continue;
		}
		if (!count)
			continue;
		while (*p == ' ' || *p == '\t')
			p++;
		if (!strncmp(p, "map ", 4)) {
			struct gs_mapping *c = &m[count - 1];
			struct gs_map_entry *g = realloc(c->map, (c->nmap + 1) * sizeof(*g));

			if (!g)
				continue;
			c->map = g;
			map_entry(&c->map[c->nmap++], p + 4);
		} else if (!strncmp(p, "mdev ", 5)) {
			m[count - 1].mdev = atoi(p + 5) != 0 || !strcmp(p + 5, "true");
		} else if (!strncmp(p, "description ", 12)) {
			gs_copy(m[count - 1].description, sizeof(m[count - 1].description), p + 12);
		}
	}
	free(data);
	*out = m;
	*n = count;
	return 0;
}

/* ---- Proxmox VMs ----------------------------------------------------------------------------------------------------- */

static void each_option(const char *list, char sep, void (*fn)(const char *key, const char *val, void *ctx), void *ctx);

struct dev_tok {
	char id[32], host[GS_BDF_STR_SIZE];
};

static void dev_tok_opt(const char *k, const char *v, void *ctx)
{
	struct dev_tok *t = ctx;

	if (!strcmp(k, "id"))
		gs_copy(t->id, sizeof(t->id), v);
	else if (!strcmp(k, "host"))
		gs_vm_norm_bdf(v, t->host);
}

/*
 * Is the VM's QEMU process alive: its pid file names a process whose command line has "-id <vmid>" (Proxmox starts every VM so,
 * and a stale pid file whose number another program reuses is not the VM). The VF each of its mapping slots holds is the
 * "host=" of the "vfio-pci,...,id=hostpciN" argument.
 */
static void proxmox_runtime(const char *root, const char *vmid, struct gs_vm *vm)
{
	char path[GS_PATH_MAX], buf[32], *cmd;
	size_t len, off;
	int pid, id_seen = 0;

	vm->running = 0;
	gs_pathf(path, sizeof(path), "%s/var/run/qemu-server/%s.pid", R(root), vmid);
	if (gs_read_attr(path, buf, sizeof(buf)))
		return;
	pid = atoi(buf);
	if (pid <= 0 || gs_pathf(path, sizeof(path), "%s/proc/%d/cmdline", R(root), pid) || gs_read_whole(path, &cmd, &len, 1 << 20))
		return;
	for (off = 0; off < len; off += strlen(cmd + off) + 1) {
		const char *arg = cmd + off;

		if (id_seen == 1) {
			vm->running |= !strcmp(arg, vmid);
			id_seen = 2;
		}
		if (!strcmp(arg, "-id") && !id_seen)
			id_seen = 1;
	}
	if (vm->running) {
		for (off = 0; off < len; off += strlen(cmd + off) + 1) {
			struct dev_tok t;

			if (strncmp(cmd + off, "vfio-pci,", 9))
				continue;
			memset(&t, 0, sizeof(t));
			each_option(cmd + off + 9, ',', dev_tok_opt, &t);
			for (unsigned int j = 0; j < vm->nat; j++)
				if (vm->at[j].mapping[0] && t.host[0] && !strcmp(vm->at[j].slot, t.id))
					gs_copy(vm->at[j].held, sizeof(vm->at[j].held), t.host);
		}
	}
	free(cmd);
}

/* Each "key=value" or "flag" of a comma list; fn returns nothing. */
static void each_option(const char *list, char sep, void (*fn)(const char *key, const char *val, void *ctx), void *ctx)
{
	char buf[1024], *save = NULL, *tok;
	char s[2] = { sep, '\0' };

	gs_copy(buf, sizeof(buf), list);
	for (tok = strtok_r(buf, s, &save); tok; tok = strtok_r(NULL, s, &save)) {
		char *eq = strchr(tok, '=');

		if (eq)
			*eq++ = '\0';
		fn(tok, eq ? eq : "", ctx);
	}
}

static void hostpci_opt(const char *k, const char *v, void *ctx)
{
	struct gs_vm_attach *a = ctx;

	if (!strcmp(k, "host") && !a->vf[0]) {
		char first[64];

		gs_copy(first, sizeof(first), v);
		first[strcspn(first, ";")] = '\0';
		gs_vm_norm_bdf(first, a->vf);
	} else if (!strcmp(k, "mapping")) {
		gs_copy(a->mapping, sizeof(a->mapping), v);
	} else if (!strcmp(k, "mdev")) {
		if (!strncmp(v, "nvidia-", 7))
			a->type = (unsigned int)atoi(v + 7);
		else
			a->type = 0;
		a->form = GS_VF_MDEV; /* decided below */
	} else if (!strcmp(k, "pcie")) {
		a->pcie = atoi(v) != 0;
	} else if (!strcmp(k, "driver")) {
		a->driver_keep = !strcmp(v, "keep");
	} else if (!k[strspn(k, "0123456789abcdefABCDEF:.;")] && !a->vf[0] && !a->mapping[0]) {
		/* the first bare token is the address */
		char first[64];

		gs_copy(first, sizeof(first), k);
		first[strcspn(first, ";")] = '\0';
		gs_vm_norm_bdf(first, a->vf);
	}
}

/* "0000:03:00.4,pcie=1,mdev=nvidia-1519" or "mapping=NAME,mdev=nvidia-1519,pcie=1": the attachment it makes. */
static void parse_hostpci(const char *value, struct gs_vm_attach *a)
{
	int mdev;

	each_option(value, ',', hostpci_opt, a);
	mdev = a->type != 0;
	if (a->mapping[0])
		a->form = GS_VF_MAPPING;
	else if (mdev)
		a->form = GS_VF_MDEV;
	else if (a->driver_keep)
		a->form = GS_VF_KEEP;
	else
		a->form = GS_VF_PLAIN;
}

static void args_opt(const char *k, const char *v, void *ctx)
{
	struct gs_vm_attach *a = ctx;

	if (!strcmp(k, "host"))
		gs_vm_norm_bdf(v, a->vf);
	else if (!strcmp(k, "bus"))
		a->root_port = strcmp(v, "pcie.0") != 0 && strcmp(v, "pci.0") != 0;
}

/* Every "-device vfio-pci,..." of an args line becomes an attachment of its own. */
static void parse_args(const char *args, struct gs_vm *vm)
{
	const char *p = args;

	while ((p = strstr(p, "vfio-pci,")) && vm->nat < GS_VM_AT_MAX) {
		char tok[512];
		size_t n = strcspn(p, " \t");
		struct gs_vm_attach a;

		if (n >= sizeof(tok))
			n = sizeof(tok) - 1;
		memcpy(tok, p, n);
		tok[n] = '\0';
		p += n;
		memset(&a, 0, sizeof(a));
		a.form = GS_VF_ARGS;
		each_option(tok + 9, ',', args_opt, &a);
		if (a.vf[0])
			vm->at[vm->nat++] = a;
	}
}

/* The text of a "key: value" line's value as Proxmox reads it: the blanks after the colon and at the end are not part of it. */
static char *trim_value(char *val)
{
	char *e;

	while (*val == ' ' || *val == '\t')
		val++;
	e = val + strlen(val);
	while (e > val && isspace((unsigned char)e[-1]))
		*--e = '\0';
	return val;
}

static int proxmox_vm(const char *root, const char *file, const char *vmid, struct gs_vm *vm, char *unreadable, size_t ulen)
{
	char *data, *line, *save = NULL;
	size_t dl;
	int own = 1;

	memset(vm, 0, sizeof(*vm));
	gs_copy(vm->manager, sizeof(vm->manager), "proxmox");
	gs_copy(vm->ref, sizeof(vm->ref), vmid);
	if (gs_read_whole(file, &data, &dl, 1 << 20)) {
		if (unreadable && !unreadable[0])
			gs_copy(unreadable, ulen, file);
		return -1;
	}
	for (line = strtok_r(data, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		char *colon, *val;

		if (*line == '[') {
			/* Snapshots and pending changes are not the VM's configuration; a pending section is noted, because a writer would race it. */
			own = 0;
			vm->pending |= !strncmp(line, "[PENDING]", 9);
			continue;
		}
		if (!own || *line == '#' || !(colon = strchr(line, ':')))
			continue;
		*colon = '\0';
		val = trim_value(colon + 1);
		if (!strncmp(line, "hostpci", 7) && isdigit((unsigned char)line[7]) && vm->nat < GS_VM_AT_MAX) {
			struct gs_vm_attach *a = &vm->at[vm->nat];
			unsigned long slot = strtoul(line + 7, NULL, 10);

			if (slot < GS_PVE_HOSTPCI_MAX)
				vm->hostpci_used |= 1u << slot;
			memset(a, 0, sizeof(*a));
			gs_copy(a->slot, sizeof(a->slot), line);
			parse_hostpci(val, a);
			if (a->vf[0] || a->mapping[0])
				vm->nat++;
		} else if (!strcmp(line, "args")) {
			parse_args(val, vm);
		} else if (!strcmp(line, "name")) {
			gs_copy(vm->name, sizeof(vm->name), val);
		} else if (!strcmp(line, "machine")) {
			vm->q35 = strstr(val, "q35") != NULL;
		} else if (!strcmp(line, "bios")) {
			vm->ovmf = !strcmp(val, "ovmf");
		} else if (!strcmp(line, "ostype")) {
			vm->win = val[0] == 'w';
		} else if (!strcmp(line, "localtime")) {
			vm->clock_utc = val[0] == '0';
		} else if (!strcmp(line, "agent")) {
			vm->agent = val[0] == '1' || !strncmp(val, "enabled=1", 9);
		} else if (!strcmp(line, "template")) {
			vm->is_template = val[0] == '1';
		}
	}
	free(data);
	proxmox_runtime(root, vmid, vm);
	return 0;
}

int gs_vm_proxmox_read(const char *root, const char *vmid, struct gs_vm *vm)
{
	char file[GS_PATH_MAX];

	if (gs_pathf(file, sizeof(file), "%s/etc/pve/qemu-server/%s.conf", R(root), vmid))
		return -1;
	return proxmox_vm(root, file, vmid, vm, NULL, 0);
}

static int cmp_vm(const void *a, const void *b)
{
	const struct gs_vm *x = a, *y = b;
	int m = strcmp(x->manager, y->manager);
	unsigned long nx = strtoul(x->ref, NULL, 10), ny = strtoul(y->ref, NULL, 10);

	if (m)
		return m;
	if (nx != ny)
		return nx < ny ? -1 : 1;
	return strcmp(x->ref, y->ref);
}

static int proxmox_list(const char *root, struct gs_vm **out, unsigned int *n, unsigned int *cap, char *unreadable, size_t ulen)
{
	char dir[GS_PATH_MAX];
	DIR *d;
	struct dirent *de;

	gs_pathf(dir, sizeof(dir), "%s/etc/pve/qemu-server", R(root));
	d = opendir(dir);
	if (!d) {
		/* On a Proxmox host the folder is always there once pmxcfs runs: without it, the VMs are not known (not "none"). */
		if ((errno != ENOENT || gs_proxmox_host(R(root))) && unreadable && !unreadable[0])
			gs_copy(unreadable, ulen, dir);
		return 0;
	}
	while ((de = readdir(d))) {
		char vmid[32], file[GS_PATH_MAX];
		size_t l = strlen(de->d_name);

		if (l < 6 || strcmp(de->d_name + l - 5, ".conf") || l - 5 >= sizeof(vmid) || strspn(de->d_name, "0123456789") != l - 5)
			continue;
		memcpy(vmid, de->d_name, l - 5);
		vmid[l - 5] = '\0';
		gs_pathf(file, sizeof(file), "%s/%s", dir, de->d_name);
		if (*n == *cap) {
			struct gs_vm *g = realloc(*out, (*cap = *cap ? *cap * 2 : 16) * sizeof(**out));

			if (!g)
				break;
			*out = g;
		}
		if (proxmox_vm(root, file, vmid, &(*out)[*n], unreadable, ulen) == 0)
			(*n)++;
	}
	closedir(d);
	return 0;
}

/* ---- libvirt domains: the XML of /etc/libvirt/qemu, read as text (nothing runs) ----------------------------------------------- */

/* The value of name='...' or name="..." in the tag [s, e); 0 when it is not there. */
static int xml_attr(const char *s, const char *e, const char *name, char *out, size_t len)
{
	size_t n = strlen(name);

	for (const char *p = s; p + n + 2 < e; p++) {
		char q;
		const char *v;

		if (strncmp(p, name, n) || p[n] != '=' || (p > s && !isspace((unsigned char)p[-1])))
			continue;
		q = p[n + 1];
		if (q != '\'' && q != '"')
			continue;
		v = p + n + 2;
		for (size_t i = 0; v + i < e; i++)
			if (v[i] == q) {
				snprintf(out, len, "%.*s", (int)i, v);
				return 1;
			}
	}
	return 0;
}

/* The end of the tag that starts at s: the position of its '>'. */
static const char *tag_end(const char *s)
{
	const char *e = strchr(s, '>');

	return e ? e : s + strlen(s);
}

static unsigned int hexattr(const char *s, const char *e, const char *name)
{
	char v[32];

	return xml_attr(s, e, name, v, sizeof(v)) ? (unsigned int)strtoul(v, NULL, 16) : 0;
}

static const char *const owners[][2] = {
	{ "<nova:instance", "OpenStack Nova" }, { "ovirt-vm:vm", "oVirt" }, { "<kubevirt", "KubeVirt" }, { "opennebula", "OpenNebula" },
};

static int libvirt_vm(const char *root, const char *file, const char *name, struct gs_vm *vm, char *unreadable, size_t ulen)
{
	char *xml, pid[32], path[GS_PATH_MAX];
	size_t len;
	const char *p, *typ;

	memset(vm, 0, sizeof(*vm));
	gs_copy(vm->manager, sizeof(vm->manager), "libvirt");
	gs_copy(vm->ref, sizeof(vm->ref), name);
	gs_copy(vm->name, sizeof(vm->name), name);
	if (gs_read_whole(file, &xml, &len, 4 << 20)) {
		if (unreadable && !unreadable[0])
			gs_copy(unreadable, ulen, file);
		return -1;
	}
	if ((typ = strstr(xml, "<type ")) && strncmp(typ, "<type ", 6) == 0) {
		char machine[96];

		vm->q35 = xml_attr(typ, tag_end(typ), "machine", machine, sizeof(machine)) && strstr(machine, "q35");
	}
	vm->ovmf = strstr(xml, "<loader") != NULL;
	vm->win = strstr(xml, "microsoft.com/win") != NULL;
	vm->clock_utc = strstr(xml, "<clock offset='utc'") != NULL || strstr(xml, "<clock offset=\"utc\"") != NULL;
	vm->agent = strstr(xml, "org.qemu.guest_agent.0") != NULL;
	for (size_t i = 0; i < sizeof(owners) / sizeof(owners[0]); i++)
		if (strstr(xml, owners[i][0]))
			gs_copy(vm->owner, sizeof(vm->owner), owners[i][1]);
	for (p = xml; (p = strstr(p, "<hostdev")) && vm->nat < GS_VM_AT_MAX;) {
		const char *end = strstr(p, "</hostdev>"), *src, *addr, *open_end = tag_end(p);
		struct gs_vm_attach *a = &vm->at[vm->nat];
		char typ_[16], managed[16];

		if (!end)
			break;
		memset(a, 0, sizeof(*a));
		if (xml_attr(p, open_end, "type", typ_, sizeof(typ_)) && !strcmp(typ_, "pci") && (src = strstr(p, "<source")) && src < end &&
		    (addr = strstr(src, "<address")) && addr < end) {
			const char *ae = tag_end(addr);

			snprintf(a->vf, sizeof(a->vf), "%04x:%02x:%02x.%x", hexattr(addr, ae, "domain"), hexattr(addr, ae, "bus"),
				 hexattr(addr, ae, "slot"), hexattr(addr, ae, "function"));
			managed[0] = '\0';
			xml_attr(p, open_end, "managed", managed, sizeof(managed));
			a->form = !strcmp(managed, "yes") ? GS_VF_HOSTDEV_MANAGED : GS_VF_HOSTDEV_UNMANAGED;
			vm->nat++;
		}
		p = end + 1;
	}
	free(xml);
	gs_pathf(path, sizeof(path), "%s/run/libvirt/qemu/%s.pid", R(root), name);
	if (!gs_read_attr(path, pid, sizeof(pid)) && atoi(pid) > 0) {
		char cmdpath[GS_PATH_MAX], *cmd, guest[GS_VM_NAME_MAX + 16];
		size_t cl;

		snprintf(guest, sizeof(guest), "guest=%s", name);
		if (!gs_pathf(cmdpath, sizeof(cmdpath), "%s/proc/%d/cmdline", R(root), atoi(pid)) && !gs_read_whole(cmdpath, &cmd, &cl, 1 << 20)) {
			for (size_t off = 0; off < cl; off += strlen(cmd + off) + 1)
				if (!strncmp(cmd + off, guest, strlen(guest)))
					vm->running = 1;
			free(cmd);
		}
	}
	return 0;
}

static int libvirt_list(const char *root, struct gs_vm **out, unsigned int *n, unsigned int *cap, char *unreadable, size_t ulen)
{
	char dir[GS_PATH_MAX];
	DIR *d;
	struct dirent *de;

	gs_pathf(dir, sizeof(dir), "%s/etc/libvirt/qemu", R(root));
	d = opendir(dir);
	if (!d) {
		if (errno != ENOENT && unreadable && !unreadable[0])
			gs_copy(unreadable, ulen, dir);
		return 0;
	}
	while ((de = readdir(d))) {
		char name[GS_VM_NAME_MAX], file[GS_PATH_MAX];
		size_t l = strlen(de->d_name);

		if (l < 5 || strcmp(de->d_name + l - 4, ".xml") || l - 4 >= sizeof(name))
			continue;
		memcpy(name, de->d_name, l - 4);
		name[l - 4] = '\0';
		gs_pathf(file, sizeof(file), "%s/%s", dir, de->d_name);
		if (*n == *cap) {
			struct gs_vm *g = realloc(*out, (*cap = *cap ? *cap * 2 : 16) * sizeof(**out));

			if (!g)
				break;
			*out = g;
		}
		if (libvirt_vm(root, file, name, &(*out)[*n], unreadable, ulen) == 0)
			(*n)++;
	}
	closedir(d);
	return 0;
}

/* ---- QEMU processes no manager claims: /proc ---------------------------------------------------------------------------------- */

static int qemu_list(const char *root, struct gs_vm **out, unsigned int *n, unsigned int *cap)
{
	char dir[GS_PATH_MAX];
	DIR *d;
	struct dirent *de;

	gs_pathf(dir, sizeof(dir), "%s/proc", R(root));
	d = opendir(dir);
	if (!d)
		return 0;
	while ((de = readdir(d))) {
		char path[GS_PATH_MAX], *cmd;
		size_t len, off;
		int claimed = 0, qemu = 0;
		struct gs_vm v;

		if (strspn(de->d_name, "0123456789") != strlen(de->d_name) || !de->d_name[0])
			continue;
		if (gs_pathf(path, sizeof(path), "%s/%s/cmdline", dir, de->d_name) || gs_read_whole(path, &cmd, &len, 1 << 20))
			continue;
		memset(&v, 0, sizeof(v));
		gs_copy(v.manager, sizeof(v.manager), "qemu");
		snprintf(v.ref, sizeof(v.ref), "pid %.40s", de->d_name);
		snprintf(v.name, sizeof(v.name), "pid %.40s", de->d_name);
		v.running = 1;
		for (off = 0; off < len; off += strlen(cmd + off) + 1) {
			const char *arg = cmd + off;
			const char *base = off == 0 ? strrchr(arg, '/') : NULL;

			base = base ? base + 1 : arg;
			if (off == 0)
				qemu = strstr(base, "qemu-system") || !strcmp(base, "kvm");
			if (!strncmp(arg, "guest=", 6) || !strncmp(arg, "/var/run/qemu-server/", 21) || !strcmp(arg, "-id"))
				claimed = 1;
			if (!strncmp(arg, "vfio-pci,", 9) && v.nat < GS_VM_AT_MAX) {
				struct gs_vm_attach a;

				memset(&a, 0, sizeof(a));
				a.form = GS_VF_QEMU;
				each_option(arg + 9, ',', args_opt, &a);
				if (a.vf[0])
					v.at[v.nat++] = a;
			}
			if (!strcmp(arg, "-agent") || strstr(arg, "org.qemu.guest_agent.0"))
				v.agent = 1;
		}
		free(cmd);
		if (!qemu || claimed || !v.nat)
			continue;
		if (*n == *cap) {
			struct gs_vm *g = realloc(*out, (*cap = *cap ? *cap * 2 : 16) * sizeof(**out));

			if (!g)
				break;
			*out = g;
		}
		(*out)[(*n)++] = v;
	}
	closedir(d);
	return 0;
}

static void vm_list(const char *root, struct gs_vm **out, unsigned int *n, char *unreadable, size_t ulen, int proxmox)
{
	unsigned int cap = 0;

	*out = NULL;
	*n = 0;
	if (!root)
		return;
	if (unreadable && ulen)
		unreadable[0] = '\0';
	if (proxmox)
		proxmox_list(root, out, n, &cap, unreadable, ulen);
	libvirt_list(root, out, n, &cap, unreadable, ulen);
	qemu_list(root, out, n, &cap);
	if (*n)
		qsort(*out, *n, sizeof(**out), cmp_vm);
}

int gs_vm_list(const char *root, struct gs_vm **out, unsigned int *n, char *unreadable, size_t ulen)
{
	vm_list(root, out, n, unreadable, ulen, 1);
	return 0;
}

/*
 * The rows of gs_vf_users; with candidates 1 a running VM's mapping also lists its other VFs as candidates (holds 0). proxmox 0 reads
 * neither the Proxmox VMs nor their mappings.
 */
static int users(const char *root, struct gs_vf_user *out, unsigned int max, char *unreadable, size_t ulen, int candidates, int proxmox)
{
	struct gs_vm *vms;
	struct gs_mapping *maps = NULL;
	unsigned int nvm, nmap = 0, n = 0;
	char why[GS_PATH_MAX];

	/* Empty unless a reader below names what it could not read (a NULL root reads nothing). */
	if (unreadable && ulen)
		unreadable[0] = '\0';
	vm_list(root, &vms, &nvm, unreadable, ulen, proxmox);
	if (proxmox && gs_mappings_read(root, &maps, &nmap, why, sizeof(why)) && unreadable && ulen && !unreadable[0])
		gs_copy(unreadable, ulen, why);
	for (unsigned int i = 0; i < nvm; i++) {
		for (unsigned int j = 0; j < vms[i].nat; j++) {
			const struct gs_vm_attach *a = &vms[i].at[j];
			int held_known = a->held[0] != '\0';

			if (a->mapping[0]) {
				if (held_known && n < max) {
					struct gs_vf_user *u = &out[n++];

					memset(u, 0, sizeof(*u));
					gs_copy(u->vf, sizeof(u->vf), a->held);
					gs_copy(u->vmid, sizeof(u->vmid), vms[i].ref);
					u->running = vms[i].running;
					gs_copy(u->mapping, sizeof(u->mapping), a->mapping);
					u->form = a->form;
					u->type = a->type;
					u->holds = 1;
					gs_copy(u->manager, sizeof(u->manager), vms[i].manager);
				}
				if (held_known && !candidates)
					continue;
				for (unsigned int k = 0; k < nmap; k++) {
					if (strcmp(maps[k].name, a->mapping))
						continue;
					for (unsigned int e = 0; e < maps[k].nmap && n < max; e++) {
						struct gs_vf_user *u;

						if (held_known && !strcmp(maps[k].map[e].path, a->held))
							continue;
						u = &out[n++];
						memset(u, 0, sizeof(*u));
						gs_copy(u->vf, sizeof(u->vf), maps[k].map[e].path);
						gs_copy(u->vmid, sizeof(u->vmid), vms[i].ref);
						u->running = vms[i].running;
						gs_copy(u->mapping, sizeof(u->mapping), a->mapping);
						u->form = a->form;
						u->type = a->type;
						gs_copy(u->manager, sizeof(u->manager), vms[i].manager);
					}
				}
			} else if (n < max) {
				struct gs_vf_user *u = &out[n++];

				memset(u, 0, sizeof(*u));
				gs_copy(u->vf, sizeof(u->vf), a->vf);
				gs_copy(u->vmid, sizeof(u->vmid), vms[i].ref);
				u->running = vms[i].running;
				u->form = a->form;
				u->type = a->type;
				u->holds = 1;
				gs_copy(u->manager, sizeof(u->manager), vms[i].manager);
			}
		}
	}
	gs_mappings_free(maps, nmap);
	free(vms);
	return (int)n;
}

int gs_vf_users(const char *root, struct gs_vf_user *out, unsigned int max, char *unreadable, size_t ulen)
{
	return users(root, out, max, unreadable, ulen, 0, 1);
}

int gs_vf_users_libvirt_qemu(const char *root, struct gs_vf_user *out, unsigned int max, char *unreadable, size_t ulen)
{
	return users(root, out, max, unreadable, ulen, 0, 0);
}

int gs_vf_named(const char *root, const char *vf)
{
	struct gs_vf_user u[256];
	char unreadable[GS_PATH_MAX];
	int n = users(root, u, 256, unreadable, sizeof(unreadable), 1, 1);

	if (unreadable[0])
		return -1;
	for (int i = 0; i < n; i++)
		if (!strcmp(u[i].vf, vf))
			return 1;
	return 0;
}

int gs_vf_type_zero_normal(const char *root, const char *vf, char *why, size_t len)
{
	struct gs_vf_user u[256];
	char unreadable[GS_PATH_MAX];
	int n = users(root, u, 256, unreadable, sizeof(unreadable), 1, 1), best = -1, told = -1;

	if (why && len)
		why[0] = '\0';
	for (int i = 0; i < n; i++) {
		if (strcmp(u[i].vf, vf))
			continue;
		/* A running VM that holds the VF has had its type set at start: type 0 now is a fault (Proxmox clears it only at stop). */
		if (u[i].holds && u[i].running)
			return 0;
		/* A stopped Proxmox VM whose line sets no type: the VM is at fault, not the VF. `vm attach` rewrites a plain or driver=keep
		 * line; an args: line is the user's to remove first (vm check says so). */
		if (u[i].form == GS_VF_PLAIN || u[i].form == GS_VF_KEEP || u[i].form == GS_VF_ARGS) {
			if (told < 0)
				told = i;
			continue;
		}
		/* Activation types the VFs of libvirt and QEMU, and nothing types a mapping without mdev=: type 0 there is a fault. */
		if (u[i].form == GS_VF_HOSTDEV_UNMANAGED || u[i].form == GS_VF_HOSTDEV_MANAGED || u[i].form == GS_VF_QEMU ||
		    (u[i].form == GS_VF_MAPPING && !u[i].type))
			return 0;
		if (best < 0)
			best = i;
	}
	if (told >= 0) {
		if (why && len)
			snprintf(why, len, "VM %s names it %s, which gives it no vGPU type; %srun `sudo geforce-sriov vm attach %s`", u[told].vmid,
				 u[told].form == GS_VF_ARGS ? "through args:" :
				 u[told].form == GS_VF_KEEP ? "with driver=keep and no mdev=" : "in hostpci without mdev=",
				 u[told].form == GS_VF_ARGS ? "remove that device from the VM's args: line, then " : "", u[told].vmid);
		return 2;
	}
	if (best < 0)
		return 0;
	if (why && len)
		snprintf(why, len, "Proxmox sets the type when VM %s starts (%s=nvidia-%u) and clears it when the VM stops", u[best].vmid,
			 u[best].form == GS_VF_MAPPING ? "mapping, mdev" : "mdev", u[best].type);
	return 1;
}
