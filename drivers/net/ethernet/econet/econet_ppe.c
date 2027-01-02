// SPDX-License-Identifier: GPL-2.0-only
/*
 * PPE (Packet Processing Engine) hardware flow offload for EcoNet EN751627.
 *
 * Based on upstream Linux drivers/net/ethernet/mediatek/mtk_ppe.c and
 * mtk_ppe_offload.c (Copyright (C) 2020 Felix Fietkau <nbd@nbd.name>), with
 * EN751627 64-byte big-endian FOE layout, 13-bit hash fold, and act_dp
 * register findings documented by koenieee/VMG8825-T50-Openwrt-support.
 */

#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/if_vlan.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/jiffies.h>
#include <linux/mutex.h>
#include <linux/rhashtable.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>
#include <linux/unaligned.h>
#include <net/dsa.h>
#include <net/flow_offload.h>
#include <net/pkt_cls.h>

#include "econet_eth_pvt.h"
#include "econet_ppe.h"

struct en75_flow_entry {
	struct rhash_head	node;
	unsigned long		cookie;
	struct hlist_node	list;
	struct flow_block	*block;
	struct en75_foe_entry	data;
	u16			hash;
};

struct en75_ppe_block {
	struct en75_ppe		*ppe;
	struct flow_block	*block;
};

struct en75_ppe {
	struct device		*dev;
	void __iomem		*base;
	void __iomem		*fe_base;
	struct en75_foe_entry	*foe_table;

	spinlock_t		lock;
	struct mutex		mutex;
	struct list_head	block_cb_list;

	struct rhashtable	flow_table;
	bool			flow_table_ready;

	struct hlist_head	foe_flow[EN75_PPE_ENTRIES / EN75_PPE_HASH_OFFSET];

	u64			flows_added;
	u64			flows_removed;
	u64			flows_rebound;
	u64			flows_collisions;
	u64			stats_hits;
};

static const struct rhashtable_params en75_flow_ht_params = {
	.head_offset = offsetof(struct en75_flow_entry, node),
	.key_offset = offsetof(struct en75_flow_entry, cookie),
	.key_len = sizeof(unsigned long),
	.automatic_shrinking = true,
};

static u32 ppe_r32(struct en75_ppe *ppe, u32 reg)
{
	return ioread32(ppe->base + reg);
}

static void ppe_w32(struct en75_ppe *ppe, u32 reg, u32 val)
{
	iowrite32(val, ppe->base + reg);
}

static void ppe_m32(struct en75_ppe *ppe, u32 reg, u32 mask, u32 set)
{
	u32 val = ppe_r32(ppe, reg);

	val &= ~mask;
	val |= set;
	ppe_w32(ppe, reg, val);
}

static u32 en75_ppe_timestamp(struct en75_ppe *ppe)
{
	return ioread32(ppe->fe_base + 0x0010) & EN75_FOE_IB1_BIND_TIMESTAMP;
}

static u32 en75_foe_entry_idle_time(struct en75_ppe *ppe, u32 ib1)
{
	u32 mask = EN75_FOE_IB1_BIND_TIMESTAMP;
	u32 now = en75_ppe_timestamp(ppe);
	u32 ts = ib1 & mask;

	if (ts > now)
		return mask + 1 - ts + now;

	return now - ts;
}

static void en75_foe_swap(void *dst, const void *src, int len)
{
	const u32 *s = src;
	u32 *d = dst;
	int i;

	for (i = 0; i < len / 4; i++)
		d[i] = swab32(s[i]);
}

static u32 en75_foe_ib1(const struct en75_foe_entry *hwe)
{
	return swab32(READ_ONCE(hwe->ib1));
}

static struct en75_foe_entry *en75_foe_get_entry(struct en75_ppe *ppe, u16 hash)
{
	return (struct en75_foe_entry *)((u8 *)ppe->foe_table +
					 hash * EN75_PPE_ENTRY_SIZE);
}

static void en75_ppe_cache_clear(struct en75_ppe *ppe)
{
	ppe_m32(ppe, PPE_CAH_CTRL, 0, PPE_CAH_CTRL_X_MODE);
	ppe_m32(ppe, PPE_CAH_CTRL, PPE_CAH_CTRL_X_MODE, 0);
}

static u32 en75_ppe_hash_entry(struct en75_foe_entry *e)
{
	u32 hv1, hv2, hv3;
	u32 hash;

	switch (FIELD_GET(EN75_FOE_IB1_PACKET_TYPE, e->ib1)) {
	case EN75_PPE_PKT_TYPE_IPV4_ROUTE:
	case EN75_PPE_PKT_TYPE_IPV4_HNAPT:
		hv1 = e->ipv4.orig.ports;
		hv2 = e->ipv4.orig.dest_ip;
		hv3 = e->ipv4.orig.src_ip;
		break;
	default:
		WARN_ON_ONCE(1);
		return EN75_PPE_HASH_MASK;
	}

	hash = (hv1 & hv2) | ((~hv1) & hv3);
	hash = (hash >> 24) | ((hash & 0xffffff) << 8);
	hash ^= hv1 ^ hv2 ^ hv3;
	hash = (hash & 0x1fff) ^ (hash >> 26) ^ ((hash >> 13) & 0x1fff);
	hash &= EN75_PPE_ENTRIES - 1;

	return hash;
}

static struct en75_foe_mac_info *en75_foe_entry_l2(struct en75_foe_entry *entry)
{
	int type = FIELD_GET(EN75_FOE_IB1_PACKET_TYPE, entry->ib1);

	if (type >= EN75_PPE_PKT_TYPE_IPV4_DSLITE)
		return &entry->ipv6.l2;

	return &entry->ipv4.l2;
}

static u32 *en75_foe_entry_ib2(struct en75_foe_entry *entry)
{
	int type = FIELD_GET(EN75_FOE_IB1_PACKET_TYPE, entry->ib1);

	if (type >= EN75_PPE_PKT_TYPE_IPV4_DSLITE)
		return &entry->ipv6.ib2;

	return &entry->ipv4.ib2;
}

static int en75_foe_entry_prepare(struct en75_foe_entry *entry, int type,
				  int l4proto, u8 pse_port, const u8 *src_mac,
				  const u8 *dest_mac)
{
	struct en75_foe_mac_info *l2;
	u32 ports_pad, val;

	memset(entry, 0, sizeof(*entry));

	entry->ib1 = FIELD_PREP(EN75_FOE_IB1_STATE, EN75_FOE_STATE_BIND) |
		     FIELD_PREP(EN75_FOE_IB1_PACKET_TYPE, type) |
		     FIELD_PREP(EN75_FOE_IB1_UDP, l4proto == IPPROTO_UDP) |
		     EN75_FOE_IB1_BIND_CACHE | EN75_FOE_IB1_BIND_TTL;

	val = FIELD_PREP(EN75_FOE_IB2_DEST_PORT, pse_port) |
	      FIELD_PREP(EN75_FOE_IB2_PORT_MG, 0x3f) |
	      FIELD_PREP(EN75_FOE_IB2_PORT_AG, 0x1f);

	if (is_multicast_ether_addr(dest_mac))
		val |= EN75_FOE_IB2_MULTICAST;

	ports_pad = 0xa5a5a500 | (l4proto & 0xff);
	if (type == EN75_PPE_PKT_TYPE_IPV4_ROUTE)
		entry->ipv4.orig.ports = ports_pad;

	entry->ipv4.ib2 = val;
	l2 = &entry->ipv4.l2;

	l2->dest_mac_hi = get_unaligned_be32(dest_mac);
	l2->dest_mac_lo = get_unaligned_be16(dest_mac + 4);
	l2->src_mac_hi = get_unaligned_be32(src_mac);
	l2->src_mac_lo = get_unaligned_be16(src_mac + 4);
	l2->etype = ETH_P_IP;

	return 0;
}

static void en75_foe_entry_set_pse_port(struct en75_foe_entry *entry, u8 port)
{
	u32 *ib2 = en75_foe_entry_ib2(entry);

	*ib2 &= ~EN75_FOE_IB2_DEST_PORT;
	*ib2 |= FIELD_PREP(EN75_FOE_IB2_DEST_PORT, port);

	/*
	 * EN751627 reads the egress port from legacy Ralink act_dp (byte 40
	 * in table order), which lands in the low byte here before swab32().
	 */
	if (FIELD_GET(EN75_FOE_IB1_PACKET_TYPE, entry->ib1) <
	    EN75_PPE_PKT_TYPE_IPV6_ROUTE_3T)
		entry->ipv4.udf_tsid = port;
}

static int en75_foe_entry_set_ipv4_tuple(struct en75_foe_entry *entry,
					 bool egress, __be32 src_addr,
					 __be16 src_port, __be32 dest_addr,
					 __be16 dest_port)
{
	int type = FIELD_GET(EN75_FOE_IB1_PACKET_TYPE, entry->ib1);
	struct en75_ipv4_tuple *t;

	switch (type) {
	case EN75_PPE_PKT_TYPE_IPV4_HNAPT:
		if (egress) {
			t = &entry->ipv4.new;
			break;
		}
		fallthrough;
	case EN75_PPE_PKT_TYPE_IPV4_ROUTE:
		t = &entry->ipv4.orig;
		break;
	default:
		WARN_ON_ONCE(1);
		return -EINVAL;
	}

	t->src_ip = be32_to_cpu(src_addr);
	t->dest_ip = be32_to_cpu(dest_addr);

	if (type == EN75_PPE_PKT_TYPE_IPV4_ROUTE)
		return 0;

	t->src_port = be16_to_cpu(src_port);
	t->dest_port = be16_to_cpu(dest_port);

	return 0;
}

static void en75_foe_entry_set_dsa(struct en75_foe_entry *entry, int port)
{
	struct en75_foe_mac_info *l2 = en75_foe_entry_l2(entry);

	l2->etype = BIT(port);

	if (!(entry->ib1 & EN75_FOE_IB1_BIND_VLAN_LAYER))
		entry->ib1 |= FIELD_PREP(EN75_FOE_IB1_BIND_VLAN_LAYER, 1);
	else
		l2->etype |= BIT(8);

	entry->ib1 &= ~EN75_FOE_IB1_BIND_VLAN_TAG;
}

static int en75_foe_entry_set_vlan(struct en75_foe_entry *entry, int vid)
{
	struct en75_foe_mac_info *l2 = en75_foe_entry_l2(entry);

	switch (FIELD_GET(EN75_FOE_IB1_BIND_VLAN_LAYER, entry->ib1)) {
	case 0:
		entry->ib1 |= EN75_FOE_IB1_BIND_VLAN_TAG |
			      FIELD_PREP(EN75_FOE_IB1_BIND_VLAN_LAYER, 1);
		l2->vlan1 = vid;
		return 0;
	case 1:
		if (!(entry->ib1 & EN75_FOE_IB1_BIND_VLAN_TAG)) {
			l2->vlan1 = vid;
			l2->etype |= BIT(8);
		} else {
			l2->vlan2 = vid;
			entry->ib1 += FIELD_PREP(EN75_FOE_IB1_BIND_VLAN_LAYER, 1);
		}
		return 0;
	default:
		return -ENOSPC;
	}
}

static int en75_foe_entry_set_pppoe(struct en75_foe_entry *entry, int sid)
{
	struct en75_foe_mac_info *l2 = en75_foe_entry_l2(entry);

	if (!(entry->ib1 & EN75_FOE_IB1_BIND_VLAN_LAYER) ||
	    (entry->ib1 & EN75_FOE_IB1_BIND_VLAN_TAG))
		l2->etype = ETH_P_PPP_SES;

	entry->ib1 |= EN75_FOE_IB1_BIND_PPPOE;
	l2->pppoe_id = sid;

	return 0;
}

static int en75_flow_entry_match_len(struct en75_foe_entry *entry)
{
	int type = FIELD_GET(EN75_FOE_IB1_PACKET_TYPE, entry->ib1);

	if (type > EN75_PPE_PKT_TYPE_IPV4_DSLITE)
		return offsetof(struct en75_foe_entry, ipv6._rsv);

	return offsetof(struct en75_foe_entry, ipv4.ib2);
}

static bool en75_flow_entry_match(struct en75_flow_entry *entry,
				  struct en75_foe_entry *data, int len)
{
	if ((data->ib1 ^ entry->data.ib1) & EN75_FOE_IB1_UDP)
		return false;

	if (FIELD_GET(EN75_FOE_IB1_PACKET_TYPE, data->ib1) !=
	    FIELD_GET(EN75_FOE_IB1_PACKET_TYPE, entry->data.ib1))
		return false;

	if (len > EN75_PPE_ENTRY_SIZE)
		return false;

	return !memcmp(&entry->data.data, &data->data, len - sizeof(data->ib1));
}

/* Caller holds ppe->lock. */
static void __en75_foe_entry_clear(struct en75_ppe *ppe,
				   struct en75_flow_entry *entry)
{
	struct en75_foe_entry foe = {};
	struct en75_foe_entry *hwe;
	int match_len;
	u32 ib1;

	if (entry->hash == EN75_PPE_HASH_UNBOUND)
		return;

	hwe = en75_foe_get_entry(ppe, entry->hash);
	en75_foe_swap(&foe, hwe, EN75_PPE_ENTRY_SIZE);
	match_len = en75_flow_entry_match_len(&entry->data);

	if (en75_flow_entry_match(entry, &foe, match_len)) {
		ib1 = foe.ib1;
		ib1 &= ~EN75_FOE_IB1_STATE;
		ib1 |= FIELD_PREP(EN75_FOE_IB1_STATE, EN75_FOE_STATE_INVALID);
		WRITE_ONCE(hwe->ib1, swab32(ib1));
		dma_wmb();
		en75_ppe_cache_clear(ppe);
	}

	entry->hash = EN75_PPE_HASH_UNBOUND;
}

/* Caller holds ppe->lock. */
static void __en75_foe_entry_commit(struct en75_ppe *ppe,
				    struct en75_foe_entry *entry, u16 hash)
{
	struct en75_foe_entry *hwe = en75_foe_get_entry(ppe, hash);

	entry->ib1 &= ~EN75_FOE_IB1_BIND_TIMESTAMP;
	entry->ib1 |= FIELD_PREP(EN75_FOE_IB1_BIND_TIMESTAMP,
				 en75_ppe_timestamp(ppe));

	en75_foe_swap(&hwe->data, &entry->data,
		      EN75_PPE_ENTRY_SIZE - sizeof(hwe->ib1));
	wmb();
	WRITE_ONCE(hwe->ib1, swab32(entry->ib1));
	dma_wmb();

	en75_ppe_cache_clear(ppe);
}

static void en75_foe_entry_clear(struct en75_ppe *ppe,
				 struct en75_flow_entry *entry)
{
	spin_lock_bh(&ppe->lock);
	__en75_foe_entry_clear(ppe, entry);
	hlist_del_init(&entry->list);
	ppe->flows_removed++;
	spin_unlock_bh(&ppe->lock);
}

static int en75_foe_entry_commit(struct en75_ppe *ppe,
				 struct en75_flow_entry *entry)
{
	u32 hash = en75_ppe_hash_entry(&entry->data);
	struct hlist_head *head = &ppe->foe_flow[hash / EN75_PPE_HASH_OFFSET];
	struct en75_flow_entry *cur;

	spin_lock_bh(&ppe->lock);
	hlist_for_each_entry(cur, head, list) {
		if (cur->hash == hash) {
			ppe->flows_collisions++;
			spin_unlock_bh(&ppe->lock);
			return -ENOSPC;
		}
	}

	entry->hash = hash;
	hlist_add_head(&entry->list, head);
	__en75_foe_entry_commit(ppe, &entry->data, hash);
	ppe->flows_added++;
	spin_unlock_bh(&ppe->lock);

	return 0;
}

void en75_ppe_check_skb(struct en75_ppe *ppe, struct sk_buff *skb,
			u16 hash, u8 crsn)
{
	struct en75_foe_entry foe = {};
	struct en75_flow_entry *entry, *cur;
	struct hlist_head *head;
	int entry_len;

	if (!ppe || crsn != EN75_PPE_CPU_REASON_HIT_UNBIND_RATE_REACHED)
		return;

	if (hash == EN75_PPE_NO_ENTRY)
		return;

	if (WARN_ON_ONCE(hash >= EN75_PPE_ENTRIES))
		return;

	head = &ppe->foe_flow[hash / EN75_PPE_HASH_OFFSET];

	spin_lock_bh(&ppe->lock);

	en75_foe_swap(&foe, en75_foe_get_entry(ppe, hash), EN75_PPE_ENTRY_SIZE);
	entry_len = en75_flow_entry_match_len(&foe);

	hlist_for_each_entry(entry, head, list) {
		bool busy = false;

		if (!en75_flow_entry_match(entry, &foe, entry_len))
			continue;

		hlist_for_each_entry(cur, head, list) {
			if (cur != entry && cur->hash == hash) {
				busy = true;
				break;
			}
		}
		if (busy)
			break;

		entry->hash = hash;
		__en75_foe_entry_commit(ppe, &entry->data, hash);
		ppe->flows_rebound++;
		break;
	}

	spin_unlock_bh(&ppe->lock);
}

/* ---- flow_cls offload ---- */

struct en75_flow_data {
	struct ethhdr eth;

	union {
		struct {
			__be32 src_addr;
			__be32 dst_addr;
		} v4;
	};

	__be16 src_port;
	__be16 dst_port;

	struct {
		struct {
			u16 id;
			__be16 proto;
		} vlans[2];
		u8 num;
	} vlan;
	struct {
		u16 sid;
		u8 num;
	} pppoe;
};

/*
 * nf_flow_table_offload builds 16-bit Ethernet header mangles arithmetically
 * ("val = val16 << 16" for source, "val = val16" for destination), so extract
 * the half-word numerically rather than indexing bytes directly.
 */
static void en75_flow_offload_mangle_eth(const struct flow_action_entry *act,
					 void *eth)
{
	void *dest = eth + act->mangle.offset;
	u16 half;

	if (act->mangle.offset > 8)
		return;

	switch (act->mangle.mask) {
	case 0x0000ffff:
		half = act->mangle.val >> 16;
		memcpy(dest + 2, &half, sizeof(half));
		break;
	case 0xffff0000:
		half = act->mangle.val;
		memcpy(dest, &half, sizeof(half));
		break;
	default:
		memcpy(dest, &act->mangle.val, 4);
		break;
	}
}

static int en75_flow_mangle_ports(const struct flow_action_entry *act,
				  struct en75_flow_data *data)
{
	u32 val = ntohl(act->mangle.val);

	switch (act->mangle.offset) {
	case 0:
		if (act->mangle.mask == ~htonl(0xffff))
			data->dst_port = cpu_to_be16(val);
		else
			data->src_port = cpu_to_be16(val >> 16);
		break;
	case 2:
		data->dst_port = cpu_to_be16(val);
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int en75_flow_mangle_ipv4(const struct flow_action_entry *act,
				 struct en75_flow_data *data)
{
	__be32 *dest;

	switch (act->mangle.offset) {
	case offsetof(struct iphdr, saddr):
		dest = &data->v4.src_addr;
		break;
	case offsetof(struct iphdr, daddr):
		dest = &data->v4.dst_addr;
		break;
	default:
		return -EINVAL;
	}

	memcpy(dest, &act->mangle.val, sizeof(u32));

	return 0;
}

static int en75_flow_get_dsa_port(struct net_device **dev)
{
#if IS_ENABLED(CONFIG_NET_DSA)
	struct dsa_port *dp;

	dp = dsa_port_from_netdev(*dev);
	if (IS_ERR(dp))
		return -ENODEV;

	if (dp->cpu_dp->tag_ops->proto != DSA_TAG_PROTO_MTK)
		return -ENODEV;

	*dev = dsa_port_to_conduit(dp);

	return dp->index;
#else
	return -ENODEV;
#endif
}

static int en75_resolve_gdm_port(struct net_device *dev, int *dsa_port)
{
	struct net_device *cur = dev;

	*dsa_port = -1;
	if (!cur)
		return -ENODEV;

	while (is_vlan_dev(cur))
		cur = vlan_dev_real_dev(cur);

	*dsa_port = en75_flow_get_dsa_port(&cur);

	return en75_port_fport(cur);
}

static int en75_flow_set_output_device(struct en75_foe_entry *foe,
				       struct net_device *dev)
{
	int dsa_port, fport;

	fport = en75_resolve_gdm_port(dev, &dsa_port);
	if (fport != ETX_FPORT_GDM1 && fport != ETX_FPORT_GDM2)
		return -EOPNOTSUPP;

	if (dsa_port >= 0)
		en75_foe_entry_set_dsa(foe, dsa_port);

	en75_foe_entry_set_pse_port(foe, fport);

	return 0;
}

static int en75_flow_offload_replace(struct en75_ppe *ppe,
				     struct flow_block *block,
				     struct flow_cls_offload *f)
{
	struct flow_rule *rule = flow_cls_offload_flow_rule(f);
	struct net_device *idev = NULL, *odev = NULL;
	struct flow_action_entry *act;
	struct en75_flow_data data = {};
	struct en75_foe_entry foe;
	struct en75_flow_entry *entry;
	int in_dsa, in_fport;
	int offload_type = 0;
	u16 addr_type = 0;
	u8 l4proto = 0;
	int err = 0;
	int i;

	if (rhashtable_lookup_fast(&ppe->flow_table, &f->cookie,
				   en75_flow_ht_params))
		return -EEXIST;

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_META)) {
		struct flow_match_meta match;

		flow_rule_match_meta(rule, &match);
		idev = dev_get_by_index(&init_net, match.key->ingress_ifindex);
		in_fport = en75_resolve_gdm_port(idev, &in_dsa);
		dev_put(idev);
		if (in_fport != ETX_FPORT_GDM1 && in_fport != ETX_FPORT_GDM2)
			return -EOPNOTSUPP;
	} else {
		return -EOPNOTSUPP;
	}

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_CONTROL)) {
		struct flow_match_control match;

		flow_rule_match_control(rule, &match);
		addr_type = match.key->addr_type;

		if (flow_rule_has_control_flags(match.mask->flags,
						f->common.extack))
			return -EOPNOTSUPP;
	} else {
		return -EOPNOTSUPP;
	}

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_BASIC)) {
		struct flow_match_basic match;

		flow_rule_match_basic(rule, &match);
		l4proto = match.key->ip_proto;
	} else {
		return -EOPNOTSUPP;
	}

	switch (addr_type) {
	case FLOW_DISSECTOR_KEY_IPV4_ADDRS:
		offload_type = EN75_PPE_PKT_TYPE_IPV4_HNAPT;
		break;
	default:
		return -EOPNOTSUPP;
	}

	flow_action_for_each(i, act, &rule->action) {
		switch (act->id) {
		case FLOW_ACTION_MANGLE:
			if (act->mangle.htype == FLOW_ACT_MANGLE_HDR_TYPE_ETH)
				en75_flow_offload_mangle_eth(act, &data.eth);
			break;
		case FLOW_ACTION_REDIRECT:
			odev = act->dev;
			break;
		case FLOW_ACTION_CSUM:
			break;
		case FLOW_ACTION_VLAN_PUSH:
			if (data.vlan.num + data.pppoe.num == 2 ||
			    act->vlan.proto != htons(ETH_P_8021Q))
				return -EOPNOTSUPP;

			data.vlan.vlans[data.vlan.num].id = act->vlan.vid;
			data.vlan.vlans[data.vlan.num].proto = act->vlan.proto;
			data.vlan.num++;
			break;
		case FLOW_ACTION_VLAN_POP:
			break;
		case FLOW_ACTION_PPPOE_PUSH:
			if (data.pppoe.num == 1 || data.vlan.num == 2)
				return -EOPNOTSUPP;

			data.pppoe.sid = act->pppoe.sid;
			data.pppoe.num++;
			break;
		default:
			return -EOPNOTSUPP;
		}
	}

	if (!is_valid_ether_addr(data.eth.h_source) ||
	    !is_valid_ether_addr(data.eth.h_dest))
		return -EINVAL;

	err = en75_foe_entry_prepare(&foe, offload_type, l4proto, 0,
				     data.eth.h_source, data.eth.h_dest);
	if (err)
		return err;

	if (!flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_PORTS))
		return -EOPNOTSUPP;

	{
		struct flow_match_ports ports;

		flow_rule_match_ports(rule, &ports);
		data.src_port = ports.key->src;
		data.dst_port = ports.key->dst;
	}

	if (!flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IPV4_ADDRS))
		return -EOPNOTSUPP;

	{
		struct flow_match_ipv4_addrs addrs;

		flow_rule_match_ipv4_addrs(rule, &addrs);
		data.v4.src_addr = addrs.key->src;
		data.v4.dst_addr = addrs.key->dst;

		en75_foe_entry_set_ipv4_tuple(&foe, false, data.v4.src_addr,
					      data.src_port, data.v4.dst_addr,
					      data.dst_port);
	}

	flow_action_for_each(i, act, &rule->action) {
		if (act->id != FLOW_ACTION_MANGLE)
			continue;

		switch (act->mangle.htype) {
		case FLOW_ACT_MANGLE_HDR_TYPE_TCP:
		case FLOW_ACT_MANGLE_HDR_TYPE_UDP:
			err = en75_flow_mangle_ports(act, &data);
			break;
		case FLOW_ACT_MANGLE_HDR_TYPE_IP4:
			err = en75_flow_mangle_ipv4(act, &data);
			break;
		case FLOW_ACT_MANGLE_HDR_TYPE_ETH:
			break;
		default:
			return -EOPNOTSUPP;
		}

		if (err)
			return err;
	}

	err = en75_foe_entry_set_ipv4_tuple(&foe, true, data.v4.src_addr,
					    data.src_port, data.v4.dst_addr,
					    data.dst_port);
	if (err)
		return err;

	err = en75_flow_set_output_device(&foe, odev);
	if (err)
		return err;

	for (i = 0; i < data.vlan.num; i++) {
		err = en75_foe_entry_set_vlan(&foe, data.vlan.vlans[i].id);
		if (err)
			return err;
	}

	if (data.pppoe.num == 1) {
		err = en75_foe_entry_set_pppoe(&foe, data.pppoe.sid);
		if (err)
			return err;
	}

	entry = kzalloc(sizeof(*entry), GFP_KERNEL);
	if (!entry)
		return -ENOMEM;

	entry->cookie = f->cookie;
	entry->block = block;
	entry->hash = EN75_PPE_HASH_UNBOUND;
	memcpy(&entry->data, &foe, sizeof(entry->data));

	err = en75_foe_entry_commit(ppe, entry);
	if (err < 0)
		goto free;

	err = rhashtable_insert_fast(&ppe->flow_table, &entry->node,
				     en75_flow_ht_params);
	if (err < 0)
		goto clear;

	return 0;

clear:
	en75_foe_entry_clear(ppe, entry);
free:
	kfree(entry);
	return err;
}

static int en75_flow_offload_destroy(struct en75_ppe *ppe,
				     struct flow_cls_offload *f)
{
	struct en75_flow_entry *entry;

	entry = rhashtable_lookup_fast(&ppe->flow_table, &f->cookie,
				       en75_flow_ht_params);
	if (!entry)
		return -ENOENT;

	en75_foe_entry_clear(ppe, entry);
	rhashtable_remove_fast(&ppe->flow_table, &entry->node,
			       en75_flow_ht_params);
	kfree(entry);

	return 0;
}

static int en75_flow_offload_stats(struct en75_ppe *ppe,
				   struct flow_cls_offload *f)
{
	struct en75_flow_entry *entry;
	struct en75_foe_entry foe = {};
	int match_len;

	entry = rhashtable_lookup_fast(&ppe->flow_table, &f->cookie,
				       en75_flow_ht_params);
	if (!entry)
		return -ENOENT;

	spin_lock_bh(&ppe->lock);
	if (entry->hash != EN75_PPE_HASH_UNBOUND) {
		en75_foe_swap(&foe, en75_foe_get_entry(ppe, entry->hash),
			      EN75_PPE_ENTRY_SIZE);
		match_len = en75_flow_entry_match_len(&entry->data);
		if (FIELD_GET(EN75_FOE_IB1_STATE, foe.ib1) == EN75_FOE_STATE_BIND &&
		    en75_flow_entry_match(entry, &foe, match_len)) {
			u32 idle = en75_foe_entry_idle_time(ppe, foe.ib1);

			f->stats.lastused = jiffies - idle * HZ;
			ppe->stats_hits++;
		} else {
			entry->hash = EN75_PPE_HASH_UNBOUND;
		}
	}
	spin_unlock_bh(&ppe->lock);

	return 0;
}

static void en75_ppe_flush_block(struct en75_ppe *ppe, struct flow_block *block)
{
	HLIST_HEAD(dead);
	struct en75_flow_entry *entry;
	struct hlist_node *tmp;
	int i;

	mutex_lock(&ppe->mutex);
	spin_lock_bh(&ppe->lock);
	for (i = 0; i < ARRAY_SIZE(ppe->foe_flow); i++) {
		hlist_for_each_entry_safe(entry, tmp, &ppe->foe_flow[i], list) {
			if (entry->block != block)
				continue;

			__en75_foe_entry_clear(ppe, entry);
			hlist_del(&entry->list);
			hlist_add_head(&entry->list, &dead);
			ppe->flows_removed++;
		}
	}
	spin_unlock_bh(&ppe->lock);

	hlist_for_each_entry_safe(entry, tmp, &dead, list) {
		hlist_del(&entry->list);
		rhashtable_remove_fast(&ppe->flow_table, &entry->node,
				       en75_flow_ht_params);
		kfree(entry);
	}
	mutex_unlock(&ppe->mutex);
}

static int en75_flow_offload_cmd(struct en75_ppe *ppe,
				 struct flow_block *block,
				 struct flow_cls_offload *cls)
{
	int err;

	mutex_lock(&ppe->mutex);
	switch (cls->command) {
	case FLOW_CLS_REPLACE:
		err = en75_flow_offload_replace(ppe, block, cls);
		break;
	case FLOW_CLS_DESTROY:
		err = en75_flow_offload_destroy(ppe, cls);
		break;
	case FLOW_CLS_STATS:
		err = en75_flow_offload_stats(ppe, cls);
		break;
	default:
		err = -EOPNOTSUPP;
		break;
	}
	mutex_unlock(&ppe->mutex);

	return err;
}

static void en75_ppe_block_release(void *cb_priv)
{
	kfree(cb_priv);
}

static int en75_setup_tc_block_cb(enum tc_setup_type type, void *type_data,
				  void *cb_priv)
{
	struct en75_ppe_block *pb = cb_priv;

	if (type != TC_SETUP_CLSFLOWER)
		return -EOPNOTSUPP;

	return en75_flow_offload_cmd(pb->ppe, pb->block, type_data);
}

static int en75_setup_tc_block(struct en75_ppe *ppe, struct net_device *dev,
			       struct flow_block_offload *f)
{
	struct flow_block_cb *block_cb;
	struct en75_ppe_block *pb;
	flow_setup_cb_t *cb = en75_setup_tc_block_cb;

	if (f->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS)
		return -EOPNOTSUPP;

	f->driver_block_list = &ppe->block_cb_list;

	switch (f->command) {
	case FLOW_BLOCK_BIND:
		block_cb = flow_block_cb_lookup(f->block, cb, ppe);
		if (block_cb) {
			flow_block_cb_incref(block_cb);
			return 0;
		}
		pb = kzalloc(sizeof(*pb), GFP_KERNEL);
		if (!pb)
			return -ENOMEM;
		pb->ppe = ppe;
		pb->block = f->block;
		block_cb = flow_block_cb_alloc(cb, ppe, pb,
					       en75_ppe_block_release);
		if (IS_ERR(block_cb)) {
			kfree(pb);
			return PTR_ERR(block_cb);
		}

		flow_block_cb_incref(block_cb);
		flow_block_cb_add(block_cb, f);
		list_add_tail(&block_cb->driver_list, &ppe->block_cb_list);
		return 0;
	case FLOW_BLOCK_UNBIND:
		block_cb = flow_block_cb_lookup(f->block, cb, ppe);
		if (!block_cb)
			return -ENOENT;

		if (!flow_block_cb_decref(block_cb)) {
			flow_block_cb_remove(block_cb, f);
			list_del(&block_cb->driver_list);
			en75_ppe_flush_block(ppe, f->block);
		}
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

int en75_ppe_setup_tc(struct en75_ppe *ppe, struct net_device *dev,
		      enum tc_setup_type type, void *type_data)
{
	if (!ppe)
		return -EOPNOTSUPP;

	switch (type) {
	case TC_SETUP_BLOCK:
	case TC_SETUP_FT:
		return en75_setup_tc_block(ppe, dev, type_data);
	default:
		return -EOPNOTSUPP;
	}
}

/* ---- diagnostics ---- */

struct en75_ppe_snapshot_flow {
	u16 hash;
	u32 src_ip;
	u32 dst_ip;
	u16 src_port;
	u16 dst_port;
	u32 entry_ts;
	u32 idle_s;
	bool bound_hw;
};

struct en75_ppe_snapshot {
	int bound;
	int used;
	u32 fe_ts;
	u64 added;
	u64 removed;
	u64 rebound;
	u64 collisions;
	u64 stats_hits;
	int sample_n;
	struct en75_ppe_snapshot_flow sample[16];
};

static void en75_ppe_take_snapshot(struct en75_ppe *ppe,
				   struct en75_ppe_snapshot *snap)
{
	int i;

	memset(snap, 0, sizeof(*snap));

	spin_lock_bh(&ppe->lock);
	snap->fe_ts = en75_ppe_timestamp(ppe);
	snap->added = ppe->flows_added;
	snap->removed = ppe->flows_removed;
	snap->rebound = ppe->flows_rebound;
	snap->collisions = ppe->flows_collisions;
	snap->stats_hits = ppe->stats_hits;

	for (i = 0; i < ARRAY_SIZE(ppe->foe_flow); i++) {
		struct en75_flow_entry *entry;

		hlist_for_each_entry(entry, &ppe->foe_flow[i], list) {
			if (entry->hash == EN75_PPE_HASH_UNBOUND)
				continue;

			snap->bound++;
			if (snap->sample_n < ARRAY_SIZE(snap->sample)) {
				struct en75_ppe_snapshot_flow *sf =
					&snap->sample[snap->sample_n++];
				struct en75_ipv4_tuple *t =
					&entry->data.ipv4.orig;
				u32 ib1 = en75_foe_ib1(en75_foe_get_entry(ppe, entry->hash));

				sf->hash = entry->hash;
				sf->src_ip = t->src_ip;
				sf->dst_ip = t->dest_ip;
				sf->src_port = t->src_port;
				sf->dst_port = t->dest_port;
				if (FIELD_GET(EN75_FOE_IB1_STATE, ib1) ==
				    EN75_FOE_STATE_BIND) {
					sf->bound_hw = true;
					sf->entry_ts = ib1 & EN75_FOE_IB1_BIND_TIMESTAMP;
					sf->idle_s = en75_foe_entry_idle_time(ppe, ib1);
				} else {
					sf->bound_hw = false;
				}
			}
		}
	}

	for (i = 0; i < EN75_PPE_ENTRIES; i++) {
		if (en75_foe_ib1(en75_foe_get_entry(ppe, i)))
			snap->used++;
	}
	spin_unlock_bh(&ppe->lock);
}

int en75_ppe_flows_show(struct seq_file *m, void *v)
{
	struct en75_ppe *ppe = m->private;
	struct en75_ppe_snapshot snap;
	int i;

	if (!ppe) {
		seq_puts(m, "PPE flow offload not initialised\n");
		return 0;
	}

	en75_ppe_take_snapshot(ppe, &snap);

	seq_printf(m, "flows_bound      = %d\n", snap.bound);
	seq_printf(m, "flows_added      = %llu\n", snap.added);
	seq_printf(m, "flows_removed    = %llu\n", snap.removed);
	seq_printf(m, "flows_rebound    = %llu\n", snap.rebound);
	seq_printf(m, "flows_collisions = %llu\n", snap.collisions);
	seq_printf(m, "stats_hits       = %llu\n", snap.stats_hits);
	seq_printf(m, "foe_entries_used = %d / %d\n", snap.used, EN75_PPE_ENTRIES);
	seq_printf(m, "fe_timestamp     = %u\n", snap.fe_ts);

	for (i = 0; i < snap.sample_n; i++) {
		struct en75_ppe_snapshot_flow *sf = &snap.sample[i];

		if (sf->bound_hw)
			seq_printf(m, "flow slot=%u %pI4h:%u -> %pI4h:%u ts=%u idle=%us\n",
				   sf->hash, &sf->src_ip, sf->src_port,
				   &sf->dst_ip, sf->dst_port, sf->entry_ts,
				   sf->idle_s);
		else
			seq_printf(m, "flow slot=%u %pI4h:%u -> %pI4h:%u state=aged\n",
				   sf->hash, &sf->src_ip, sf->src_port,
				   &sf->dst_ip, sf->dst_port);
	}

	return 0;
}

ssize_t en75_ppe_flows_sysfs_show(struct en75_ppe *ppe, char *buf)
{
	struct en75_ppe_snapshot snap;
	int i, len = 0;

	if (!ppe)
		return sysfs_emit(buf, "PPE flow offload not initialised\n");

	en75_ppe_take_snapshot(ppe, &snap);

	len += sysfs_emit_at(buf, len, "flows_bound      = %d\n", snap.bound);
	len += sysfs_emit_at(buf, len, "flows_added      = %llu\n", snap.added);
	len += sysfs_emit_at(buf, len, "flows_removed    = %llu\n", snap.removed);
	len += sysfs_emit_at(buf, len, "flows_rebound    = %llu\n", snap.rebound);
	len += sysfs_emit_at(buf, len, "flows_collisions = %llu\n", snap.collisions);
	len += sysfs_emit_at(buf, len, "stats_hits       = %llu\n", snap.stats_hits);
	len += sysfs_emit_at(buf, len, "foe_entries_used = %d / %d\n",
			     snap.used, EN75_PPE_ENTRIES);
	len += sysfs_emit_at(buf, len, "fe_timestamp     = %u\n", snap.fe_ts);

	for (i = 0; i < snap.sample_n; i++) {
		struct en75_ppe_snapshot_flow *sf = &snap.sample[i];

		if (sf->bound_hw)
			len += sysfs_emit_at(buf, len,
					     "flow slot=%u %pI4h:%u -> %pI4h:%u ts=%u idle=%us\n",
					     sf->hash, &sf->src_ip, sf->src_port,
					     &sf->dst_ip, sf->dst_port,
					     sf->entry_ts, sf->idle_s);
		else
			len += sysfs_emit_at(buf, len,
					     "flow slot=%u %pI4h:%u -> %pI4h:%u state=aged\n",
					     sf->hash, &sf->src_ip, sf->src_port,
					     &sf->dst_ip, sf->dst_port);
	}

	return len;
}

/* ---- setup / teardown ---- */

struct en75_ppe *en75_ppe_flow_init(struct device *dev, void __iomem *fe_base,
				    void __iomem *ppe_base,
				    struct en75_foe_entry *foe_table)
{
	struct en75_ppe *ppe;
	int err;

	BUILD_BUG_ON(sizeof(struct en75_foe_entry) < EN75_PPE_ENTRY_SIZE);
	BUILD_BUG_ON(offsetof(struct en75_foe_entry, ipv4.udf_tsid) != 40);
	BUILD_BUG_ON(offsetof(struct en75_foe_entry, ipv4.l2) +
		     sizeof(struct en75_foe_mac_info) != EN75_PPE_ENTRY_SIZE);

	ppe = devm_kzalloc(dev, sizeof(*ppe), GFP_KERNEL);
	if (!ppe)
		return ERR_PTR(-ENOMEM);

	ppe->dev = dev;
	ppe->fe_base = fe_base;
	ppe->base = ppe_base;
	ppe->foe_table = foe_table;
	spin_lock_init(&ppe->lock);
	mutex_init(&ppe->mutex);
	INIT_LIST_HEAD(&ppe->block_cb_list);

	err = rhashtable_init(&ppe->flow_table, &en75_flow_ht_params);
	if (err)
		return ERR_PTR(err);

	ppe->flow_table_ready = true;

	return ppe;
}

static void en75_ppe_free_flow(void *ptr, void *arg)
{
	kfree(ptr);
}

void en75_ppe_flow_exit(struct en75_ppe *ppe)
{
	if (!ppe || !ppe->flow_table_ready)
		return;

	rhashtable_free_and_destroy(&ppe->flow_table, en75_ppe_free_flow, NULL);
	ppe->flow_table_ready = false;
}
