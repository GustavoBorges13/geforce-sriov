// SPDX-License-Identifier: MIT
/*
 * The frame-rate cap of a card's VFs (config key frame_rate_cap.<address>, `--frame-rate-cap`).
 *
 * Measured (Blackwell, vGPU type DC-3Q, a Windows guest presenting with vsync off): NVIDIA's frame-rate limiter holds the loop at
 * 60.0 FPS, and frame_rate_limiter=0 written to nvidia/vgpu_params of the VF before the VM starts lifts it (24-27k FPS, BW-TESTS T3).
 * NVIDIA's user guide documents frame_rate_limiter=0 ("disables frame rate limiting"), so "off" writes that key. The other facts
 * of the attribute (measured on both cards): it is writable only while no VM holds the VF (EPERM while one runs), it survives a
 * VM's stop and start, and a vGPU type reset clears it. So the value has to land after the type is set and before the VM starts.
 *
 * Without the key nothing is written: NVIDIA's default, where the scheduler decides (NVIDIA documents that equal share and fixed share
 * turn the limiter off; best effort keeps it). With the key, activation (and `retype VF`) writes it right after the type it sets, which
 * serves a VM that keeps that type (libvirt, plain QEMU). Proxmox sets the type at a VM's start and writes 0 at its stop, which clears
 * the value, so on a Proxmox host such a card is a keeper card (gs_frl_keeper()): activation types its VFs, and after each VM stop the
 * keeper (`geforce-sriov retype`, src/activate.c) types the VF again and writes the cap; Proxmox's start then finds the type in place,
 * writes nothing, and the cap stays.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "gs_lifecycle.h"

int gs_frl_parse(const char *value, struct gs_frl *out)
{
	if (strcmp(value, "default") == 0)
		out->mode = GS_FRL_DEFAULT;
	else if (strcmp(value, "off") == 0)
		out->mode = GS_FRL_OFF;
	else
		return -1;
	return 0;
}

const char *gs_frl_text(const struct gs_frl *f)
{
	return f->mode == GS_FRL_OFF ? "off" : "default";
}

int gs_frl_param(const struct gs_frl *f, char *buf, size_t len)
{
	if (f->mode != GS_FRL_OFF)
		return 0;
	snprintf(buf, len, "frame_rate_limiter=0");
	return 1;
}

int gs_frl_written(const char *params)
{
	return strncmp(params, "frame_rate_limiter=", 19) == 0;
}

struct gs_frl gs_config_frl_for(const struct gs_config *cfg, const char *pf)
{
	const struct gs_card_choice *c = gs_config_card(cfg, pf);
	struct gs_frl none = { GS_FRL_UNSET };

	return c ? c->frl : none;
}

int gs_frl_keeper(const struct gs_config *cfg, const char *pf)
{
	return gs_config_frl_for(cfg, pf).mode == GS_FRL_OFF;
}

int gs_frl_any_keeper(const struct gs_config *cfg)
{
	for (unsigned int i = 0; i < cfg->nbdfs; i++)
		if (gs_frl_keeper(cfg, cfg->bdfs[i].str))
			return 1;
	return 0;
}

int gs_frl_read_vf(const struct gs_host *h, const char *vf, char *buf, size_t len)
{
	size_t n;
	int r = gs_read_dev_attr(h->sys, vf, "nvidia/vgpu_params", buf, len);

	if (r)
		return r;
	/* Trim the newline sysfs adds. */
	for (n = strlen(buf); n && (buf[n - 1] == ' ' || buf[n - 1] == '\n'); n--)
		buf[n - 1] = '\0';
	return 0;
}

int gs_frl_write_vf(const struct gs_host *h, const struct gs_frl *f, const char *vf, char *why, size_t len)
{
	char param[32], line[34], path[GS_PATH_MAX], got[128] = "";
	int r;

	if (!gs_frl_param(f, param, sizeof(param)))
		return 1;
	if (gs_pathf(path, sizeof(path), "%s/bus/pci/devices/%s/nvidia/vgpu_params", h->sys, vf))
		return -ENAMETOOLONG;
	/* NVIDIA's store drops the last byte as the newline: without "\n" the parameter is stored cut short and QEMU refuses the VM. */
	snprintf(line, sizeof(line), "%s\n", param);
	gs_notify_extend(SYSFS_DEADLINE_MS);
	if (h->write_attr_deadline)
		r = h->write_attr_deadline(h, path, line, SYSFS_DEADLINE_MS);
	else
		r = h->write_attr ? h->write_attr(path, line) : -ENOSYS;
	if (r) {
		snprintf(why, len, "writing %s to nvidia/vgpu_params failed: %s", param, r == -ETIMEDOUT ? "it did not finish" : strerror(-r));
		return r;
	}
	if (gs_frl_read_vf(h, vf, got, sizeof(got)) || strcmp(got, param) != 0) {
		snprintf(why, len, "nvidia/vgpu_params reads '%s' after writing %s", got, param);
		return -EIO;
	}
	return 0;
}
