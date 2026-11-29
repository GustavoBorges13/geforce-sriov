// SPDX-License-Identifier: MIT
/*
 * The vGPU scheduler: which policy shares a card's time between its vGPUs. NVIDIA's default is best effort, which also keeps the
 * frame-rate limiter of a vGPU (60 FPS). Equal share and fixed share turn that limiter off (NVIDIA's vGPU documentation) and give
 * each running vGPU an equal share (equal share) or a share fixed by its type's maximum count (fixed share).
 *
 * NVIDIA's persistent setting sets it (NVIDIA Virtual GPU Software User Guide 19.0, "Changing Scheduling Behavior for Time-Sliced
 * vGPUs and MIG-Backed, Time-Sliced vGPUs": "Linux-Based Hypervisors: Changing the Time-Sliced vGPU Scheduling Behavior for Select
 * GPUs by Using the RmPVMRL Registry Key" and the table "RmPVMRL Registry Key"): the registry DWORD RmPVMRL, given per GPU with
 * the nvidia module option NVreg_RegistryDwordsPerDevice="pci=<domain>:<bdf>;RmPVMRL=<value>[;pci=...]" in a modprobe.d file.
 * NVIDIA's driver reads it when its module loads, before any desktop or vGPU uses the card, so the boot needs no command. install
 * writes the option into the package's registry file (src/install.c).
 *
 * A change on a running host is also set at once with NVIDIA's other route (same guide, "Changing Scheduling Behavior ... by Using
 * the nvidia-smi Command"): `nvidia-smi vgpu set-scheduler-state -i <pci> -p 1|2|3`, volatile, and refused while a vGPU exists on
 * the GPU. Activation compares the config with the policy NVIDIA reports now (`nvidia-smi vgpu -i <pci> -ss`), so that a change set
 * at once earlier in the same boot, and a change back, are seen. It runs the command for a card whose VFs have no vGPU type, reads
 * the policy back, and says "now" only when it reads the config's; any other case leaves the change to the next boot, said with the
 * reason, never an error.
 *
 * The values (guide table "RmPVMRL Registry Key"; strict round robin is NVIDIA's default for both shares and the only mode the
 * guide keeps after release 19), each with NVIDIA's own frequency and averaging factor:
 *   0x00  best effort, NVIDIA's default: no entry is written for the card;
 *   0x01  equal share, strict round robin;
 *   0x11  fixed share, strict round robin.
 *
 * Each card has its own value, as RmPVMRL is per device: scheduler.<address> sets one card; a card without its own key takes the
 * host's scheduler=.
 *
 * Under equal or fixed share NVIDIA's scheduler serves only the VMs of the card: the host's own work there gets no GPU time. The
 * host display (D177) and host CUDA (D182) therefore run on a card only while it uses best effort.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "gs_lifecycle.h"

static const char *const sched_text[] = { "best-effort", "equal-share", "fixed-share" };
static const char *const sched_nvidia[] = { "Best Effort", "Equal Share", "Fixed Share" };

const char *gs_sched_text(unsigned int policy)
{
	return policy < GS_SCHED_COUNT ? sched_text[policy] : "best-effort";
}

int gs_sched_parse(const char *value, unsigned char *policy)
{
	for (unsigned int p = 0; p < GS_SCHED_COUNT; p++)
		if (strcmp(value, sched_text[p]) == 0) {
			*policy = (unsigned char)p;
			return 0;
		}
	return -1;
}

struct gs_sched gs_config_sched_for(const struct gs_config *cfg, const char *pf)
{
	for (unsigned int i = 0; i < cfg->ncard; i++)
		if (strcmp(cfg->card[i].pf, pf) == 0 && cfg->card[i].sched_set)
			return cfg->card[i].sched;
	return cfg->sched;
}

unsigned int gs_sched_rmpvmrl(const struct gs_sched *s)
{
	if (s->policy == GS_SCHED_BEST_EFFORT || s->policy >= GS_SCHED_COUNT)
		return 0;
	return s->policy == GS_SCHED_FIXED_SHARE ? 0x11u : 0x01u;
}

void gs_sched_describe(const struct gs_sched *s, char *buf, size_t len)
{
	snprintf(buf, len, "%s", s->policy == GS_SCHED_EQUAL_SHARE ? "equal share" : s->policy == GS_SCHED_FIXED_SHARE ? "fixed share" :
		 "best effort");
}

int gs_sched_check(const struct gs_config *cfg, int flags, char *why, size_t len)
{
	for (unsigned int i = 0; i < cfg->ncard; i++) {
		const struct gs_card_choice *c = &cfg->card[i];
		struct gs_sched s = gs_config_sched_for(cfg, c->pf);

		/* Equal and fixed share turn NVIDIA's frame-rate limiter off by themselves (D165): "off" is best effort's opt-in only. */
		if (c->frl.mode == GS_FRL_OFF && s.policy != GS_SCHED_BEST_EFFORT) {
			if (flags)
				snprintf(why, len, "--frame-rate-cap %s=off needs the best effort scheduler on that card: %s already has no frame-rate cap. "
					 "Drop the cap setting (--frame-rate-cap %s=default), or choose --scheduler %s=best-effort",
					 c->pf, s.policy == GS_SCHED_FIXED_SHARE ? "fixed share" : "equal share", c->pf, c->pf);
			else
				snprintf(why, len, "frame_rate_cap.%s=off needs the best effort scheduler on that card: %s already has no frame-rate cap",
					 c->pf, s.policy == GS_SCHED_FIXED_SHARE ? "fixed share" : "equal share");
			return -1;
		}
	}
	return gs_sched_host_cuda_check(cfg, flags, why, len);
}

int gs_sched_host_cuda_warning(const struct gs_sched *s, const char *pf, char *buf, size_t len)
{
	char name[16];

	if (s->policy == GS_SCHED_BEST_EFFORT || s->policy >= GS_SCHED_COUNT)
		return 0;
	gs_sched_describe(s, name, sizeof(name));
	snprintf(buf, len, "%s uses %s, and host CUDA is on: host CUDA does not run on this GPU while it uses %s (NVIDIA's scheduler "
		 "then serves only the VMs). Host CUDA keeps working on the GPUs that use best effort", pf, name, name);
	return 1;
}

int gs_sched_host_cuda_check(const struct gs_config *cfg, int flags, char *why, size_t len)
{
	char list[GS_CFG_MAX_BDFS * (GS_BDF_STR_SIZE + 2)] = "";

	if (cfg->host_cuda != GS_SW_ON || !cfg->nbdfs)
		return 0;
	for (unsigned int i = 0; i < cfg->nbdfs; i++) {
		struct gs_sched s = gs_config_sched_for(cfg, cfg->bdfs[i].str);

		if (s.policy == GS_SCHED_BEST_EFFORT)
			return 0;
		snprintf(list + strlen(list), sizeof(list) - strlen(list), "%s%s", i ? ", " : "", cfg->bdfs[i].str);
	}
	snprintf(why, len, "%s=on, and %s (%s) uses equal or fixed share, so host CUDA has no GPU to run on: NVIDIA's scheduler then serves "
		 "only the VMs of a GPU. Choose best effort for %s (%s%s%s=best-effort), or turn host CUDA off (%s=off)",
		 flags ? "--host-cuda" : "host_cuda", cfg->nbdfs == 1 ? "the selected GPU" : "every selected GPU", list,
		 cfg->nbdfs == 1 ? "it" : "one of them", cfg->nbdfs == 1 ? "" : "for example ", flags ? "--scheduler " : "scheduler.",
		 cfg->bdfs[0].str, flags ? "--host-cuda" : "host_cuda");
	return -1;
}

int gs_sched_display_refusal(const struct gs_config *cfg, const struct gs_card *c, int flags, char *why, size_t len)
{
	struct gs_sched s = gs_config_sched_for(cfg, c->pf.str);
	char name[16];

	if (s.policy == GS_SCHED_BEST_EFFORT || !c->present || !gs_display_console(cfg, c))
		return 0;
	gs_sched_describe(&s, name, sizeof(name));
	snprintf(why, len, "%s shows the host display (console or desktop), and %s on the same GPU leaves the display server no GPU "
		 "time, so the display manager restarts it again and again. Choose best effort for this GPU (%s%s=best-effort), or turn "
		 "the host display off (%sdisplay=off)", c->pf.str, name, flags ? "--scheduler " : "scheduler.", c->pf.str, flags ? "--" : "");
	return 1;
}

int gs_sched_registry_option(const struct gs_config *cfg, char *buf, size_t len)
{
	size_t off;
	int n = 0, any = 0;

	if (len)
		buf[0] = '\0';
	for (unsigned int i = 0; i < cfg->nbdfs; i++) {
		struct gs_sched s = gs_config_sched_for(cfg, cfg->bdfs[i].str);
		unsigned int v = gs_sched_rmpvmrl(&s);

		if (!v)
			continue;
		off = (size_t)n;
		n = snprintf(buf + off, len - off, "%spci=%s;RmPVMRL=0x%08x", any ? ";" : "options nvidia NVreg_RegistryDwordsPerDevice=\"",
			     cfg->bdfs[i].str, v);
		if (n < 0 || (size_t)n >= len - off)
			goto overflow;
		n += (int)off;
		any = 1;
	}
	if (!any)
		return 0;
	off = (size_t)n;
	n = snprintf(buf + off, len - off, "\"\n");
	if (n < 0 || (size_t)n >= len - off)
		goto overflow;
	return n + (int)off;
overflow:
	if (len)
		buf[0] = '\0';
	return -1;
}

/* The value of the first "Scheduler Policy" line of `nvidia-smi vgpu -ss`, trimmed ("" when there is none). */
static void policy_of(const char *out, char *buf, size_t len)
{
	const char *p = strstr(out, "Scheduler Policy");
	size_t n;

	buf[0] = '\0';
	if (!p || !(p = strchr(p, ':')))
		return;
	p++;
	while (*p == ' ' || *p == '\t')
		p++;
	n = strcspn(p, "\r\n");
	if (n >= len)
		n = len - 1;
	memcpy(buf, p, n);
	buf[n] = '\0';
	while (n && buf[n - 1] == ' ')
		buf[--n] = '\0';
}

/*
 * The RmPVMRL the loaded nvidia module read for pf: its value in the RegistryDwordsPerDevice line of h->proc/driver/nvidia/params,
 * 0 when that line has no entry for pf (best effort), -1 when the file cannot be read (the module is not loaded: it reads the
 * registry file when it loads).
 */
static long loaded_value(const struct gs_host *h, const char *pf)
{
	char p[GS_PATH_MAX], key[GS_BDF_STR_SIZE + 24], *data;
	const char *line, *at;
	size_t dlen;
	long v = 0;

	if (!h->proc || gs_pathf(p, sizeof(p), "%s/driver/nvidia/params", h->proc) || gs_read_whole(p, &data, &dlen, 1 << 20))
		return -1;
	snprintf(key, sizeof(key), "pci=%s;RmPVMRL=", pf);
	for (line = data; line && *line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL) {
		size_t ll = strcspn(line, "\n");

		if (strncmp(line, "RegistryDwordsPerDevice:", 24) != 0)
			continue;
		for (at = line; (at = strstr(at, key)) && at < line + ll; at += strlen(key)) {
			/* An entry starts the value or follows a ';' (so pci=0000:03:00.0 never matches inside another address). */
			if (at[-1] == '"' || at[-1] == ';' || at[-1] == ' ') {
				v = (long)strtoul(at + strlen(key), NULL, 0);
				break;
			}
		}
		break;
	}
	free(data);
	return v;
}

/* The first line of out (a refusal of nvidia-smi), at most len - 1 bytes. */
static void first_line(const char *out, char *buf, size_t len)
{
	size_t n = strcspn(out, "\r\n");

	if (n >= len)
		n = len - 1;
	memcpy(buf, out, n);
	buf[n] = '\0';
}

int gs_sched_idle(const struct gs_host *h, const struct gs_addr *pf)
{
	char t[16];

	return loaded_value(h, pf->str) >= 0 && gs_vf_typed(h->sys, pf, 0, t, sizeof(t)) < 0;
}

void gs_sched_apply_now(const struct gs_host *h, const struct gs_config *cfg, const struct gs_addr *pfs, unsigned int n)
{
	for (unsigned int i = 0; i < n; i++) {
		const struct gs_addr *pf = &pfs[i];
		struct gs_sched s = gs_config_sched_for(cfg, pf->str);
		const char *get[] = { "nvidia-smi", "vgpu", "-i", pf->str, "-ss", NULL };
		const char *set[] = { "nvidia-smi", "vgpu", "set-scheduler-state", "-i", pf->str, "-p", NULL, NULL };
		const char *nv = sched_nvidia[s.policy < GS_SCHED_COUNT ? s.policy : 0];
		char want[128], out[2048], policy[64] = "", t[16], num[4], why[384], said[200];
		long loaded = loaded_value(h, pf->str);
		int vf;

		/* The module is not loaded: it reads the registry file when it loads. */
		if (loaded < 0)
			continue;
		gs_sched_describe(&s, want, sizeof(want));
		if (h->capture && h->capture(get, out, sizeof(out)) == 0)
			policy_of(out, policy, sizeof(policy));
		if (!policy[0]) {
			if ((unsigned long)loaded == gs_sched_rmpvmrl(&s))
				continue; /* the module read the config's value, and nothing says it changed since */
			snprintf(why, sizeof(why), "`nvidia-smi vgpu -i %s -ss` does not report the scheduler policy now", pf->str);
			goto later;
		}
		if (strcasecmp(policy, nv) == 0)
			continue;
		if ((vf = gs_vf_typed(h->sys, pf, 0, t, sizeof(t))) >= 0) {
			snprintf(why, sizeof(why), "VF %d has a vGPU type, and NVIDIA changes the scheduler now only while\nno vGPU exists on the GPU (it reads %s now)",
				 vf, policy);
			goto later;
		}
		/* NVIDIA's command (user guide, "Changing Scheduling Behavior ... by Using the nvidia-smi Command"): -p 1, 2 or 3. */
		snprintf(num, sizeof(num), "%u", (unsigned int)s.policy + 1);
		set[6] = num;
		gs_notify_extend(2 * GS_CAPTURE_TIMEOUT_MS);
		out[0] = '\0';
		if (h->capture(set, out, sizeof(out)) != 0) {
			first_line(out, said, sizeof(said));
			snprintf(why, sizeof(why), "nvidia-smi vgpu set-scheduler-state refused it%s%s (it reads %s now)", said[0] ? ": " : "", said, policy);
			goto later;
		}
		policy[0] = '\0';
		if (h->capture(get, out, sizeof(out)) == 0)
			policy_of(out, policy, sizeof(policy));
		if (strcasecmp(policy, nv) != 0) {
			snprintf(why, sizeof(why), "after nvidia-smi vgpu set-scheduler-state, `nvidia-smi vgpu -i %s -ss` reads %s", pf->str,
				 policy[0] ? policy : "no scheduler policy");
			goto later;
		}
		printf("%s: scheduler set to %s now with nvidia-smi; the registry file keeps it for later boots\n", pf->str, want);
		continue;
later:
		printf("%s: scheduler %s takes effect at the next boot: %s\n", pf->str, want, why);
	}
}

int gs_sched_status_line(const struct gs_host *h, const struct gs_config *cfg, const struct gs_addr *pf, char *buf, size_t len)
{
	const char *get[] = { "nvidia-smi", "vgpu", "-i", pf->str, "-ss", NULL };
	struct gs_sched s = gs_config_sched_for(cfg, pf->str);
	unsigned int v = gs_sched_rmpvmrl(&s);
	char out[2048], policy[64] = "", want[128], from[48];

	/* The state now, as NVIDIA reports it: nothing when nvidia-smi does not answer (the module is not loaded, say). */
	if (h->capture && h->capture(get, out, sizeof(out)) == 0)
		policy_of(out, policy, sizeof(policy));
	gs_sched_describe(&s, want, sizeof(want));
	if (v)
		snprintf(from, sizeof(from), "RmPVMRL=0x%08x", v);
	else
		snprintf(from, sizeof(from), "NVIDIA's default");
	if (!policy[0] && !v)
		return 0;
	if (!policy[0])
		snprintf(buf, len, "scheduler: %s (%s); NVIDIA reads it when its module loads (`nvidia-smi vgpu -i %s -ss` shows the state now)",
			 want, from, pf->str);
	else if (strcasecmp(policy, sched_nvidia[s.policy < GS_SCHED_COUNT ? s.policy : 0]) == 0)
		snprintf(buf, len, "scheduler: %s (%s); reads %s", want, from, policy);
	else
		snprintf(buf, len, "scheduler: reads %s now; %s (%s) from the next boot", policy, want, from);
	return 1;
}
