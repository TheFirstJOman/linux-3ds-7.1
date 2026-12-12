// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *  Nintendo 3DS Secure Digital Host Controller driver
 *
 *  Copyright (C) 2021 Santiago Herrera
 *
 *  Based on toshsd.c, copyright (C) 2014 Ondrej Zary and 2007 Richard Betts
 */

#define DRIVER_NAME	"3ds-sdhc"
#define pr_fmt(fmt) DRIVER_NAME ": " fmt

#include <linux/io.h>
#include <linux/atomic.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/mutex.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/mmc/mmc.h>
#include <linux/mmc/host.h>
#include <linux/mmc/sdio.h>
#include <linux/dmaengine.h>
#include <linux/interrupt.h>
#include <linux/pm_runtime.h>
#include <linux/pm.h>
#include <linux/pm_wakeup.h>
#include <linux/mmc/pm.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/dma-mapping.h>
#include <linux/dma-direction.h>
#include <linux/platform_device.h>
#include <linux/mod_devicetable.h>

#include "ctr_sdhc.h"

enum {
	DMABUF_UNMAPPED = 1,
	DMABUF_MAPPED = 2,
};

struct ctr_sdhc_dma_buf {
	struct device *dma_dev;
	void *cpu_addr;
	dma_addr_t dma_addr;
	size_t size;
};

static atomic_t ctr_sdhc_cdmactl_reported = ATOMIC_INIT(0);

static void ctr_sdhc_enable_cdmactl(struct device *dev)
{
	struct device_node *cfg_np;
	void __iomem *cfg;
	u16 before, value, readback;

	cfg_np = of_find_compatible_node(NULL, NULL,
					 "nintendo,3ds-cfg-syscon");
	if (!cfg_np) {
		dev_warn(dev, "CFG syscon node not found\n");
		return;
	}

	cfg = of_iomap(cfg_np, 0);
	of_node_put(cfg_np);
	if (!cfg) {
		dev_warn(dev, "could not map CFG syscon\n");
		return;
	}

	before = readw(cfg + 0x10c);
	value = before | BIT(4);
	if (value != before)
		writew(value, cfg + 0x10c);
	readback = readw(cfg + 0x10c);
	iounmap(cfg);

	dev_info(dev,
		 "CFG11_CDMA_CNT: before=%04X write=%04X readback=%04X WiFi_DMA(bit4)=%u SDIO3_DMA(bit5)=%u\n",
		 before, value, readback,
		 !!(readback & BIT(4)), !!(readback & BIT(5)));
}

static void ctr_sdhc_free_dma_buf(void *data)
{
	struct ctr_sdhc_dma_buf *buf = data;

	dma_free_coherent(buf->dma_dev, buf->size,
			  buf->cpu_addr, buf->dma_addr);
	kfree(buf);
}

static int ctr_sdhc_alloc_dma_buf(struct device *dev,
				  struct ctr_sdhc *host)
{
	struct ctr_sdhc_dma_buf *buf;
	struct device *dma_dev;
	int err;

	dma_dev = dmaengine_get_dma_device(host->dma_chan);
	if (!dma_dev)
		return -ENODEV;

	buf = kzalloc(sizeof(*buf), GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	buf->dma_dev = dma_dev;
	buf->size = host->bounce_size;
	buf->cpu_addr = dma_alloc_coherent(dma_dev, buf->size,
					   &buf->dma_addr, GFP_KERNEL);
	if (!buf->cpu_addr) {
		kfree(buf);
		return -ENOMEM;
	}

	err = devm_add_action_or_reset(dev, ctr_sdhc_free_dma_buf, buf);
	if (err)
		return err;

	host->bounce = buf->cpu_addr;
	host->bounce_dma = buf->dma_addr;

	dev_info(dev, "DMA bounce: device=%s dma=%pad size=%zu\n",
		 dev_name(dma_dev), &host->bounce_dma, host->bounce_size);

	return 0;
}

#define SDHC_ERRMASK \
	(SDHC_ERR_BAD_CMD | SDHC_ERR_CRC_FAIL | SDHC_ERR_STOP_BIT | \
	 SDHC_ERR_DATATIMEOUT | SDHC_ERR_TX_OVERFLOW | SDHC_ERR_RX_UNDERRUN | \
	 SDHC_ERR_CMD_TIMEOUT | SDHC_ERR_ILLEGAL_ACC)

#define SDHC_IRQMASK \
	(SDHC_STAT_CARDREMOVE | SDHC_STAT_CARDINSERT | \
	 SDHC_STAT_DATA_END | \
	 SDHC_ERRMASK | SDHC_STAT_CMDRESPEND)

#define SDHC_DEFAULT_CARDOPT \
	(SDHC_CARD_OPTION_RETRIES(14) | \
	SDHC_CARD_OPTION_TIMEOUT(14) | \
	SDHC_CARD_OPTION_NOC2) // maximum timeouts and a magic bit

// freeze the CLK pin when inactive if running above 10MHz
#define SDHC_CLKFREEZE_THRESHOLD	(10000000)

// size of the uncached DMA bounce buffer; caps the largest transfer
#define CTR_SDHC_BOUNCE_SIZE	(128 * 1024)

#define ctr_sdhc_reg16_set(h, o, v)	iowrite16((v), (h)->regs + (o))
#define ctr_sdhc_reg32_set(h, o, v)	iowrite32((v), (h)->regs + (o))

#define ctr_sdhc_reg16_get(h, o)	ioread16((h)->regs + (o))
#define ctr_sdhc_reg32_get(h, o)	ioread32((h)->regs + (o))

static int ctr_sdhc_reset(struct ctr_sdhc *host)
{
	u32 stat;
	u16 portsel;

	/* reset controller */
	ctr_sdhc_reg16_set(host, SDHC_SOFTRESET, 0);
	ctr_sdhc_reg16_set(host, SDHC_SOFTRESET, 1);
	host->app_cmd_pending = false;

	/*
	 * select the socket the card is actually wired to: the TMIO core
	 * reports port 0 in SIGSTATE (bit 5) and port 1 on the alternate
	 * SIGSTATE_A (bit 10). On the 3DS SD slot the card sits on port 1.
	 */
	stat = ctr_sdhc_reg32_get(host, SDHC_IRQ_STAT);
	/* the card is detected on the alternate (port 1) card-detect signal
	 * on this unit, so route commands/data there */
	portsel = 0;
	dev_dbg(host->dev, "reset: IRQ_STAT=%08X selecting port %d\n",
		stat, portsel);

	/* clear registers */
	ctr_sdhc_reg16_set(host, SDHC_CARD_PORTSEL, portsel);
	dev_info(host->dev,
		"SDHC reset: IRQ_STAT=%08X selected_port=%u PORTSEL=%04X CLKCTL=%04X\n",
		stat, portsel,
		ctr_sdhc_reg16_get(host, SDHC_CARD_PORTSEL),
		ctr_sdhc_reg16_get(host, SDHC_CARD_CLKCTL));
	ctr_sdhc_reg16_set(host, SDHC_CARD_CLKCTL, 0);
	ctr_sdhc_reg32_set(host, SDHC_ERROR_STATUS, 0);
	ctr_sdhc_reg16_set(host, SDHC_STOP_INTERNAL, 0);

	ctr_sdhc_reg16_set(host, SDHC_DATA16_BLK_CNT, 0);
	ctr_sdhc_reg16_set(host, SDHC_DATA16_BLK_LEN, 0);

	ctr_sdhc_reg16_set(host, SDHC_DATA32_BLK_CNT, 0);
	ctr_sdhc_reg16_set(host, SDHC_DATA32_BLK_LEN, 0);

	if (host->fifo_addr == 0x10300000) {
		ctr_sdhc_reg16_set(host, SDHC_DATA_CTL, 0);
		ctr_sdhc_reg16_set(host, SDHC_DATA32_CTL, 0);
	} else {
		ctr_sdhc_reg16_set(host, SDHC_DATA_CTL,
				   SDHC_DATA_CTL_WORD_FIFO_EN);
		ctr_sdhc_reg16_set(host, SDHC_DATA32_CTL,
				   SDHC_DATA32_CTL_WORD_FIFO_EN |
				   SDHC_DATA32_CTL_WORD_FIFO_CLR);
	}

	/* set interrupt masks */
	ctr_sdhc_reg32_set(host, SDHC_IRQ_MASK, ~(SDHC_IRQMASK | SDHC_STAT_RX_READY | SDHC_STAT_TX_REQUEST));
	ctr_sdhc_reg32_set(host, SDHC_IRQ_STAT, ~SDHC_IRQMASK);

	ctr_sdhc_reg16_set(host, SDHC_CARD_OPTION, SDHC_DEFAULT_CARDOPT);
	return 0;
}

static int ctr_sdhc_set_clk_opt(struct ctr_sdhc *host, u16 clk, u16 opt)
{
	ctr_sdhc_reg16_set(host, SDHC_CARD_CLKCTL, clk);
	ctr_sdhc_reg16_set(host, SDHC_CARD_OPTION, opt);
	return 0;
}

static u32 ctr_sdhc_irqstat_get(struct ctr_sdhc *host);

static int ctr_sdhc_send_cmdarg(struct ctr_sdhc *host, u16 cmd, u32 arg)
{
	u32 sdio_addr = (arg >> 9) & 0x1ffff;
	if (host->fifo_addr == 0x10322000 &&
	    (cmd & SDHC_CMD_MASK) == SD_IO_RW_EXTENDED)
		dev_dbg(host->dev,
			 "SDIO CMD53 ISSUE: cmdreg=%04X arg=%08X IRQ=%08X ERR=%08X DATA_CTL=%04X FIFO32=%04X BLK=%04X/%04X\n",
			 cmd, arg, ctr_sdhc_irqstat_get(host),
			 ctr_sdhc_reg32_get(host, SDHC_ERROR_STATUS),
			 ctr_sdhc_reg16_get(host, SDHC_DATA_CTL),
			 ctr_sdhc_reg16_get(host, SDHC_DATA32_CTL),
			 ctr_sdhc_reg16_get(host, SDHC_DATA32_BLK_LEN),
			 ctr_sdhc_reg16_get(host, SDHC_DATA32_BLK_CNT));


	if (host->fifo_addr == 0x10322000 &&
	    (cmd & SDHC_CMD_MASK) == SD_IO_RW_EXTENDED &&
	    sdio_addr == 0x405)
		dev_dbg(host->dev,
			 "SDIO LOOKAHEAD CMD53: cmd=%04X arg=%08X rw=%u fn=%u block=%u incr=%u addr=%05X count=%u IRQ=%08X ERR=%08X DATA_CTL=%04X DATA32=%04X BLK=%04X/%04X\n",
			 cmd, arg, (arg >> 31) & 1, (arg >> 28) & 7,
			 (arg >> 27) & 1, (arg >> 26) & 1, sdio_addr,
			 arg & 0x1ff, ctr_sdhc_irqstat_get(host),
			 ctr_sdhc_reg32_get(host, SDHC_ERROR_STATUS),
			 ctr_sdhc_reg16_get(host, SDHC_DATA_CTL),
			 ctr_sdhc_reg16_get(host, SDHC_DATA32_CTL),
			 ctr_sdhc_reg16_get(host, SDHC_DATA32_BLK_LEN),
			 ctr_sdhc_reg16_get(host, SDHC_DATA32_BLK_CNT));

	ctr_sdhc_reg32_set(host, SDHC_CMD_PARAM, arg);
	ctr_sdhc_reg16_set(host, SDHC_CMD, cmd);
	return 0;
}

static int ctr_sdhc_set_blk_len_cnt(struct ctr_sdhc *host, u16 len, u16 cnt)
{
	ctr_sdhc_reg16_set(host, SDHC_DATA16_BLK_LEN, len);
	ctr_sdhc_reg16_set(host, SDHC_DATA16_BLK_CNT, cnt);

	ctr_sdhc_reg16_set(host, SDHC_DATA32_BLK_LEN, len);
	ctr_sdhc_reg16_set(host, SDHC_DATA32_BLK_CNT, cnt);
	return 0;
}

static int ctr_sdhc_get_resp(struct ctr_sdhc *host, u32 *resp, unsigned n)
{
	int i;
	for (i = 0; i < n; i++)
		resp[i] = ctr_sdhc_reg32_get(host, SDHC_CMD_RESPONSE + (i * 4));
	return 0;
}

static int ctr_sdhc_stop_internal_set(struct ctr_sdhc *host, u16 val)
{
	ctr_sdhc_reg16_set(host, SDHC_STOP_INTERNAL, val);
	return 0;
}

static u32 ctr_sdhc_irqstat_get(struct ctr_sdhc *host)
{
	return ctr_sdhc_reg32_get(host, SDHC_IRQ_STAT);
}

static atomic_t ctr_sdhc_dataend_ack_count = ATOMIC_INIT(0);

static int ctr_sdhc_irqstat_ack(struct ctr_sdhc *host, u32 ack)
{
	u32 write_value = ~ack;

	ctr_sdhc_reg32_set(host, SDHC_IRQ_STAT, write_value);

	if (host->fifo_addr == 0x10300000 &&
	    (ack & SDHC_STAT_DATA_END)) {
		int sequence = atomic_inc_return(&ctr_sdhc_dataend_ack_count);

		if (sequence <= 8) {
			u32 readback = ctr_sdhc_irqstat_get(host);

			dev_warn(host->dev,
				 "SDHC DATA_END ACK #%d: ack=%08X write=%08X readback=%08X PIO_ACTIVE=%u PIO=%zu/%zu MRQ=%u STOP=%04X B16=%04X/%04X\n",
				 sequence, ack, write_value, readback,
				 host->pio_active, host->pio_bytes, host->pio_len,
				 !!host->mrq,
				 ctr_sdhc_reg16_get(host, SDHC_STOP_INTERNAL),
				 ctr_sdhc_reg16_get(host, SDHC_DATA16_BLK_LEN),
				 ctr_sdhc_reg16_get(host, SDHC_DATA16_BLK_CNT));
		}
	}

	return 0;
}

static int ctr_sdhc_irqmask_set(struct ctr_sdhc *host, u32 mask)
{
	ctr_sdhc_reg32_set(host, SDHC_IRQ_MASK, mask);
	return 0;
}

/*
 * Arm or disarm delivery of the in-band SDIO (DAT1) card interrupt. Gates it
 * with both controls nocash uses: CARD_IRQ_CTL bit0 enables DAT1 detection and
 * CARD_IRQ_MASK bit0 (1 = masked) gates delivery. Disarming has to actually
 * drop the controller's output to the GIC - the line is level-triggered, so a
 * still-asserted source would re-fire the moment genirq unmasks it - hence we
 * turn off detection as well as masking. Caller holds sdio_lock.
 */
static void ctr_sdhc_sdioirq_arm(struct ctr_sdhc *host, bool armed)
{
	u16 ctl = ctr_sdhc_reg16_get(host, SDHC_CARD_IRQ_CTL);

	if (armed)
		ctl |= 1;
	else
		ctl &= ~1;
	ctr_sdhc_reg16_set(host, SDHC_CARD_IRQ_CTL, ctl);
	ctr_sdhc_reg16_set(host, SDHC_CARD_IRQ_MASK, armed ? 0xfffe : 0xffff);
}

static void __ctr_sdhc_set_ios(struct ctr_sdhc *host, struct mmc_ios *ios)
{
	u16 clk_ctl, card_opt;

	if (ios->clock) {
		unsigned int clkdiv = clk_get_rate(host->sdclk) / ios->clock;

		// get the divider that best achieves the desired clkrate
		clk_ctl = (clkdiv <= 1) ? 0 : (roundup_pow_of_two(clkdiv) / 4);

		clk_ctl |= SDHC_CARD_CLKCTL_PIN_ENABLE;

		if (ios->clock >= SDHC_CLKFREEZE_THRESHOLD)
			clk_ctl |= SDHC_CARD_CLKCTL_PIN_FREEZE;
	} else {
		// power off the clock entirely
		clk_ctl = 0;
	}

	switch (ios->bus_width) {
	default:
		dev_err(host->dev, "invalid bus width %d\n", ios->bus_width);
		return;
	case MMC_BUS_WIDTH_1:
		card_opt = SDHC_DEFAULT_CARDOPT | SDHC_CARD_OPTION_1BIT;
		break;
	case MMC_BUS_WIDTH_4:
		card_opt = SDHC_DEFAULT_CARDOPT | SDHC_CARD_OPTION_4BIT;
		break;
	}

	if (ios->power_mode == MMC_POWER_OFF)
		clk_ctl = 0; // force-disable the clock altogether

	/* set the desired clock divider and card option config */
	ctr_sdhc_set_clk_opt(host, clk_ctl, card_opt);
	mdelay(10);
}

static void ctr_sdhc_check_done(struct ctr_sdhc *host, int err)
{
	struct mmc_request *mrq;
	unsigned long flags;
	u32 stat, expected;

	/*
	 * The three DONE bits are raised from two contexts (threaded IRQ +
	 * DMA callback), so the check-and-complete has to be serialised: done
	 * under done_lock so a request is completed exactly once, never twice
	 * (which corrupts the MMC core) and never zero times.
	 */
	spin_lock_irqsave(&host->done_lock, flags);

	mrq = host->mrq;
	stat = atomic_read(&host->stat);
	if (!mrq || (stat & SDHC_FULL_DONE)) {
		spin_unlock_irqrestore(&host->done_lock, flags);
		return;
	}

	expected = SDHC_CMD_DONE |
		(mrq->data ? (SDHC_SD_DONE | SDHC_DMAC_DONE) : 0);

	/*
	 * Complete once all expected bits are set; tolerate extra bits. An exact
	 * match wrongly hangs if the controller raises a stray flag (e.g. it
	 * asserts DATA_END on long R2 responses like CMD2/CMD9, setting SD_DONE
	 * on a command with no data phase).
	 */
	if ((stat & expected) != expected && err >= 0) {
		dev_dbg(host->dev,
			 "SDHC WAIT: cmd=%u stat=%08x expected=%08x missing=%08x bytes=%zu cookie=%d\n",
			 mrq->cmd ? mrq->cmd->opcode : 0xff,
			 stat, expected, expected & ~stat,
			 mrq->data ? (size_t)mrq->data->blksz * mrq->data->blocks : 0,
			 host->dma_cookie);
		spin_unlock_irqrestore(&host->done_lock, flags);
		return;
	}

	atomic_or(SDHC_FULL_DONE, &host->stat); // mark as fully processed

	if (err < 0 && mrq->cmd)
		mrq->cmd->error = err;

	host->mrq = NULL;

	spin_unlock_irqrestore(&host->done_lock, flags);

	if (host->fifo_addr == 0x10300000)
		dev_dbg(host->dev,
			 "SDHC COMPLETE: cmd=%u arg=%08x retries=%u result=%d stat=%08x expected=%08x bytes=%u/%zu cmd_err=%d data_err=%d\n",
			 mrq->cmd ? mrq->cmd->opcode : 0xff,
			 mrq->cmd ? mrq->cmd->arg : 0,
			 mrq->cmd ? mrq->cmd->retries : 0,
			 err, stat, expected,
			 mrq->data ? mrq->data->bytes_xfered : 0,
			 mrq->data ? (size_t)mrq->data->blksz * mrq->data->blocks : 0,
			 mrq->cmd ? mrq->cmd->error : 0,
			 mrq->data ? mrq->data->error : 0);

	/*
	 * Done outside done_lock and safe because we own the request
	 * (SDHC_FULL_DONE claimed above): on error a pending DMA may still be
	 * outstanding, tear it down; on a successful read, copy the freshly
	 * DMA'd data out of the uncached bounce into the request.
	 */
	if (mrq->data) {
		struct mmc_data *data = mrq->data;

		if (err < 0) {
			if (!host->pio_active)
				dmaengine_terminate_async(host->dma_chan);
		} else if (data->flags & MMC_DATA_READ) {
			sg_copy_from_buffer(data->sg, data->sg_len,
					    host->bounce,
					    (size_t)data->blksz * data->blocks);
		}
		host->pio_active = false;
	}

	mmc_request_done(host->mmc, mrq);
}

static void ctr_sdhc_respend_irq(struct ctr_sdhc *host, u32 irqstat)
{
	struct mmc_request *mrq = host->mrq;
	struct mmc_command *cmd;

	if (!mrq)
		return;

	cmd = mrq->cmd;

	if (!(irqstat & SDHC_STAT_CMDRESPEND))
		return;

	if (!cmd) {
		dev_err(host->dev, "spurious CMD IRQ: got end of response "
			"but no command is active\n");
		return;
	}

	if (cmd->flags & MMC_RSP_PRESENT) {
		/* use the response captured in hard-IRQ context */
		u32 *respbuf = host->hardirq_resp;

		if (cmd->flags & MMC_RSP_136) { /* 136bit response, fill 32 */
			u32 *resp = cmd->resp;

			resp[0] = (respbuf[3] << 8) | (respbuf[2] >> 24);
			resp[1] = (respbuf[2] << 8) | (respbuf[1] >> 24);
			resp[2] = (respbuf[1] << 8) | (respbuf[0] >> 24);
			resp[3] = respbuf[0] << 8;
		} else { /* plain 32 bit response */
			cmd->resp[0] = respbuf[0];
		}
	}

	host->app_cmd_pending = cmd->opcode == MMC_APP_CMD &&
				!!(cmd->resp[0] & R1_APP_CMD);
	if (cmd->opcode == MMC_APP_CMD && host->fifo_addr == 0x10300000)
		dev_warn(host->dev, "CMD55 response=%08x APP_CMD=%u\n",
			 cmd->resp[0], host->app_cmd_pending);
	dev_dbg(host->dev, "command IRQ complete %d %d %x\n", cmd->opcode,
		cmd->error, cmd->flags);

	atomic_or(SDHC_CMD_DONE, &host->stat);
}

static int ctr_sdhc_card_hotplug_irq(struct ctr_sdhc *host, u32 irqstat)
{
	if (irqstat & SDHC_STAT_CARDREMOVE)
		dev_dbg(host->dev, "card removed\n");
	else if (irqstat & SDHC_STAT_CARDINSERT)
		dev_dbg(host->dev, "card inserted\n");
	else
		return 0;

	/* finish any pending requests and do a full hw reset */
	ctr_sdhc_reset(host);
	if (!(irqstat & SDHC_STAT_CARDPRESENT)) {
		ctr_sdhc_check_done(host, -ENOMEDIUM);
	}
	mmc_detect_change(host->mmc, 1);
	return 1;
}

static void ctr_sdhc_pio_transfer_irq(struct ctr_sdhc *host,
				     u32 irqstat)
{
	struct mmc_data *data;
	size_t remaining, chunk;
	u8 *buffer;
	bool read;

	if (!host->pio_active || !host->mrq || !host->mrq->data)
		return;

	data = host->mrq->data;
	read = !!(data->flags & MMC_DATA_READ);

	if (read) {
		if (!(irqstat & SDHC_STAT_RX_READY))
			return;
	} else {
		if (!(irqstat & SDHC_STAT_TX_REQUEST))
			return;
	}

	if (host->pio_bytes >= host->pio_len)
		return;

	remaining = host->pio_len - host->pio_bytes;
	chunk = min_t(size_t, data->blksz, remaining);
	buffer = (u8 *)host->bounce + host->pio_bytes;

	if (read)
		ioread16_rep(host->regs + SDHC_DATA16_FIFO_PORT,
			     buffer, chunk / 2);
	else
		iowrite16_rep(host->regs + SDHC_DATA16_FIFO_PORT,
			      buffer, chunk / 2);

	host->pio_bytes += chunk;

	dev_dbg(host->dev, "SDHC PIO: %s %zu/%zu bytes\n",
		 read ? "RX" : "TX", host->pio_bytes, host->pio_len);

	if (host->pio_bytes == host->pio_len) {
		data->bytes_xfered = host->pio_len;
		data->error = 0;
		dev_dbg(host->dev,
			 "SDHC PIO FINAL: irq=%08X raw=%08X B16=%04X/%04X B32=%04X/%04X STOP=%04X\n",
			 irqstat, ctr_sdhc_irqstat_get(host),
			 ctr_sdhc_reg16_get(host, SDHC_DATA16_BLK_LEN),
			 ctr_sdhc_reg16_get(host, SDHC_DATA16_BLK_CNT),
			 ctr_sdhc_reg16_get(host, SDHC_DATA32_BLK_LEN),
			 ctr_sdhc_reg16_get(host, SDHC_DATA32_BLK_CNT),
			 ctr_sdhc_reg16_get(host, SDHC_STOP_INTERNAL));
		atomic_or(SDHC_DMAC_DONE, &host->stat);
	}
}

static void ctr_sdhc_dataend_irq(struct ctr_sdhc *host, u32 irqstat)
{
	if (irqstat & SDHC_STAT_DATA_END) {
		// mark the SD data xfer as done
		if (host->fifo_addr == 0x10300000)
			dev_dbg(host->dev,
				 "SDHC DATA_END RECEIVED: irq=%08X pio=%zu/%zu\n",
				 irqstat, host->pio_bytes, host->pio_len);
		atomic_or(SDHC_SD_DONE, &host->stat);
	}
}

/*
 * Hard-IRQ handler: runs immediately when the controller raises the IRQ, so it
 * captures the command response while it is still valid (the response
 * registers appear to only hold data briefly after the response arrives - a
 * delayed threaded read gets all zeroes). The heavy lifting stays in the
 * thread below.
 */
static irqreturn_t ctr_sdhc_irq_primary(int irq, void *data)
{
	struct ctr_sdhc *host = data;

	host->hardirq_irqstat = ctr_sdhc_irqstat_get(host);
	host->hardirq_resp[0] = ctr_sdhc_reg32_get(host, SDHC_CMD_RESPONSE);
	host->hardirq_resp[1] = ctr_sdhc_reg32_get(host, SDHC_CMD_RESPONSE + 4);
	host->hardirq_resp[2] = ctr_sdhc_reg32_get(host, SDHC_CMD_RESPONSE + 8);
	host->hardirq_resp[3] = ctr_sdhc_reg32_get(host, SDHC_CMD_RESPONSE + 12);

	return IRQ_WAKE_THREAD;
}


static atomic_t ctr_sdhc_failure_summary_printed = ATOMIC_INIT(0);
static atomic_t ctr_sdhc_cd_report_count = ATOMIC_INIT(0);
static atomic_t ctr_sdhc_cmd8_timeout_printed = ATOMIC_INIT(0);

static void ctr_sdhc_report_failure(struct ctr_sdhc *host,
				    u32 irqstat, int error)
{
	struct mmc_command *cmd = host->mrq ? host->mrq->cmd : NULL;

	if (host->fifo_addr != 0x10300000 || !cmd)
		return;

	if (error == -ETIMEDOUT) {
		if (cmd->opcode == SD_IO_RW_DIRECT) {
			dev_warn(host->dev,
				"SDHC-EXPECTED-PROBE-TIMEOUT CMD52 ARG=%08x\n",
				cmd->arg);
			return;
		}
		if (cmd->opcode == 8 && !host->mrq->data) {
			if (!atomic_cmpxchg(&ctr_sdhc_cmd8_timeout_printed, 0, 1))
				dev_warn(host->dev,
					"SDHC-CMD8-TIMEOUT ARG=%08x; continuing probe\n",
					cmd->arg);
			return;
		}
		if (cmd->opcode == SD_IO_SEND_OP_COND ||
		    cmd->opcode == MMC_SEND_OP_COND)
			return;
	}

	if (atomic_cmpxchg(&ctr_sdhc_failure_summary_printed, 0, 1))
		return;

	dev_err(host->dev, "SDHC FAILURE SUMMARY\n");
	dev_err(host->dev, "CMD=%u ARG=%08x ERROR=%d\n",
		cmd->opcode, cmd->arg, error);
	dev_err(host->dev, "IRQ=%08x HW=%08x\n",
		irqstat, ctr_sdhc_reg32_get(host, SDHC_ERROR_STATUS));
	dev_err(host->dev, "CMDREG=%04x PORT=%u CLK=%04x\n",
		ctr_sdhc_reg16_get(host, SDHC_CMD),
		ctr_sdhc_reg16_get(host, SDHC_CARD_PORTSEL),
		ctr_sdhc_reg16_get(host, SDHC_CARD_CLKCTL));
	dev_err(host->dev, "OPT=%04x STOP=%04x FLAGS=%08x\n",
		ctr_sdhc_reg16_get(host, SDHC_CARD_OPTION),
		ctr_sdhc_reg16_get(host, SDHC_STOP_INTERNAL), cmd->flags);
	dev_err(host->dev, "RESP0=%08x RESP1=%08x\n",
		host->hardirq_resp[0], host->hardirq_resp[1]);
	dev_err(host->dev, "RESP2=%08x RESP3=%08x\n",
		host->hardirq_resp[2], host->hardirq_resp[3]);
}

static irqreturn_t ctr_sdhc_irq_thread(int irq, void *data)
{
	struct ctr_sdhc *host = data;
	u32 irqstat;
	int loops = 0;
	int max_loops = 64;

	mutex_lock(&host->lock);

	if (host->fifo_addr == 0x10322000 &&
	    host->mrq && host->mrq->cmd &&
	    host->mrq->cmd->opcode == SD_IO_RW_EXTENDED) {
		static atomic_t cmd53_irq_count = ATOMIC_INIT(0);
		int n = atomic_inc_return(&cmd53_irq_count);

		if (n <= 8)
			dev_dbg(host->dev,
				 "SDIO CMD53 IRQ #%d: HARD=%08X CURRENT=%08X RESP=%08X/%08X ERR=%08X CMD=%04X FIFO32=%04X DATA_CTL=%04X\n",
				 n, host->hardirq_irqstat,
				 ctr_sdhc_irqstat_get(host),
				 host->hardirq_resp[0], host->hardirq_resp[1],
				 ctr_sdhc_reg32_get(host, SDHC_ERROR_STATUS),
				 ctr_sdhc_reg16_get(host, SDHC_CMD),
				 ctr_sdhc_reg16_get(host, SDHC_DATA32_CTL),
				 ctr_sdhc_reg16_get(host, SDHC_DATA_CTL));
	}

	if (host->pio_active && host->mrq && host->mrq->data &&
	    host->mrq->data->blksz)
		max_loops = (host->pio_len + host->mrq->data->blksz - 1) /
			    host->mrq->data->blksz + 8;

	/*
	 * Drain the controller status in a loop. The IRQ line is level-style
	 * (asserted while any status bit is set) but wired as EDGE_RISING at
	 * the GIC, so a status bit that sets after we ack - without the line
	 * dipping low - raises no fresh edge and its event would be lost,
	 * hanging the request. Looping until the status reads clear catches
	 * bits that appear while we are still processing.
	 */
	while ((irqstat = (ctr_sdhc_irqstat_get(host) & (SDHC_IRQMASK | SDHC_STAT_RX_READY | SDHC_STAT_TX_REQUEST))) != 0) {
		int error = 0;

		dev_dbg(host->dev, "IRQ status: %x\n", irqstat);

		if (host->fifo_addr == 0x10322000) {
			static atomic_t wifi_irq_report_count = ATOMIC_INIT(0);
			int n = atomic_inc_return(&wifi_irq_report_count);

			if (n <= 8)
				dev_dbg(host->dev,
					 "SDIO DATA32 SNAPSHOT #%d: IRQ=%08X RAW=%08X CMD=%04X DATA_CTL=%04X DATA32_IRQ=%04X B32_LEN=%04X B32_CNT=%04X ERR=%08X STOP=%04X CLK=%04X\n",
					 n, irqstat, ctr_sdhc_irqstat_get(host),
					 ctr_sdhc_reg16_get(host, SDHC_CMD),
					 ctr_sdhc_reg16_get(host, SDHC_DATA_CTL),
					 ctr_sdhc_reg16_get(host, SDHC_DATA32_CTL),
					 ctr_sdhc_reg16_get(host, SDHC_DATA32_BLK_LEN),
					 ctr_sdhc_reg16_get(host, SDHC_DATA32_BLK_CNT),
					 ctr_sdhc_reg32_get(host, SDHC_ERROR_STATUS),
					 ctr_sdhc_reg16_get(host, SDHC_STOP_INTERNAL),
					 ctr_sdhc_reg16_get(host, SDHC_CARD_CLKCTL));
		}

		ctr_sdhc_irqstat_ack(host, irqstat);

		if (++loops > max_loops) {
			dev_err(host->dev,
				"stuck IRQ (status %08X), bailing after %d passes (limit %d, PIO=%zu/%zu)\n",
				irqstat, loops, max_loops,
				host->pio_bytes, host->pio_len);
			break;
		}

		/* handle any pending hotplug events */
		if (ctr_sdhc_card_hotplug_irq(host, irqstat))
			continue;

		/* nothing else to do without an active request */
		if (host->mrq == NULL)
			continue;

		if (irqstat & SDHC_ERR_CMD_TIMEOUT) {
			/* timeouts are expected during probing (e.g. CMD5 on a
			 * non-SDIO card), so don't log them */
			error = -ETIMEDOUT;
		} else if (irqstat & SDHC_ERR_CRC_FAIL) {
			error = -EILSEQ;
		} else if (irqstat & SDHC_ERRMASK) {

			error = -EIO;
		}

		if (error) {
			/*
			 * Complete with the error immediately instead of leaving
			 * the request pending until the MMC core's software
			 * timeout fires (check_done records the error).
			 */
			ctr_sdhc_report_failure(host, irqstat, error);
			ctr_sdhc_check_done(host, error);
			continue;
		}

		ctr_sdhc_pio_transfer_irq(host, irqstat);
		ctr_sdhc_respend_irq(host, irqstat);
		ctr_sdhc_dataend_irq(host, irqstat);
		ctr_sdhc_check_done(host, 0);
	}

	mutex_unlock(&host->lock);
	return IRQ_HANDLED;
}


/** Set clock and power state */
static void ctr_sdhc_set_ios(struct mmc_host *mmc, struct mmc_ios *ios)
{
	struct ctr_sdhc *host = mmc_priv(mmc);
	mutex_lock(&host->lock);
	__ctr_sdhc_set_ios(host, ios);
	mutex_unlock(&host->lock);
}


/** Write-Protect & Card Detect handling */
static int ctr_sdhc_get_ro(struct mmc_host *mmc)
{
	struct ctr_sdhc *host = mmc_priv(mmc);
	return !(ctr_sdhc_irqstat_get(host) & SDHC_STAT_WRITEPROT);
}

static int ctr_sdhc_get_cd(struct mmc_host *mmc)
{
	struct ctr_sdhc *host = mmc_priv(mmc);
	u32 stat = ctr_sdhc_irqstat_get(host);
	int present = !!(stat &
		(SDHC_STAT_CARDPRESENT | SDHC_STAT_CARDPRESENT_A));

	if (atomic_inc_return(&ctr_sdhc_cd_report_count) <= 4)
		dev_dbg(host->dev,
			"SDHC get_cd: IRQ_STAT=%08X present=%d PORTSEL=%04X CLKCTL=%04X\n",
			stat, present,
			ctr_sdhc_reg16_get(host, SDHC_CARD_PORTSEL),
			ctr_sdhc_reg16_get(host, SDHC_CARD_CLKCTL));
	return present;
}

static void ctr_sdhc_dma_callback(void *async_param)
{
	struct ctr_sdhc *host = async_param;
	struct mmc_data *data;
	unsigned long flags;

	/*
	 * Read the active request under done_lock - the threaded IRQ handler may
	 * be completing and clearing host->mrq concurrently. The callback only
	 * fires on completion, so treat the transfer as successful.
	 */
	spin_lock_irqsave(&host->done_lock, flags);
	data = host->mrq ? host->mrq->data : NULL;
	if (data) {
		data->bytes_xfered = data->blocks * data->blksz;
		data->error = 0;
	}
	spin_unlock_irqrestore(&host->done_lock, flags);

	if (!data)
		return;

	dev_dbg(host->dev, "SDHC DMA callback fired: cookie=%d bytes=%u\n",
		 host->dma_cookie, data->bytes_xfered);
	atomic_or(SDHC_DMAC_DONE, &host->stat);
	ctr_sdhc_check_done(host, 0);
}


/** Data and command request issuing */
static int ctr_sdhc_start_data(struct ctr_sdhc *host, struct mmc_data *data)
{
	struct dma_slave_config dmacfg = {};
	struct dma_chan *dma = host->dma_chan;
	int config_err;
	size_t len = (size_t)data->blksz * data->blocks;

	/*
	 * Stage every transfer through the uncached bounce buffer (see struct
	 * ctr_sdhc): on this non-snooping ARM11 MPCore, DMAing straight into the
	 * request pages leaves stale/garbage data in whichever core later reads
	 * it, because cache-invalidate maintenance is not broadcast across cores.
	 */
	if (len > host->bounce_size) {
		dev_err(host->dev, "transfer of %zu B exceeds bounce buffer\n",
			len);
		return -EINVAL;
	}

	host->pio_active = false;

	if (host->fifo_addr == 0x10322000 &&
	    atomic_cmpxchg(&ctr_sdhc_cdmactl_reported, 0, 1) == 0)
		ctr_sdhc_enable_cdmactl(host->dev);

	if (host->fifo_addr == 0x10300000) {
		size_t copied;

		if ((len & 1) || (data->blksz & 1))
			return -EINVAL;

		if (data->flags & MMC_DATA_WRITE) {
			copied = sg_copy_to_buffer(data->sg, data->sg_len,
						   host->bounce, len);
			if (copied != len)
				return -EIO;
		}

		ctr_sdhc_reg16_set(host, SDHC_DATA_CTL, 0);
		ctr_sdhc_reg16_set(host, SDHC_DATA32_CTL, 0);
		ctr_sdhc_reg16_set(host, SDHC_DATA16_BLK_LEN, data->blksz);
		ctr_sdhc_reg16_set(host, SDHC_DATA16_BLK_CNT, data->blocks);

		host->pio_len = len;
		host->pio_bytes = 0;
		host->pio_active = true;
		data->bytes_xfered = 0;
		data->error = 0;

		dev_dbg(host->dev,
			 "SDHC PIO start: cmd=%u arg=%08x retries=%u %s len=%zu blksz=%u blocks=%u\n",
			 host->mrq && host->mrq->cmd ? host->mrq->cmd->opcode : 0xff,
			 host->mrq && host->mrq->cmd ? host->mrq->cmd->arg : 0,
			 host->mrq && host->mrq->cmd ? host->mrq->cmd->retries : 0,
			 (data->flags & MMC_DATA_READ) ? "read" : "write",
			 len, data->blksz, data->blocks);
		return 0;
	}

	if (data->flags & MMC_DATA_WRITE) {
		sg_copy_to_buffer(data->sg, data->sg_len, host->bounce, len);
		dmacfg.direction = DMA_MEM_TO_DEV;
	} else {
		dmacfg.direction = DMA_DEV_TO_MEM;
	}

	dmacfg.src_addr_width = DMA_SLAVE_BUSWIDTH_4_BYTES;
	dmacfg.dst_addr_width = DMA_SLAVE_BUSWIDTH_4_BYTES;
	dmacfg.src_maxburst = 1;
	dmacfg.dst_maxburst = 1;
	dmacfg.src_addr = host->fifo_addr;
	dmacfg.dst_addr = host->fifo_addr;
	config_err = dmaengine_slave_config(dma, &dmacfg);
	if (config_err) {
		dev_err(host->dev, "DMA slave configuration failed: %d\n", config_err);
		return config_err;
	}
	dev_dbg(host->dev,
		 "SDHC DMA config: ret=%d dir=%d len=%zu blksz=%u blocks=%u burst=%u/%u\n",
		 config_err, dmacfg.direction, len, data->blksz, data->blocks,
		 dmacfg.src_maxburst, dmacfg.dst_maxburst);

	host->txdesc = dmaengine_prep_slave_single(dma, host->bounce_dma, len,
						   dmacfg.direction,
						   DMA_PREP_INTERRUPT);
	if (!host->txdesc) {
		dev_err(host->dev,
			"failed to create DMA transfer descriptor\n");
		return -ENOMEM;
	}

	host->txdesc->callback = ctr_sdhc_dma_callback;
	host->txdesc->callback_param = host;

	ctr_sdhc_set_blk_len_cnt(host, data->blksz, data->blocks);

	if (host->fifo_addr == 0x10322000) {
		static atomic_t fifo_report_count = ATOMIC_INIT(0);
		u16 fifo_ctl = SDHC_DATA32_CTL_WORD_FIFO_EN |
			       SDHC_DATA32_CTL_WORD_FIFO_CLR;
		int n;

		ctr_sdhc_reg16_set(host, SDHC_DATA32_CTL, fifo_ctl);
		n = atomic_inc_return(&fifo_report_count);
		if (n <= 4)
			dev_dbg(host->dev,
				 "SDIO FIFO rearm #%d: DMA_EXT=%04X FIFO32=%04X B32=%04X/%04X\n",
				 n, ctr_sdhc_reg16_get(host, SDHC_DATA_CTL),
				 ctr_sdhc_reg16_get(host, SDHC_DATA32_CTL),
				 ctr_sdhc_reg16_get(host, SDHC_DATA32_BLK_LEN),
				 ctr_sdhc_reg16_get(host, SDHC_DATA32_BLK_CNT));
	}

	host->dma_cookie = dmaengine_submit(host->txdesc);
	config_err = dma_submit_error(host->dma_cookie);
	if (config_err) {
		dev_err(host->dev, "DMA descriptor submission failed: %d\n", config_err);
		return config_err;
	}
	dev_dbg(host->dev,
		 "SDHC DMA submit: cookie=%d error=%d len=%zu\n",
		 host->dma_cookie, dma_submit_error(host->dma_cookie), len);
	dma_async_issue_pending(dma);
	return 0;
}

static int ctr_sdhc_start_request(struct ctr_sdhc *host,
				struct mmc_request *mrq)
{
	u16 cmd_reg;
	int err, cmd_op;
	struct mmc_data *data = mrq->data;
	struct mmc_command *cmd = mrq->cmd;

	cmd_op = cmd->opcode;
	cmd_reg = cmd_op;

	atomic_set(&host->stat, 0);

	if (cmd_op == MMC_STOP_TRANSMISSION) {
		/*
		 * the hardware supports automatically issuing a
		 * STOP_TRANSMISSION command, so do it and
		 * fake the response to make it look fine
		 */
		unsigned long flags;

		ctr_sdhc_stop_internal_set(host, SDHC_STOP_INTERNAL_ISSUE);

		cmd->resp[0] = cmd->opcode;
		cmd->resp[1] = 0;
		cmd->resp[2] = 0;
		cmd->resp[3] = 0;

		/*
		 * Clear the active request before completing it - this path
		 * fakes the response and never reaches check_done, so without
		 * this host->mrq stays set and every later request gets -EBUSY.
		 */
		spin_lock_irqsave(&host->done_lock, flags);
		host->mrq = NULL;
		spin_unlock_irqrestore(&host->done_lock, flags);

		mmc_request_done(host->mmc, mrq);
		return 0;
	}

	switch (mmc_resp_type(cmd)) {
	case MMC_RSP_NONE:
		cmd_reg |= SDHC_CMDRSP_NONE;
		break;
	case MMC_RSP_R1:
		cmd_reg |= SDHC_CMDRSP_R1;
		break;
	case MMC_RSP_R1B:
		cmd_reg |= SDHC_CMDRSP_R1B;
		break;
	case MMC_RSP_R2:
		cmd_reg |= SDHC_CMDRSP_R2;
		break;
	case MMC_RSP_R3:
		cmd_reg |= SDHC_CMDRSP_R3;
		break;
	default:
		dev_err(host->dev, "Unknown response type %d\n",
			mmc_resp_type(cmd));
		break;
	}

	/* handle SDIO command bits */
	switch(cmd_op) {
	case SD_IO_RW_DIRECT:
	case SD_IO_RW_EXTENDED:
		cmd_reg |= SDHC_CMD_SECURE;
		break;

	default:
		break;
	}

	if (cmd_op != MMC_APP_CMD && host->app_cmd_pending) {
		cmd_reg |= SDHC_CMDTYPE_APP;
		host->app_cmd_pending = false;
		if (host->fifo_addr == 0x10300000)
			dev_warn(host->dev, "CMD55 accepted; sending ACMD%u\n",
				 cmd_op);
	}

	/* start the data transfer if needed */
	if (data) {
		cmd_reg |= SDHC_CMD_DATA_XFER;

		if (data->blocks > 1) {
			err = ctr_sdhc_stop_internal_set(host,
				SDHC_STOP_INTERNAL_ENABLE);
			if (err)
				return err;

			cmd_reg |= SDHC_CMD_DATA_MULTI;
		}

		if (data->flags & MMC_DATA_READ)
			cmd_reg |= SDHC_CMD_DATA_READ;

		err = ctr_sdhc_start_data(host, data);
		if (err)
			return err;
	}

	dev_dbg(host->dev, "send cmd: %d arg %08X\n", cmd->opcode, cmd->arg);

	return ctr_sdhc_send_cmdarg(host, cmd_reg, cmd->arg);
}

static void ctr_sdhc_request(struct mmc_host *mmc, struct mmc_request *mrq)
{
	struct mmc_command *cmd = mrq->cmd;
	struct ctr_sdhc *host = mmc_priv(mmc);

	mutex_lock(&host->lock);
	/*
	 * A soldered, non-removable SDIO card (the AR6014 WiFi) may never assert
	 * the controller's card-present bit, so only gate on card-detect for
	 * genuinely removable hosts - otherwise every command is rejected with
	 * -ENOMEDIUM and the card never enumerates.
	 */
	if (!(mmc->caps & MMC_CAP_NONREMOVABLE) && ctr_sdhc_get_cd(mmc) <= 0) {
		/* card not present, immediately return an error */
		cmd->error = -ENOMEDIUM;
	} else if (host->mrq != NULL) {
		/* already another request in progrsss */
		cmd->error = -EBUSY;
	} else {
		host->mrq = mrq;
		cmd->error = ctr_sdhc_start_request(host, mrq);
	}

	if (cmd->error) {
		// finish early if there was an error during setup
		mmc_request_done(mmc, mrq);
	}
	mutex_unlock(&host->lock);
}


/*
 * In-band SDIO IRQ support (DAT1 card interrupt, the second GIC line).
 *
 * The card holds DAT1 low until the SDIO function driver (ath6kl) services
 * the interrupt, which the mmc core does asynchronously from sdio_irq_work.
 * If we left the controller IRQ enabled across that window it would fire
 * continuously (the storm that forced polling before), so this uses the
 * MMC_CAP2_SDIO_IRQ_NOTHREAD model: the hard handler masks the card IRQ and
 * signals the core, and ack_sdio_irq re-arms it once the function is serviced.
 */
static irqreturn_t ctr_sdhc_sdio_irq(int irq, void *data)
{
	struct ctr_sdhc *host = data;
	u16 stat;

	spin_lock(&host->sdio_lock);
	stat = ctr_sdhc_reg16_get(host, SDHC_CARD_IRQ_STAT);
	if (!(stat & 1)) {
		spin_unlock(&host->sdio_lock);
		return IRQ_NONE;
	}

	/* disarm before acking, or DAT1-still-low immediately re-triggers */
	ctr_sdhc_sdioirq_arm(host, false);
	ctr_sdhc_reg16_set(host, SDHC_CARD_IRQ_STAT, stat & ~1);
	spin_unlock(&host->sdio_lock);

	sdio_signal_irq(host->mmc);
	return IRQ_HANDLED;
}

static void ctr_sdhc_enable_sdio_irq(struct mmc_host *mmc, int enable)
{
	struct ctr_sdhc *host = mmc_priv(mmc);
	unsigned long flags;

	spin_lock_irqsave(&host->sdio_lock, flags);
	ctr_sdhc_sdioirq_arm(host, enable);
	spin_unlock_irqrestore(&host->sdio_lock, flags);
}

static void ctr_sdhc_ack_sdio_irq(struct mmc_host *mmc)
{
	struct ctr_sdhc *host = mmc_priv(mmc);
	unsigned long flags;

	/*
	 * Just re-arm. The card IRQ line is level-triggered, so if the card is
	 * still (or again) asserting DAT1 the interrupt simply re-fires once we
	 * unmask - no need to poll the status and re-signal by hand.
	 */
	spin_lock_irqsave(&host->sdio_lock, flags);
	ctr_sdhc_sdioirq_arm(host, true);
	spin_unlock_irqrestore(&host->sdio_lock, flags);
}

static const struct mmc_host_ops ctr_sdhc_ops = {
	.request	= ctr_sdhc_request,
	.set_ios	= ctr_sdhc_set_ios,
	.get_ro		= ctr_sdhc_get_ro,
	.get_cd		= ctr_sdhc_get_cd,
	.enable_sdio_irq = ctr_sdhc_enable_sdio_irq,
	.ack_sdio_irq	= ctr_sdhc_ack_sdio_irq,
};

static int ctr_sdhc_probe(struct platform_device *pdev)
{
	int err;
	struct clk *sdclk;
	struct device *dev;
	struct mmc_host *mmc;
	unsigned long clkrate;
	struct ctr_sdhc *host;

	dev = &pdev->dev;

	sdclk = devm_clk_get(dev, NULL);
	if (IS_ERR(sdclk)) {
		dev_err(dev, "no clock provided\n");
		return PTR_ERR(sdclk);
	}

	err = clk_prepare_enable(sdclk);
	if (err)
		return err;

	clkrate = clk_get_rate(sdclk);
	if (!clkrate)
		return -EINVAL;

	mmc = mmc_alloc_host(sizeof(struct ctr_sdhc), dev);
	if (!mmc)
		return -ENOMEM;

	host = mmc_priv(mmc);
	platform_set_drvdata(pdev, host);

	/* set up host data */
	if (of_property_read_u32(dev->of_node, "fifo-addr", &host->fifo_addr)) {
		err = -EINVAL;
		goto free_mmc;
	}

	host->dev = dev;
	host->mmc = mmc;
	host->sdclk = sdclk;

	host->dma_chan = dma_request_chan(dev, "fifo");
	if (IS_ERR(host->dma_chan)) {
		dev_err(dev, "failed to get DMA channel\n");
		err = PTR_ERR(host->dma_chan);
		goto free_mmc;
	}

	host->regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(host->regs)) {
		err = PTR_ERR(host->regs);
		goto free_dmachan;
	}

	/* uncached DMA staging buffer (see struct ctr_sdhc / ctr_sdhc_start_data) */
	host->bounce_size = CTR_SDHC_BOUNCE_SIZE;
	err = ctr_sdhc_alloc_dma_buf(dev, host);
	if (err) {
		dev_err(dev, "failed to allocate PL330 DMA bounce buffer: %d\n", err);
		goto free_dmachan;
	}

	mmc->ops = &ctr_sdhc_ops;
	mmc->caps = MMC_CAP_4_BIT_DATA | MMC_CAP_MMC_HIGHSPEED |
		    MMC_CAP_SD_HIGHSPEED | MMC_CAP_SDIO_IRQ;
	/*
	 * The in-band SDIO IRQ is delivered on its own GIC line and serviced
	 * out of line by the mmc core; use the no-thread model so the hard
	 * handler can mask the card IRQ until ack_sdio_irq re-arms it, which
	 * is what keeps it from storming (see ctr_sdhc_sdio_irq).
	 */
	mmc->caps2 = MMC_CAP2_SDIO_IRQ_NOTHREAD;
	if (host->fifo_addr == 0x10322000) {
		mmc->pm_caps = MMC_PM_KEEP_POWER | MMC_PM_WAKE_SDIO_IRQ;
		err = devm_device_init_wakeup(dev);
		if (err)
			goto free_dmachan;
	}
	mmc->ocr_avail = MMC_VDD_32_33 | MMC_VDD_33_34;

	mmc->max_blk_size = 0x200;
	/* every transfer is staged through the fixed-size bounce buffer */
	mmc->max_blk_count = CTR_SDHC_BOUNCE_SIZE / mmc->max_blk_size;

	mmc->f_max = clkrate / 2;
	mmc->f_min = clkrate / 512;

	mmc->max_segs = 1;
	mmc->max_seg_size = CTR_SDHC_BOUNCE_SIZE;
	mmc->max_req_size = CTR_SDHC_BOUNCE_SIZE;

	err = mmc_of_parse(mmc);
	if (err < 0)
		goto free_dmachan;

	mutex_init(&host->lock);
	spin_lock_init(&host->done_lock);
	spin_lock_init(&host->sdio_lock);

	ctr_sdhc_reset(host);

	err = devm_request_threaded_irq(dev, platform_get_irq(pdev, 0),
					ctr_sdhc_irq_primary, ctr_sdhc_irq_thread,
					IRQF_ONESHOT, dev_name(dev), host);
	if (err)
		goto free_mmc;

	/*
	 * The DAT1 card interrupt (second GIC line): a light hard handler that
	 * masks and hands off to the mmc core (see ctr_sdhc_sdio_irq).
	 * Retain the IRQ number for NWM SDIO wake configuration.
	 */
	host->sdio_irq = platform_get_irq(pdev, 1);
	if (host->sdio_irq < 0) {
		err = host->sdio_irq;
		goto free_mmc;
	}

	err = devm_request_irq(dev, host->sdio_irq, ctr_sdhc_sdio_irq, 0,
			       dev_name(dev), host);
	if (err)
		goto free_mmc;

	mmc_add_host(mmc);
	dev_info(dev, "SDHC host registered: fifo=%08X f_min=%u f_max=%u OCR=%08X\n",
		host->fifo_addr, mmc->f_min, mmc->f_max, mmc->ocr_avail);


	pm_suspend_ignore_children(&pdev->dev, 1);
	return 0;

free_dmachan:
	dma_release_channel(host->dma_chan);

free_mmc:
	mmc_free_host(mmc);
	return err;
}

static const struct of_device_id ctr_sdhc_of_match[] = {
	{ .compatible = "nintendo," DRIVER_NAME },
	{},
};
MODULE_DEVICE_TABLE(of, ctr_sdhc_of_match);

#ifdef CONFIG_PM_SLEEP
static int ctr_sdhc_suspend(struct device *dev)
{
	struct ctr_sdhc *host = dev_get_drvdata(dev);
	struct mmc_host *mmc = host->mmc;
	int ret;

	/* Only the NWM/Wi-Fi controller has a DAT1 wake connection. */
	if (host->fifo_addr != 0x10322000 || !device_may_wakeup(dev))
		return 0;

	/* The SDIO function driver must have requested both suspend features. */
	if ((mmc->pm_flags & (MMC_PM_KEEP_POWER | MMC_PM_WAKE_SDIO_IRQ)) !=
	    (MMC_PM_KEEP_POWER | MMC_PM_WAKE_SDIO_IRQ))
		return 0;

	ret = enable_irq_wake(host->sdio_irq);
	if (ret) {
		dev_err(dev, "failed to enable SDIO DAT1 wake IRQ: %d\n", ret);
		return ret;
	}

	host->sdio_irq_wake_enabled = true;
	dev_dbg(dev, "SDIO DAT1 IRQ armed as a system wake source\n");
	return 0;
}

static int ctr_sdhc_resume(struct device *dev)
{
	struct ctr_sdhc *host = dev_get_drvdata(dev);
	int ret;

	if (!host->sdio_irq_wake_enabled)
		return 0;

	ret = disable_irq_wake(host->sdio_irq);
	if (ret) {
		dev_err(dev, "failed to disable SDIO DAT1 wake IRQ: %d\n", ret);
		return ret;
	}

	host->sdio_irq_wake_enabled = false;
	dev_dbg(dev, "SDIO DAT1 wake IRQ disarmed\n");
	return 0;
}

static const struct dev_pm_ops ctr_sdhc_pm_ops = {
	SET_SYSTEM_SLEEP_PM_OPS(ctr_sdhc_suspend, ctr_sdhc_resume)
};
#define CTR_SDHC_PM_OPS (&ctr_sdhc_pm_ops)
#else
#define CTR_SDHC_PM_OPS NULL
#endif

static struct platform_driver ctr_sdhc_driver = {
	.probe = ctr_sdhc_probe,

	.driver = {
		.name = DRIVER_NAME,
		.owner = THIS_MODULE,
		.of_match_table = of_match_ptr(ctr_sdhc_of_match),
		.pm = CTR_SDHC_PM_OPS,
	},
};

module_platform_driver(ctr_sdhc_driver);

MODULE_DESCRIPTION("Nintendo 3DS SDHC driver");
MODULE_AUTHOR("Santiago Herrera");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:" DRIVER_NAME);
