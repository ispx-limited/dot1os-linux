/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * PPE (Packet Processing Engine) hardware flow offload for EcoNet EN751627.
 *
 * Based on upstream Linux drivers/net/ethernet/mediatek/mtk_ppe.{c,h} and
 * mtk_ppe_offload.c (Copyright (C) 2020 Felix Fietkau <nbd@nbd.name>), with
 * EN751627 64-byte big-endian FOE layout, 13-bit hash fold, and act_dp
 * register findings documented by koenieee/VMG8825-T50-Openwrt-support.
 *
 * Scope: routed IPv4 (HNAPT) flows between GDM Ethernet/DSA ports. IPv6
 * 5-tuple entries exceed the 64-byte hardware slot and stay in software.
 */
#ifndef ECONET_PPE_H
#define ECONET_PPE_H

#include <linux/bitfield.h>
#include <linux/if_ether.h>
#include <linux/kernel.h>
#include <linux/netdevice.h>
#include <net/pkt_cls.h>

/* PPE register offsets relative to struct en751221_regs.ppe[] (+0xC00). */
#define PPE_GLO_CFG			0x200
#define PPE_FLOW_CFG			0x204
#define PPE_IP_PROT_CHK			0x208
#define PPE_IP_PROT_0			0x20c
#define PPE_IP_PROT_1			0x210
#define PPE_IP_PROT_2			0x214
#define PPE_IP_PROT_3			0x218
#define PPE_TB_CFG			0x21c
#define PPE_TB_BASE			0x220
#define PPE_TB_USED			0x224
#define PPE_BNDR			0x228
#define PPE_BIND_LMT_0			0x22c
#define PPE_BIND_LMT_1			0x230
#define PPE_KA				0x234
#define PPE_UNB_AGE			0x238
#define PPE_BND_AGE_0			0x23c
#define PPE_BND_AGE_1			0x240
#define PPE_HASH_SEED			0x244
#define PPE_DFP_CPORT			0x248
#define PPE_MTU_DRP			0x24c
#define PPE_MTU_VLYR_0			0x250
#define PPE_MTU_VLYR_1			0x254
#define PPE_MTU_VLYR_2			0x258
#define PPE_VLAN_TPID			0x25c
#define PPE_CAH_CTRL			0x320
#define PPE_CAH_TAG_SRH			0x324
#define PPE_CAH_LINE_RW			0x328
#define PPE_CAH_WDATA			0x32c
#define PPE_CAH_RDATA			0x330

/* PPE_GLO_CFG */
#define PPE_GLO_CFG_EN			BIT(0)
#define PPE_GLO_CFG_IP4_L4_CS_DROP	BIT(2)
#define PPE_GLO_CFG_IP4_CS_DROP		BIT(3)
#define PPE_GLO_CFG_FLOW_DROP_UPDATE	BIT(9)
#define PPE_GLO_CFG_BUSY		BIT(31)

/* PPE_FLOW_CFG */
#define PPE_FLOW_CFG_IP4_TCP_FRAG	BIT(6)
#define PPE_FLOW_CFG_IP4_UDP_FRAG	BIT(7)
#define PPE_FLOW_CFG_IP6_3T_ROUTE	BIT(8)
#define PPE_FLOW_CFG_IP6_5T_ROUTE	BIT(9)
#define PPE_FLOW_CFG_IP6_6RD		BIT(10)
#define PPE_FLOW_CFG_IP4_NAT		BIT(12)
#define PPE_FLOW_CFG_IP4_NAPT		BIT(13)
#define PPE_FLOW_CFG_IP4_DSLITE		BIT(14)
#define PPE_FLOW_CFG_IP4_NAT_FRAG	BIT(17)

/* PPE_IP_PROT_CHK */
#define PPE_IP_PROT_CHK_IPV4		GENMASK(15, 0)
#define PPE_IP_PROT_CHK_IPV6		GENMASK(31, 16)

/* PPE_TB_CFG */
#define PPE_TB_CFG_ENTRY_NUM		GENMASK(2, 0)
#define PPE_TB_CFG_ENTRY_80B		BIT(3)
#define PPE_TB_CFG_SEARCH_MISS		GENMASK(5, 4)
#define PPE_TB_CFG_AGE_NON_L4		BIT(7)
#define PPE_TB_CFG_AGE_UNBIND		BIT(8)
#define PPE_TB_CFG_AGE_TCP		BIT(9)
#define PPE_TB_CFG_AGE_UDP		BIT(10)
#define PPE_TB_CFG_AGE_TCP_FIN		BIT(11)
#define PPE_TB_CFG_KEEPALIVE		GENMASK(13, 12)
#define PPE_TB_CFG_HASH_MODE		GENMASK(15, 14)
#define PPE_TB_CFG_SCAN_MODE		GENMASK(17, 16)

#define PPE_SEARCH_MISS_FORWARD_BUILD	3
#define PPE_KEEPALIVE_DISABLE		0
#define PPE_SCAN_MODE_CHECK_AGE		1

#define PPE_TB_USED_NUM			GENMASK(13, 0)

#define PPE_BNDR_BIND			GENMASK(15, 0)
#define PPE_BNDR_PREBIND		GENMASK(31, 16)
#define PPE_BIND_LMT_0_QUARTER		GENMASK(13, 0)
#define PPE_BIND_LMT_0_HALF		GENMASK(29, 16)
#define PPE_BIND_LMT_1_FULL		GENMASK(13, 0)
#define PPE_BIND_LMT_1_NON_L4		GENMASK(23, 16)
#define PPE_UNB_AGE_DELTA		GENMASK(7, 0)
#define PPE_UNB_AGE_MIN_PACKETS		GENMASK(31, 16)
#define PPE_BND_AGE_0_DELTA_UDP		GENMASK(14, 0)
#define PPE_BND_AGE_0_DELTA_NON_L4	GENMASK(30, 16)
#define PPE_BND_AGE_1_DELTA_TCP		GENMASK(14, 0)
#define PPE_BND_AGE_1_DELTA_TCP_FIN	GENMASK(30, 16)

#define PPE_CAH_CTRL_EN			BIT(0)
#define PPE_CAH_CTRL_X_MODE		BIT(9)

/*
 * FOE table geometry.
 *
 * 16384 entries matches the full 14-bit ppe_entry field in the RX descriptor.
 * Hardware stride is 64 bytes on EN751627 (swab32 word-swapped from CPU order).
 */
#define EN75_PPE_ENTRIES_SHIFT		4
#define EN75_PPE_ENTRIES		(1024 << EN75_PPE_ENTRIES_SHIFT)
#define EN75_PPE_NO_ENTRY		0x3fff
#define EN75_PPE_HASH_UNBOUND		0xffff
#define EN75_PPE_HASH_MASK		(EN75_PPE_ENTRIES - 1)
#define EN75_PPE_ENTRY_SIZE		64
#define EN75_PPE_HASH_OFFSET		2

#define EN75_FOE_IB1_BIND_TIMESTAMP	GENMASK(14, 0)
#define EN75_FOE_IB1_BIND_KEEPALIVE	BIT(15)
#define EN75_FOE_IB1_BIND_VLAN_LAYER	GENMASK(18, 16)
#define EN75_FOE_IB1_BIND_PPPOE		BIT(19)
#define EN75_FOE_IB1_BIND_VLAN_TAG	BIT(20)
#define EN75_FOE_IB1_BIND_CACHE		BIT(22)
#define EN75_FOE_IB1_BIND_TTL		BIT(24)
#define EN75_FOE_IB1_PACKET_TYPE	GENMASK(27, 25)
#define EN75_FOE_IB1_STATE		GENMASK(29, 28)
#define EN75_FOE_IB1_UDP		BIT(30)
#define EN75_FOE_IB1_STATIC		BIT(31)

#define EN75_FOE_IB1_UNBIND_TIMESTAMP	GENMASK(7, 0)
#define EN75_FOE_IB1_UNBIND_PACKETS	GENMASK(23, 8)

#define EN75_FOE_IB2_QID		GENMASK(3, 0)
#define EN75_FOE_IB2_PSE_QOS		BIT(4)
#define EN75_FOE_IB2_DEST_PORT		GENMASK(7, 5)
#define EN75_FOE_IB2_MULTICAST		BIT(8)
#define EN75_FOE_IB2_PORT_MG		GENMASK(17, 12)
#define EN75_FOE_IB2_PORT_AG		GENMASK(23, 18)

enum {
	EN75_PPE_PKT_TYPE_IPV4_HNAPT		= 0,
	EN75_PPE_PKT_TYPE_IPV4_ROUTE		= 1,
	EN75_PPE_PKT_TYPE_BRIDGE		= 2,
	EN75_PPE_PKT_TYPE_IPV4_DSLITE		= 3,
	EN75_PPE_PKT_TYPE_IPV6_ROUTE_3T		= 4,
	EN75_PPE_PKT_TYPE_IPV6_ROUTE_5T		= 5,
	EN75_PPE_PKT_TYPE_IPV6_6RD		= 7,
};

enum {
	EN75_FOE_STATE_INVALID,
	EN75_FOE_STATE_UNBIND,
	EN75_FOE_STATE_BIND,
	EN75_FOE_STATE_FIN,
};

#define EN75_PPE_CPU_REASON_HIT_UNBIND_RATE_REACHED	0x0f

/*
 * Every 16-bit pair is ordered opposite to little-endian upstream mtk_ppe.h
 * because FOE entries are whole-word byte-swapped (swab32) between the
 * big-endian MIPS CPU and the little-endian PPE table.
 */
struct en75_foe_mac_info {
	u16 etype;
	u16 vlan1;

	u32 dest_mac_hi;

	u16 dest_mac_lo;
	u16 vlan2;

	u32 src_mac_hi;

	u16 src_mac_lo;
	u16 pppoe_id;
};

struct en75_ipv4_tuple {
	u32 src_ip;
	u32 dest_ip;
	union {
		struct {
			u16 src_port;
			u16 dest_port;
		};
		struct {
			u8 protocol;
			u8 _pad[3];
		};
		u32 ports;
	};
};

struct en75_foe_ipv4 {
	struct en75_ipv4_tuple orig;

	u32 ib2;

	struct en75_ipv4_tuple new;

	u16 timestamp;
	u16 _rsv0[3];

	/* Legacy Ralink act_dp egress port sits at byte 40 in table order. */
	u32 udf_tsid;

	struct en75_foe_mac_info l2;
};

struct en75_foe_ipv6 {
	u32 src_ip[4];
	u32 dest_ip[4];

	union {
		struct {
			u8 protocol;
			u8 _pad[3];
		};
		struct {
			u16 src_port;
			u16 dest_port;
		};
		u32 ports;
	};

	u32 _rsv[3];

	u32 udf;

	u32 ib2;
	struct en75_foe_mac_info l2;
};

struct en75_foe_entry {
	u32 ib1;

	union {
		struct en75_foe_ipv4 ipv4;
		struct en75_foe_ipv6 ipv6;
		u32 data[19];
	};
};

struct en75_ppe;
struct seq_file;

struct en75_ppe *en75_ppe_flow_init(struct device *dev, void __iomem *fe_base,
				    void __iomem *ppe_base,
				    struct en75_foe_entry *foe_table);
void en75_ppe_flow_exit(struct en75_ppe *ppe);

void en75_ppe_check_skb(struct en75_ppe *ppe, struct sk_buff *skb,
			u16 hash, u8 crsn);

int en75_ppe_setup_tc(struct en75_ppe *ppe, struct net_device *dev,
		      enum tc_setup_type type, void *type_data);

int en75_ppe_flows_show(struct seq_file *m, void *v);
ssize_t en75_ppe_flows_sysfs_show(struct en75_ppe *ppe, char *buf);

#endif
