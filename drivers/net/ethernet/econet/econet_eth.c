// SPDX-License-Identifier: GPL-2.0-only
/*
 * EcoNet EN751221 Ethernet Driver
 *
 * This Ethernet system consists of 2 QDMA engines and 2 GDM ports.
 *
 * The QDMA engine manages DMA and also QoS prioritization, taking advantage of
 * the fact that the packet is in memory and can therefore be sent at the
 * appropriate time.
 *
 * The GDM port is the outward-facing port of the Ethernet device and it
 * corrisponds to the net_device that are registered with the kernel.
 *
 * The QDMAs are *loosely* coupled with the GDM ports, it is possible to send
 * a packet to GDM2 by registering it with QDMA1 or vice versa. On the receive
 * side, the GDM is configured which QDMA to send various types of packets to.
 * Practically speaking, it is sensible to link GDM1 with QDMA1 and GDM2 with
 * QDMA2.
 *
 * When sending, the GDM driver must in fact register the packet with a QDMA
 * engine. The main driver (this file) passes an opaque QDMA driver struct to
 * the GDM driver which then calls en75_qdma_xmit() when it has a packet to
 * send. In order to avoid race conditions during driver teardown, the GDM
 * calls en75_qdma_use() and only calls en75_qdma_unuse() when the GDM driver
 * itself is tearing down. The QDMA will not teardown until it no longer has
 * any users. Any number of GDMs could share a QDMA without problem.
 */
#include <linux/debugfs.h>
#include <linux/dma-mapping.h>
#include <linux/skbuff.h>
#include <linux/etherdevice.h>
#include <linux/seq_file.h>
#include <linux/sysfs.h>
#include <net/dsa.h>
#include <linux/platform_device.h>
#include <linux/reset.h>
#include <linux/of_net.h>

#include "gdm_regs.h"
#include "linux/dev_printk.h"
#include "linux/ioport.h"
#include "linux/mdio.h"
#include "linux/netdevice.h"
#include "qdma_desc.h"
#include "qdma_regs.h"
#include "econet_eth_pvt.h"
#include "econet_ppe.h"

/* MT7530 switch configuration */
#define  PMCR_FORCE_FDX			BIT(1)
#define  PMCR_FORCE_LNK			BIT(0)
#define  PMCR_FORCE_SPEED_1000		BIT(3)
#define  PMCR_BACKOFF_EN		BIT(9)
#define  PMCR_BACKPR_EN			BIT(8)
#define  PMCR_MAC_MODE			BIT(16)
#define  MT7530_FORCE_MODE		BIT(15)
#define  PMCR_MAC_TX_EN			BIT(14)
#define  PMCR_MAC_RX_EN			BIT(13)
#define  PMCR_IFG_XMIT_MASK		GENMASK(19, 18)
#define  PMCR_IFG_XMIT(x)		FIELD_PREP(PMCR_IFG_XMIT_MASK, x)
#define    IFG_64BIT 2
/* Match bootloader value, 0x9e30b */
#define EN75_PMCR_CONFIG (u32)( \
		PMCR_FORCE_FDX | PMCR_FORCE_LNK | PMCR_FORCE_SPEED_1000 | \
		PMCR_BACKOFF_EN | PMCR_BACKPR_EN | PMCR_MAC_MODE | \
		MT7530_FORCE_MODE | PMCR_MAC_TX_EN | PMCR_MAC_RX_EN | \
		PMCR_IFG_XMIT(IFG_64BIT) \
	)
#define MT753X_PMCR_P(x)		(0x3000 + ((x) * 0x100))

#define MT753X_MFC			0x10
#define  BC_FFP_MASK			GENMASK(31, 24)
#define  BC_FFP(x)			FIELD_PREP(BC_FFP_MASK, x)
#define  UNM_FFP_MASK			GENMASK(23, 16)
#define  UNM_FFP(x)			FIELD_PREP(UNM_FFP_MASK, x)
#define  UNU_FFP_MASK			GENMASK(15, 8)
#define  UNU_FFP(x)			FIELD_PREP(UNU_FFP_MASK, x)
#define  MT7530_CPU_EN			BIT(7)
#define  MT7530_CPU_PORT_MASK		GENMASK(6, 4)
#define  MT7530_CPU_PORT(x)		FIELD_PREP(MT7530_CPU_PORT_MASK, x)

#define EN75_MFC_CONFIG (u32)( \
		BC_FFP(0xff) | UNM_FFP(0xff) | UNU_FFP(0xff) | \
		MT7530_CPU_EN | MT7530_CPU_PORT(6) \
	)

#define SWITCH_MAC_HI			0x30e8
#define SWITCH_MAC_LO			0x30e4

static bool ppe_offload = true;
module_param(ppe_offload, bool, 0444);
MODULE_PARM_DESC(ppe_offload,
		 "Bring up the PPE hardware flow-offload engine and route GDM ingress through it (default on)");

struct en75_eth_pvt {
	struct en75_eth			pub;
	const struct en75_soc_data	*soc;
	struct net_device		*ports[EN75_NUM_GDM_PORTS];
	struct en751221_regs __iomem	*regs;
	struct reset_control		*reset;
	int				qdma_irq[EN75_NUM_QDMA * QDMA_NUM_IRQS];
	struct en75_qdma		*qdma[EN75_NUM_QDMA];
	struct en75_debug		*debug;
	struct en75_ppe			*ppe;
	struct en75_foe_entry		*foe_table;
	dma_addr_t			foe_phys;
	bool				ppe_running;
	struct dentry			*ppe_regs_dentry;
	struct dentry			*ppe_flows_dentry;
	bool				sysfs_added;
	/* Whether our register window covers the on-die switch, see probe. */
	bool				has_switch_regs;
};

union gdm_regs {
	struct gdm	regs;
	u32		words[0x800 / sizeof(u32)];
};

struct en751221_regs {
	/* BFB50000 - BFB50400 */
	u32		fe[0x400 / sizeof(u32)];

	/* BFB50400 - BFB50C00 */
	union gdm_regs	port0;

	/* BFB50C00 - BFB51000 */
	u32		ppe[0x400 / sizeof(u32)];

	/* BFB51000 - BFB51400 */
	u32		unknown_deadbeef[0x400 / sizeof(u32)];

	/* BFB51400 - BFB51C00 */
	union gdm_regs	port1;

	/* BFB51C00 - BFB52000 */
	u32		unknown_deadbeef2[0x400 / sizeof(u32)];

	/* BFB52000 - BFB52400 */
	u32		ppe_accounting[0x400 / sizeof(u32)];

	/* BFB52400 - BFB54000 */
	u32		ppe_unused[0x1c00 / sizeof(u32)];

	/* BFB54000 - BFB56000 */
	struct qregs	qdma_regs[EN75_NUM_QDMA];

	/* BFB56000 - BFB58000 */
	u32		unknown_zeroed[0x2000 / sizeof(u32)];

	/* BFB58000 - BFB60000 */
	u32		switch_regs[0x8000 / sizeof(u32)];
};
_Static_assert(sizeof(struct en751221_regs) == 0x10000, "en751221_regs size incorrect");

bool en75_ppe_enabled(struct en75_eth *eth)
{
	struct en75_eth_pvt *ep = (struct en75_eth_pvt *)eth;

	return ep && ep->ppe_running;
}

struct en75_ppe *en75_eth_ppe(struct en75_eth *eth)
{
	struct en75_eth_pvt *ep = (struct en75_eth_pvt *)eth;

	return ep ? ep->ppe : NULL;
}

struct net_device *en75_get_port(struct en75_eth *eth, enum etx_fport sport)
{
	struct en75_eth_pvt *ep = (struct en75_eth_pvt *) eth;

	if (sport == ETX_FPORT_GDM2) {
		return ep->ports[1];
	} else {
		if (sport != ETX_FPORT_GDM1 && !(sport & ERX_SPORT_FROM_SWITCH))
			dev_info_ratelimited(eth->dev,
					     "rx: on unexpected fport %d\n",
					     sport);
		return ep->ports[0];
	}
}

int en75_port_set_macaddr(struct en75_eth *eth, enum etx_fport portn, const u8 *addr)
{
	struct en75_eth_pvt *ep = (struct en75_eth_pvt *) eth;
	u32 __iomem *reg = ep->regs->switch_regs;
	struct gdm_mymac_msb msb = { .word = 0 };
	struct gdm_mymac_lsb lsb = { .word = 0 };

	/*
	 * This programs the switch source MAC address (SMACCR). Those
	 * registers live in the switch register block, so when the switch is
	 * managed by the mt7530 DSA driver they are not ours to write.
	 */
	if (!ep->has_switch_regs)
		return 0;

	if (portn != ETX_FPORT_GDM1)
		return 0;

	set_gdm_mymac_msb_a(&msb, addr[0]);
	set_gdm_mymac_msb_b(&msb, addr[1]);
	set_gdm_mymac_lsb_c(&lsb, addr[2]);
	set_gdm_mymac_lsb_d(&lsb, addr[3]);
	set_gdm_mymac_lsb_e(&lsb, addr[4]);
	set_gdm_mymac_lsb_f(&lsb, addr[5]);

	en75_wreg(lsb, (struct gdm_mymac_lsb *)&reg[SWITCH_MAC_LO / 4]);
	en75_wreg(msb, (struct gdm_mymac_msb *)&reg[SWITCH_MAC_HI / 4]);

	return 0;
}

static int en75_init_port(struct en75_eth_pvt *eth, struct device_node *np)
{
	const __be32 *id_ptr = of_get_property(np, "reg", NULL);
	struct net_device *dev;
	u32 id;

	if (!id_ptr) {
		dev_err(eth->pub.dev, "missing gdm port id\n");
		return -EINVAL;
	}

	id = be32_to_cpup(id_ptr) + 1;

	if (!id || id > ARRAY_SIZE(eth->ports)) {
		dev_err(eth->pub.dev, "invalid gdm port id: %d\n", id);
		return -EINVAL;
	}

	if (eth->ports[id - 1]) {
		dev_err(eth->pub.dev, "duplicate gdm port id: %d\n", id);
		return -EINVAL;
	}

	if (id == 1)
		dev = en75_alloc_gdm_port(&eth->pub, np,
					  &eth->regs->port0.regs,
					  eth->qdma[0],
					  ETX_FPORT_GDM1,
					  false);
	else if (id == 2)
		dev = en75_alloc_gdm_port(&eth->pub, np,
					  &eth->regs->port1.regs,
					  eth->qdma[1],
					  ETX_FPORT_GDM2,
					  true);
	else
		return -EINVAL;

	if (IS_ERR(dev))
		return PTR_ERR(dev);
	
	eth->ports[id - 1] = dev;
	return 0;
}

static void en75_prepare_qdma_cfg(struct en75_qdma_cfg *cfg,
				  const struct en75_soc_data *soc)
{
	memset(cfg, 0, sizeof(*cfg));
	cfg->num_rx_descs[0] = 512;
	cfg->num_rx_descs[1] = 32;
	cfg->num_tx_descs[0] = 512;
	cfg->num_tx_descs[1] = 32;
	cfg->done_list_size[0] = 1024;
	cfg->fwd_max_packet_size = EN75_MAX_PACKET_SIZE;
	cfg->fwd_low_threshold = 32;
	cfg->num_fwd_descs = 256;
	cfg->soc = soc;
}

static u32 en75_ppe_rd(struct en751221_regs __iomem *regs, u32 off)
{
	return ioread32(&regs->ppe[off / sizeof(u32)]);
}

static void en75_ppe_wr(struct en751221_regs __iomem *regs, u32 off, u32 val)
{
	iowrite32(val, &regs->ppe[off / sizeof(u32)]);
}

static const struct {
	const char	*name;
	u32		off;
} en75_ppe_reg_dump[] = {
	{ "PPE_GLO_CFG",	PPE_GLO_CFG },
	{ "PPE_FLOW_CFG",	PPE_FLOW_CFG },
	{ "PPE_IP_PROT_CHK",	PPE_IP_PROT_CHK },
	{ "PPE_TB_CFG",		PPE_TB_CFG },
	{ "PPE_TB_BASE",	PPE_TB_BASE },
	{ "PPE_TB_USED",	PPE_TB_USED },
	{ "PPE_BNDR",		PPE_BNDR },
	{ "PPE_BIND_LMT_0",	PPE_BIND_LMT_0 },
	{ "PPE_BIND_LMT_1",	PPE_BIND_LMT_1 },
	{ "PPE_KA",		PPE_KA },
	{ "PPE_UNB_AGE",	PPE_UNB_AGE },
	{ "PPE_BND_AGE_0",	PPE_BND_AGE_0 },
	{ "PPE_BND_AGE_1",	PPE_BND_AGE_1 },
	{ "PPE_HASH_SEED",	PPE_HASH_SEED },
	{ "PPE_DFP_CPORT",	PPE_DFP_CPORT },
	{ "PPE_MTU_DRP",	PPE_MTU_DRP },
	{ "PPE_VLAN_TPID",	PPE_VLAN_TPID },
	{ "PPE_CAH_CTRL",	PPE_CAH_CTRL },
};

static int en75_ppe_regs_show(struct seq_file *m, void *v)
{
	struct en75_eth_pvt *eth = m->private;
	int i;

	for (i = 0; i < ARRAY_SIZE(en75_ppe_reg_dump); i++)
		seq_printf(m, "%-16s (0x%03x) = 0x%08x\n",
			   en75_ppe_reg_dump[i].name,
			   en75_ppe_reg_dump[i].off,
			   en75_ppe_rd(eth->regs, en75_ppe_reg_dump[i].off));

	seq_printf(m, "\nppe_offload      = %d\n", eth->ppe_running);
	seq_printf(m, "foe_entries_used = %lu / %d\n",
		   FIELD_GET(PPE_TB_USED_NUM,
			     en75_ppe_rd(eth->regs, PPE_TB_USED)),
		   EN75_PPE_ENTRIES);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(en75_ppe_regs);

DEFINE_SHOW_ATTRIBUTE(en75_ppe_flows);

static ssize_t ppe_flows_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct en75_eth_pvt *eth = dev_get_drvdata(dev);

	return en75_ppe_flows_sysfs_show(eth->ppe, buf);
}
static DEVICE_ATTR_RO(ppe_flows);

static ssize_t ppe_regs_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct en75_eth_pvt *eth = dev_get_drvdata(dev);
	int i, len = 0;

	for (i = 0; i < ARRAY_SIZE(en75_ppe_reg_dump); i++)
		len += sysfs_emit_at(buf, len, "%-16s (0x%03x) = 0x%08x\n",
				     en75_ppe_reg_dump[i].name,
				     en75_ppe_reg_dump[i].off,
				     en75_ppe_rd(eth->regs,
						 en75_ppe_reg_dump[i].off));

	len += sysfs_emit_at(buf, len, "\nppe_offload      = %d\n",
			     eth->ppe_running);
	len += sysfs_emit_at(buf, len, "foe_entries_used = %lu / %d\n",
			     FIELD_GET(PPE_TB_USED_NUM,
				       en75_ppe_rd(eth->regs, PPE_TB_USED)),
			     EN75_PPE_ENTRIES);
	return len;
}
static DEVICE_ATTR_RO(ppe_regs);

static struct attribute *en75_ppe_attrs[] = {
	&dev_attr_ppe_flows.attr,
	&dev_attr_ppe_regs.attr,
	NULL,
};

static const struct attribute_group en75_ppe_attr_group = {
	.attrs = en75_ppe_attrs,
};

static void en75_ppe_stop(struct en75_eth_pvt *eth)
{
	if (!eth->ppe_running && !eth->ppe)
		return;

	eth->ppe_running = false;
	if (eth->regs) {
		en75_ppe_wr(eth->regs, PPE_GLO_CFG, 0);
		en75_ppe_wr(eth->regs, PPE_TB_BASE, 0);
	}
	en75_ppe_flow_exit(eth->ppe);
	eth->ppe = NULL;
}

static void en75_ppe_stop_action(void *data)
{
	en75_ppe_stop(data);
}

static int en75_ppe_start(struct en75_eth_pvt *eth)
{
	struct en751221_regs __iomem *regs = eth->regs;
	struct device *dev = eth->pub.dev;
	u32 val;
	int err;

	eth->foe_table = dmam_alloc_coherent(dev,
					     EN75_PPE_ENTRIES * EN75_PPE_ENTRY_SIZE,
					     &eth->foe_phys, GFP_KERNEL);
	if (!eth->foe_table)
		return -ENOMEM;

	en75_ppe_wr(regs, PPE_TB_BASE, eth->foe_phys);

	/*
	 * ENTRY_80B is deliberately left clear: EN751627 uses a 64-byte FOE
	 * stride regardless of how that bit reads back from reset.
	 */
	val = PPE_TB_CFG_AGE_NON_L4 |
	      PPE_TB_CFG_AGE_UNBIND |
	      PPE_TB_CFG_AGE_TCP |
	      PPE_TB_CFG_AGE_UDP |
	      PPE_TB_CFG_AGE_TCP_FIN |
	      FIELD_PREP(PPE_TB_CFG_SEARCH_MISS, PPE_SEARCH_MISS_FORWARD_BUILD) |
	      FIELD_PREP(PPE_TB_CFG_KEEPALIVE, PPE_KEEPALIVE_DISABLE) |
	      FIELD_PREP(PPE_TB_CFG_HASH_MODE, 1) |
	      FIELD_PREP(PPE_TB_CFG_SCAN_MODE, PPE_SCAN_MODE_CHECK_AGE) |
	      FIELD_PREP(PPE_TB_CFG_ENTRY_NUM, EN75_PPE_ENTRIES_SHIFT);
	en75_ppe_wr(regs, PPE_TB_CFG, val);

	en75_ppe_wr(regs, PPE_IP_PROT_CHK,
		    PPE_IP_PROT_CHK_IPV4 | PPE_IP_PROT_CHK_IPV6);
	en75_ppe_wr(regs, PPE_VLAN_TPID, 0x81008100);

	en75_ppe_wr(regs, PPE_CAH_CTRL, PPE_CAH_CTRL_X_MODE);
	en75_ppe_wr(regs, PPE_CAH_CTRL, 0);
	en75_ppe_wr(regs, PPE_CAH_CTRL, PPE_CAH_CTRL_EN);

	en75_ppe_wr(regs, PPE_FLOW_CFG,
		    PPE_FLOW_CFG_IP6_3T_ROUTE | PPE_FLOW_CFG_IP6_5T_ROUTE |
		    PPE_FLOW_CFG_IP6_6RD | PPE_FLOW_CFG_IP4_NAT |
		    PPE_FLOW_CFG_IP4_NAPT | PPE_FLOW_CFG_IP4_DSLITE |
		    PPE_FLOW_CFG_IP4_NAT_FRAG | PPE_FLOW_CFG_IP4_TCP_FRAG |
		    PPE_FLOW_CFG_IP4_UDP_FRAG);

	en75_ppe_wr(regs, PPE_UNB_AGE,
		    FIELD_PREP(PPE_UNB_AGE_MIN_PACKETS, 1000) |
		    FIELD_PREP(PPE_UNB_AGE_DELTA, 3));
	en75_ppe_wr(regs, PPE_BND_AGE_0,
		    FIELD_PREP(PPE_BND_AGE_0_DELTA_UDP, 12) |
		    FIELD_PREP(PPE_BND_AGE_0_DELTA_NON_L4, 1));
	en75_ppe_wr(regs, PPE_BND_AGE_1,
		    FIELD_PREP(PPE_BND_AGE_1_DELTA_TCP_FIN, 1) |
		    FIELD_PREP(PPE_BND_AGE_1_DELTA_TCP, 7));
	en75_ppe_wr(regs, PPE_BIND_LMT_0,
		    PPE_BIND_LMT_0_QUARTER | PPE_BIND_LMT_0_HALF);
	en75_ppe_wr(regs, PPE_BIND_LMT_1,
		    PPE_BIND_LMT_1_FULL | FIELD_PREP(PPE_BIND_LMT_1_NON_L4, 1));
	en75_ppe_wr(regs, PPE_BNDR,
		    FIELD_PREP(PPE_BNDR_BIND, 30) |
		    FIELD_PREP(PPE_BNDR_PREBIND, 1));

	en75_ppe_wr(regs, PPE_GLO_CFG,
		    PPE_GLO_CFG_EN | PPE_GLO_CFG_IP4_L4_CS_DROP |
		    PPE_GLO_CFG_IP4_CS_DROP | PPE_GLO_CFG_FLOW_DROP_UPDATE);
	en75_ppe_wr(regs, PPE_DFP_CPORT, 0);

	eth->ppe = en75_ppe_flow_init(dev, &regs->fe[0], &regs->ppe[0],
				      eth->foe_table);
	if (IS_ERR(eth->ppe)) {
		en75_ppe_wr(regs, PPE_GLO_CFG, 0);
		en75_ppe_wr(regs, PPE_TB_BASE, 0);
		err = PTR_ERR(eth->ppe);
		eth->ppe = NULL;
		return err;
	}

	eth->ppe_running = true;
	err = devm_add_action_or_reset(dev, en75_ppe_stop_action, eth);
	if (err)
		return err;

	dev_info(dev, "PPE up: %d FOE entries (%dB) at %pad\n",
		 EN75_PPE_ENTRIES, EN75_PPE_ENTRY_SIZE, &eth->foe_phys);
	return 0;
}

static void en75_remove(struct platform_device *pdev)
{
	struct en75_eth_pvt *eth = platform_get_drvdata(pdev);
	int i;

	if (!eth)
		return;

	for (i = 0; i < ARRAY_SIZE(eth->ports); i++) {
		if (!eth->ports[i])
			continue;

		unregister_netdev(eth->ports[i]);
	}

	for (i = 0; i < ARRAY_SIZE(eth->qdma); i++)
		if (eth->qdma[i])
			en75_qdma_destroy(eth->qdma[i]);

	if (eth->sysfs_added) {
		sysfs_remove_group(&pdev->dev.kobj, &en75_ppe_attr_group);
		eth->sysfs_added = false;
	}
	debugfs_remove(eth->ppe_flows_dentry);
	eth->ppe_flows_dentry = NULL;
	debugfs_remove(eth->ppe_regs_dentry);
	eth->ppe_regs_dentry = NULL;
	en75_debugfs_exit(eth->debug);

	en75_ppe_stop(eth);

	for (i = 0; i < ARRAY_SIZE(eth->ports); i++) {
		if (!eth->ports[i])
			continue;

		en75_port_free_metadata(eth->ports[i]);
	}

	platform_set_drvdata(pdev, NULL);
}

static int en75_probe(struct platform_device *pdev)
{
	struct en75_debug_conf debug_conf = {0};
	struct en751221_regs __iomem *regs;
	struct resource *regs_res;
	struct en75_eth_pvt *eth;
	struct en75_qdma_cfg cfg;
	struct device_node *np;
	int i, err, irq;

	eth = devm_kzalloc(&pdev->dev, sizeof(*eth), GFP_KERNEL);
	if (!eth)
		return -ENOMEM;

	eth->soc = of_device_get_match_data(&pdev->dev);
	if (!eth->soc)
		return dev_err_probe(&pdev->dev, -EINVAL, "No matching SoC data\n");

	eth->pub.dev = &pdev->dev;
	platform_set_drvdata(pdev, eth);

	err = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (err)
		return dev_err_probe(&pdev->dev, err, 
				     "failed setting DMA mask\n");

	regs = devm_platform_get_and_ioremap_resource(pdev, 0, &regs_res);
	if (IS_ERR(regs))
		return dev_err_probe(&pdev->dev, PTR_ERR(regs),
				     "failed to map registers\n");

	if (resource_size(regs_res) <
	    offsetof(struct en751221_regs, switch_regs)) {
		return dev_err_probe(&pdev->dev, -EINVAL,
				     "insufficient register space\n");
	}

	/*
	 * The on-die switch sits right above the frame engine in the register
	 * space. When it is managed by the mt7530 DSA driver it is described
	 * by its own device tree node and claims those registers itself, so
	 * the window handed to us stops short of them. In that case we are
	 * purely the DSA conduit and must leave the switch alone.
	 */
	eth->has_switch_regs =
		resource_size(regs_res) >= sizeof(struct en751221_regs);

	eth->regs = regs;

	eth->reset = devm_reset_control_array_get_exclusive(&pdev->dev);
	if (IS_ERR(eth->reset)) {
		dev_warn(&pdev->dev, "failed to get resets %pe\n", eth->reset);
	} else {
		err = reset_control_assert(eth->reset);
		if (err)
			return err;

		msleep(20);
		err = reset_control_deassert(eth->reset);
		if (err)
			return err;
	}

	for (i = 0; i < ARRAY_SIZE(eth->qdma_irq); i++) {
		irq = platform_get_irq(pdev, i);
		if (irq < 0)
			return dev_err_probe(&pdev->dev, irq,
					     "failed to get IRQ %d\n", i);
		eth->qdma_irq[i] = irq;
	}

	/* Bring up the PPE before allocating ports so en75_dev_init sees it. */
	if (eth->soc->has_ppe && ppe_offload) {
		err = en75_ppe_start(eth);
		if (err)
			return err;
	}

	BUILD_BUG_ON(ARRAY_SIZE(eth->qdma) != ARRAY_SIZE(regs->qdma_regs));
	BUILD_BUG_ON(ARRAY_SIZE(eth->qdma) != ARRAY_SIZE(eth->qdma_irq) * QDMA_NUM_IRQS);
	for (i = 0; i < ARRAY_SIZE(eth->qdma); i++) {
		en75_prepare_qdma_cfg(&cfg, eth->soc);
		eth->qdma[i] = en75_qdma_new(&eth->pub, &regs->qdma_regs[i], i,
					     &eth->qdma_irq[i * QDMA_NUM_IRQS],
					     QDMA_NUM_IRQS, &cfg,
					     &debug_conf.qdma[i]);

		if (IS_ERR(eth->qdma[i])) {
			err = PTR_ERR(eth->qdma[i]);
			eth->qdma[i] = NULL;
			goto error;
		}
	}

	for_each_child_of_node(pdev->dev.of_node, np) {
		if (!of_device_is_compatible(np, "econet,eth-mac"))
			continue;

		if (!of_device_is_available(np))
			continue;

		err = en75_init_port(eth, np);
		if (err) {
			of_node_put(np);
			goto error;
		}
	}

	eth->debug = en75_debugfs_init(&debug_conf);

	if (eth->soc->has_ppe) {
		err = sysfs_create_group(&pdev->dev.kobj, &en75_ppe_attr_group);
		if (err)
			goto error;
		eth->sysfs_added = true;
		eth->ppe_regs_dentry = debugfs_create_file("ppe_regs", 0444,
							   NULL, eth,
							   &en75_ppe_regs_fops);
		eth->ppe_flows_dentry = debugfs_create_file("ppe_flows", 0444,
							    NULL, eth->ppe,
							    &en75_ppe_flows_fops);
	}

	/* Configure the MT7530 as a dumb switch, unless it is managed by DSA */
	if (eth->has_switch_regs) {
		en75_wreg(EN75_PMCR_CONFIG, &regs->switch_regs[MT753X_PMCR_P(5) / 4]);
		en75_wreg(EN75_PMCR_CONFIG, &regs->switch_regs[MT753X_PMCR_P(6) / 4]);
		en75_wreg(EN75_MFC_CONFIG, &regs->switch_regs[MT753X_MFC / 4]);
	}

	return 0;

error:
	en75_remove(pdev);
	return err;
}

static const struct en75_soc_data en751221_soc_data = {
	.dscp_byte_swap = true,
	.has_ppe = false,
};

static const struct en75_soc_data en751627_soc_data = {
	.dscp_byte_swap = true,
	.has_ppe = true,
};

static const struct en75_soc_data en7528_soc_data = {
	.dscp_byte_swap = false,
	.has_ppe = false,
};

static const struct of_device_id of_en75_match[] = {
	{ .compatible = "econet,en751221-eth", .data = &en751221_soc_data },
	{ .compatible = "econet,en751627-eth", .data = &en751627_soc_data },
	{ .compatible = "econet,en7528-eth", .data = &en7528_soc_data },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, of_en75_match);

static struct platform_driver en75_driver = {
	.probe = en75_probe,
	.remove = en75_remove,
	.driver = {
		.name = KBUILD_MODNAME,
		.of_match_table = of_en75_match,
	},
};
module_platform_driver(en75_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Caleb James DeLisle <cjd@cjdns.fr>");
MODULE_DESCRIPTION("Ethernet driver for EcoNet SoC");
