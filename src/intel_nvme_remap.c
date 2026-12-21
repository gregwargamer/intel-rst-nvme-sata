// SPDX-License-Identifier: GPL-2.0
/*
 * intel-nvme-remap: expose Intel RST remapped NVMe devices behind AHCI/RAID
 * controllers without modifying the stock Linux kernel.
 *
 * Adapted from Daniel Drake's Endless OS driver (2019).
 * Uses the existing CONFIG_VMD hook in struct pci_sysdata so
 * pci_real_dma_dev() redirects DMA/IOMMU lookups to the parent controller.
 * Forwards parent MSI-X vectors (BAR0 vector table / BAR1 PBA) to a virtual
 * edge-triggered IRQ shared by the synthesized NVMe children.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/ahci-remap.h>
#include <linux/bitmap.h>
#include <linux/bits.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/sizes.h>
#include <asm/pci.h>

#define AHCI_PCI_BAR_STANDARD	5
#define AHCI_HOST_CTL		0x04
#define AHCI_HOST_IRQ_STAT	0x08
#define AHCI_HOST_PORTS_IMPL	0x0c
#define AHCI_HOST_IRQ_EN	BIT(1)
#define AHCI_HOST_AHCI_EN	BIT(31)
#define VIRT_CFG_SIZE		256
#define MAX_MSIX_VECS		256

static bool use_vmd_dma = true;
module_param(use_vmd_dma, bool, 0444);
MODULE_PARM_DESC(use_vmd_dma,
		 "Route DMA/IOMMU lookups through parent via sysdata.vmd_dev (default: true)");

static bool use_msix = true;
module_param(use_msix, bool, 0444);
MODULE_PARM_DESC(use_msix,
		 "Enable parent MSI-X vector forwarding (default: true)");

static bool debug;
module_param(debug, bool, 0444);
MODULE_PARM_DESC(debug,
		 "Enable verbose register/PBA debug logging (default: false)");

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
	int			virt_irq;
	int			msix_nvecs;
	DECLARE_BITMAP(seen_vecs, MAX_MSIX_VECS);
};

struct nr_msix_vec {
	struct nvme_remap_dev	*nrdev;
	int			vec_idx;
};

static void nr_irq_noop(struct irq_data *d) {}

static struct irq_chip nr_irq_chip = {
	.name		= "intel-nvme-remap",
	.irq_ack	= nr_irq_noop,
	.irq_mask	= nr_irq_noop,
	.irq_unmask	= nr_irq_noop,
};

static irqreturn_t nvme_remap_msix_isr(int irq, void *data)
{
	struct nr_msix_vec *v = data;
	struct nvme_remap_dev *nrdev = v->nrdev;

	if (debug && v->vec_idx < MAX_MSIX_VECS &&
	    !test_and_set_bit(v->vec_idx, nrdev->seen_vecs))
		dev_info(&nrdev->dev->dev, "MSI-X vector %d (irq %d) fired\n",
			 v->vec_idx, irq);

	generic_handle_irq(nrdev->virt_irq);
	return IRQ_HANDLED;
}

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

static int nvme_remap_pci_read(struct pci_bus *bus, unsigned int devfn,
			       int where, int size, u32 *value)
{
	struct nvme_remap_dev *nrdev = nrdev_from_bus(bus);
	unsigned int slot = PCI_SLOT(devfn);
	unsigned int func = PCI_FUNC(devfn);
	u8 cfg[VIRT_CFG_SIZE];
	int idx;

	*value = ~0U;

	if (func != 0 || slot < 1 || slot > nrdev->num_remapped_devices)
		return PCIBIOS_DEVICE_NOT_FOUND;

	if (where < 0 || size <= 0 || where + size > VIRT_CFG_SIZE ||
	    (where & (size - 1)))
		return PCIBIOS_BAD_REGISTER_NUMBER;

	idx = slot - 1;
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

	if (func != 0 || slot < 1 || slot > nrdev->num_remapped_devices)
		return PCIBIOS_DEVICE_NOT_FOUND;

	if (where < 0 || size <= 0 || where + size > VIRT_CFG_SIZE ||
	    (where & (size - 1)))
		return PCIBIOS_BAD_REGISTER_NUMBER;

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

	{
		u32 ghc = readl(mmio + AHCI_HOST_CTL);
		u32 isr = readl(mmio + AHCI_HOST_IRQ_STAT);

		if (isr)
			writel(isr, mmio + AHCI_HOST_IRQ_STAT);
		writel(ghc | AHCI_HOST_AHCI_EN | AHCI_HOST_IRQ_EN,
		       mmio + AHCI_HOST_CTL);
		ghc = readl(mmio + AHCI_HOST_CTL);
		dev_info(&dev->dev, "enabled GHC.IE: GHC=0x%08x (stale IS=0x%08x)\n",
			 ghc, isr);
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

	nrdev->mmio_res = (struct resource){
		.name	= "intel-nvme-remap mmio",
		.start	= bar_start + AHCI_REMAP_N_OFFSET,
		.end	= bar_start + AHCI_REMAP_N_OFFSET +
			  AHCI_MAX_REMAP * AHCI_REMAP_N_SIZE - 1,
		.flags	= IORESOURCE_MEM,
	};
	pci_add_resource(resources, &nrdev->mmio_res);

	nrdev->num_remapped_devices = count;
	dev_info(&dev->dev, "found %d remapped NVMe device(s)\n", count);
	return 0;
}

static void nvme_remap_free_virt_irq(void *data)
{
	struct nvme_remap_dev *nrdev = data;

	irq_free_descs(nrdev->virt_irq, 1);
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

static int nvme_remap_probe(struct pci_dev *dev,
			    const struct pci_device_id *id)
{
	struct nvme_remap_dev *nrdev;
	struct pci_dev *child;
	LIST_HEAD(resources);
	int child_irq;
	int i, ret;

	nrdev = devm_kzalloc(&dev->dev, sizeof(*nrdev), GFP_KERNEL);
	if (!nrdev)
		return -ENOMEM;

	nrdev->dev = dev;
	nrdev->sysdata.domain = find_free_domain();
	nrdev->sysdata.node = dev_to_node(&dev->dev);
#if IS_ENABLED(CONFIG_VMD)
	nrdev->sysdata.vmd_dev = use_vmd_dma ? dev : NULL;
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
	 *   1) virt_irq descriptor
	 *   2) parent MSI-X vector allocation
	 *   3) parent MSI-X handlers
	 *   4) virtual root bus (torn down FIRST on remove)
	 */
	nrdev->virt_irq = irq_alloc_descs(-1, 0, 1, dev_to_node(&dev->dev));
	if (nrdev->virt_irq < 0) {
		pci_free_resource_list(&resources);
		return nrdev->virt_irq;
	}
	irq_set_chip_and_handler(nrdev->virt_irq, &nr_irq_chip, handle_edge_irq);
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
					ret = devm_request_irq(&dev->dev,
							       pci_irq_vector(dev, i),
							       nvme_remap_msix_isr,
							       0,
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
					 "allocated %d/%d MSI-X vectors on parent, forwarding to virt_irq=%d\n",
					 nvecs, max_vecs, nrdev->virt_irq);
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

	child_irq = (nrdev->msix_nvecs > 0) ? nrdev->virt_irq : dev->irq;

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

	dev_info(&dev->dev, "created virtual root bus %04x:00 (child_irq=%d, msix_nvecs=%d, vmd_dma=%d)\n",
		 nrdev->sysdata.domain, child_irq, nrdev->msix_nvecs,
#if IS_ENABLED(CONFIG_VMD)
		 nrdev->sysdata.vmd_dev != NULL
#else
		 0
#endif
		);

	for (i = 0; i < nrdev->num_remapped_devices; i++) {
		child = pci_scan_single_device(nrdev->bus, PCI_DEVFN(i + 1, 0));
		if (!child) {
			dev_warn(&dev->dev, "pci_scan_single_device slot %d failed\n",
				 i + 1);
			continue;
		}
		child->resource[0].flags |= IORESOURCE_PCI_FIXED;
		ret = pci_claim_resource(child, 0);
		if (ret)
			dev_warn(&dev->dev, "slot %d BAR0 claim returned %d\n",
				 i + 1, ret);
		child->irq = child_irq;
		set_dev_node(&child->dev, dev_to_node(&dev->dev));
		dev_info(&dev->dev, "synthesized NVMe device %s BAR0=%pR irq=%d\n",
			 pci_name(child), &child->resource[0], child->irq);
	}

	pci_bus_add_devices(nrdev->bus);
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

static struct pci_driver nvme_remap_drv = {
	.name		= KBUILD_MODNAME,
	.id_table	= nvme_remap_ids,
	.probe		= nvme_remap_probe,
};
module_pci_driver(nvme_remap_drv);

MODULE_AUTHOR("Daniel Drake <drake@endlessm.com>, Emilio Diaz Segovia (ElMiloPy)");
MODULE_DESCRIPTION("Access Intel RST remapped NVMe devices via virtual PCI bus");
MODULE_VERSION("1.0.0");
MODULE_LICENSE("GPL v2");
