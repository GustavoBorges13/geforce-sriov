// SPDX-License-Identifier: MIT
/* PCI addresses and /etc/geforce-sriov/config (format shared with hook/gs_hook.c). */
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>

#include "gs_lifecycle.h"

int gs_addr_parse(const char *s, struct gs_addr *out)
{
	struct gs_bdf b;
	size_t n = s ? strlen(s) : 0;

	if (n == 0 || n >= GS_BDF_STR_SIZE || !gs_parse_bdf(s, &b))
		return -1;
	out->domain = b.domain;
	out->bus = b.bus;
	out->slot = b.devfn >> 3;
	out->func = b.devfn & 7;
	memcpy(out->str, s, n + 1);
	return 0;
}

int gs_parse_switch(const char *value, int *out)
{
	if (strcmp(value, "on") == 0)
		*out = GS_SW_ON;
	else if (strcmp(value, "off") == 0)
		*out = GS_SW_OFF;
	else
		return -1;
	return 0;
}

int gs_parse_addr_list(const char *key, const char *value, struct gs_addr *out, unsigned int *n, char *err,
		       size_t errlen)
{
	const char *p = value;
	unsigned int count = 0, i;

	for (;;) {
		const char *comma = strchr(p, ',');
		size_t len = comma ? (size_t)(comma - p) : strlen(p);
		char item[GS_BDF_STR_SIZE + 1];
		struct gs_addr b;

		if (len == 0 || len >= sizeof(item)) {
			snprintf(err, errlen, "%s: empty or malformed entry", key);
			return -1;
		}
		memcpy(item, p, len);
		item[len] = '\0';
		if (gs_addr_parse(item, &b)) {
			snprintf(err, errlen, "%s: '%s' is not a full PCI address dddd:bb:ss.f as in /sys/bus/pci/devices (lowercase hex; a domain over 4 digits has no leading zero; at most %x)",
				 key, item, GS_PCI_DOMAIN_MAX);
			return -1;
		}
		if (b.func != 0) {
			snprintf(err, errlen, "%s: %s is not function 0; select the GPU's physical function", key, item);
			return -1;
		}
		for (i = 0; i < count; i++) {
			if (strcmp(out[i].str, b.str) == 0) {
				snprintf(err, errlen, "%s: %s listed twice", key, item);
				return -1;
			}
		}
		if (count == GS_CFG_MAX_BDFS) {
			snprintf(err, errlen, "%s: more than %u devices", key, GS_CFG_MAX_BDFS);
			return -1;
		}
		out[count++] = b;
		if (!comma)
			break;
		p = comma + 1;
	}
	*n = count;
	return 0;
}

void gs_addr_list_str(const struct gs_addr *list, unsigned int n, char *buf, size_t len)
{
	size_t off = 0;

	if (len)
		buf[0] = '\0';
	for (unsigned int i = 0; i < n && off < len; i++) {
		int k = snprintf(buf + off, len - off, "%s%s", i ? "," : "", list[i].str);

		if (k < 0)
			break;
		off += (size_t)k;
	}
}


void gs_config_defaults(struct gs_config *cfg)
{
	memset(cfg, 0, sizeof(*cfg));
	cfg->ari = GS_SW_ON;
	cfg->msix = GS_SW_ON;
	cfg->display = GS_DISPLAY_OFF; /* NVIDIA's vGPU host is headless: no console or desktop on a vGPU card (D147) */
	snprintf(cfg->sriov_manage, sizeof(cfg->sriov_manage), "%s", GS_SRIOV_MANAGE_DEFAULT);
}

int gs_desktop_check(const struct gs_config *cfg, int flags, char *why, size_t len)
{
	if (cfg->host_desktop != GS_DESKTOP_ON || cfg->display == GS_DISPLAY_BOOT_GPU)
		return 0;
	snprintf(why, len, "%s", flags ? "--host-desktop=on needs --display=boot-gpu: the desktop draws on the host console of the boot GPU. "
				   "Add --display=boot-gpu, or give --host-desktop=off" :
				   "host_desktop=on needs display=boot-gpu: the desktop draws on the host console of the boot GPU. "
				   "Set display=boot-gpu, or host_desktop=off");
	return -1;
}

static const struct gs_card_choice *card_choice(const struct gs_config *cfg, const char *pf)
{
	for (unsigned int i = 0; pf && i < cfg->ncard; i++)
		if (strcmp(cfg->card[i].pf, pf) == 0)
			return &cfg->card[i];
	return NULL;
}

const struct gs_card_choice *gs_config_card(const struct gs_config *cfg, const char *pf)
{
	return card_choice(cfg, pf);
}

unsigned int gs_config_vfs_for(const struct gs_config *cfg, const char *pf)
{
	const struct gs_card_choice *c = card_choice(cfg, pf);

	if (c && c->vfs)
		return c->vfs;
	return cfg->vfs ? cfg->vfs : GS_DEFAULT_VFS;
}

int gs_config_vfs_is_set(const struct gs_config *cfg, const char *pf)
{
	const struct gs_card_choice *c = card_choice(cfg, pf);

	return cfg->vfs != 0 || (c && c->vfs != 0);
}

static int pf_selected(const struct gs_config *cfg, const char *pf)
{
	for (unsigned int i = 0; i < cfg->nbdfs; i++)
		if (strcmp(cfg->bdfs[i].str, pf) == 0)
			return 1;
	return 0;
}

/* Drop the per-card entries that set nothing. */
static void card_compact(struct gs_config *cfg)
{
	unsigned int k = 0;

	for (unsigned int i = 0; i < cfg->ncard; i++)
		if (cfg->card[i].vfs || cfg->card[i].type || cfg->card[i].nvf_types || cfg->card[i].frl.mode || cfg->card[i].sched_set)
			cfg->card[k++] = cfg->card[i];
	cfg->ncard = k;
}

void gs_config_select(struct gs_config *cfg, const struct gs_addr *devices, unsigned int n)
{
	unsigned int k = 0;

	memcpy(cfg->bdfs, devices, n * sizeof(cfg->bdfs[0]));
	cfg->nbdfs = n;
	/* A per-card key names a selected card: the entries of a card that is not selected any more go with it. */
	for (unsigned int i = 0; i < cfg->ncard; i++)
		if (pf_selected(cfg, cfg->card[i].pf))
			cfg->card[k++] = cfg->card[i];
	cfg->ncard = k;
}

int gs_config_set_vfs_all(struct gs_config *cfg, unsigned int vfs)
{
	int changed = cfg->vfs != vfs;

	cfg->vfs = vfs;
	for (unsigned int i = 0; i < cfg->ncard; i++) {
		changed |= cfg->card[i].vfs != 0;
		cfg->card[i].vfs = 0;
	}
	card_compact(cfg);
	return changed;
}

unsigned int gs_config_vgpu_type_for(const struct gs_config *cfg, const char *pf)
{
	const struct gs_card_choice *c = card_choice(cfg, pf);

	return c ? c->type : 0;
}

int gs_parse_vfs(const char *value, unsigned int *out)
{
	unsigned int v = 0;
	size_t i;

	if (!value[0] || value[0] == '0' || strlen(value) > 2)
		return -1;
	for (i = 0; value[i]; i++) {
		if (value[i] < '0' || value[i] > '9')
			return -1;
		v = v * 10 + (unsigned int)(value[i] - '0');
	}
	if (v < 1 || v > GS_VFS_MAX)
		return -1;
	*out = v;
	return 0;
}

unsigned int gs_effective_vfs(const struct gs_device *e, const struct gs_config *cfg, const char *pf, unsigned int raw)
{
	return gs_vf_limit(e, raw, gs_config_vfs_for(cfg, pf));
}

/* The key that sets the count of pf, as the user wrote it: "vfs.<pf>" or "vfs". */
static void vfs_key_name(const struct gs_config *cfg, const char *pf, char *buf, size_t len)
{
	const struct gs_card_choice *c = card_choice(cfg, pf);

	if (c && c->vfs)
		snprintf(buf, len, "vfs.%s", pf);
	else
		snprintf(buf, len, "vfs");
}

int gs_vfs_check(const struct gs_device *e, const struct gs_config *cfg, const char *pf, char *why, size_t len)
{
	unsigned int gen_ceiling = gs_generation_vf_ceiling(e->generation), want, ceiling;
	char key[GS_BDF_STR_SIZE + 8];

	if (!gs_config_vfs_is_set(cfg, pf))
		return 0;
	want = gs_config_vfs_for(cfg, pf);
	/* A row with a table TotalVFs (Ampere, Ada) is judged against it, capped by the generation's ceiling; a row without one
	 * (Blackwell) against the ceiling here, and against the card's own sriov_totalvfs where the card is read. */
	ceiling = e->totalvfs ? gs_vf_ceiling(e, e->totalvfs) : gen_ceiling;
	if (want <= ceiling)
		return 0;
	vfs_key_name(cfg, pf, key, sizeof(key));
	if (ceiling == gen_ceiling && !gs_generation_ari_decoding(e->generation))
		snprintf(why, len, "%s=%u is above the %u VFs an %s card presents: its VFs sit on functions 4 to 7 of the slot, as ARI decoding in the GPU does not work",
			 key, want, ceiling, gs_generation_name(e->generation));
	else if (ceiling == e->totalvfs)
		snprintf(why, len, "%s=%u is above the hardware default of 10de:%04x, %u VFs", key, want, e->device, e->totalvfs);
	else
		snprintf(why, len, "%s=%u is above the %u VFs geforce-sriov presents on 10de:%04x", key, want, ceiling, e->device);
	return -1;
}

void gs_vfs_describe(const struct gs_device *e, const struct gs_config *cfg, const char *pf, char *buf, size_t len)
{
	char how[64];

	if (gs_config_vfs_is_set(cfg, pf)) {
		char key[GS_BDF_STR_SIZE + 8];

		vfs_key_name(cfg, pf, key, sizeof(key));
		snprintf(how, sizeof(how), "%s=%u", key, gs_config_vfs_for(cfg, pf));
	} else {
		snprintf(how, sizeof(how), "default");
	}
	if (!e->totalvfs) {
		snprintf(buf, len, "the card's own TotalVFs, at most %u (%s)", gs_config_vfs_for(cfg, pf), how);
		return;
	}
	snprintf(buf, len, "hardware default %u, geforce-sriov presents %u (%s)", e->totalvfs,
		 gs_effective_vfs(e, cfg, pf, e->totalvfs), how);
}

static int valid_key(const char *k, size_t n)
{
	size_t i;

	if (n == 0)
		return 0;
	for (i = 0; i < n; i++) {
		char c = k[i];

		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == ':'))
			return 0;
	}
	return 1;
}

enum { K_BDFS, K_DISPLAY, K_HOST_CUDA, K_ARI, K_MSIX, K_VFS, K_SRIOV_MANAGE,
       K_D3COLD, K_HOST_DESKTOP, K_SCHEDULER,
       K_GUEST_TOOLS, K_GUEST_TOOLS_STORAGE,
       K_COUNT };
static const char *const keys[K_COUNT] = {
	"bdfs", "display", "host_cuda", "ari", "msix", "vfs",
	"sriov_manage", "d3cold", "host_desktop", "scheduler",
	"guest_tools", "guest_tools_storage",
};

/* A Proxmox storage ID: a letter, then letters, digits, - _ and ., short enough for the config struct. */
static int storage_id_ok(const char *s)
{
	if (!isalpha((unsigned char)s[0]) || strlen(s) >= GS_STORAGE_ID_MAX)
		return 0;
	for (; *s; s++)
		if (!isalnum((unsigned char)*s) && *s != '-' && *s != '_' && *s != '.')
			return 0;
	return 1;
}

/*
 * The per-card keys vfs.<address>, type.<address>, vf_types.<address>, frame_rate_cap.<address> and scheduler.<address>
 * (address as in bdfs, function 0).
 * 0: not such a key; 1: stored; -1: refused with err. Whether the address is selected is judged once the whole file is read
 * (bdfs may come after), from the line recorded in lines[].
 */
static int card_key(struct gs_config *cfg, unsigned int *lines, const char *key, size_t klen, const char *value,
		    unsigned int lineno, char *err, size_t errlen)
{
	const char *dot = memchr(key, '.', klen);
	size_t plen = dot ? (size_t)(dot - key) : 0, alen;
	int is_vfs = plen == 3 && memcmp(key, "vfs", 3) == 0, is_type = plen == 4 && memcmp(key, "type", 4) == 0;
	int is_frl = plen == 14 && memcmp(key, "frame_rate_cap", 14) == 0;
	int is_sched = plen == 9 && memcmp(key, "scheduler", 9) == 0;
	char addr[GS_BDF_STR_SIZE + 1];
	struct gs_card_choice *c = NULL;
	struct gs_addr a;
	unsigned int *field, v;

	if (!is_vfs && !is_type && !is_frl && !is_sched && !(plen == 8 && memcmp(key, "vf_types", 8) == 0))
		return 0;
	alen = klen - plen - 1;
	if (alen == 0 || alen >= sizeof(addr))
		memset(addr, 0, sizeof(addr));
	else {
		memcpy(addr, dot + 1, alen);
		addr[alen] = '\0';
	}
	if (!addr[0] || gs_addr_parse(addr, &a) || a.func != 0) {
		snprintf(err, errlen, "line %u: '%.*s' needs a full PCI address dddd:bb:ss.0 of a selected card after the dot (lowercase hex, function 0, as in bdfs)",
			 lineno, (int)klen, key);
		return -1;
	}
	for (unsigned int i = 0; i < cfg->ncard; i++)
		if (strcmp(cfg->card[i].pf, addr) == 0)
			c = &cfg->card[i];
	if (!c) {
		if (cfg->ncard == GS_CFG_MAX_BDFS) {
			snprintf(err, errlen, "line %u: more than %u cards have their own keys", lineno, GS_CFG_MAX_BDFS);
			return -1;
		}
		c = &cfg->card[cfg->ncard];
		memset(c, 0, sizeof(*c));
		memcpy(c->pf, addr, alen + 1);
		lines[cfg->ncard++] = lineno;
	}
	if (is_sched) {
		/* scheduler.<address>=best-effort|equal-share|fixed-share: the card's own scheduler (src/scheduler.c). */
		if (c->sched_set) {
			snprintf(err, errlen, "line %u: duplicate key '%.*s'", lineno, (int)klen, key);
			return -1;
		}
		if (gs_sched_parse(value, &c->sched.policy)) {
			snprintf(err, errlen, "line %u: %.*s must be best-effort, equal-share or fixed-share", lineno, (int)klen, key);
			return -1;
		}
		c->sched_set = 1;
		return 1;
	}
	if (is_frl) {
		/* frame_rate_cap.<address>=default|off: the frame-rate cap of the card's VFs (src/frl.c). */
		if (c->frl.mode) {
			snprintf(err, errlen, "line %u: duplicate key '%.*s'", lineno, (int)klen, key);
			return -1;
		}
		if (gs_frl_parse(value, &c->frl)) {
			snprintf(err, errlen, "line %u: %.*s must be default or off", lineno, (int)klen, key);
			return -1;
		}
		return 1;
	}
	if (!is_vfs && !is_type) {
		/* vf_types.<address>=T1,T2,...: one type ID per VF, in VF order. Whether the card takes mixed sizes is judged where the card is read. */
		const char *s = value;

		if (c->nvf_types) {
			snprintf(err, errlen, "line %u: duplicate key '%.*s'", lineno, (int)klen, key);
			return -1;
		}
		while (*s) {
			char tok[16];
			size_t n = strcspn(s, ",");

			if (n == 0 || n >= sizeof(tok) || c->nvf_types == GS_VFS_MAX)
				goto bad_list;
			memcpy(tok, s, n);
			tok[n] = '\0';
			if (gs_parse_vgpu_type(tok, &v))
				goto bad_list;
			c->vf_types[c->nvf_types++] = v;
			s += n;
			if (*s == ',' && !s[1])
				goto bad_list;
			if (*s == ',')
				s++;
		}
		return 1;
bad_list:
		c->nvf_types = 0;
		snprintf(err, errlen, "line %u: %.*s must list one vGPU type ID for each VF, separated by commas, at most %u (for example 1519,1519,1521,1521)",
			 lineno, (int)klen, key, GS_VFS_MAX);
		return -1;
	}
	field = is_vfs ? &c->vfs : &c->type;
	if (*field) {
		snprintf(err, errlen, "line %u: duplicate key '%.*s'", lineno, (int)klen, key);
		return -1;
	}
	if (is_vfs ? gs_parse_vfs(value, &v) : gs_parse_vgpu_type(value, &v)) {
		if (is_vfs)
			snprintf(err, errlen, "line %u: %.*s must be a number of VFs from 1 to %u", lineno, (int)klen, key, GS_VFS_MAX);
		else
			snprintf(err, errlen, "line %u: %.*s must be a vGPU type ID from 1 to %u, as nvidia/creatable_vgpu_types lists it",
				 lineno, (int)klen, key, GS_VGPU_TYPE_MAX);
		return -1;
	}
	*field = v;
	return 1;
}

int gs_config_parse(const char *text, size_t len, struct gs_config *cfg, char *err, size_t errlen)
{
	int seen[K_COUNT] = { 0 };
	size_t pos = 0;
	unsigned int lineno = 0, card_lines[GS_CFG_MAX_BDFS] = { 0 };

	gs_config_defaults(cfg);
	if (len > GS_CONFIG_MAX_BYTES) {
		snprintf(err, errlen, "larger than %d bytes", GS_CONFIG_MAX_BYTES);
		return -1;
	}
	if (memchr(text, '\0', len)) {
		snprintf(err, errlen, "contains a NUL byte");
		return -1;
	}
	while (pos < len) {
		const char *line = text + pos;
		const char *nl = memchr(line, '\n', len - pos);
		size_t n = nl ? (size_t)(nl - line) : len - pos;
		const char *eq;
		char value[GS_PATH_MAX];
		size_t klen, vlen, i;
		int k;

		pos += n + (nl ? 1 : 0);
		lineno++;
		if (n == 0 || line[0] == '#')
			continue;
		for (i = 0; i < n; i++) {
			if (line[i] == ' ' || line[i] == '\t' || line[i] == '\r' || line[i] == '\v' ||
			    line[i] == '\f') {
				snprintf(err, errlen, "line %u: whitespace is not allowed", lineno);
				return -1;
			}
		}
		eq = memchr(line, '=', n);
		if (!eq) {
			snprintf(err, errlen, "line %u: expected key=value", lineno);
			return -1;
		}
		klen = (size_t)(eq - line);
		vlen = n - klen - 1;
		if (!valid_key(line, klen)) {
			snprintf(err, errlen, "line %u: key must match [a-z0-9_.:]+", lineno);
			return -1;
		}
		if (vlen == 0 || vlen >= sizeof(value)) {
			snprintf(err, errlen, "line %u: empty or overlong value", lineno);
			return -1;
		}
		memcpy(value, eq + 1, vlen);
		value[vlen] = '\0';
		for (k = 0; k < K_COUNT; k++) {
			if (strlen(keys[k]) == klen && memcmp(keys[k], line, klen) == 0)
				break;
		}
		if (k == K_COUNT) {
			int r = card_key(cfg, card_lines, line, klen, value, lineno, err, errlen);

			if (r < 0)
				return -1;
			if (r > 0)
				continue;
		}
		if (k == K_COUNT) {
			if (memmem(line, klen, "vf", 2))
				snprintf(err, errlen, "line %u: unknown key '%.*s'; the VF count key is vfs (vfs=1..%u, default %u; Ampere and Ada at most %u)",
					 lineno, (int)klen, line, GS_VFS_MAX, GS_DEFAULT_VFS, GS_VFS_CEILING_HIDDEN);
			else
				snprintf(err, errlen, "line %u: unknown key '%.*s'", lineno, (int)klen, line);
			return -1;
		}
		if (seen[k]++) {
			snprintf(err, errlen, "line %u: duplicate key '%s'", lineno, keys[k]);
			return -1;
		}
		switch (k) {
		case K_BDFS: {
			char sub[512];

			if (gs_parse_addr_list(keys[k], value, cfg->bdfs, &cfg->nbdfs, sub, sizeof(sub))) {
				snprintf(err, errlen, "line %u: %s", lineno, sub);
				return -1;
			}
			break;
		}
		case K_DISPLAY:
			if (strcmp(value, "boot-gpu") == 0)
				cfg->display = GS_DISPLAY_BOOT_GPU;
			else if (strcmp(value, "off") == 0)
				cfg->display = GS_DISPLAY_OFF;
			else {
				snprintf(err, errlen, "line %u: display must be boot-gpu or off", lineno);
				return -1;
			}
			break;
		case K_HOST_DESKTOP:
			if (strcmp(value, "on") == 0)
				cfg->host_desktop = GS_DESKTOP_ON;
			else if (strcmp(value, "off") == 0)
				cfg->host_desktop = GS_DESKTOP_OFF;
			else {
				snprintf(err, errlen, "line %u: host_desktop must be on or off", lineno);
				return -1;
			}
			break;
		case K_ARI:
		case K_MSIX:
		case K_HOST_CUDA: {
			int *dst = k == K_ARI ? &cfg->ari : k == K_MSIX ? &cfg->msix : &cfg->host_cuda;

			if (gs_parse_switch(value, dst)) {
				snprintf(err, errlen, "line %u: %s must be on or off", lineno, keys[k]);
				return -1;
			}
			break;
		}
		case K_VFS:
			if (gs_parse_vfs(value, &cfg->vfs)) {
				snprintf(err, errlen, "line %u: vfs must be a number of VFs from 1 to %u", lineno, GS_VFS_MAX);
				return -1;
			}
			break;
		case K_SRIOV_MANAGE:
			if (gs_validate_abs_path(value)) {
				snprintf(err, errlen, "line %u: sriov_manage must be a normalized absolute path",
					 lineno);
				return -1;
			}
			snprintf(cfg->sriov_manage, sizeof(cfg->sriov_manage), "%s", value);
			break;
		case K_D3COLD:
			/* Consent only: off is the one value, and no key means no consent. */
			if (strcmp(value, "off") != 0) {
				snprintf(err, errlen, "line %u: d3cold must be off (leave the key out for no consent)", lineno);
				return -1;
			}
			cfg->d3cold_off = 1;
			break;
		case K_SCHEDULER:
			if (gs_sched_parse(value, &cfg->sched.policy)) {
				snprintf(err, errlen, "line %u: scheduler must be best-effort, equal-share or fixed-share", lineno);
				return -1;
			}
			break;
		case K_GUEST_TOOLS:
			if (strcmp(value, "on") != 0 && strcmp(value, "off") != 0) {
				snprintf(err, errlen, "line %u: guest_tools must be on or off", lineno);
				return -1;
			}
			cfg->guest_tools_off = strcmp(value, "off") == 0;
			break;
		case K_GUEST_TOOLS_STORAGE:
			if (!storage_id_ok(value)) {
				snprintf(err, errlen, "line %u: guest_tools_storage must be a Proxmox storage ID: letters, digits, - _ and . only, starting with a letter, at most %d characters",
					 lineno, GS_STORAGE_ID_MAX - 1);
				return -1;
			}
			/* The default is stored as "not set", so the canonical text shows only what differs. */
			if (strcmp(value, GS_GUEST_TOOLS_STORAGE) != 0)
				snprintf(cfg->guest_tools_storage, sizeof(cfg->guest_tools_storage), "%.63s", value); /* storage_id_ok: shorter than GS_STORAGE_ID_MAX */
			break;
		}
	}
	if (gs_sched_check(cfg, 0, err, errlen) || gs_desktop_check(cfg, 0, err, errlen))
		return -1;
	/* Every per-card key names a selected card: the line of its first key is the one to fix. */
	for (unsigned int i = 0; i < cfg->ncard; i++) {
		if (!pf_selected(cfg, cfg->card[i].pf)) {
			snprintf(err, errlen, "line %u: %s is not in bdfs; vfs.<address> and type.<address> name a selected card",
				 card_lines[i], cfg->card[i].pf);
			return -1;
		}
	}
	cfg->present = 1;
	return 0;
}

int gs_config_load(const char *path, struct gs_config *cfg, char *err, size_t errlen)
{
	char *data;
	size_t len;
	int r = gs_read_whole(path, &data, &len, GS_CONFIG_MAX_BYTES);

	if (r == -ENOENT) {
		gs_config_defaults(cfg);
		return 0;
	}
	if (r) {
		snprintf(err, errlen, "%s: %s", path,
			 r == -EFBIG ? "larger than 65536 bytes" :
			 r == -EINVAL ? "not a regular file" : strerror(-r));
		return -1;
	}
	if (gs_config_parse(data, len, cfg, err, errlen)) {
		char sub[512];

		snprintf(sub, sizeof(sub), "%s", err);
		snprintf(err, errlen, "%s: %s", path, sub);
		free(data);
		return -1;
	}
	free(data);
	return 0;
}

const char *gs_config_path(void)
{
	const char *env = getenv(GS_CONFIG_ENV);

	return env && env[0] ? env : GS_CONFIG_PATH;
}

int gs_config_render(const struct gs_config *cfg, char *buf, size_t len)
{
	size_t off = 0;
	unsigned int i;
	int n;

#define EMIT(...) do { \
		n = snprintf(buf + off, len - off, __VA_ARGS__); \
		if (n < 0 || (size_t)n >= len - off) \
			return -1; \
		off += (size_t)n; \
	} while (0)

	EMIT("# geforce-sriov configuration: key=value, no spaces; see docs.\n");
	EMIT("# bdfs: the GPUs (physical function .0) that the boot units and activate act on.\n");
	if (cfg->nbdfs) {
		EMIT("bdfs=");
		for (i = 0; i < cfg->nbdfs; i++)
			EMIT("%s%s", i ? "," : "", cfg->bdfs[i].str);
		EMIT("\n");
	} else {
		EMIT("# no device selected: the boot units do nothing\n");
	}
	if (cfg->d3cold_off)
		EMIT("# d3cold=off: consent to keep a laptop GPU powered when idle (activate sets its\n"
		     "# d3cold_allowed to 0); setup writes it after you agree.\n"
		     "d3cold=off\n");
	EMIT("ari=%s\n", cfg->ari == GS_SW_OFF ? "off" : "on");
	EMIT("display=%s\n", cfg->display == GS_DISPLAY_OFF ? "off" : "boot-gpu");
	EMIT("host_cuda=%s\n", cfg->host_cuda == GS_SW_ON ? "on" : "off");
	EMIT("host_desktop=%s\n", cfg->host_desktop == GS_DESKTOP_ON ? "on" : "off");
	EMIT("msix=%s\n", cfg->msix == GS_SW_OFF ? "off" : "on");
	if (cfg->vfs)
		EMIT("vfs=%u\n", cfg->vfs);
	for (i = 0; i < cfg->ncard; i++)
		if (cfg->card[i].vfs)
			EMIT("vfs.%s=%u\n", cfg->card[i].pf, cfg->card[i].vfs);
	if (strcmp(cfg->sriov_manage, GS_SRIOV_MANAGE_DEFAULT) != 0)
		EMIT("sriov_manage=%s\n", cfg->sriov_manage);
	EMIT("# type.<address>: the vGPU type ID that vm attach gives a VF of that card, and that check expects on it. Without it the\n"
	     "# card gets the largest Q (CUDA) type that lets all of its VFs run at the same time (setup and status name it).\n");
	for (i = 0; i < cfg->ncard; i++)
		if (cfg->card[i].type)
			EMIT("type.%s=%u\n", cfg->card[i].pf, cfg->card[i].type);
	for (i = 0; i < cfg->ncard; i++) {
		if (!cfg->card[i].nvf_types)
			continue;
		EMIT("vf_types.%s=", cfg->card[i].pf);
		for (unsigned int j = 0; j < cfg->card[i].nvf_types; j++)
			EMIT("%s%u", j ? "," : "", cfg->card[i].vf_types[j]);
		EMIT("\n");
	}
	/* frame_rate_cap.<address> is written only when it is set: NVIDIA's frame-rate limiter (60 FPS) is what an absent key means. */
	for (i = 0; i < cfg->ncard; i++)
		if (cfg->card[i].frl.mode)
			EMIT("frame_rate_cap.%s=%s\n", cfg->card[i].pf, gs_frl_text(&cfg->card[i].frl));
	/* The scheduler's keys are written only when they are set: best effort is what an absent key means. */
	if (cfg->sched.policy != GS_SCHED_BEST_EFFORT)
		EMIT("scheduler=%s\n", gs_sched_text(cfg->sched.policy));
	for (i = 0; i < cfg->ncard; i++)
		if (cfg->card[i].sched_set)
			EMIT("scheduler.%s=%s\n", cfg->card[i].pf, gs_sched_text(cfg->card[i].sched.policy));
	/* The guest tools keys are written only when they differ from the defaults: on, and the storage "local". */
	if (cfg->guest_tools_off)
		EMIT("guest_tools=off\n");
	if (cfg->guest_tools_storage[0])
		EMIT("guest_tools_storage=%s\n", cfg->guest_tools_storage);
#undef EMIT
	return (int)off;
}

/* The blocks of scripts/gs-driver-versions.tbl, as the build writes them (src/gs_versions.inc). */
static const struct gs_confirmed_version confirmed_builtin[] = {
#include "gs_versions.inc"
};
static const struct gs_confirmed_version *confirmed_rows = confirmed_builtin;
static size_t confirmed_count = sizeof(confirmed_builtin) / sizeof(confirmed_builtin[0]);

const struct gs_confirmed_version *gs_confirmed_versions(size_t *count)
{
	*count = confirmed_count;
	return confirmed_rows;
}

void gs_confirmed_versions_set(const struct gs_confirmed_version *rows, size_t count)
{
	confirmed_rows = rows ? rows : confirmed_builtin;
	confirmed_count = rows ? count : sizeof(confirmed_builtin) / sizeof(confirmed_builtin[0]);
}

const char *gs_default_host_version(void)
{
	return confirmed_rows[0].host;
}

unsigned int gs_nvidia_source_candidates(char *list, size_t len)
{
	char prefix[16];
	struct dirent *de;
	unsigned int n = 0;
	size_t used = 0;
	DIR *d = opendir("/usr/src");

	snprintf(prefix, sizeof(prefix), "nvidia-%d.", GS_HOST_MAJOR);
	if (len)
		list[0] = '\0';
	while (d && (de = readdir(d))) {
		char path[GS_PATH_MAX];
		struct stat st;

		if (strncmp(de->d_name, prefix, strlen(prefix)) || gs_pathf(path, sizeof(path), "/usr/src/%s", de->d_name) ||
		    stat(path, &st) || !S_ISDIR(st.st_mode))
			continue;
		if (len && used < len)
			used += (size_t)snprintf(list + used, len - used, "%s%s", n ? " " : "", path);
		n++;
	}
	if (d)
		closedir(d);
	return n;
}

const char *gs_nvidia_source_default(void)
{
	static char path[GS_PATH_MAX];
	char list[GS_PATH_MAX];

	if (gs_nvidia_source_candidates(list, sizeof(list)) == 1) {
		gs_copy(path, sizeof(path), list);
		return path;
	}
	snprintf(path, sizeof(path), "/usr/src/nvidia-%d.*", GS_HOST_MAJOR);
	return path;
}


