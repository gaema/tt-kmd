// SPDX-FileCopyrightText: © 2024 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt
#include <linux/bitfield.h>
#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/bsearch.h>
#include <linux/slab.h>
#include <linux/jiffies.h>
#include <linux/delay.h>
#include <linux/io-64-nonatomic-lo-hi.h>

#include "blackhole.h"
#include "enumerate.h"	// PCI_VENDOR_ID_TENSTORRENT
#include "pcie.h"
#include "module.h"
#include "msgqueue.h"
#include "tlb.h"
#include "telemetry.h"

#define MAX_MRRS 4096

#define TLB_2M_WINDOW_COUNT 202
#define TLB_2M_SHIFT 21
#define TLB_2M_WINDOW_SIZE (1 << TLB_2M_SHIFT)
#define TLB_2M_WINDOW_MASK (TLB_2M_WINDOW_SIZE - 1)

#define TLB_4G_WINDOW_COUNT 8	// NB: Not all are guaranteed to be exposed in BAR4; see blackhole_init().
#define TLB_4G_SHIFT 32
#define TLB_4G_WINDOW_SIZE (1UL << TLB_4G_SHIFT)
#define TLB_4G_WINDOW_MASK (TLB_4G_WINDOW_SIZE - 1)

#define TLB_REG_SIZE 12	// Same for 2M and 4G
#define TLB_TOTAL_WINDOW_COUNT (TLB_2M_WINDOW_COUNT + TLB_4G_WINDOW_COUNT)

#define TLB_REGS_START 0x1FC00000   // BAR0
#define TLB_REGS_LEN 0x00001000     // Covers all TLB registers

#define TLB_STRIDED_COUNT 32	// First 32 2M windows support non-rectangular multicast patterns
#define TLB_STRIDED_REG_SIZE 4
#define TLB_STRIDED_REGS_OFFSET (TLB_TOTAL_WINDOW_COUNT * TLB_REG_SIZE)

#define KERNEL_TLB_INDEX (TLB_2M_WINDOW_COUNT - 1)	// Last 2M window is ours
#define KERNEL_TLB_START (KERNEL_TLB_INDEX * TLB_2M_WINDOW_SIZE)
#define KERNEL_TLB_LEN TLB_2M_WINDOW_SIZE

#define NOC2AXI_CFG_START 0x1FD00000
#define NOC2AXI_CFG_LEN 0x00100000
#define NOC_ID_OFFSET 0x4044
#define NOC_STATUS_OFFSET 0x4200
#define NOC1_NOC2AXI_OFFSET 0x10000

// this points to outbound NOC_TLB_62 configured by CMFW
#define PCIE_DBI_ADDR 0xF800000000000000ULL

// PCI subsystem device IDs for Blackhole cards
#define PCI_SUBSYSTEM_DEVICE_GALAXY	0x0047

// ARC owns telemetry
#define ARC_X 8
#define ARC_Y 0
#define RESET_SCRATCH(N) (0x80030400 + ((N) * 4))
#define ARC_TELEMETRY_PTR RESET_SCRATCH(13)
#define ARC_TELEMETRY_DATA RESET_SCRATCH(12)

// ARC FW has a messaging interface, see msgqueue.c in tt-zephyr-platforms.git
#define ARC_MSG_QCB_PTR RESET_SCRATCH(11) // Message Queue Control Block
#define ARC_MSI_FIFO 0x800B0000           // Write 0 to trigger the ARC message queue processor
#define ARC_MSG_READY_MS 500              // Wait this long for ARC to be ready for message queue operations
// How long ARC_BOOT_STATUS may read all-ones CONTINUOUSLY before the device is
// declared dead on the latch-neutral poll path.  Must exceed the worst real ARC
// init by a wide margin: measured worst post-reset init is 35.9 s (host-observed,
// from an Aug-2026 DMC/ARC boot-guard audit),
// so 120 s is ~3.3x that.  Overshooting only delays fencing a dead die;
// undershooting fences a healthy one that is still booting, which is the exact
// regression this whole path exists to avoid.
#define BH_ARC_ALLONES_DEAD_MS 120000
#define ARC_MSG_TYPE_ASIC_STATE0 0xA0
#define ARC_MSG_TYPE_ASIC_STATE3 0xA3
#define ARC_MSG_TYPE_SET_WDT_TIMEOUT 0xC1
#define ARC_MSG_TYPE_TRIGGER_RESET 0x56
#define ARC_MSG_TYPE_POWER_SETTING 0x21
#define ARC_MSG_TYPE_TEST 0x90
#define ARC_MSG_TYPE_FW_LOG 0xC7          // TT_SMC_MSG_TT_PCIE_LOG
// Re-initialize the Tensix grid + NoC (ClearNocTranslation + NocInit +
// TensixInit in CMFW).  Reachable over the ARC message queue only while the
// ARC + NoC are alive.  See tt-zephyr-platforms reset.c:ReinitTensix.
#define ARC_MSG_TYPE_REINIT_TENSIX 0x20
#define ARC_BOOT_STATUS RESET_SCRATCH(2)
#define ARC_BOOT_STATUS_READY_FOR_MSG 0x1
#define ARC_ERROR_STATUS0 RESET_SCRATCH(4)
#define ARC_ERROR_STATUS0_CABLE_FAULT BIT(1)

// Sub-commands carried in byte 1 of the ARC_MSG_TYPE_FW_LOG header.
#define FW_LOG_SUBCMD_SETUP   0x1
#define FW_LOG_SUBCMD_RELEASE 0x2

#define IATU_BASE 0x1000	// Relative to the start of BAR2
#define IATU_OUTBOUND 0
#define IATU_OUTBOUND_REGIONS 16
#define IATU_REGION_STRIDE 0x100
#define IATU_REGION_CTRL_1_OUTBOUND 0x00
#define IATU_REGION_CTRL_2_OUTBOUND 0x04
#define IATU_LOWER_BASE_ADDR_OUTBOUND 0x08
#define IATU_UPPER_BASE_ADDR_OUTBOUND 0x0C
#define IATU_LOWER_LIMIT_ADDR_OUTBOUND 0x10
#define IATU_LOWER_TARGET_ADDR_OUTBOUND 0x14
#define IATU_UPPER_TARGET_ADDR_OUTBOUND 0x18
#define IATU_REGION_CTRL_3_OUTBOUND 0x1C
#define IATU_UPPER_LIMIT_ADDR_OUTBOUND 0x20

// IATU_REGION_CTRL_1_OUTBOUND fields
#define INCREASE_REGION_SIZE (1 << 13)

// IATU_REGION_CTRL_2_OUTBOUND fields
#define REGION_EN (1 << 31)
// Requests the controller's own DMA engine (HDMA) issues pass untranslated. Without it an outbound region also
// translates HDMA reads of host memory whose physical address falls inside the region's window: UMD's sysmem
// hugepage is pinned bottom-up at base 0, so every H2D DMA from a DMA buffer below its size read the hugepage
// instead (wormhole.c sets the same bit).
#define DMA_BYPASS (1 << 27)

#ifndef SZ_1T
#define SZ_1T 0x10000000000ULL
#endif

#define WRITE_IATU_REG(wh_dev, direction, region, reg, value) \
	write_iatu_reg(wh_dev, IATU_##direction, region, \
		       IATU_##reg##_##direction, (value))

static void write_iatu_reg(struct blackhole_device *bh_dev, unsigned direction,
			   unsigned region, unsigned reg, u32 value) {
	u32 offset = IATU_BASE + (2 * region + direction) * IATU_REGION_STRIDE
		   + reg;

	iowrite32(value, bh_dev->bar2_mapping + offset);
}

struct TLB_2M_REG {
	union {
		struct {
			u32 low32;
			u32 mid32;
			u32 high32;
		};
		// packed to make y_start straddle mid32 and high32
		struct __attribute__((packed)) {
			u64 address : 43;
			u64 x_end : 6;
			u64 y_end : 6;
			u64 x_start : 6;
			u64 y_start : 6;
			u64 noc : 2;
			u64 multicast : 1;
			u64 ordering : 2;
			u64 linked : 1;
			u64 use_static_vc : 1;
			u64 stream_header : 1;
			u64 static_vc : 3;
			u64 reserved : 18;
		};
	};
};
static_assert(sizeof(struct TLB_2M_REG) == TLB_REG_SIZE, "TLB_2M_REG size mismatch");

struct TLB_4G_REG {
	union {
		struct {
			u32 low32;
			u32 mid32;
			u32 high32;
		};
		struct __attribute__((packed)) {
			u32 address : 32;
			u32 x_end : 6;
			u32 y_end : 6;
			u32 x_start : 6;
			u32 y_start : 6;
			u32 noc : 2;
			u32 multicast : 1;
			u32 ordering : 2;
			u32 linked : 1;
			u32 use_static_vc : 1;
			u32 stream_header : 1;
			u32 static_vc : 3;
			u32 reserved : 29;
		};
	};
};
static_assert(sizeof(struct TLB_4G_REG) == TLB_REG_SIZE, "TLB_4G_REG size mismatch");

static int blackhole_configure_tlb_2M(struct blackhole_device *bh, int tlb,
				      struct tenstorrent_noc_tlb_config *config)
{
	u8 __iomem *regs = bh->tlb_regs + (tlb * TLB_REG_SIZE);
	struct TLB_2M_REG reg = { 0 };

	// Not possible to program a 2M window that doesn't start on a 2M boundary.
	if (config->addr & TLB_2M_WINDOW_MASK)
		return -EINVAL;

	reg.address = config->addr >> TLB_2M_SHIFT;
	reg.x_end = config->x_end;
	reg.y_end = config->y_end;
	reg.x_start = config->x_start;
	reg.y_start = config->y_start;
	reg.noc = config->noc;
	reg.multicast = config->mcast;
	reg.ordering = config->ordering;
	reg.linked = config->linked;
	reg.use_static_vc = config->static_vc;

	iowrite32(reg.low32, regs + 0);
	iowrite32(reg.mid32, regs + 4);
	iowrite32(reg.high32, regs + 8);

	// Strided TLB configuration is unsupported by the CONFIGURE_TLB API.
	// Write zero to clear any strided configuration set by alternate means.
	if (tlb < TLB_STRIDED_COUNT) {
		u8 __iomem *strided_reg = bh->tlb_regs + TLB_STRIDED_REGS_OFFSET + (tlb * TLB_STRIDED_REG_SIZE);
		iowrite32(0, strided_reg);
	}

	return 0;
}

static int blackhole_configure_tlb_4G(struct blackhole_device *bh, int tlb,
				      struct tenstorrent_noc_tlb_config *config)
{
	u8 __iomem *regs = bh->tlb_regs + (tlb * TLB_REG_SIZE);
	struct TLB_4G_REG reg = { 0 };

	// Not possible to program a 4G window that doesn't start on a 4G boundary.
	if (config->addr & TLB_4G_WINDOW_MASK)
		return -EINVAL;

	reg.address = config->addr >> TLB_4G_SHIFT;
	reg.x_end = config->x_end;
	reg.y_end = config->y_end;
	reg.x_start = config->x_start;
	reg.y_start = config->y_start;
	reg.noc = config->noc;
	reg.multicast = config->mcast;
	reg.ordering = config->ordering;
	reg.linked = config->linked;
	reg.use_static_vc = config->static_vc;

	iowrite32(reg.low32, regs + 0);
	iowrite32(reg.mid32, regs + 4);
	iowrite32(reg.high32, regs + 8);

	return 0;
}

static u8 __iomem *bh_configure_kernel_tlb(struct blackhole_device *bh, u32 x, u32 y, u64 addr, int noc)
{
	struct tenstorrent_noc_tlb_config config = { 0 };
	u64 offset = addr & TLB_2M_WINDOW_MASK;

	config.addr = addr & ~TLB_2M_WINDOW_MASK;
	config.x_end = x;
	config.y_end = y;
	config.ordering	= 1; // strict
	config.noc = noc;

	blackhole_configure_tlb_2M(bh, KERNEL_TLB_INDEX, &config);
	return bh->kernel_tlb + offset;
}

// Independent liveness probe.  Mirrors is_hardware_hung() (wormhole.c:129-138):
// a PCI config read of the vendor ID does not use the NoC/TLB path that is
// suspected dead, and it is the same probe tenstorrent_pci_remove() already
// uses (enumerate.c:430-431) to decide whether the device is still there.
//
// Divergence from Wormhole, deliberate: WH's second half reads SCRATCH_REG(6)
// through a directly-mapped BAR4 window (reset_unit_regs).  Blackhole has no
// equivalent bare-BAR scratch register -- ARC scratch space is reachable only
// through the kernel TLB, i.e. exactly the path being gated -- so the
// substitute is NOC2AXI's NOC_ID, which blackhole_detect_pcie_noc_x() already
// reads straight out of BAR0 with no TLB reprogram and no mutex.
// Classify *why* the card looks dead.  Used only for logging after the latch
// has already decided to arm — never as a veto (see bh_noc_read32).
//
// - Endpoint gone: PCI config vendor-ID fails / not Tenstorrent, or BAR0
//   NOC_ID is all-ones (link/BAR dead).  Wormhole-shaped probe.
// - Path dead, endpoint alive: TLB/NoC returns all-ones while BAR0 still
//   answers.  That is the p150a-host ARC/NoC hang class; the first land of this
//   latch incorrectly required the endpoint probe to agree, so it never
//   armed and hwmon kept issuing TLB MMIO forever.
static bool bh_endpoint_reset_under_us(struct blackhole_device *bh);

static bool bh_endpoint_gone(struct blackhole_device *bh)
{
	struct pci_dev *pdev = bh->tt.pdev;
	u16 vendor_id;

	if (pdev != NULL && (pci_read_config_word(pdev, PCI_VENDOR_ID, &vendor_id) != PCIBIOS_SUCCESSFUL ||
			     vendor_id != PCI_VENDOR_ID_TENSTORRENT))
		return true;

	return (ioread32(bh->noc2axi_cfg + NOC_ID_OFFSET) == 0xFFFFFFFFu);
}

static bool bh_hung(struct blackhole_device *bh)
{
	return atomic_read(&bh->hung) != 0;
}

// Arm the latch.  Safe to call from any context that has already decided the
// device is not answering; idempotent.  Logs once per transition to hung.
static void bh_set_hung(struct blackhole_device *bh, const char *why, unsigned int streak)
{
	if (atomic_xchg(&bh->hung, 1) != 0)
		return;

	// Name the cheap recovery first.  The old text said only "Reset the
	// device to clear", which sent every operator to tt-smi -r (a real ASIC
	// reset that drops all device state) even when the latch was the only
	// thing left refusing MMIO.
	if (streak)
		dev_err(&bh->tt.pdev->dev,
			"device stopped answering (%u consecutive all-ones kernel-TLB reads, %s); "
			"refusing further MMIO. Clear with "
			"'echo 0 > /sys/class/" TENSTORRENT "/%s/tt_hung', or reset the device.\n",
			streak, why, dev_name(&bh->tt.dev));
	else
		dev_err(&bh->tt.pdev->dev,
			"device stopped answering (%s); refusing further MMIO. Clear with "
			"'echo 0 > /sys/class/" TENSTORRENT "/%s/tt_hung', or reset the device.\n",
			why, dev_name(&bh->tt.dev));
}

// Clear the latch.  Called from the paths that are *allowed* to talk to a
// possibly-dead device -- reset, (re-)init, and the tt_hung sysfs control --
// because recovery has to be able to issue MMIO or the latch would make the
// device unrecoverable without a driver rebind.
static void bh_clear_hung(struct blackhole_device *bh)
{
	mutex_lock(&bh->kernel_tlb_mutex);
	bh->allones_streak = 0;
	mutex_unlock(&bh->kernel_tlb_mutex);

	atomic_set(&bh->hung, 0);
}

// Kernel-TLB read of 1, 2, 4 or 8 bytes with an error channel.  Returns 0 and
// stores *value on success; -EIO if the device is latched hung (in which case
// NO MMIO is issued at all, and the kernel TLB mutex is not even taken);
// -EBUSY if nowait was requested and another NoC user holds the mutex;
// -EINVAL for any other width.
//
// bh_hung_threshold consecutive all-ones results (all-ones at the read's own
// width) on the kernel-TLB path latch the device.  Threshold 0 disables the
// latch.  Confirmation against BAR0/config is classification-only (log
// string), never a veto: an ARC/NoC hang with a live endpoint still produces
// TLB all-ones and must arm.
//
// count_allones=false makes the read latch-NEUTRAL: the streak is neither
// advanced nor consulted.  It exists for callers that POLL a register whose
// all-ones value is an expected transient rather than evidence of death --
// see blackhole_arc_msg_locate_queue(), which waits for an ARC that is still
// booting.  A good read still clears the streak in either mode.
static int bh_noc_read(struct blackhole_device *bh, u32 x, u32 y, u64 addr, void *value, u32 width, int noc,
		       bool nowait, bool count_allones)
{
	u8 __iomem *tlb_window;
	unsigned int streak = 0;
	bool arm = false;
	bool by_duration = false;
	bool allones;
	u64 val;

	if (width != 1 && width != 2 && width != 4 && width != 8)
		return -EINVAL;

	if (bh_hung(bh))
		return -EIO;

	if (nowait) {
		if (!mutex_trylock(&bh->kernel_tlb_mutex))
			return -EBUSY;
	} else {
		mutex_lock(&bh->kernel_tlb_mutex);
	}

	tlb_window = bh_configure_kernel_tlb(bh, x, y, addr, noc);

	switch (width) {
	case 1: val = ioread8(tlb_window);  allones = (val == U8_MAX);  break;
	case 2: val = ioread16(tlb_window); allones = (val == U16_MAX); break;
	case 4: val = ioread32(tlb_window); allones = (val == U32_MAX); break;
	default: val = ioread64(tlb_window); allones = (val == U64_MAX); break;
	}

	if (!allones) {
		bh->allones_streak = 0;
		bh->allones_since = 0;
	} else if (bh_hung_threshold == 0) {
		// Latch disabled entirely.
	} else if (count_allones) {
		streak = ++bh->allones_streak;
		if (streak >= bh_hung_threshold)
			arm = true;
	} else {
		// Latch-neutral READ, duration-armed DEVICE.  A read count cannot
		// separate "still booting" from "dead" on this path -- a healthy
		// ARC is all-ones for its whole SYS_INIT and the caller polls it
		// tightly -- but elapsed time can.  Past the bound the device has
		// had far longer than any measured init and is not coming back, so
		// stop the MMIO rather than poll a corpse forever.
		if (bh->allones_since == 0) {
			bh->allones_since = jiffies ? jiffies : 1;
		} else if (time_after(jiffies, bh->allones_since +
					      msecs_to_jiffies(BH_ARC_ALLONES_DEAD_MS))) {
			arm = true;
			by_duration = true;
		}
	}

	mutex_unlock(&bh->kernel_tlb_mutex);

	if (arm) {
		// Probe OUTSIDE the TLB mutex (must not convoy other NoC users
		// behind a possibly-stalling BAR0 read).
		//
		// FIRST, rule out the case that is not a dead device at all.  The
		// DMC resets the ASIC on its own (its ARC watchdog, a therm trip,
		// ...) and that resets the PCIe endpoint too: config space comes
		// back at power-on defaults -- COMMAND 0, every BAR base 0 -- while
		// the kernel's struct resource still says f8_0000_0000.  Every BAR
		// read then returns all-ones and this latch armed on a HEALTHY,
		// freshly re-bootrommed chip.  Measured 2026-08-29 on all four p300c
		// dies of the p300c (2-card) host: vendor id answered, BAR0 register read
		// 0x0000000c (base 0), NOC_ID live the instant the BARs were
		// re-programmed by hand.  Upstream v2.9.0 has the same blind spot.
		// So: if config space answers and BAR0's base is zero, restore the
		// state saved at probe, drop the streak, and hand the caller -EIO
		// to retry -- do NOT fence the device.
		if (bh_endpoint_reset_under_us(bh)) {
			mutex_lock(&bh->kernel_tlb_mutex);
			bh->allones_streak = 0;
			bh->allones_since = 0;
			mutex_unlock(&bh->kernel_tlb_mutex);
			bh->tt.needs_hw_init = true;
			return -EIO;
		}
		{
			const char *why = by_duration ?
				"all-ones continuously past the dead-device bound, far longer than any measured ARC init" :
				(bh_endpoint_gone(bh) ?
					"endpoint/BAR dead" :
					"TLB/NoC path dead (endpoint still answers BAR0)");
			bh_set_hung(bh, why, streak);
		}
		return -EIO;
	}

	switch (width) {
	case 1: *(u8  *)value = val; break;
	case 2: *(u16 *)value = val; break;
	case 4: *(u32 *)value = val; break;
	default: *(u64 *)value = val; break;
	}
	return 0;
}

// The endpoint was reset underneath the driver (DMC-initiated ASIC reset):
// config space answers with our vendor id but sits at power-on defaults.  Detect
// it by BAR0's base being zero while the kernel has a real assignment, and
// repair it from the state pci_save_state() captured at probe.  Returns true
// when a repair was performed.  Logs once per event.
static bool bh_endpoint_reset_under_us(struct blackhole_device *bh)
{
	struct pci_dev *pdev = bh->tt.pdev;
	u16 vendor_id, command;
	u32 bar0, bar0_hi;
	u64 base, expected;

	if (pdev == NULL)
		return false;
	if (pci_read_config_word(pdev, PCI_VENDOR_ID, &vendor_id) != PCIBIOS_SUCCESSFUL ||
	    vendor_id != PCI_VENDOR_ID_TENSTORRENT)
		return false;			// really gone (or link down): let the latch decide
	if (pci_read_config_dword(pdev, PCI_BASE_ADDRESS_0, &bar0) != PCIBIOS_SUCCESSFUL ||
	    pci_read_config_dword(pdev, PCI_BASE_ADDRESS_1, &bar0_hi) != PCIBIOS_SUCCESSFUL)
		return false;
	pci_read_config_word(pdev, PCI_COMMAND, &command);
	// BAR0 is a 64-bit BAR whose base is 4 GiB aligned on these hosts, so its
	// LOW dword reads 0x0000000c on a perfectly healthy device -- testing the
	// low dword alone would call every latch event a reset.  Compare the full
	// 64-bit base against what the kernel assigned.
	base = ((u64)bar0_hi << 32) | (bar0 & PCI_BASE_ADDRESS_MEM_MASK);
	expected = pci_resource_start(pdev, 0);
	if (base == expected && (command & PCI_COMMAND_MEMORY))
		return false;			// BAR programmed as assigned and decoding: not this case
	if (base != 0 && base != expected)
		return false;			// programmed to something else entirely: not our case either

	if (!safe_pci_restore_state(pdev)) {
		dev_warn(&pdev->dev,
			 "endpoint config space is at defaults (BAR0=0x%08x CMD=0x%04x) but no saved "
			 "state to restore; leaving it to the liveness latch\n", bar0, command);
		return false;
	}
	pci_read_config_dword(pdev, PCI_BASE_ADDRESS_0, &bar0);
	pci_read_config_word(pdev, PCI_COMMAND, &command);
	dev_warn(&pdev->dev,
		 "endpoint was reset underneath us (DMC-initiated ASIC reset?): config space was at "
		 "defaults; restored BARs/COMMAND from saved state (BAR0=0x%08x CMD=0x%04x). "
		 "Hardware will re-init on next open.\n", bar0, command);
	return true;
}

static int blackhole_noc_read(struct tenstorrent_device *tt_dev, u32 x, u32 y, u64 addr, void *value, u32 width, int noc)
{
	return bh_noc_read(tt_dev_to_bh_dev(tt_dev), x, y, addr, value, width, noc, false, true);
}

static int blackhole_noc_write(struct tenstorrent_device *tt_dev, u32 x, u32 y, u64 addr, const void *value, u32 width,
			       int noc)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	u8 __iomem *tlb_window;
	int ret = 0;

	// A latched device gets no writes either.
	if (bh_hung(bh))
		return -EIO;

	mutex_lock(&bh->kernel_tlb_mutex);

	tlb_window = bh_configure_kernel_tlb(bh, x, y, addr, noc);

	switch (width) {
	case 1: iowrite8(*(const u8  *)value, tlb_window);  break;
	case 2: iowrite16(*(const u16 *)value, tlb_window); break;
	case 4: iowrite32(*(const u32 *)value, tlb_window); break;
	case 8: iowrite64(*(const u64 *)value, tlb_window); break;
	default: ret = -EINVAL; break;
	}

	mutex_unlock(&bh->kernel_tlb_mutex);

	return ret;
}

static int noc_read32(struct blackhole_device *bh, u32 x, u32 y, u64 addr, int noc, u32 *value)
{
	return bh_noc_read(bh, x, y, addr, value, sizeof(*value), noc, false, true);
}

// Latch-neutral variant for POLLING a not-yet-ready device.  See the
// count_allones note on bh_noc_read().
static int noc_read32_nolatch(struct blackhole_device *bh, u32 x, u32 y, u64 addr, int noc, u32 *value)
{
	return bh_noc_read(bh, x, y, addr, value, sizeof(*value), noc, false, false);
}

// Telemetry-path variant: never queue behind another NoC user.  See the
// comment on blackhole_read_telemetry_tag().
static int noc_read32_nowait(struct blackhole_device *bh, u32 x, u32 y, u64 addr, int noc, u32 *value)
{
	return bh_noc_read(bh, x, y, addr, value, sizeof(*value), noc, true, true);
}

static void blackhole_report_cable_fault(struct blackhole_device *bh)
{
	u32 error_status0;

	if (noc_read32(bh, ARC_X, ARC_Y, ARC_ERROR_STATUS0, 0, &error_status0) != 0 ||
	    error_status0 == U32_MAX)
		return;

	if (error_status0 & ARC_ERROR_STATUS0_CABLE_FAULT)
		dev_err(&bh->tt.pdev->dev,
			"Firmware reported a power cable fault (error status 0x%08x); "
			"shut down the system and check that the 12V-2x6 power cable is fully seated\n",
			error_status0);
}

// Returns 0 on success, -EIO if the device is latched hung (no MMIO issued).
static int noc_write32(struct blackhole_device *bh, u32 x, u32 y, u64 addr, u32 data, int noc)
{
	// blackhole_noc_write refuses (-EIO) on a latched device.
	return blackhole_noc_write(&bh->tt, x, y, addr, &data, sizeof(data), noc);
}

static int csm_read32(struct blackhole_device *bh, u64 addr, u32 *value)
{
	if (!is_range_within_csm(addr, sizeof(u32)))
		return -EINVAL;

	return noc_read32(bh, ARC_X, ARC_Y, addr, 0, value);
}

static int csm_read32_nowait(struct blackhole_device *bh, u64 addr, u32 *value)
{
	if (!is_range_within_csm(addr, sizeof(u32)))
		return -EINVAL;

	return noc_read32_nowait(bh, ARC_X, ARC_Y, addr, 0, value);
}

static int csm_write32(struct blackhole_device *bh, u64 addr, u32 value)
{
	if (!is_range_within_csm(addr, sizeof(u32)))
		return -EINVAL;

	// Propagate hung as -EIO so arc_msg_push/pop (which already check
	// csm_write32 != 0) do not believe a queue pointer advanced on a
	// dead card.
	return noc_write32(bh, ARC_X, ARC_Y, addr, value, 0);
}

static int blackhole_csm_read32(struct tenstorrent_device *tt_dev, u64 addr, u32 *value)
{
	return csm_read32(tt_dev_to_bh_dev(tt_dev), addr, value);
}

static int blackhole_csm_write32(struct tenstorrent_device *tt_dev, u64 addr, u32 value)
{
	return csm_write32(tt_dev_to_bh_dev(tt_dev), addr, value);
}

// BH has two PCIE instances, the function reads NOC ID to find out which one is active
static bool blackhole_detect_pcie_noc_x(struct blackhole_device *bh, u32 *noc_x) {
	if (bh_hung(bh))
		return false;

	*noc_x = ioread32(bh->noc2axi_cfg + NOC_ID_OFFSET) & 0x3F;
	return (*noc_x == 2 || *noc_x == 11);
}

static void blackhole_save_reset_state(struct tenstorrent_device *tt_dev) {
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	u32 x;
	u32 y = 0;
	u32 device_control;

	if (!blackhole_detect_pcie_noc_x(bh, &x))
		return;

	if (noc_read32(bh, x, y, PCIE_DBI_ADDR + DBI_DEVICE_CONTROL_DEVICE_STATUS, 0, &device_control) != 0)
		return;

	bh->saved_mps = FIELD_GET(PCI_EXP_DEVCTL_PAYLOAD, device_control);
}

static void blackhole_restore_reset_state(struct tenstorrent_device *tt_dev) {
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	u32 x;
	u32 y = 0;
	u32 device_control;

	if (!blackhole_detect_pcie_noc_x(bh, &x))
		return;

	if (noc_read32(bh, x, y, PCIE_DBI_ADDR + DBI_DEVICE_CONTROL_DEVICE_STATUS, 0, &device_control) != 0)
		return;

	device_control &= ~PCI_EXP_DEVCTL_PAYLOAD;
	device_control |= FIELD_PREP(PCI_EXP_DEVCTL_PAYLOAD, bh->saved_mps);
	(void)noc_write32(bh, x, y, PCIE_DBI_ADDR + DBI_DEVICE_CONTROL_DEVICE_STATUS, device_control, 0);
}

static ssize_t bh_show_pcie_single_counter(struct device *dev, char *buf, u32 counter_offset, int noc)
{
	struct tenstorrent_device *tt_dev = dev_get_drvdata(dev);
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	u64 offset = NOC_STATUS_OFFSET + (4 * counter_offset) + (noc * NOC1_NOC2AXI_OFFSET);
	u32 value;

	// Bare BAR0 path — was not covered by the TLB latch.  Do not poke a
	// card we have already given up on (or that PCI recovery detached).
	if (tt_dev->detached || bh_hung(bh))
		return -EIO;

	value = ioread32(bh->noc2axi_cfg + offset);
	return scnprintf(buf, PAGE_SIZE, "%u\n", value);
}

// The pair are for NOC0 and NOC1; counters for each NOC exposed separately.
#define BH_PCIE_COUNTER_ATTR_RO_PAIR(_base_name_str, _counter_type_id_const) \
static ssize_t _base_name_str##0_show(struct device *dev, struct device_attribute *attr, char *buf) \
{ \
	return bh_show_pcie_single_counter(dev, buf, _counter_type_id_const, 0); \
} \
static ssize_t _base_name_str##1_show(struct device *dev, struct device_attribute *attr, char *buf) \
{ \
	return bh_show_pcie_single_counter(dev, buf, _counter_type_id_const, 1); \
} \
static DEVICE_ATTR_RO(_base_name_str##0); \
static DEVICE_ATTR_RO(_base_name_str##1)

#define SLV_POSTED_WR_DATA_WORD_RECEIVED 0x39
#define SLV_NONPOSTED_WR_DATA_WORD_RECEIVED 0x38
#define SLV_RD_DATA_WORD_SENT 0x33
#define MST_POSTED_WR_DATA_WORD_SENT 0x9
#define MST_NONPOSTED_WR_DATA_WORD_SENT 0x8
#define MST_RD_DATA_WORD_RECEIVED 0x3

BH_PCIE_COUNTER_ATTR_RO_PAIR(slv_posted_wr_data_word_received, SLV_POSTED_WR_DATA_WORD_RECEIVED);
BH_PCIE_COUNTER_ATTR_RO_PAIR(slv_nonposted_wr_data_word_received, SLV_NONPOSTED_WR_DATA_WORD_RECEIVED);
BH_PCIE_COUNTER_ATTR_RO_PAIR(slv_rd_data_word_sent, SLV_RD_DATA_WORD_SENT);
BH_PCIE_COUNTER_ATTR_RO_PAIR(mst_posted_wr_data_word_sent, MST_POSTED_WR_DATA_WORD_SENT);
BH_PCIE_COUNTER_ATTR_RO_PAIR(mst_nonposted_wr_data_word_sent, MST_NONPOSTED_WR_DATA_WORD_SENT);
BH_PCIE_COUNTER_ATTR_RO_PAIR(mst_rd_data_word_received, MST_RD_DATA_WORD_RECEIVED);

#define ATTR_LIST(name) (&dev_attr_##name.attr)

static struct attribute *bh_pcie_perf_counters_attrs[] = {
	ATTR_LIST(slv_posted_wr_data_word_received0),
	ATTR_LIST(slv_nonposted_wr_data_word_received0),
	ATTR_LIST(slv_rd_data_word_sent0),
	ATTR_LIST(mst_posted_wr_data_word_sent0),
	ATTR_LIST(mst_nonposted_wr_data_word_sent0),
	ATTR_LIST(mst_rd_data_word_received0),
	ATTR_LIST(slv_posted_wr_data_word_received1),
	ATTR_LIST(slv_nonposted_wr_data_word_received1),
	ATTR_LIST(slv_rd_data_word_sent1),
	ATTR_LIST(mst_posted_wr_data_word_sent1),
	ATTR_LIST(mst_nonposted_wr_data_word_sent1),
	ATTR_LIST(mst_rd_data_word_received1),
	NULL,
};

static const struct attribute_group bh_pcie_perf_counters_group = {
	.name = "pcie_perf_counters",
	.attrs = bh_pcie_perf_counters_attrs,
};

// Liveness-latch control + observability.
//
// Before this existed the latch was write-only from the kernel's side: nothing
// but a dmesg grep could answer "is this die fenced?", and nothing but an ASIC
// reset (tt-smi -r) or a module reload could un-fence it.  Both drop all device
// state on the die, and the module reload drops it on every die in the box, so
// a probe that read one unmapped NoC coordinate cost a human intervention.
//
// The latch is a HOST-SIDE SOFTWARE FLAG.  Arming it only stops the driver
// issuing MMIO; clearing it writes nothing whatsoever to the device.  So the
// clear is not a "force" and cannot corrupt hardware state -- it only restores
// the driver's willingness to look.
//
// Clearing is bounded, not a bypass.  bh_clear_hung() resets allones_streak to
// 0, so a device that really is dead re-arms after at most bh_hung_threshold
// further kernel-TLB reads -- or immediately, on the ARC_BOOT_STATUS path,
// which arms on a single all-ones read.  The unbounded hwmon/telemetry MMIO
// storm the latch exists to stop therefore stays stopped: the cost of a
// mistaken clear is a few reads, not a regression to the pre-latch behaviour.
//
// Writing 1 arms the latch.  That is deliberately supported: it lets a probe
// harness fence a die it is about to poke at, and it makes the guard testable
// without having to wedge real silicon.
static ssize_t tt_hung_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct tenstorrent_device *tt_dev = dev_get_drvdata(dev);
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);

	return scnprintf(buf, PAGE_SIZE, "%u\n", bh_hung(bh) ? 1 : 0);
}

static ssize_t tt_hung_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct tenstorrent_device *tt_dev = dev_get_drvdata(dev);
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	unsigned int arm;
	int r;

	r = kstrtouint(buf, 0, &arm);
	if (r)
		return r;

	if (arm) {
		bh_set_hung(bh, "armed via tt_hung sysfs", 0);
	} else {
		if (bh_hung(bh))
			dev_info(&tt_dev->pdev->dev,
				 "host-hang latch cleared via tt_hung sysfs; resuming MMIO. "
				 "It re-arms on the next all-ones read if the device really is gone.\n");
		bh_clear_hung(bh);
	}

	return count;
}
static DEVICE_ATTR_RW(tt_hung);

// AICLK pin (data-movement lever L5, route C).
//
// A non-metal consumer of the card -- a DMA tool, a host-to-host driver,
// anything that does not open the device through tt-metal/UMD -- runs at the
// IDLE AICLK (800 MHz on p150a).  The firmware's DVFS goes busy only when a
// client sends AICLK_GO_BUSY, which UMD does at device open and nothing else
// does.  Measured on p150a 2026-08-26: the identical D2H binary reads
// 44.80 -> 58.61 GB/s (130.82%) when a metal process merely sits open beside
// it.  So every absolute figure a non-metal path produces carries an unnamed
// ~30% unless the clock is held, and until now the only holder was a metal
// process.
//
// TT_SMC_MSG_FORCE_AICLK (0x33) pins AICLK to an exact MHz "regardless of any
// limits" (aiclk_ppm.c): the TDP / thermal / voltage arbiters are bypassed
// while pinned, which makes this an operator knob, never a default.  Writing
// 0 releases the pin and hands the card back to the PPM.  TT_SMC_MSG_GET_AICLK
// (0x34) reports the live clock and whether the PPM is uncontrolled / forced /
// unforced.  Both messages are in the vendor firmware since at least v19.13.0.
//
// The pin is FIRMWARE state: it survives fd close and a module reload, and
// clears only on a 0 write or an ASIC reset.  That is deliberate -- a harness
// pins once, runs several tools, and unpins -- and it is why the pin is a
// sysfs attribute rather than a per-fd ioctl.  The firmware range check is
// mirrored here so an out-of-range write fails with -EINVAL instead of a
// generic ARC refusal.
#define ARC_MSG_TYPE_FORCE_AICLK 0x33
#define ARC_MSG_TYPE_GET_AICLK 0x34
#define BH_AICLK_FORCE_MIN_MHZ 200	// firmware AICLK_FMIN_MIN
#define BH_AICLK_FORCE_MAX_MHZ 1400	// firmware AICLK_FMAX_MAX

// Serialises the sysfs-originated AICLK messages against each other, so a
// store's message and its aiclk_forced_mhz update stay together.  The queue
// itself is serialised by arc_msg_send_sync() (arc_msg_mutex).
static DEFINE_MUTEX(bh_aiclk_msg_mutex);

static ssize_t tt_aiclk_force_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct tenstorrent_device *tt_dev = dev_get_drvdata(dev);
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);

	return scnprintf(buf, PAGE_SIZE, "%u\n", bh->aiclk_forced_mhz);
}

static ssize_t tt_aiclk_force_store(struct device *dev, struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct tenstorrent_device *tt_dev = dev_get_drvdata(dev);
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	struct arc_msg msg = { 0 };
	unsigned int mhz;
	bool ok;
	int r;

	r = kstrtouint(buf, 0, &mhz);
	if (r)
		return r;

	if (mhz != 0 && (mhz < BH_AICLK_FORCE_MIN_MHZ || mhz > BH_AICLK_FORCE_MAX_MHZ))
		return -EINVAL;

	if (tt_dev->detached || bh_hung(bh))
		return -EIO;

	msg.header = ARC_MSG_TYPE_FORCE_AICLK;
	msg.payload[0] = mhz;

	mutex_lock(&bh_aiclk_msg_mutex);
	ok = (arc_msg_send_sync(&bh->tt, &msg) == 0);
	mutex_unlock(&bh_aiclk_msg_mutex);

	if (!ok) {
		dev_warn(&tt_dev->pdev->dev,
			 "FORCE_AICLK %u MHz not accepted (firmware refused, or ARC not answering)\n", mhz);
		return -EIO;
	}

	bh->aiclk_forced_mhz = mhz;
	if (mhz)
		dev_info(&tt_dev->pdev->dev,
			 "AICLK pinned at %u MHz via tt_aiclk_force; PPM limits are bypassed while pinned\n", mhz);
	else
		dev_info(&tt_dev->pdev->dev, "AICLK pin released via tt_aiclk_force; PPM resumes\n");

	return count;
}
static DEVICE_ATTR_RW(tt_aiclk_force);

static ssize_t tt_aiclk_mode_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct tenstorrent_device *tt_dev = dev_get_drvdata(dev);
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	struct arc_msg msg = { 0 };
	const char *mode;
	bool ok;

	if (tt_dev->detached || bh_hung(bh))
		return -EIO;

	msg.header = ARC_MSG_TYPE_GET_AICLK;

	mutex_lock(&bh_aiclk_msg_mutex);
	ok = (arc_msg_send_sync(&bh->tt, &msg) == 0);
	mutex_unlock(&bh_aiclk_msg_mutex);

	if (!ok)
		return -EIO;

	// Response words: data[1] = AICLK in MHz, data[2] = clock mode
	// (aiclk_ppm.c get_aiclk_handler); data[0] is the status the queue
	// already consumed as msg.header.
	switch (msg.payload[1]) {
	case 1:
		mode = "uncontrolled";	// DVFS disabled in firmware
		break;
	case 2:
		mode = "forced";
		break;
	case 3:
		mode = "unforced";
		break;
	default:
		mode = "unknown";
		break;
	}

	return scnprintf(buf, PAGE_SIZE, "%u %s\n", msg.payload[0], mode);
}
static DEVICE_ATTR_RO(tt_aiclk_mode);

static struct attribute *bh_hang_attrs[] = {
	ATTR_LIST(tt_hung),
	ATTR_LIST(tt_aiclk_force),
	ATTR_LIST(tt_aiclk_mode),
	NULL,
};

// Unnamed group: tt_hung lands directly in the device directory next to the
// tt_* telemetry attributes.  Registered unconditionally and separately from
// the telemetry group, because the case that most needs it -- a die fenced
// early enough that telemetry_probe() failed -- is exactly the case where the
// telemetry group is absent.
static const struct attribute_group bh_hang_group = {
	.attrs = bh_hang_attrs,
};

static const struct tt_hwmon_label bh_hwmon_labels[] = {
	{ "asic_temp", hwmon_temp,  hwmon_temp_label  },
	{ "vcore",     hwmon_in,    hwmon_in_label    },
	{ "current",   hwmon_curr,  hwmon_curr_label  },
	{ "power",     hwmon_power, hwmon_power_label },
	{ "fan_rpm",   hwmon_fan,   hwmon_fan_label   },
	{ NULL },	// sentinel
};

static const struct tt_hwmon_attr bh_hwmon_attrs[] = {
	{ TELEMETRY_ASIC_TEMP,          hwmon_temp,  hwmon_temp_input  },
	{ TELEMETRY_THM_LIMIT_THROTTLE, hwmon_temp,  hwmon_temp_max    },
	{ TELEMETRY_VCORE,              hwmon_in,    hwmon_in_input    },
	{ TELEMETRY_VDD_LIMITS,         hwmon_in,    hwmon_in_max      },
	{ TELEMETRY_CURRENT,            hwmon_curr,  hwmon_curr_input  },
	{ TELEMETRY_TDC_LIMIT_MAX,      hwmon_curr,  hwmon_curr_max    },
	{ TELEMETRY_POWER,              hwmon_power, hwmon_power_input },
	{ TELEMETRY_TDP_LIMIT_MAX,      hwmon_power, hwmon_power_max   },
	{ TELEMETRY_FAN_RPM,            hwmon_fan,   hwmon_fan_input   },
	{ 0 },	// sentinel
};

static struct tenstorrent_sysfs_attr bh_sysfs_attributes[] = {
	{ TELEMETRY_AICLK, __ATTR(tt_aiclk,  S_IRUGO, tt_sysfs_show_u32_dec, NULL) },
	{ TELEMETRY_AXICLK, __ATTR(tt_axiclk, S_IRUGO, tt_sysfs_show_u32_dec, NULL) },
	{ TELEMETRY_ARCCLK, __ATTR(tt_arcclk, S_IRUGO, tt_sysfs_show_u32_dec, NULL) },
	{ TELEMETRY_BOARD_ID, __ATTR(tt_serial, S_IRUGO, tt_sysfs_show_u64_hex, NULL) },
	{ TELEMETRY_BOARD_ID, __ATTR(tt_card_type, S_IRUGO, tt_sysfs_show_card_type, NULL) },
	{ TELEMETRY_FLASH_BUNDLE_VERSION, __ATTR(tt_fw_bundle_ver, S_IRUGO, tt_sysfs_show_u32_ver, NULL) },
	{ TELEMETRY_BM_APP_FW_VERSION, __ATTR(tt_m3app_fw_ver, S_IRUGO, tt_sysfs_show_u32_ver, NULL) },
	{ TELEMETRY_ASIC_ID, __ATTR(tt_asic_id, S_IRUGO, tt_sysfs_show_u64_hex, NULL) },
	{ TELEMETRY_TIMER_HEARTBEAT, __ATTR(tt_heartbeat, S_IRUGO, tt_sysfs_show_u32_dec, NULL) },
	{ TELEMETRY_THERM_TRIP_COUNT, __ATTR(tt_therm_trip_count, S_IRUGO, tt_sysfs_show_u32_dec, NULL) },
	// The enabled-Tensix-column mask the firmware publishes after harvesting. It is the one source of a die's grid
	// that needs no device open: the visible worker grid is (popcount - 1 dispatch column) x 10 rows, and it moves
	// with every flash (110 / 120 / 130 on our cards) under an unchanged fw_bundle_version. Hidden, like every row
	// here, on firmware that does not publish the tag.
	{ TELEMETRY_ENABLED_TENSIX_COL, __ATTR(tt_tensix_col_enabled, S_IRUGO, tt_sysfs_show_u32_hex, NULL) },
};

static const struct hwmon_channel_info *bh_hwmon_channel_info[] = {
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT | HWMON_T_LABEL | HWMON_T_MAX),
	HWMON_CHANNEL_INFO(in, HWMON_I_INPUT | HWMON_I_LABEL | HWMON_I_MAX),
	HWMON_CHANNEL_INFO(curr, HWMON_C_INPUT | HWMON_C_LABEL | HWMON_C_MAX),
	HWMON_CHANNEL_INFO(power, HWMON_P_INPUT | HWMON_P_LABEL | HWMON_P_MAX),
	HWMON_CHANNEL_INFO(fan, HWMON_F_INPUT | HWMON_F_LABEL),
	NULL,
};

static const struct hwmon_chip_info bh_hwmon_chip_info = {
	.ops = &tt_hwmon_ops,
	.info = bh_hwmon_channel_info,
};

static int blackhole_read_telemetry_tag(struct tenstorrent_device *tt_dev, u64 address, u32 *value)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);

	// Telemetry is the lowest-value, highest-frequency NoC consumer in the
	// driver (one hwmon/sysfs read per poll), and kernel_tlb_mutex is the
	// device's ONLY kernel-side NoC serializer -- the ARC message queue,
	// save/restore_reset_state and the last-close grid re-init all go
	// through it.  A telemetry read that stalls on the wire while holding
	// it convoys every one of those, including the recovery paths.  So
	// telemetry never waits for the mutex: if someone else is on the NoC,
	// the sample is dropped (-EBUSY) rather than queued.
	return csm_read32_nowait(bh, address, value);
}

static int blackhole_populate_telemetry_cache(struct tenstorrent_device *tt_dev,
					      struct telem_cache_entry *cache,
					      u16 count)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	u32 base_addr, data_addr;
	u32 version, major_ver, minor_ver, patch_ver;
	u32 tags_addr, num_entries, i;

	if (noc_read32(bh, ARC_X, ARC_Y, ARC_TELEMETRY_PTR, 0, &base_addr) != 0 ||
	    noc_read32(bh, ARC_X, ARC_Y, ARC_TELEMETRY_DATA, 0, &data_addr) != 0) {
		dev_err(&tt_dev->pdev->dev, "Telemetry not available (device not responding)\n");
		return -EIO;
	}

	// The telemetry header is two u32s: a version, then an entry count.
	if (!is_range_within_csm(base_addr, 2 * sizeof(u32)) || !is_range_within_csm(data_addr, sizeof(u32))) {
		dev_err(&tt_dev->pdev->dev, "Telemetry not available\n");
		return -ENODEV;
	}

	if (noc_read32(bh, ARC_X, ARC_Y, base_addr, 0, &version) != 0)
		return -EIO;

	major_ver = (version >> 16) & 0xFF;
	minor_ver = (version >> 8) & 0xFF;
	patch_ver = version & 0xFF;

	if (major_ver > 1) {
		dev_err(&tt_dev->pdev->dev, "Unsupported telemetry version %u.%u.%u\n", major_ver, minor_ver, patch_ver);
		return -ENOTSUPP;
	}

	tags_addr = base_addr + 8;
	if (noc_read32(bh, ARC_X, ARC_Y, base_addr + 4, 0, &num_entries) != 0)
		return -EIO;

	if (num_entries > TELEMETRY_MAX_ENTRIES ||
	    !is_range_within_csm(tags_addr, num_entries * sizeof(u32))) {
		dev_err(&tt_dev->pdev->dev, "Bad telemetry table: %u entries at 0x%08X\n", num_entries, tags_addr);
		return -ENODEV;
	}

	for (i = 0; i < num_entries; i++) {
		u32 tag_entry;
		u16 tag_id;
		u16 offset;
		u32 addr;
		struct telem_cache_entry key;
		struct telem_cache_entry *entry;

		if (noc_read32(bh, ARC_X, ARC_Y, tags_addr + (i * 4), 0, &tag_entry) != 0)
			return -EIO;

		tag_id = tag_entry & 0xFFFF;
		offset = (tag_entry >> 16) & 0xFFFF;
		addr = data_addr + (offset * sizeof(u32));
		key.tag_id = tag_id;

		cond_resched();

		if (!is_range_within_csm(addr, sizeof(u32))) {
			dev_err(&tt_dev->pdev->dev, "Telemetry tag %u has invalid address 0x%08X\n", tag_id, addr);
			continue;
		}

		entry = bsearch(&key, cache, count, sizeof(*cache),
				telem_cache_entry_cmp);
		if (entry)
			entry->address = addr;
	}

	return 0;
}

static int blackhole_arc_msg_locate_queue(struct tenstorrent_device *tt_dev, u32 *queue_base, u32 *num_entries)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	u32 boot_status;
	u32 queue_ctrl_addr;
	u32 base;
	u32 queue_info;
	unsigned long timeout = jiffies + msecs_to_jiffies(ARC_MSG_READY_MS);

	do {
		// Latch-NEUTRAL read: this loop is WAITING for the ARC, and an ARC
		// that has not finished SYS_INIT reads all-ones on ARC_BOOT_STATUS.
		// That is its normal pre-init value, not evidence of death, so it
		// must neither advance nor trip the liveness latch.
		if (noc_read32_nolatch(bh, ARC_X, ARC_Y, ARC_BOOT_STATUS, 0, &boot_status) != 0)
			return -EIO; // already latched hung, or MMIO refused
		if (boot_status == 0xFFFFFFFFu) {
			// Upstream behaviour: a RETRYABLE failure.  Do NOT latch here.
			// ARC init is measured at up to 35.9 s worst case while this
			// wait is ARC_MSG_READY_MS (500 ms, upstream's value), so the
			// device is routinely not ready on the first calls after a
			// reset or a host boot.  Latching on that turned "not up yet"
			// into "permanently dead": every subsequent MMIO was refused
			// device-wide, including the recovery paths, so the ARC would
			// finish booting into a driver that would no longer talk to it.
			// A genuinely dead device still latches via the streak path on
			// the hwmon/telemetry/ioctl reads, which is what that path is
			// for.  Measured 2026-08-29: the p150a host failed this way on
			// some boots and not others; the p300c (2-card) host is a real
			// hang and latches correctly through the streak path.
			// arc_msg_pump() treats a locate failure as transient and
			// leaves the queued message for a later pump.
			return -EIO;
		}
		if (boot_status & ARC_BOOT_STATUS_READY_FOR_MSG)
			break;
	} while (time_before(jiffies, timeout));

	if (!(boot_status & ARC_BOOT_STATUS_READY_FOR_MSG))
		return -EIO;

	if (noc_read32(bh, ARC_X, ARC_Y, ARC_MSG_QCB_PTR, 0, &queue_ctrl_addr) != 0)
		return -EIO;

	if (csm_read32(bh, queue_ctrl_addr + 0, &base) != 0)
		return -EIO;

	if (csm_read32(bh, queue_ctrl_addr + 4, &queue_info) != 0)
		return -EIO;

	*queue_base = base;
	*num_entries = queue_info & 0xFF;
	return 0;
}

static void blackhole_arc_msg_trigger(struct tenstorrent_device *tt_dev)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);

	// Trigger ARC interrupt.  On a latched device the write is refused; the
	// pump then never sees a response and the caller times out, while the
	// queue-pointer writes before it already failed with -EIO.
	noc_write32(bh, ARC_X, ARC_Y, ARC_MSI_FIFO, 0, 0);
}

// The generic fwlog implementation invokes these shims for its control path.
// ARC message construction and arc_msg_send_sync() are Blackhole-specific;
// buffer management, parsing, output, and ownership handoff live in fwlog.c.
bool fw_log_hw_setup(void *hw_ctx, dma_addr_t buffer_dma, u32 buffer_size)
{
	struct blackhole_device *bh = hw_ctx;
	struct arc_msg msg = { 0 };

	msg.header = ARC_MSG_TYPE_FW_LOG | (FW_LOG_SUBCMD_SETUP << 8) |
		     (FW_LOG_PROTOCOL_VERSION << 16);
	msg.payload[0] = lower_32_bits(buffer_dma);
	msg.payload[1] = upper_32_bits(buffer_dma);
	msg.payload[2] = buffer_size;
	return arc_msg_send_sync(&bh->tt, &msg) == 0;
}

bool fw_log_hw_release(void *hw_ctx)
{
	struct blackhole_device *bh = hw_ctx;
	struct arc_msg msg = { 0 };

	msg.header = ARC_MSG_TYPE_FW_LOG | (FW_LOG_SUBCMD_RELEASE << 8);
	return arc_msg_send_sync(&bh->tt, &msg) == 0;
}

static void blackhole_interrupt(struct tenstorrent_device *tt_dev)
{
	fw_log_interrupt(&tt_dev->fw_log);
}

static bool blackhole_reset(struct tenstorrent_device *tt_dev, u32 reset_flag)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	struct pci_dev *pdev = tt_dev->pdev;

	// Reset is a recovery path: it is explicitly allowed to talk to a device
	// we have given up on, so drop the latch before trying.  If the device is
	// still dead the first read re-latches it.
	bh_clear_hung(bh);

	if (reset_flag == TENSTORRENT_RESET_DEVICE_ASIC_DMC_RESET) {
		struct arc_msg msg = { 0 };
		u16 reset_arg = 3; // Argument for ASIC + M3 reset

		msg.header = ARC_MSG_TYPE_TEST;
		if (arc_msg_send_sync(&bh->tt, &msg) != 0) {
			dev_warn(&tt_dev->pdev->dev, "Couldn't communicate with firmware; NOC is likely hung.\n");
			return false;
		}

		set_reset_marker(pdev);

		memset(&msg, 0, sizeof(msg));
		msg.header = ARC_MSG_TYPE_TRIGGER_RESET;
		msg.payload[0] = reset_arg;
		arc_msg_send_sync(&bh->tt, &msg);
		return true; // Possibly a lie...
	} else if (reset_flag == TENSTORRENT_RESET_DEVICE_ASIC_RESET) {
		set_reset_marker(pdev);
		return pcie_timer_interrupt(pdev);
	}

	return false;
}

// Called from tt_cdev_release via dev_class->last_release_cb when the LAST fd
// closes the device (open_fds_list empty).  A process killed mid-init
// (SIGKILL / OOM) leaves the Tensix grid + NoC in a partially-programmed state
// that wedges the next opener; re-initializing here makes the wedge
// self-healing.  Because this only fires at count==0 there is no surviving
// client to disturb.
//
// REINIT_TENSIX rides the ARC message queue, so it only works while the ARC +
// NoC are still alive.  If the NoC is already hung arc_msg_send_sync fails
// (boot_status reads 0xFFFFFFFF); we no-op gracefully in that case -- the
// deeper recovery is the DMC-side auto-reset watchdog (sideband, not NoC),
// which is out of scope for this last-close path.  Never crash the release
// path: this runs under chardev_mutex with no fd to return an error to.
//
// NEVER send it to an ARC that has not FINISHED init.  A message queue that
// answers is not proof the ARC is healthy: CMFW services the queue from the
// system workqueue (prio -1), which preempts a main thread (prio 0) stalled
// inside SYS_INIT.  So a chip stuck in bh_arc_init_end() -- e.g. the unbounded
// PVT sdif_busy wait in init_telemetry(), which sits AFTER init_msgqueue() --
// happily accepts REINIT_TENSIX, runs ClearNocTranslation()/NocInit()/
// TensixInit() underneath a half-initialised chip, and the NoC goes all-ones
// for good.  Measured 2026-08-28 on the p300c host: msg_queue_ready set, our
// last-close REINIT pushed at t~72, NoC dark at t=74, on all four p300c dies;
// upstream's kmd never sends this message, so upstream sees only the stall.
//
// The gate is the telemetry table pointer.  init_telemetry() publishes
// TELEMETRY_TABLE_REG_ADDR (RESET_SCRATCH(13)) only AFTER its first
// update_telemetry(), i.e. after the PVT reads -- so a pointer that points into
// CSM proves the ARC got past the last unbounded wait in SYS_INIT.  Read it
// LIVE here rather than trusting the probe-time result: on a healthy boot the
// probe at t~7 s runs before the ARC is up and fails, while by last-close the
// ARC is long finished.
static void blackhole_last_release(struct tenstorrent_device *tt_dev)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	struct arc_msg msg = { 0 };
	u32 telem_ptr, boot_status, hb0, hb1;

	if (!reset_on_last_close)
		return;

	// Device is gone or mid-reset: nothing safe to talk to.
	if (tt_dev->detached || tt_dev->needs_hw_init)
		return;

	// 2026-08-29, MEASURED: the pointer test alone is NOT enough.  RESET_UNIT
	// scratch RAM is not cleared by an ASIC reset, so after a DMC re-bootrom
	// the previous run's telemetry pointer is still there and this gate passed
	// on a chip that had NOT reached init_telemetry() yet.  The REINIT went
	// out, TensixInit's broadcast NoC write never completed, and the DMC's
	// JTAG capture put the ARC at 0x1002BF80 = WriteReg <- NOC2AXIWrite32 in
	// tensix_inject_instruction, on all four p300c dies.  So require, in
	// addition, that msg_queue_ready is set for THIS boot and that the
	// telemetry heartbeat is actually advancing -- a counter only the running
	// telemetry timer bumps, which no stale scratch value can fake.
	if (noc_read32(bh, ARC_X, ARC_Y, ARC_BOOT_STATUS, 0, &boot_status) != 0 ||
	    boot_status == 0xFFFFFFFFu || !(boot_status & ARC_BOOT_STATUS_READY_FOR_MSG) ||
	    noc_read32(bh, ARC_X, ARC_Y, ARC_TELEMETRY_PTR, 0, &telem_ptr) != 0 ||
	    !is_range_within_csm(telem_ptr, 1)) {
		dev_warn(&tt_dev->pdev->dev,
			 "last-close grid re-init skipped; ARC has not finished init "
			 "(queue/telemetry not published). Re-init here would take the NoC down.\n");
		return;
	}
	if (blackhole_read_telemetry_tag(tt_dev, TELEMETRY_TIMER_HEARTBEAT, &hb0) != 0) {
		dev_warn(&tt_dev->pdev->dev,
			 "last-close grid re-init skipped; telemetry heartbeat unreadable.\n");
		return;
	}
	msleep(60);
	if (blackhole_read_telemetry_tag(tt_dev, TELEMETRY_TIMER_HEARTBEAT, &hb1) != 0 || hb1 == hb0) {
		dev_warn(&tt_dev->pdev->dev,
			 "last-close grid re-init skipped; ARC telemetry heartbeat not advancing "
			 "(%u -> %u). Re-init here would take the NoC down.\n", hb0, hb1);
		return;
	}

	msg.header = ARC_MSG_TYPE_REINIT_TENSIX;
	if (arc_msg_send_sync(&bh->tt, &msg) != 0)
		dev_warn(&tt_dev->pdev->dev,
			 "last-close grid re-init skipped; ARC/NoC unresponsive (likely hung). "
			 "A DMC/cold reset may be required.\n");
}

static void blackhole_telem_retry_work(struct work_struct *work);

static bool blackhole_init(struct tenstorrent_device *tt_dev)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	struct device *dev = &tt_dev->pdev->dev;
	resource_size_t bar4_len = pci_resource_len(tt_dev->pdev, 4);
	int i;

	INIT_DELAYED_WORK(&bh->telem_retry_work, blackhole_telem_retry_work);

	// Limit 4G window count to what's available; partial windows not supported.
	tt_dev->tlb_counts[1] = bar4_len / TLB_4G_WINDOW_SIZE;

	tt_dev->telemetry_attrs = devm_kcalloc(dev, ARRAY_SIZE(bh_sysfs_attributes) + 1, sizeof(struct attribute *), GFP_KERNEL);

	if (!tt_dev->telemetry_attrs)
		return false;

	bh->tlb_regs = pci_iomap_range(bh->tt.pdev, 0, TLB_REGS_START, TLB_REGS_LEN);
	bh->kernel_tlb = pci_iomap_range(bh->tt.pdev, 0, KERNEL_TLB_START, KERNEL_TLB_LEN);
	bh->noc2axi_cfg = pci_iomap_range(bh->tt.pdev, 0, NOC2AXI_CFG_START, NOC2AXI_CFG_LEN);
	bh->bar2_mapping = pci_iomap(bh->tt.pdev, 2, 0);

	if (!bh->tlb_regs || !bh->kernel_tlb || !bh->noc2axi_cfg || !bh->bar2_mapping) {
		if (bh->tlb_regs)
			pci_iounmap(bh->tt.pdev, bh->tlb_regs);

		if (bh->kernel_tlb)
			pci_iounmap(bh->tt.pdev, bh->kernel_tlb);

		if (bh->noc2axi_cfg)
			pci_iounmap(bh->tt.pdev, bh->noc2axi_cfg);

		if (bh->bar2_mapping)
			pci_iounmap(bh->tt.pdev, bh->bar2_mapping);

		return false;
	}

	// Claim the topmost 2M window for kernel use.
	set_bit(KERNEL_TLB_INDEX, tt_dev->tlbs);
	mutex_init(&bh->kernel_tlb_mutex);

	bh->allones_streak = 0;
	atomic_set(&bh->hung, 0);

	// Initialize once and reserve the device-lifetime DMA buffer. The MSI
	// handler may schedule work after the firmware handshake, which happens
	// later in blackhole_init_hardware().
	fw_log_init(&tt_dev->fw_log, &tt_dev->pdev->dev, bh);

	tt_dev->hwmon_attributes = bh_hwmon_attrs;
	tt_dev->hwmon_labels = bh_hwmon_labels;
	tt_dev->telemetry_sysfs = bh_sysfs_attributes;
	tt_dev->telemetry_sysfs_count = ARRAY_SIZE(bh_sysfs_attributes);

	for (i = 0; i < ARRAY_SIZE(bh_sysfs_attributes); ++i)
		tt_dev->telemetry_attrs[i] = &bh_sysfs_attributes[i].attr.attr;
	tt_dev->telemetry_group.attrs = tt_dev->telemetry_attrs;
	tt_dev->telemetry_group.is_visible = tt_sysfs_telemetry_is_visible;

	return true;
}

static bool blackhole_init_hardware(struct tenstorrent_device *tt_dev)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	struct pci_dev *pdev = tt_dev->pdev;
	struct arc_msg msg = { 0 };

	// (Re-)init is the other recovery path -- probe, resume, and the PCIe
	// error handler's .resume all land here.  Same reasoning as reset.
	bh_clear_hung(bh);

	if (bh_hung_threshold != 0)
		dev_info(&pdev->dev,
			 "host-hang MMIO latch enabled (bh_hung_threshold=%u)\n",
			 bh_hung_threshold);

	pcie_set_readrq(pdev, MAX_MRRS);

	msg.header = ARC_MSG_TYPE_ASIC_STATE0;
	if (arc_msg_send_sync(&bh->tt, &msg) != 0)
		dev_err(&tt_dev->pdev->dev, "Failed to send ARC message for A0 state\n");
	else
		blackhole_report_cable_fault(bh);

	memset(&msg, 0, sizeof(msg));
	msg.header = ARC_MSG_TYPE_SET_WDT_TIMEOUT;
	msg.payload[0] = 1000 * auto_reset_timeout; // Convert seconds to milliseconds
	if (arc_msg_send_sync(&bh->tt, &msg) != 0)
		dev_warn(&tt_dev->pdev->dev, "Failed to set ARC watchdog timeout (this is normal for old FW)\n");

	// Best-effort: start firmware log forwarding. Also re-runs on resume.
	fw_log_setup(&tt_dev->fw_log);

	return true;
}

// Register the telemetry sysfs group and hwmon device once a probe has
// succeeded.  Idempotent: after a reset both are already registered and only
// the tag cache was refreshed.
static void blackhole_register_telemetry(struct tenstorrent_device *tt_dev)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	struct device *hwmon_device;

	if (!bh->telemetry_group_registered &&
	    !device_add_group(&tt_dev->dev, &tt_dev->telemetry_group))
		bh->telemetry_group_registered = true;

	if (tt_dev->hwmon_dev)
		return;

	hwmon_device = hwmon_device_register_with_info(&tt_dev->pdev->dev, "blackhole", tt_dev,
						       &bh_hwmon_chip_info, NULL);
	if (IS_ERR(hwmon_device)) {
		dev_warn(&tt_dev->pdev->dev, "Failed to initialize hwmon.\n");
		return;
	}
	tt_dev->hwmon_dev = hwmon_device;

	// Notify udev that telemetry attributes are now available.
	kobject_uevent(&tt_dev->dev.kobj, KOBJ_CHANGE);
}

#define BH_TELEM_RETRIES 120
#define BH_TELEM_RETRY_MS 1000

// The same readiness test blackhole_populate_telemetry_cache() applies, read
// latch-neutral and without logging: the ARC is still in SYS_INIT while this
// polls, so an all-ones or out-of-CSM read here is "not yet", not a fault.
static bool blackhole_fw_telemetry_ready(struct blackhole_device *bh)
{
	u32 base_addr, data_addr;

	if (noc_read32_nolatch(bh, ARC_X, ARC_Y, ARC_TELEMETRY_PTR, 0, &base_addr) != 0 ||
	    noc_read32_nolatch(bh, ARC_X, ARC_Y, ARC_TELEMETRY_DATA, 0, &data_addr) != 0)
		return false;

	return is_range_within_csm(base_addr, 2 * sizeof(u32)) &&
	       is_range_within_csm(data_addr, sizeof(u32));
}

static void blackhole_telem_retry_arm(struct blackhole_device *bh)
{
	bh->telem_retries = BH_TELEM_RETRIES;
	bh->telem_retry_since = jiffies;
	mod_delayed_work(system_wq, &bh->telem_retry_work, msecs_to_jiffies(BH_TELEM_RETRY_MS));
}

static void blackhole_telem_retry_work(struct work_struct *work)
{
	struct delayed_work *dwork = to_delayed_work(work);
	struct blackhole_device *bh = container_of(dwork, struct blackhole_device, telem_retry_work);
	struct tenstorrent_device *tt_dev = &bh->tt;
	int r;

	if (tt_dev->detached)
		return;

	down_write(&tt_dev->reset_rwsem);
	// A reset started since this was armed: its POST_RESET probes again and
	// re-arms on failure, so there is nothing for this run to do.
	if (tt_dev->detached || tt_dev->needs_hw_init) {
		up_write(&tt_dev->reset_rwsem);
		return;
	}
	r = blackhole_fw_telemetry_ready(bh) ? tt_telemetry_probe(tt_dev) : -EAGAIN;
	up_write(&tt_dev->reset_rwsem);

	if (r) {
		if (bh->telem_retries-- > 0)
			schedule_delayed_work(&bh->telem_retry_work, msecs_to_jiffies(BH_TELEM_RETRY_MS));
		else
			dev_err(&tt_dev->pdev->dev, "Timed out waiting for FW telemetry (%d s)\n",
				BH_TELEM_RETRIES * BH_TELEM_RETRY_MS / 1000);
		return;
	}

	dev_info(&tt_dev->pdev->dev, "Telemetry available %u ms after the first probe\n",
		 jiffies_to_msecs(jiffies - bh->telem_retry_since));
	blackhole_register_telemetry(tt_dev);
}

// .probe_telemetry: the post-reset re-probe (chardev RESET_DEVICE
// POST_RESET, reset_rwsem held exclusive).  Probe now; when the ARC has not
// published its table yet, keep probing from telem_retry_work.
static int blackhole_probe_telemetry(struct tenstorrent_device *tt_dev)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	int r = tt_telemetry_probe(tt_dev);

	if (r)
		blackhole_telem_retry_arm(bh);
	return r;
}

static bool blackhole_init_telemetry(struct tenstorrent_device *tt_dev)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	int r;

	// Register the latch control first and unconditionally: it is the
	// recovery handle, so it must exist even when everything after this
	// point fails on a die that is already fenced.
	if (!bh->hang_group_registered) {
		r = device_add_group(&tt_dev->dev, &bh_hang_group);
		if (r)
			dev_err(&tt_dev->pdev->dev, "host-hang latch control unavailable: %d\n", r);
		else
			bh->hang_group_registered = true;
	}

	r = device_add_group(&tt_dev->dev, &bh_pcie_perf_counters_group);
	if (r)
		dev_err(&tt_dev->pdev->dev, "PCIe perf counters unavailable: %d\n", r);
	else
		bh->pcie_perf_group_registered = true;

	r = tt_telemetry_probe(tt_dev);
	if (!r)
		blackhole_register_telemetry(tt_dev);
	else
		blackhole_telem_retry_arm(bh);	// ARC still in SYS_INIT at probe

	return true;
}

static void blackhole_cleanup_telemetry(struct tenstorrent_device *tt_dev)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);

	// Before unregistering: the retry registers the group and hwmon device.
	// Callers do not hold reset_rwsem, which the work takes.
	cancel_delayed_work_sync(&bh->telem_retry_work);

	if (tt_dev->hwmon_dev) {
		hwmon_device_unregister(tt_dev->hwmon_dev);
		tt_dev->hwmon_dev = NULL;
	}

	if (bh->telemetry_group_registered) {
		device_remove_group(&tt_dev->dev, &tt_dev->telemetry_group);
		bh->telemetry_group_registered = false;
	}

	if (bh->pcie_perf_group_registered) {
		device_remove_group(&tt_dev->dev, &bh_pcie_perf_counters_group);
		bh->pcie_perf_group_registered = false;
	}

	if (bh->hang_group_registered) {
		device_remove_group(&tt_dev->dev, &bh_hang_group);
		bh->hang_group_registered = false;
	}
}

static void blackhole_cleanup_hardware(struct tenstorrent_device *tt_dev)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	struct arc_msg msg = { 0 };

	if (tt_dev->detached)
		return;

	// Suspend retains the DMA allocation and reuses it at resume. IRQs were
	// disabled by the common suspend path, so drain any batch that was queued
	// before firmware is told to stop; otherwise it could run concurrently
	// with fw_log_setup() clearing and reinitializing the shared buffer.
	fw_log_quiesce(&tt_dev->fw_log);

	// Tell firmware to stop writing the shared log buffer while the device
	// is still reachable. The buffer itself is freed later on the
	// always-run device cleanup path (blackhole_cleanup -> fw_log_free).
	fw_log_notify_release(&tt_dev->fw_log);

	msg.header = ARC_MSG_TYPE_ASIC_STATE3;
	if (arc_msg_send_sync(&bh->tt, &msg) != 0)
		dev_err(&tt_dev->pdev->dev, "Failed to send ARC message for A3 state\n");
}

static void blackhole_cleanup(struct tenstorrent_device *tt_dev)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);

	// Software teardown of firmware logging: disable, drain the workqueue,
	// and free the shared buffer. Runs unconditionally (no hardware
	// access) so the buffer is always released even on an unreachable
	// device. Firmware was asked to stop in blackhole_cleanup_hardware.
	fw_log_free(&tt_dev->fw_log);

	if (bh->tlb_regs)
		pci_iounmap(tt_dev->pdev, bh->tlb_regs);
	if (bh->kernel_tlb)
		pci_iounmap(tt_dev->pdev, bh->kernel_tlb);
	if (bh->noc2axi_cfg)
		pci_iounmap(tt_dev->pdev, bh->noc2axi_cfg);
	if (bh->bar2_mapping)
		pci_iounmap(tt_dev->pdev, bh->bar2_mapping);
}

static int blackhole_configure_tlb(struct tenstorrent_device *tt_dev, int tlb,
				   struct tenstorrent_noc_tlb_config *config)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);

	if (tlb >= 0 && tlb < TLB_2M_WINDOW_COUNT)
		return blackhole_configure_tlb_2M(bh, tlb, config);

	if (tlb >= TLB_2M_WINDOW_COUNT && tlb < TLB_TOTAL_WINDOW_COUNT)
		return blackhole_configure_tlb_4G(bh, tlb, config);

	return -EINVAL;
}

static int blackhole_describe_tlb(struct tenstorrent_device *tt_dev, int tlb,
				  struct tlb_descriptor *desc)
{
	bool is_2M = tlb < TLB_2M_WINDOW_COUNT;

	if (tlb < 0 || tlb >= TLB_TOTAL_WINDOW_COUNT)
		return -EINVAL;

	desc->bar = is_2M ? 0 : 4;
	desc->size = is_2M ? TLB_2M_WINDOW_SIZE : TLB_4G_WINDOW_SIZE;
	desc->bar_offset =
		is_2M ? tlb * TLB_2M_WINDOW_SIZE :
			(tlb - TLB_2M_WINDOW_COUNT) * TLB_4G_WINDOW_SIZE;

	return 0;
}

static int blackhole_configure_outbound_atu(struct tenstorrent_device *tt_dev, u32 region, u64 base, u64 limit,
					    u64 target)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	u64 size = limit - base + 1;
	u32 region_ctrl_1 = INCREASE_REGION_SIZE;
	u32 region_ctrl_2 = (limit == 0) ? 0 : (REGION_EN | DMA_BYPASS);
	u32 region_ctrl_3 = 0;
	u32 lower_base = lower_32_bits(base);
	u32 upper_base = upper_32_bits(base);
	u32 lower_target = lower_32_bits(target);
	u32 upper_target = upper_32_bits(target);
	u32 lower_limit = lower_32_bits(limit);
	u32 upper_limit = upper_32_bits(limit);

	// iATU has a max region size of 1T.
	if (size > SZ_1T)
		return -EINVAL;

	if (region >= IATU_OUTBOUND_REGIONS)
		return -EINVAL;

	WRITE_IATU_REG(bh, OUTBOUND, region, LOWER_BASE_ADDR, lower_base);
	WRITE_IATU_REG(bh, OUTBOUND, region, UPPER_BASE_ADDR, upper_base);
	WRITE_IATU_REG(bh, OUTBOUND, region, LOWER_TARGET_ADDR, lower_target);
	WRITE_IATU_REG(bh, OUTBOUND, region, UPPER_TARGET_ADDR, upper_target);
	WRITE_IATU_REG(bh, OUTBOUND, region, LOWER_LIMIT_ADDR, lower_limit);
	WRITE_IATU_REG(bh, OUTBOUND, region, UPPER_LIMIT_ADDR, upper_limit);
	WRITE_IATU_REG(bh, OUTBOUND, region, REGION_CTRL_1, region_ctrl_1);
	WRITE_IATU_REG(bh, OUTBOUND, region, REGION_CTRL_2, region_ctrl_2);
	WRITE_IATU_REG(bh, OUTBOUND, region, REGION_CTRL_3, region_ctrl_3);

	return 0;
}

static void blackhole_noc_write32(struct tenstorrent_device *tt_dev, u32 x, u32 y, u64 addr, u32 data, int noc)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);

	(void)noc_write32(bh, x, y, addr, data, noc);
}

static int blackhole_set_power_state(struct tenstorrent_device *tt_dev, struct tenstorrent_power_state *power_state)
{
	struct blackhole_device *bh = tt_dev_to_bh_dev(tt_dev);
	struct arc_msg msg = {0};

	msg.header = ARC_MSG_TYPE_POWER_SETTING | (power_state->validity << 8) | (power_state->power_flags << 16);
	BUILD_BUG_ON(sizeof(power_state->power_settings) != sizeof(msg.payload));
	memcpy(msg.payload, power_state->power_settings, sizeof(msg.payload));

	return arc_msg_send_sync(&bh->tt, &msg);
}

struct tenstorrent_device_class blackhole_class = {
	.name = "Blackhole",
	.instance_size = sizeof(struct blackhole_device),
	// An IOVA can be used directly as a NOC address, and the upper 6 bits of
	// a 64-bit NOC-outbound address select the PCIe outbound TLB window. An
	// IOVA wider than 58 bits would select the wrong window and silently
	// misdirect the DMA. Same limit for both masks.
	.coherent_dma_bits = 58,
	.streaming_dma_bits = 58,
	.noc_dma_limit = (1ULL << 58) - 1,
	.noc_pcie_offset = (4ULL << 58),
	.tlb_kinds = 2,
	.tlb_counts = { TLB_2M_WINDOW_COUNT, TLB_4G_WINDOW_COUNT },
	.tlb_sizes = { TLB_2M_WINDOW_SIZE, TLB_4G_WINDOW_SIZE },
	.reset = blackhole_reset,
	.init_device = blackhole_init,
	.init_hardware = blackhole_init_hardware,
	.init_telemetry = blackhole_init_telemetry,
	.cleanup_telemetry = blackhole_cleanup_telemetry,
	.read_telemetry_tag = blackhole_read_telemetry_tag,
	.populate_telemetry_cache = blackhole_populate_telemetry_cache,
	.probe_telemetry = blackhole_probe_telemetry,
	.cleanup_hardware = blackhole_cleanup_hardware,
	.cleanup_device = blackhole_cleanup,
	.last_release_cb = blackhole_last_release,
	.configure_tlb = blackhole_configure_tlb,
	.describe_tlb = blackhole_describe_tlb,
	.save_reset_state = blackhole_save_reset_state,
	.restore_reset_state = blackhole_restore_reset_state,
	.configure_outbound_atu = blackhole_configure_outbound_atu,
	.noc_write32 = blackhole_noc_write32,
	.interrupt = blackhole_interrupt,
	.noc_read = blackhole_noc_read,		// also the gaema h2h shim's NOC read
	.noc_write = blackhole_noc_write,
	.csm_read32 = blackhole_csm_read32,
	.csm_write32 = blackhole_csm_write32,
	.arc_msg_locate_queue = blackhole_arc_msg_locate_queue,
	.arc_msg_trigger = blackhole_arc_msg_trigger,
	.set_power_state = blackhole_set_power_state,
};
