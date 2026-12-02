// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Per-AHCI-port LED activity triggers.
 *
 * - One trigger per AHCI PCI port, "ahci-<pci name>-p<port>", blinked on each
 *   command libata issues there; gpio-leds picks it via linux,default-trigger.
 * - Mainline has only ledtrig-disk (all disks); ataN ids reorder across boots (#329).
 * - ata_qc_issue tracepoint is not exported: looked up by name.
 * - Replaces stock's ahci.c/libahci.c EM-message GPIO hack (4.19 vendor tree).
 *
 * Copyright (C) 2026 Awto / Daniel Tyrrell
 */

#include <linux/device.h>
#include <linux/leds.h>
#include <linux/libata.h>
#include <linux/module.h>
#include <linux/mod_devicetable.h>
#include <linux/pci.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/tracepoint.h>

/* Same on/off period as mainline ledtrig-disk (BLINK_DELAY, ms). */
#define ATA_LEDTRIG_BLINK_MS	30
#define ATA_LEDTRIG_MAX		32

struct ata_ledtrig_port {
	struct ata_port *ap;		/* compared only, never dereferenced */
	struct led_trigger *trig;
};

struct ata_ledtrig {
	struct tracepoint *tp;
	unsigned int n;
	struct ata_ledtrig_port port[ATA_LEDTRIG_MAX];
};

static void ata_ledtrig_issue(void *data, struct ata_queued_cmd *qc)
{
	struct ata_ledtrig *priv = data;
	unsigned int i;

	for (i = 0; i < priv->n; i++) {
		if (priv->port[i].ap == qc->ap) {
			led_trigger_blink_oneshot(priv->port[i].trig,
						  ATA_LEDTRIG_BLINK_MS,
						  ATA_LEDTRIG_BLINK_MS, 0);
			return;
		}
	}
}

static void ata_ledtrig_find_tp(struct tracepoint *tp, void *priv)
{
	struct tracepoint **out = priv;

	if (!strcmp(tp->name, "ata_qc_issue"))
		*out = tp;
}

/* libata's own drivers set the ata_host as drvdata on the PCI device. */
static struct ata_host *ata_ledtrig_host(struct pci_dev *pdev)
{
	struct device_driver *drv = pdev->dev.driver;

	if ((pdev->class >> 8) != PCI_CLASS_STORAGE_SATA_AHCI || !drv ||
	    strncmp(drv->name, "ahci", 4))
		return NULL;
	return pci_get_drvdata(pdev);
}

static void ata_ledtrig_release(struct ata_ledtrig *priv)
{
	unsigned int i;

	for (i = 0; i < priv->n; i++)
		led_trigger_unregister_simple(priv->port[i].trig);
	priv->n = 0;
}

static int ata_ledtrig_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct pci_dev *pci = NULL;
	struct ata_ledtrig *priv;
	int i, ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	for_each_kernel_tracepoint(ata_ledtrig_find_tp, &priv->tp);
	if (!priv->tp)
		return dev_err_probe(dev, -ENODEV,
				     "no ata_qc_issue tracepoint (CONFIG_TRACEPOINTS?)\n");

	for_each_pci_dev(pci) {
		struct ata_host *host;

		device_lock(&pci->dev);
		host = ata_ledtrig_host(pci);
		for (i = 0; host && i < host->n_ports; i++) {
			struct ata_ledtrig_port *p = &priv->port[priv->n];
			char *name;

			if (priv->n == ATA_LEDTRIG_MAX)
				break;
			name = devm_kasprintf(dev, GFP_KERNEL, "ahci-%s-p%u",
					      pci_name(pci), host->ports[i]->port_no);
			if (!name)
				break;
			led_trigger_register_simple(name, &p->trig);
			if (!p->trig)
				continue;
			p->ap = host->ports[i];
			priv->n++;
		}
		device_unlock(&pci->dev);
	}

	/* AHCI not bound yet: retry once more drivers have probed. */
	if (!priv->n)
		return -EPROBE_DEFER;

	ret = tracepoint_probe_register(priv->tp, ata_ledtrig_issue, priv);
	if (ret) {
		ata_ledtrig_release(priv);
		return dev_err_probe(dev, ret, "tracepoint register failed\n");
	}

	platform_set_drvdata(pdev, priv);
	dev_info(dev, "%u AHCI port LED triggers\n", priv->n);
	return 0;
}

static void ata_ledtrig_remove(struct platform_device *pdev)
{
	struct ata_ledtrig *priv = platform_get_drvdata(pdev);

	tracepoint_probe_unregister(priv->tp, ata_ledtrig_issue, priv);
	tracepoint_synchronize_unregister();
	ata_ledtrig_release(priv);
}

static const struct of_device_id ata_ledtrig_of_match[] = {
	{ .compatible = "awto,ahci-port-led-triggers" },
	{ }
};
MODULE_DEVICE_TABLE(of, ata_ledtrig_of_match);

static struct platform_driver ata_ledtrig_driver = {
	.probe = ata_ledtrig_probe,
	.remove = ata_ledtrig_remove,
	.driver = {
		.name = "ata-ledtrig",
		.of_match_table = ata_ledtrig_of_match,
	},
};
module_platform_driver(ata_ledtrig_driver);

MODULE_DESCRIPTION("Per-AHCI-port LED activity triggers");
MODULE_AUTHOR("Daniel Tyrrell <dan@awto.au>");
MODULE_LICENSE("GPL");
