// SPDX-License-Identifier: GPL-2.0-only
/*
 * Falcon HS DMA and engine reset transport for GA10x/AD10x.
 * Adapted from Zagitta/gpu-unlock (GPL-2.0-only).
 */
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/string.h>
#include <linux/timekeeping.h>

#include "falcon.h"
#include "prep.h"
#include "registers.h"

static int falcon_read(const struct plm_falcon_io *io, u32 offset, u32 *value)
{
	return io->read(io->context, offset, value);
}

static void falcon_write(const struct plm_falcon_io *io, u32 offset, u32 value)
{
	io->write(io->context, offset, value);
}

static bool inaccessible(u32 value)
{
	return value == ~0u || (value & 0xffff0000u) == 0xbadf0000u;
}

int plm_falcon_poll(const struct plm_falcon_io *io, u32 offset, u32 mask, u32 expect,
		    unsigned int budget_us, bool timeout_is_failure, u32 *last)
{
	ktime_t deadline = ktime_add_us(ktime_get(), budget_us);
	u32 value = 0;

	for (;;) {
		int ret = falcon_read(io, offset, &value);

		if (last)
			*last = value;
		if (ret || inaccessible(value)) {
			dev_err(io->dev, "geforce_sriov_plm: poll inaccessible reg=%#x last=%#x mask=%#x expected=%#x\n",
				offset, value, mask, expect);
			return -EIO;
		}
		if ((value & mask) == expect)
			return 0;
		if (ktime_compare(ktime_get(), deadline) >= 0) {
			if (!timeout_is_failure)
				return -ETIMEDOUT;
			dev_err(io->dev, "geforce_sriov_plm: poll timeout reg=%#x last=%#x mask=%#x expected=%#x budget_us=%u\n",
				offset, value, mask, expect, budget_us);
			return -ETIMEDOUT;
		}
		usleep_range(50, 100);
	}
}

int plm_falcon_engine_reset(const struct plm_falcon_io *io, u32 base,
			    const char *phase, u32 *hwcfg_out,
			    struct plm_falcon_evidence *evidence)
{
	unsigned int j;
	u32 engine, hwcfg, last = 0;
	int ret;

	memset(evidence, 0, sizeof(*evidence));
	if (falcon_read(io, base + PLM_FALCON_ENGINE_OFFSET, &engine) || inaccessible(engine))
		return -ENODEV;
	falcon_write(io, base + PLM_FALCON_ENGINE_OFFSET, engine | 1);
	for (j = 0; j < 10; j++) {
		if (falcon_read(io, base + PLM_FALCON_ENGINE_OFFSET, &engine) ||
		    inaccessible(engine)) {
			dev_err(io->dev, "geforce_sriov_plm: engine reset assert unreadable phase=%s base=%#x\n",
				phase, base);
			return -EIO;
		}
	}
	ret = plm_falcon_poll(io, base + PLM_FALCON_ENGINE_OFFSET, 1, 1, 1000, true, &last);
	if (ret)
		return ret;
	evidence->reset_asserted = true;
	if (falcon_read(io, base + PLM_FALCON_ENGINE_OFFSET, &engine) || inaccessible(engine))
		return -EIO;
	falcon_write(io, base + PLM_FALCON_ENGINE_OFFSET, engine & ~1u);
	for (j = 0; j < 10; j++) {
		if (falcon_read(io, base + PLM_FALCON_ENGINE_OFFSET, &engine) ||
		    inaccessible(engine)) {
			dev_err(io->dev, "geforce_sriov_plm: engine reset release unreadable phase=%s base=%#x\n",
				phase, base);
			return -EIO;
		}
	}
	ret = plm_falcon_poll(io, base + PLM_FALCON_ENGINE_OFFSET, 1, 0, 1000, true, NULL);
	if (ret)
		return ret;
	evidence->reset_released = true;
	ret = plm_falcon_poll(io, base + PLM_FALCON_HWCFG2_OFFSET, 1u << 12, 0, 1000000, true, NULL);
	if (ret)
		return ret;
	if (falcon_read(io, base + PLM_FALCON_HWCFG2_OFFSET, &hwcfg) || inaccessible(hwcfg))
		return -EIO;
	if (hwcfg_out)
		*hwcfg_out = hwcfg;
	return 0;
}

int plm_falcon_reset(const struct plm_falcon_io *io, const struct plm_falcon_engine *eng,
		     struct plm_falcon_evidence *evidence)
{
	u32 hwcfg, bcr, chip;
	int ret;

	memset(evidence, 0, sizeof(*evidence));
	ret = plm_falcon_poll(io, eng->base + PLM_FALCON_HWCFG2_OFFSET,
			      1u << 31, 1u << 31, 1000, false, NULL);
	if (ret && ret != -ETIMEDOUT)
		return ret;
	ret = plm_falcon_engine_reset(io, eng->base, "pre-launch", &hwcfg, evidence);
	if (ret)
		return ret;
	if (hwcfg & (1u << 10)) {
		if (falcon_read(io, eng->falcon2 + PLM_RISCV_BCR_CTRL_OFFSET, &bcr) ||
		    inaccessible(bcr))
			return -ENODEV;
		if (bcr & (1u << 4)) {
			falcon_write(io, eng->falcon2 + PLM_RISCV_BCR_CTRL_OFFSET, 0);
			ret = plm_falcon_poll(io, eng->falcon2 + PLM_RISCV_BCR_CTRL_OFFSET,
					      0x11, 1, 1000000, true, NULL);
			if (ret)
				return ret;
		}
	}
	if (falcon_read(io, PLM_PMC_BOOT_0_OFFSET, &chip) || inaccessible(chip))
		return -ENODEV;
	falcon_write(io, eng->base + PLM_FALCON_RM_OFFSET, chip);
	return 0;
}

static bool falcon_dma_valid(u32 dest, u32 mem_off, dma_addr_t src, u32 size)
{
	u64 rounded = ((u64)size + 255) & ~255ull;

	return size && !((dest | mem_off | src) & 255) &&
		(u64)dest + rounded <= (1ull << 24) &&
		(u64)mem_off + rounded <= (1ull << 32) &&
		src < (1ull << 49) &&
		(u64)mem_off + rounded <= (1ull << 49) - src;
}

int plm_falcon_dma(const struct plm_falcon_io *io, u32 base, u32 dest, u32 mem_off,
		   dma_addr_t src, u32 size, u32 cmd)
{
	u32 done = 0;
	int ret;

	if (!falcon_dma_valid(dest, mem_off, src, size))
		return -EINVAL;
	ret = plm_falcon_poll(io, base + PLM_FALCON_DMATRFCMD_OFFSET, 1, 0, 1000000, true, NULL);
	if (ret)
		return ret;
	falcon_write(io, base + PLM_FALCON_DMATRFBASE_OFFSET, lower_32_bits(src >> 8));
	falcon_write(io, base + PLM_FALCON_DMATRFBASE1_OFFSET, upper_32_bits(src >> 8) & 0x1ff);
	while (done < size) {
		ret = plm_falcon_poll(io, base + PLM_FALCON_DMATRFCMD_OFFSET, 1, 0,
				      1000000, true, NULL);
		if (ret) {
			dev_err(io->dev, "geforce_sriov_plm: Falcon DMA progress done=%u/%u\n",
				done, size);
			return ret;
		}
		falcon_write(io, base + PLM_FALCON_DMATRFMOFFS_OFFSET, dest);
		falcon_write(io, base + PLM_FALCON_DMATRFFBOFFS_OFFSET, mem_off);
		falcon_write(io, base + PLM_FALCON_DMATRFCMD_OFFSET, cmd);
		done += 256;
		dest += 256;
		mem_off += 256;
	}
	return plm_falcon_poll(io, base + PLM_FALCON_DMATRFCMD_OFFSET, 2, 2, 1000000, true, NULL);
}

int plm_falcon_hs(const struct plm_falcon_io *io, const struct plm_falcon_engine *eng,
		  const struct plm_falcon_hs_image *program,
		  struct plm_falcon_evidence *evidence)
{
	u32 trans, cpuctl;
	dma_addr_t code_src;
	int ret;

	memset(evidence, 0, sizeof(*evidence));
	if (program->dma > ~0ull - program->code_off ||
	    program->dma + program->code_off < program->code_va ||
	    program->dma > ~0ull - program->data_off)
		return -ERANGE;
	code_src = program->dma + program->code_off - program->code_va;
	if (!falcon_dma_valid(program->code_pa, program->code_va, code_src, program->code_size) ||
	    (program->data_size && !falcon_dma_valid(program->data_pa, 0,
						     program->dma + program->data_off,
						     program->data_size)))
		return -EINVAL;
	ret = plm_falcon_reset(io, eng, evidence);
	if (ret)
		return ret;
	ret = plm_falcon_poll(io, eng->base + PLM_FALCON_CPUCTL_OFFSET, 16, 0, 1000,
			      !program->stale_halt_ok, NULL);
	if (ret && !(ret == -ETIMEDOUT && program->stale_halt_ok))
		return ret;
	if (falcon_read(io, eng->fbif + PLM_FBIF_CTL_OFFSET, &trans) || inaccessible(trans))
		return -EIO;
	trans |= 1u << 7;
	falcon_write(io, eng->fbif + PLM_FBIF_CTL_OFFSET, trans);
	falcon_write(io, eng->base + PLM_FALCON_DMACTL_OFFSET, 0);
	if (falcon_read(io, eng->fbif + PLM_FBIF_TRANSCFG(0), &trans) || inaccessible(trans))
		return -ENODEV;
	trans = (trans & ~7u) | 5u;
	falcon_write(io, eng->fbif + PLM_FBIF_TRANSCFG(0), trans);
	dma_wmb();
	if (program->os_code_size) {
		ret = plm_falcon_dma(io, eng->base, 0, 0,
				     program->dma + program->os_code_off, program->os_code_size,
				     plm_dma_cmd(true, false));
		if (ret)
			return ret;
	}
	ret = plm_falcon_dma(io, eng->base, program->code_pa, program->code_va, code_src,
			     program->code_size, plm_dma_cmd(true, true));
	if (ret)
		return ret;
	if (program->data_size) {
		ret = plm_falcon_dma(io, eng->base, program->data_pa, 0,
				     program->dma + program->data_off, program->data_size,
				     plm_dma_cmd(false, false));
		if (ret)
			return ret;
	}
	evidence->reloaded = true;
	falcon_write(io, eng->falcon2 + PLM_FALCON2_BROM_PARAADDR_OFFSET, program->sig_dmem);
	falcon_write(io, eng->falcon2 + PLM_FALCON2_BROM_ENGIDMASK_OFFSET, program->engine_mask);
	falcon_write(io, eng->falcon2 + PLM_FALCON2_BROM_CURR_UCODE_ID_OFFSET, program->ucode_id & 0xff);
	falcon_write(io, eng->falcon2 + PLM_FALCON2_MOD_SEL_OFFSET, 1);
	falcon_write(io, eng->base + PLM_FALCON_BOOTVEC_OFFSET, program->code_va);
	falcon_write(io, eng->base + PLM_FALCON_MAILBOX0_OFFSET, program->mailbox0);
	falcon_write(io, eng->base + PLM_FALCON_MAILBOX1_OFFSET, program->mailbox1);
	if (falcon_read(io, eng->base + PLM_FALCON_CPUCTL_OFFSET, &cpuctl) || inaccessible(cpuctl))
		return -EIO;
	evidence->started = true;
	if (cpuctl & (1u << 6))
		falcon_write(io, eng->base + PLM_FALCON_CPUCTL_ALIAS_OFFSET, 1u << 1);
	else
		falcon_write(io, eng->base + PLM_FALCON_CPUCTL_OFFSET, 1u << 1);

	ret = plm_falcon_poll(io, eng->base + PLM_FALCON_CPUCTL_OFFSET,
			      1u << 4, 1u << 4, 5000000, true, NULL);
	if (ret)
		return ret;
	evidence->halted = true;
	return 0;
}
