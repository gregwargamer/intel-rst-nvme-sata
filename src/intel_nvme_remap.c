// SPDX-License-Identifier: GPL-2.0
/*
 * intel-nvme-remap: expose Intel RST remapped NVMe devices behind AHCI/RAID
 * controllers without modifying the stock Linux kernel.
 *
 * Adapted from Daniel Drake's Endless OS driver (2019).
 * Uses the existing CONFIG_VMD hook in struct pci_sysdata so
 * pci_real_dma_dev() redirects DMA/IOMMU lookups to the parent controller.
 * Forwards parent MSI-X vectors (BAR0 vector table / BAR1 PBA) to a virtual
 * edge-triggered IRQ shared by the synthesized children.
 *
 * Modified by gregwargamer, December 2026 (based on ElMiloPy's v1.0.1): SATA
 * support, one virtual IRQ per child, fallback polling, ahci ordering, no
 * suspend and no unloading. The paragraphs below describe these changes.
 *
 * When the controller also implements SATA ports, a virtual
 * AHCI function is created in slot 0 so the stock ahci driver keeps driving
 * them. ahci resets the whole HBA when it probes, so the NVMe children are
 * only added once ahci has finished binding. If ahci never binds, slot 0 is
 * removed so that a late ahci cannot reset the HBA under live NVMe drives.
 *
 * Interrupts: how the remapped drives signal completions differs between
 * machines (MSI-X on some, INTx on others) and an interrupt can get lost when
 * a level is turned into a message. Each child therefore has its own virtual
 * IRQ, run by the parent's interrupts and also by a timer. The timer is slow
 * while interrupts work. It turns fast when it finds completions twice in a row
 * for a child without any interrupt in between, so the disks stay usable even
 * with no interrupt at all.
 *
 * Which vector belongs to which drive is not documented, so every vector runs
 * all children at first. After a long run of hits on the same child it runs
 * just that one, which spares the others (ahci reads a register each time).
 * One miss that another child explains puts it back to square one.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/ahci-remap.h>
#include <linux/bitmap.h>
#include <linux/bits.h>
#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/hrtimer.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/pm_runtime.h>
#include <linux/sizes.h>
#include <linux/workqueue.h>
#include <asm/pci.h>

#define AHCI_PCI_BAR_STANDARD	5
#define AHCI_HOST_CTL		0x04
#define AHCI_HOST_IRQ_STAT	0x08
#define AHCI_HOST_PORTS_IMPL	0x0c
#define AHCI_HOST_IRQ_EN	BIT(1)
#define AHCI_HOST_AHCI_EN	BIT(31)
#define VIRT_CFG_SIZE		256
#define MAX_MSIX_VECS		256
#define MAX_CHILDREN		(AHCI_MAX_REMAP + 1)	/* slot 0 is SATA */
#define FAST_POLL_HOLD_MS	1000
#define POLL_WARN_AFTER		1000
#define VEC_LEARN_HITS		256

static bool use_vmd_dma = true;
module_param(use_vmd_dma, bool, 0444);
MODULE_PARM_DESC(use_vmd_dma,
		 "Route DMA/IOMMU lookups through parent via sysdata.vmd_dev (default: true)");

static bool use_msix = true;
module_param(use_msix, bool, 0444);
MODULE_PARM_DESC(use_msix,
		 "Enable parent MSI-X vector forwarding (default: true)");

static bool sata = true;
module_param(sata, bool, 0444);
MODULE_PARM_DESC(sata,
		 "Expose the SATA ports through a virtual AHCI function (default: true)");

static unsigned int ahci_wait_ms = 10000;
module_param(ahci_wait_ms, uint, 0444);
MODULE_PARM_DESC(ahci_wait_ms,
		 "How long to wait for ahci to bind before adding NVMe (default: 10000)");

static unsigned int poll_ms = 10;
module_param(poll_ms, uint, 0444);
MODULE_PARM_DESC(poll_ms,
		 "Safety poll interval while interrupts work, 0 disables polling (default: 10)");

static unsigned int poll_fast_us = 500;
module_param(poll_fast_us, uint, 0444);
MODULE_PARM_DESC(poll_fast_us,
		 "Poll interval while interrupts are being missed (default: 500, minimum: 100)");

static bool debug;
module_param(debug, bool, 0444);
MODULE_PARM_DESC(debug,
		 "Enable verbose register/PBA debug logging (default: false)");

struct nr_child {
	int			virq;
	atomic_t		runs;
	atomic_long_t		missed;
	atomic_long_t		by_irq;
	bool			irq_due;	/* poll served it before any IRQ */
	bool			warned;
};

struct nvme_remap_dev {
	struct pci_sysdata	sysdata;
	struct pci_dev		*dev;
	struct pci_bus		*bus;
	struct resource		busn_res;
	struct resource		mmio_res;
	struct resource		remapped_dev_mem[AHCI_MAX_REMAP];
	bool			bar_sizing[AHCI_MAX_REMAP];
	bool			bar_sizing_hi[AHCI_MAX_REMAP];
	u16			cmd_reg[AHCI_MAX_REMAP];
	int			num_remapped_devices;
	struct nr_child		child[MAX_CHILDREN];
	int			first_virq;
	struct hrtimer		poll_timer;
	unsigned long		fast_until;
	atomic_long_t		parent_irqs;
	bool			has_sata;
	bool			stopping;
	bool			ahci_bar_sizing;
	u16			ahci_cmd;
	struct resource		ahci_mem;
	struct pci_dev		*ahci;
	struct work_struct	nvme_work;
	int			msix_nvecs;
	DECLARE_BITMAP(seen_vecs, MAX_MSIX_VECS);
};

/* Written from the vector's own handler only, which never runs concurrently */
struct nr_msix_vec {
	struct nvme_remap_dev	*nrdev;
	int			vec_idx;
	int			owner;		/* last child served, or -1 */
	unsigned int		hits;		/* consecutive hits of owner */
};

static void nr_irq_noop(struct irq_data *d) {}

static struct irq_chip nr_irq_chip = {
	.name		= "intel-nvme-remap",
	.irq_ack	= nr_irq_noop,
	.irq_mask	= nr_irq_noop,
	.irq_unmask	= nr_irq_noop,
};

/*
 * Run the handler of one child. Interrupts and the poll timer may get here on
 * several CPUs at once: only the first one runs the handler, and it goes round
 * again for the others, so no event is dropped and nobody spins.
 *
 * genirq counts the runs that no handler claimed. Clearing the counters before
 * each run tells whether this one found work, and keeps the spurious interrupt
 * detector from disabling the virtual IRQ because of the polling.
 */
static bool nvme_remap_run_child(struct nr_child *c)
{
	struct irq_desc *desc = irq_data_to_desc(irq_get_irq_data(c->virq));
	bool handled = false;
	int runs;

	if (atomic_inc_return(&c->runs) != 1)
		return true;

	do {
		runs = atomic_read(&c->runs);
		if (!READ_ONCE(desc->action))
			continue;
		if (irqd_irq_disabled(&desc->irq_data)) {
			/* genirq marks it pending and replays it on enable */
			generic_handle_irq(c->virq);
			continue;
		}
		desc->irq_count = 0;
		desc->irqs_unhandled = 0;
		generic_handle_irq(c->virq);
		if (!desc->irqs_unhandled)
			handled = true;
	} while (atomic_sub_return(runs, &c->runs));

	return handled;
}

/*
 * Same, on behalf of a parent interrupt. An interrupt that finds nothing
 * because the poll timer was quicker still proves that interrupts work.
 */
static bool nvme_remap_irq_child(struct nr_child *c)
{
	bool handled = nvme_remap_run_child(c);

	if (handled)
		atomic_long_inc(&c->by_irq);
	if (READ_ONCE(c->irq_due))
		WRITE_ONCE(c->irq_due, false);
	return handled;
}

static irqreturn_t nvme_remap_msix_isr(int irq, void *data)
{
	struct nr_msix_vec *v = data;
	struct nvme_remap_dev *nrdev = v->nrdev;
	bool owner_hit = false;
	int owner, i;

	if (debug && v->vec_idx < MAX_MSIX_VECS &&
	    !test_and_set_bit(v->vec_idx, nrdev->seen_vecs))
		dev_info(&nrdev->dev->dev, "MSI-X vector %d (irq %d) fired\n",
			 v->vec_idx, irq);

	atomic_long_inc(&nrdev->parent_irqs);

	owner = v->owner;
	if (owner >= 0) {
		owner_hit = nvme_remap_irq_child(&nrdev->child[owner]);
		if (owner_hit && v->hits >= VEC_LEARN_HITS)
			return IRQ_HANDLED;
	}

	for (i = 0; i < MAX_CHILDREN; i++) {
		if (i == owner || !nvme_remap_irq_child(&nrdev->child[i]))
			continue;
		if (!owner_hit) {
			v->owner = i;
			v->hits = 0;
		}
	}
	if (owner_hit)
		v->hits++;
	return IRQ_HANDLED;
}

/* INTx may be shared with other devices, so report honestly what was ours */
static irqreturn_t nvme_remap_intx_isr(int irq, void *data)
{
	struct nvme_remap_dev *nrdev = data;
	irqreturn_t ret = IRQ_NONE;
	int i;

	for (i = 0; i < MAX_CHILDREN; i++) {
		if (nvme_remap_irq_child(&nrdev->child[i]))
			ret = IRQ_HANDLED;
	}
	if (ret == IRQ_HANDLED)
		atomic_long_inc(&nrdev->parent_irqs);
	return ret;
}

static enum hrtimer_restart nvme_remap_poll(struct hrtimer *t)
{
	struct nvme_remap_dev *nrdev =
		container_of(t, struct nvme_remap_dev, poll_timer);
	u64 ns;
	int i;

	for (i = 0; i < MAX_CHILDREN; i++) {
		struct nr_child *c = &nrdev->child[i];
		long missed;

		if (!nvme_remap_run_child(c))
			continue;

		/* The first hit may just be a race with the interrupt */
		if (!READ_ONCE(c->irq_due)) {
			WRITE_ONCE(c->irq_due, true);
			continue;
		}

		missed = atomic_long_inc_return(&c->missed);
		nrdev->fast_until = jiffies + msecs_to_jiffies(FAST_POLL_HOLD_MS);
		if (!c->warned && missed >= POLL_WARN_AFTER &&
		    missed > atomic_long_read(&c->by_irq)) {
			c->warned = true;
			dev_warn(&nrdev->dev->dev,
				 "slot %d gets no interrupts (%s) and runs on polling, slowly; try use_msix=%d\n",
				 i, nrdev->msix_nvecs ? "MSI-X" : "INTx",
				 nrdev->msix_nvecs ? 0 : 1);
		}
	}

	if (time_before(jiffies, nrdev->fast_until))
		ns = max(poll_fast_us, 100U) * (u64)NSEC_PER_USEC;
	else
		ns = poll_ms * (u64)NSEC_PER_MSEC;
	hrtimer_forward_now(t, ns_to_ktime(ns));
	return HRTIMER_RESTART;
}

static ssize_t rst_stats_show(struct device *d, struct device_attribute *attr,
			      char *buf)
{
	struct nvme_remap_dev *nrdev = dev_get_drvdata(d);
	int i, len;

	len = sysfs_emit(buf, "mode %s\nparent_irqs %ld\n",
			 nrdev->msix_nvecs ? "msix" : "intx",
			 atomic_long_read(&nrdev->parent_irqs));
	for (i = nrdev->has_sata ? 0 : 1; i <= nrdev->num_remapped_devices; i++)
		len += sysfs_emit_at(buf, len, "%s%d irq %d by_irq %ld missed %ld\n",
				     i ? "nvme" : "sata", i,
				     nrdev->child[i].virq,
				     atomic_long_read(&nrdev->child[i].by_irq),
				     atomic_long_read(&nrdev->child[i].missed));
	return len;
}
static DEVICE_ATTR_RO(rst_stats);

static struct attribute *nvme_remap_attrs[] = {
	&dev_attr_rst_stats.attr,
	NULL
};
ATTRIBUTE_GROUPS(nvme_remap);

static inline struct nvme_remap_dev *nrdev_from_bus(struct pci_bus *bus)
{
	return container_of(bus->sysdata, struct nvme_remap_dev, sysdata);
}

static int find_free_domain(void)
{
	int domain = 0xffff;
	struct pci_bus *bus = NULL;

	while ((bus = pci_find_next_bus(bus)) != NULL)
		domain = max_t(int, domain, pci_domain_nr(bus));

	return domain + 1;
}

static void nvme_remap_build_cfg(struct nvme_remap_dev *nrdev, int idx,
				 u8 cfg[VIRT_CFG_SIZE])
{
	const struct resource *mem = &nrdev->remapped_dev_mem[idx];
	bool is_64bit = upper_32_bits(mem->end) != 0;
	u16 cmd = nrdev->cmd_reg[idx] | PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER;
	u32 bar0, bar1 = 0;

	memset(cfg, 0, VIRT_CFG_SIZE);

	/* Vendor/Device ID (real NVMe config space is inaccessible) */
	*(__le16 *)(cfg + PCI_VENDOR_ID) = cpu_to_le16(PCI_VENDOR_ID_INTEL);
	*(__le16 *)(cfg + PCI_DEVICE_ID) = cpu_to_le16(0x0000);
	*(__le16 *)(cfg + PCI_COMMAND) = cpu_to_le16(cmd);
	*(__le16 *)(cfg + PCI_STATUS) = cpu_to_le16(0x0000);

	/* Class code: NVMe (0x010802) */
	cfg[PCI_CLASS_PROG] = PCI_CLASS_STORAGE_EXPRESS & 0xff;
	*(__le16 *)(cfg + PCI_CLASS_DEVICE) =
		cpu_to_le16((PCI_CLASS_STORAGE_EXPRESS >> 8) & 0xffff);

	cfg[PCI_HEADER_TYPE] = PCI_HEADER_TYPE_NORMAL;
	cfg[PCI_INTERRUPT_PIN] = 0x00;

	if (is_64bit) {
		if (nrdev->bar_sizing[idx])
			bar0 = ~(u32)(AHCI_REMAP_N_SIZE - 1) |
			       PCI_BASE_ADDRESS_MEM_TYPE_64;
		else
			bar0 = lower_32_bits(mem->start) |
			       PCI_BASE_ADDRESS_MEM_TYPE_64;

		bar1 = nrdev->bar_sizing_hi[idx] ? ~0U :
		       upper_32_bits(mem->start);
	} else {
		if (nrdev->bar_sizing[idx])
			bar0 = ~(u32)(AHCI_REMAP_N_SIZE - 1);
		else
			bar0 = lower_32_bits(mem->start);
	}

	*(__le32 *)(cfg + PCI_BASE_ADDRESS_0) = cpu_to_le32(bar0);
	*(__le32 *)(cfg + PCI_BASE_ADDRESS_1) = cpu_to_le32(bar1);
}

/*
 * Slot 0. Only what ahci needs is shown: no capabilities (so no MSI and no
 * power management), and BAR5 cut down to the part before the NVMe windows.
 * Nothing written here ever reaches the real config space.
 */
static void nvme_remap_build_ahci_cfg(struct nvme_remap_dev *nrdev,
				      u8 cfg[VIRT_CFG_SIZE])
{
	u16 cmd = nrdev->ahci_cmd | PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER;
	u32 bar5 = lower_32_bits(nrdev->ahci_mem.start);

	memset(cfg, 0, VIRT_CFG_SIZE);
	*(__le16 *)(cfg + PCI_VENDOR_ID) = cpu_to_le16(PCI_VENDOR_ID_INTEL);
	*(__le16 *)(cfg + PCI_DEVICE_ID) = cpu_to_le16(0x0000);
	*(__le16 *)(cfg + PCI_COMMAND) = cpu_to_le16(cmd);
	cfg[PCI_CLASS_PROG] = PCI_CLASS_STORAGE_SATA_AHCI & 0xff;
	*(__le16 *)(cfg + PCI_CLASS_DEVICE) =
		cpu_to_le16(PCI_CLASS_STORAGE_SATA_AHCI >> 8);
	cfg[PCI_HEADER_TYPE] = PCI_HEADER_TYPE_NORMAL;
	if (nrdev->ahci_bar_sizing)
		bar5 = ~(u32)(AHCI_REMAP_N_OFFSET - 1);
	*(__le32 *)(cfg + PCI_BASE_ADDRESS_5) = cpu_to_le32(bar5);
}

static int nvme_remap_pci_read(struct pci_bus *bus, unsigned int devfn,
			       int where, int size, u32 *value)
{
	struct nvme_remap_dev *nrdev = nrdev_from_bus(bus);
	unsigned int slot = PCI_SLOT(devfn);
	unsigned int func = PCI_FUNC(devfn);
	u8 cfg[VIRT_CFG_SIZE];
	int idx;

	*value = ~0U;

	if (func != 0 || slot > nrdev->num_remapped_devices ||
	    (slot == 0 && !nrdev->has_sata))
		return PCIBIOS_DEVICE_NOT_FOUND;

	if (where < 0 || size <= 0 || where + size > VIRT_CFG_SIZE ||
	    (where & (size - 1)))
		return PCIBIOS_BAD_REGISTER_NUMBER;

	idx = slot - 1;
	if (slot == 0)
		nvme_remap_build_ahci_cfg(nrdev, cfg);
	else
		nvme_remap_build_cfg(nrdev, idx, cfg);

	switch (size) {
	case 1:
		*value = cfg[where];
		break;
	case 2:
		*value = le16_to_cpup((__le16 *)(cfg + where));
		break;
	case 4:
		*value = le32_to_cpup((__le32 *)(cfg + where));
		break;
	default:
		return PCIBIOS_BAD_REGISTER_NUMBER;
	}

	return PCIBIOS_SUCCESSFUL;
}

static int nvme_remap_pci_write(struct pci_bus *bus, unsigned int devfn,
				int where, int size, u32 value)
{
	struct nvme_remap_dev *nrdev = nrdev_from_bus(bus);
	unsigned int slot = PCI_SLOT(devfn);
	unsigned int func = PCI_FUNC(devfn);
	int idx;

	if (func != 0 || slot > nrdev->num_remapped_devices ||
	    (slot == 0 && !nrdev->has_sata))
		return PCIBIOS_DEVICE_NOT_FOUND;

	if (where < 0 || size <= 0 || where + size > VIRT_CFG_SIZE ||
	    (where & (size - 1)))
		return PCIBIOS_BAD_REGISTER_NUMBER;

	if (slot == 0) {
		if (where == PCI_BASE_ADDRESS_5 && size == 4)
			nrdev->ahci_bar_sizing = (value == 0xffffffffU);
		else if (where == PCI_COMMAND && size == 2)
			nrdev->ahci_cmd = value;
		return PCIBIOS_SUCCESSFUL;
	}

	idx = slot - 1;

	if (where == PCI_BASE_ADDRESS_0 && size == 4) {
		nrdev->bar_sizing[idx] = (value == 0xffffffffU);
		return PCIBIOS_SUCCESSFUL;
	}

	if (where == PCI_BASE_ADDRESS_1 && size == 4) {
		nrdev->bar_sizing_hi[idx] = (value == 0xffffffffU);
		return PCIBIOS_SUCCESSFUL;
	}

	if (where == PCI_COMMAND && size == 2) {
		nrdev->cmd_reg[idx] = value;
		return PCIBIOS_SUCCESSFUL;
	}

	return PCIBIOS_SUCCESSFUL;
}

static struct pci_ops nvme_remap_pci_ops = {
	.read	= nvme_remap_pci_read,
	.write	= nvme_remap_pci_write,
};

static int find_remapped_devices(struct nvme_remap_dev *nrdev,
				 struct list_head *resources)
{
	struct pci_dev *dev = nrdev->dev;
	resource_size_t bar_start, bar_len;
	resource_size_t bar1_start, bar1_len;
	void __iomem *mmio;
	u32 vscap, ports_impl, dcc, off;
	u64 cap;
	int i, count = 0;

	bar_start = pci_resource_start(dev, AHCI_PCI_BAR_STANDARD);
	bar_len = pci_resource_len(dev, AHCI_PCI_BAR_STANDARD);

	if (bar_len < SZ_512K) {
		dev_info(&dev->dev, "BAR5 len %pa < 512K; skipping\n", &bar_len);
		return -ENODEV;
	}

	mmio = pcim_iomap(dev, AHCI_PCI_BAR_STANDARD, 0);
	if (!mmio) {
		dev_err(&dev->dev, "pcim_iomap(BAR5) failed\n");
		return -ENOMEM;
	}

	ports_impl = readl(mmio + AHCI_HOST_PORTS_IMPL);
	vscap = readl(mmio + AHCI_VSCAP);
	dev_info(&dev->dev, "BAR5=%pa len=%pa HOST_PORTS_IMPL=0x%08x VSCAP=0x%08x\n",
		 &bar_start, &bar_len, ports_impl, vscap);

	if (!(vscap & 1)) {
		dev_info(&dev->dev, "NRMBE not set; no remapped NVMe devices\n");
		pcim_iounmap(dev, mmio);
		return -ENODEV;
	}

	cap = readq(mmio + AHCI_REMAP_CAP);
	dev_info(&dev->dev, "AHCI_REMAP_CAP=0x%016llx\n",
		 (unsigned long long)cap);

	if (debug) {
		for (off = 0x800; off < 0xa00; off += 4) {
			u32 val = readl(mmio + off);

			if (val)
				dev_info(&dev->dev, "BAR5+0x%03x = 0x%08x\n",
					 off, val);
		}
	}

	for (i = 0; i < AHCI_MAX_REMAP; i++) {
		struct resource *res;

		if (!(cap & BIT_ULL(i)))
			continue;

		dcc = readl(mmio + ahci_remap_dcc(i));
		dev_info(&dev->dev, "slot %d: DCC=0x%08x\n", i, dcc);

		if (dcc == 0xffffffffU || (dcc & BIT(31)) ||
		    (dcc & 0xffffff) != PCI_CLASS_STORAGE_EXPRESS) {
			dev_info(&dev->dev, "slot %d: not NVMe, skipping\n", i);
			continue;
		}

		res = &nrdev->remapped_dev_mem[count++];
		res->name = "intel-nvme-remap";
		res->start = bar_start + ahci_remap_base(i);
		res->end = res->start + AHCI_REMAP_N_SIZE - 1;
		res->flags = IORESOURCE_MEM;
	}

	if (count == 0) {
		pcim_iounmap(dev, mmio);
		dev_info(&dev->dev, "no usable remapped NVMe slots found\n");
		return -ENODEV;
	}

	pcim_iounmap(dev, mmio);

	/* Diagnostic dump of BAR1 MSI-X PBA bits 0..127 */
	if (debug) {
		bar1_start = pci_resource_start(dev, 1);
		bar1_len = pci_resource_len(dev, 1);
		if (bar1_start && bar1_len >= 16) {
			void __iomem *pba = ioremap(bar1_start, bar1_len);

			if (pba) {
				dev_info(&dev->dev,
					 "BAR1 PBA (%pa len=%pa): %08x %08x %08x %08x\n",
					 &bar1_start, &bar1_len,
					 readl(pba + 0x0), readl(pba + 0x4),
					 readl(pba + 0x8), readl(pba + 0xc));
				iounmap(pba);
			}
		}
	}

	nrdev->has_sata = sata && ports_impl;
	if (nrdev->has_sata && upper_32_bits(bar_start + bar_len - 1)) {
		dev_err(&dev->dev, "BAR5 above 4G is not supported with SATA ports\n");
		return -EOPNOTSUPP;
	}
	nrdev->ahci_mem = (struct resource)
		DEFINE_RES_MEM(bar_start, AHCI_REMAP_N_OFFSET);

	nrdev->mmio_res = (struct resource){
		.name	= "intel-nvme-remap mmio",
		.start	= bar_start,
		.end	= bar_start + AHCI_REMAP_N_OFFSET +
			  AHCI_MAX_REMAP * AHCI_REMAP_N_SIZE - 1,
		.flags	= IORESOURCE_MEM,
	};
	pci_add_resource(resources, &nrdev->mmio_res);

	nrdev->num_remapped_devices = count;
	dev_info(&dev->dev, "found %d remapped NVMe device(s)\n", count);
	return 0;
}

/*
 * The drives cannot signal anything without GHC.IE. Only set it once the
 * parent's handlers are installed: an INTx line may be shared.
 */
static int nvme_remap_enable_irqs(struct nvme_remap_dev *nrdev)
{
	struct pci_dev *dev = nrdev->dev;
	void __iomem *mmio;
	u32 ghc, isr;

	mmio = ioremap(pci_resource_start(dev, AHCI_PCI_BAR_STANDARD), SZ_4K);
	if (!mmio)
		return -ENOMEM;

	ghc = readl(mmio + AHCI_HOST_CTL);
	isr = readl(mmio + AHCI_HOST_IRQ_STAT);
	if (isr)
		writel(isr, mmio + AHCI_HOST_IRQ_STAT);
	writel(ghc | AHCI_HOST_AHCI_EN | AHCI_HOST_IRQ_EN, mmio + AHCI_HOST_CTL);
	ghc = readl(mmio + AHCI_HOST_CTL);
	dev_info(&dev->dev, "enabled GHC.IE: GHC=0x%08x (stale IS=0x%08x)\n",
		 ghc, isr);
	iounmap(mmio);
	return 0;
}

static void nvme_remap_free_virt_irq(void *data)
{
	struct nvme_remap_dev *nrdev = data;

	irq_free_descs(nrdev->first_virq, MAX_CHILDREN);
}

static void nvme_remap_stop_poll(void *data)
{
	struct nvme_remap_dev *nrdev = data;

	hrtimer_cancel(&nrdev->poll_timer);
}

static void nvme_remap_free_msix(void *data)
{
	struct pci_dev *dev = data;

	pci_free_irq_vectors(dev);
}

static void nvme_remap_remove_root_bus(void *data)
{
	struct nvme_remap_dev *nrdev = data;
	void __iomem *mmio;

	pci_stop_root_bus(nrdev->bus);
	pci_remove_root_bus(nrdev->bus);

	mmio = ioremap(pci_resource_start(nrdev->dev, AHCI_PCI_BAR_STANDARD), SZ_4K);
	if (mmio) {
		u32 ghc = readl(mmio + AHCI_HOST_CTL);

		writel(ghc & ~AHCI_HOST_IRQ_EN, mmio + AHCI_HOST_CTL);
		iounmap(mmio);
	}
}

static void nvme_remap_add_child(struct nvme_remap_dev *nrdev, int slot)
{
	struct pci_dev *dev = nrdev->dev;
	int bar = slot ? 0 : AHCI_PCI_BAR_STANDARD;
	struct pci_dev *child;
	int ret;

	child = pci_scan_single_device(nrdev->bus, PCI_DEVFN(slot, 0));
	if (!child) {
		dev_warn(&dev->dev, "pci_scan_single_device slot %d failed\n",
			 slot);
		return;
	}
	child->resource[bar].flags |= IORESOURCE_PCI_FIXED;
	ret = pci_claim_resource(child, bar);
	if (ret)
		dev_warn(&dev->dev, "slot %d BAR%d claim returned %d\n",
			 slot, bar, ret);
	child->irq = nrdev->child[slot].virq;
	set_dev_node(&child->dev, dev_to_node(&dev->dev));
	if (!slot) {
		/*
		 * Runtime suspend in ahci clears GHC.IE, which would also
		 * silence the NVMe drives: never let it happen.
		 */
		pm_runtime_get_noresume(&child->dev);
		nrdev->ahci = child;
	}
	dev_info(&dev->dev, "synthesized %s device %s BAR%d=%pR irq=%d\n",
		 slot ? "NVMe" : "AHCI", pci_name(child), bar,
		 &child->resource[bar], child->irq);
}

static void nvme_remap_nvme_work(struct work_struct *work)
{
	struct nvme_remap_dev *nrdev =
		container_of(work, struct nvme_remap_dev, nvme_work);
	unsigned long end = jiffies + msecs_to_jiffies(ahci_wait_ms);
	int i;

	/* Load ahci now rather than let it show up once the NVMe are in use */
	if (nrdev->ahci)
		request_module("ahci");

	while (nrdev->ahci && !device_is_bound(&nrdev->ahci->dev)) {
		if (READ_ONCE(nrdev->stopping))
			return;
		if (time_after(jiffies, end))
			break;
		msleep(20);
	}

	pci_lock_rescan_remove();
	if (nrdev->ahci && !device_is_bound(&nrdev->ahci->dev)) {
		dev_err(&nrdev->dev->dev,
			"ahci did not bind within %u ms: SATA disks are left out until next boot, adding NVMe\n",
			ahci_wait_ms);
		pm_runtime_put_noidle(&nrdev->ahci->dev);
		pci_stop_and_remove_bus_device(nrdev->ahci);
		nrdev->ahci = NULL;
		/* a failed ahci probe may have left the HBA with IE off */
		nvme_remap_enable_irqs(nrdev);
	}

	for (i = 0; i < nrdev->num_remapped_devices; i++)
		nvme_remap_add_child(nrdev, i + 1);
	pci_bus_add_devices(nrdev->bus);
	pci_unlock_rescan_remove();
}

static void nvme_remap_cancel_work(void *data)
{
	struct nvme_remap_dev *nrdev = data;

	WRITE_ONCE(nrdev->stopping, true);
	cancel_work_sync(&nrdev->nvme_work);
}

static int nvme_remap_probe(struct pci_dev *dev,
			    const struct pci_device_id *id)
{
	struct nvme_remap_dev *nrdev;
	LIST_HEAD(resources);
	int i, ret;

	nrdev = devm_kzalloc(&dev->dev, sizeof(*nrdev), GFP_KERNEL);
	if (!nrdev)
		return -ENOMEM;

	nrdev->dev = dev;
	nrdev->sysdata.domain = find_free_domain();
	nrdev->sysdata.node = dev_to_node(&dev->dev);
#if IS_ENABLED(CONFIG_VMD)
	nrdev->sysdata.vmd_dev = use_vmd_dma ? dev : NULL;
#else
	if (device_iommu_mapped(&dev->dev)) {
		dev_err(&dev->dev, "needs CONFIG_VMD when the IOMMU is on\n");
		return -EOPNOTSUPP;
	}
#endif
	pci_set_drvdata(dev, nrdev);

	ret = pcim_enable_device(dev);
	if (ret < 0)
		return ret;

	pci_set_master(dev);
	pci_intx(dev, 1);

	ret = find_remapped_devices(nrdev, &resources);
	if (ret) {
		pci_free_resource_list(&resources);
		return ret;
	}

	/*
	 * LIFO devm order:
	 *   1) virtual IRQ descriptors
	 *   2) parent interrupt vectors, then their handlers
	 *   3) poll timer
	 *   4) virtual root bus (torn down FIRST on remove)
	 */
	nrdev->first_virq = irq_alloc_descs(-1, 0, MAX_CHILDREN,
					    dev_to_node(&dev->dev));
	if (nrdev->first_virq < 0) {
		pci_free_resource_list(&resources);
		return nrdev->first_virq;
	}
	for (i = 0; i < MAX_CHILDREN; i++) {
		nrdev->child[i].virq = nrdev->first_virq + i;
		irq_set_chip_and_handler(nrdev->child[i].virq, &nr_irq_chip,
					 handle_edge_irq);
	}
	ret = devm_add_action_or_reset(&dev->dev, nvme_remap_free_virt_irq, nrdev);
	if (ret) {
		pci_free_resource_list(&resources);
		return ret;
	}

	if (use_msix) {
		int max_vecs = pci_msix_vec_count(dev);
		int nvecs;

		if (max_vecs > MAX_MSIX_VECS)
			max_vecs = MAX_MSIX_VECS;

		if (max_vecs > 0) {
			nvecs = pci_alloc_irq_vectors(dev, 1, max_vecs, PCI_IRQ_MSIX);
			if (nvecs > 0) {
				struct nr_msix_vec *vecs;

				nrdev->msix_nvecs = nvecs;
				ret = devm_add_action_or_reset(&dev->dev,
							       nvme_remap_free_msix,
							       dev);
				if (ret) {
					pci_free_resource_list(&resources);
					return ret;
				}

				vecs = devm_kcalloc(&dev->dev, nvecs, sizeof(*vecs),
						    GFP_KERNEL);
				if (!vecs) {
					pci_free_resource_list(&resources);
					return -ENOMEM;
				}

				for (i = 0; i < nvecs; i++) {
					vecs[i].nrdev = nrdev;
					vecs[i].vec_idx = i;
					vecs[i].owner = -1;
					ret = devm_request_irq(&dev->dev,
							       pci_irq_vector(dev, i),
							       nvme_remap_msix_isr,
							       IRQF_NO_THREAD,
							       "intel-nvme-remap",
							       &vecs[i]);
					if (ret) {
						dev_err(&dev->dev,
							"devm_request_irq vec %d failed: %d\n",
							i, ret);
						pci_free_resource_list(&resources);
						return ret;
					}
				}

				dev_info(&dev->dev,
					 "allocated %d/%d MSI-X vectors on parent\n",
					 nvecs, max_vecs);
			} else {
				dev_warn(&dev->dev,
					 "pci_alloc_irq_vectors(MSIX, max=%d) returned %d; falling back to INTx irq=%d\n",
					 max_vecs, nvecs, dev->irq);
			}
		} else {
			dev_warn(&dev->dev,
				 "pci_msix_vec_count returned %d; falling back to INTx irq=%d\n",
				 max_vecs, dev->irq);
		}
	}

	if (!nrdev->msix_nvecs) {
		pci_intx(dev, 1);
		ret = devm_request_irq(&dev->dev, dev->irq, nvme_remap_intx_isr,
				       IRQF_SHARED | IRQF_NO_THREAD,
				       "intel-nvme-remap", nrdev);
		if (ret) {
			/* Polling can still carry the disks */
			dev_err(&dev->dev, "INTx irq %d unusable: %d\n",
				dev->irq, ret);
			if (!poll_ms) {
				pci_free_resource_list(&resources);
				return ret;
			}
		}
	}

	hrtimer_setup(&nrdev->poll_timer, nvme_remap_poll, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL_HARD);
	nrdev->fast_until = jiffies;
	ret = devm_add_action_or_reset(&dev->dev, nvme_remap_stop_poll, nrdev);
	if (!ret)
		ret = nvme_remap_enable_irqs(nrdev);
	if (ret) {
		pci_free_resource_list(&resources);
		return ret;
	}

	nrdev->busn_res = (struct resource){
		.name	= "intel-nvme-remap busn",
		.start	= 0,
		.end	= 0,
		.flags	= IORESOURCE_BUS | IORESOURCE_PCI_FIXED,
	};
	pci_add_resource(&resources, &nrdev->busn_res);

	nrdev->bus = pci_create_root_bus(&dev->dev, 0, &nvme_remap_pci_ops,
					 &nrdev->sysdata, &resources);
	if (!nrdev->bus) {
		pci_free_resource_list(&resources);
		return -ENODEV;
	}

	ret = devm_add_action_or_reset(&dev->dev, nvme_remap_remove_root_bus,
				       nrdev);
	if (ret)
		return ret;

	nrdev->bus->bus_flags |= PCI_BUS_FLAGS_NO_MSI;

	dev_info(&dev->dev, "created virtual root bus %04x:00 (msix_nvecs=%d, vmd_dma=%d)\n",
		 nrdev->sysdata.domain, nrdev->msix_nvecs,
#if IS_ENABLED(CONFIG_VMD)
		 nrdev->sysdata.vmd_dev != NULL
#else
		 0
#endif
		);

	INIT_WORK(&nrdev->nvme_work, nvme_remap_nvme_work);
	ret = devm_add_action_or_reset(&dev->dev, nvme_remap_cancel_work,
				       nrdev);
	if (ret)
		return ret;

	/* Disks hang off this module from here on: never let it be unloaded */
	__module_get(THIS_MODULE);

	if (poll_ms)
		hrtimer_start(&nrdev->poll_timer, ms_to_ktime(poll_ms),
			      HRTIMER_MODE_REL_HARD);

	if (nrdev->has_sata) {
		pci_lock_rescan_remove();
		nvme_remap_add_child(nrdev, 0);
		pci_bus_add_devices(nrdev->bus);
		pci_unlock_rescan_remove();
	}
	queue_work(system_long_wq, &nrdev->nvme_work);
	return 0;
}

static const struct pci_device_id nvme_remap_ids[] = {
	{
		PCI_VDEVICE(INTEL, PCI_ANY_ID),
		.class = PCI_CLASS_STORAGE_RAID << 8,
		.class_mask = 0xffffff00,
	},
	{ 0, }
};
MODULE_DEVICE_TABLE(pci, nvme_remap_ids);

/*
 * Resuming would make ahci reset the HBA under the NVMe drives. Refuse to
 * sleep, and do it in prepare(), before any of the children is suspended.
 */
static int nvme_remap_prepare(struct device *dev)
{
	dev_err(dev, "suspend is not supported with remapped NVMe drives\n");
	return -EBUSY;
}

static const struct dev_pm_ops nvme_remap_pm = {
	.prepare = pm_sleep_ptr(nvme_remap_prepare),
};

static struct pci_driver nvme_remap_drv = {
	.name		= KBUILD_MODNAME,
	.id_table	= nvme_remap_ids,
	.probe		= nvme_remap_probe,
	.dev_groups	= nvme_remap_groups,
	.driver		= {
		.suppress_bind_attrs = true,
		.pm = &nvme_remap_pm,
	},
};
module_pci_driver(nvme_remap_drv);

MODULE_AUTHOR("Daniel Drake <drake@endlessm.com>, Emilio Diaz Segovia (ElMiloPy)");
MODULE_DESCRIPTION("Access Intel RST remapped NVMe devices via virtual PCI bus");
MODULE_VERSION("1.0.1.2");
MODULE_LICENSE("GPL v2");
