// SPDX-License-Identifier: GPL-2.0-only

#include <asm/mach-rtl-otto/mach-rtl-otto.h>
#include <linux/etherdevice.h>
#include <linux/math64.h>
#include <linux/regmap.h>
#include <linux/soc/realtek/otto_table.h>
#include <linux/string.h>

#include "otto_l2.h"
#include "otto_dsa.h"
#include "otto_vlan.h"

#define RTL838X_L2_BC_FLD(pmsk)			(pmsk << 9)
#define RTL838X_L2_CTRL_0			(0x3200)
#define RTL838X_L2_CTRL_0_LUTCAM_EN		BIT(11)
/* Source is a group address: trap 14, drop 9. Source is all zeros: action 13:12, learn 6 */
#define RTL838X_L2_CTRL_0_BAD_SA_MASK		(BIT(14) | GENMASK(13, 12) | BIT(9) | BIT(6))
#define RTL838X_L2_CTRL_0_BAD_SA_DROP		(BIT(12) | BIT(9))
#define RTL838X_L2_CTRL_1			(0x3204)
#define RTL838X_L2_FLD_PMSK			(0x3288)
#define RTL838X_L2_LRN_CONSTRT			(0x329C)
#define RTL838X_L2_LRN_CONSTRT_EN		(0x3368)
#define RTL838X_L2_PORT_AGING_OUT		(0x3358)
#define RTL838X_L2_PORT_LM_ACT(p)		(0x3208 + ((p) << 2))
#define RTL838X_L2_PORT_LRN_CONSTRT		(0x32A0)
#define RTL838X_L2_PORT_MV_ACT			(0x335c)
#define RTL838X_L2_PORT_NEW_SALRN(p)		(0x328c + (((p >> 4) << 2)))
#define RTL838X_L2_PORT_NEW_SA_FWD		(0x3294)
#define RTL838X_L2_PORT_STATIC_MV_ACT		(0x327c)
#define RTL838X_L2_TBL_FLUSH_CTRL		(0x3370)
#define RTL838X_L2_UNKN_UC_FLD(pmsk)		(pmsk)
#define RTL838X_SPCL_TRAP_ARP_CTRL		(0x698C)
#define RTL838X_SPCL_TRAP_SWITCH_MAC_CTRL	(0x6998)

#define RTL839X_L2_BC_FLD(pmsk)			(pmsk << 12)
#define RTL839X_L2_CTRL_0			(0x3800)
#define RTL839X_L2_CTRL_0_LUTCAM_EN		BIT(11)
/* Source is a group address: trap 16, drop 9. Source is all zeros: trap 18, drop 17, learn 6 */
#define RTL839X_L2_CTRL_0_BAD_SA_MASK		(GENMASK(18, 16) | BIT(9) | BIT(6))
#define RTL839X_L2_CTRL_0_BAD_SA_DROP		(BIT(17) | BIT(9))
#define RTL839X_L2_CTRL_1			(0x3804)
#define RTL839X_L2_FLD_PMSK			(0x38EC)
#define RTL839X_L2_LRN_CONSTRT			(0x3910)
#define RTL839X_L2_PORT_AGING_OUT		(0x3b74)
#define RTL839X_L2_PORT_LM_ACT(p)		(0x3808 + ((p) << 2))
#define RTL839X_L2_PORT_LRN_CONSTRT		(0x3914)
#define RTL839X_L2_PORT_MV_ACT			(0x3b80)
#define RTL839X_L2_PORT_NEW_SALRN(p)		(0x38F0 + (((p >> 4) << 2)))
#define RTL839X_L2_PORT_NEW_SA_FWD		(0x3900)
#define RTL839X_L2_PORT_STATIC_MV_ACT		(0x38dc)
#define RTL839X_L2_TBL_FLUSH_CTRL		(0x3ba0)
#define RTL839X_L2_UNKN_UC_FLD(pmsk)		(pmsk)
#define RTL839X_SPCL_TRAP_ARP_CTRL		(0x1060)
#define RTL839X_SPCL_TRAP_SWITCH_MAC_CTRL	(0x1068)

#define RTL83XX_L2_UC_LM_ACT_MASK		GENMASK(1, 0)

#define RTL930X_L2_AGE_CTRL			(0x8FDC)
#define RTL930X_L2_BC_FLD_PMSK			(0x9068)
#define RTL930X_L2_CTRL				(0x8FD8)
#define RTL930X_L2_CTRL_L2_STT_MV_REF		BIT(13)
#define RTL930X_L2_CTRL_LUTCAM_EN		BIT(12)
#define RTL930X_L2_GLB_STT_PORT_MV_ACT		(0x9044)
#define RTL930X_L2_GLB_STT_PORT_MV_LRN		(0x9048)
#define RTL930X_L2_LRN_CONSTRT_CTRL		(0x909c)
#define RTL930X_L2_LRN_PORT_CONSTRT_CTRL	(0x90A4)
#define RTL930X_L2_PORT_AGE_CTRL		(0x8FE0)
#define RTL930X_L2_PORT_MV_ACT			(0x9000)
#define RTL930X_L2_PORT_NEW_SA_FWD		(0x8FF4)
#define RTL930X_L2_PORT_SALRN(p)		(0x8FEC + (((p >> 4) << 2)))
#define RTL930X_L2_PORT_STATIC_MV_ACT		(0x9010)
#define RTL930X_L2_PORT_STATIC_MV_LRN		(0x901C)
#define RTL930X_L2_PORT_UC_LM_ACT(p)		(0x906c + (((p) / 10) << 2))
#define RTL930X_L2_TBL_FLUSH_CTRL		(0x9404)
#define RTL930X_L2_TRK_STATIC_MV_ACT		(0x9020)
#define RTL930X_L2_TRK_STATIC_MV_LRN		(0x903C)
#define RTL930X_L2_UNKN_UC_FLD_PMSK		(0x9064)
#define RTL930X_MC_PMASK_FRONT_PORTS		(GENMASK(RTL930X_CPU_PORT - 1, 0))

#define RTL931X_L2_AGE_CTRL			(0xC804)
#define RTL931X_L2_BC_FLD_PMSK			(0xC8FC)
#define RTL931X_L2_CTRL				(0xC800)
#define RTL931X_L2_CTRL_L2_STT_MV_REF		BIT(13)
#define RTL931X_L2_GLB_STT_PORT_MV_ACT		(0xc8cc)
#define RTL931X_L2_GLB_STT_PORT_MV_LRN		(0xC8D0)
#define RTL931X_L2_LRN_CONSTRT_CTRL		(0xC964)
#define RTL931X_L2_LRN_PORT_CONSTRT_CTRL	(0xC96C)
#define RTL931X_L2_PORT_AGE_CTRL		(0xc808)
#define RTL931X_L2_PORT_MV_ACT			(0xc848)
#define RTL931X_L2_PORT_NEW_SALRN(p)		(0xC820 + (((p >> 4) << 2)))
#define RTL931X_L2_PORT_NEW_SA_FWD		(0xC830)
#define RTL931X_L2_PORT_STATIC_MV_ACT		(0xc868)
#define RTL931X_L2_PORT_STATIC_MV_LRN		(0xC880)
#define RTL931X_L2_PORT_UC_LM_ACT(p)		(0xc904 + (((p) / 10) << 2))
#define RTL931X_L2_TBL_FLUSH_CTRL		(0xCD9C)
#define RTL931X_L2_TRK_STATIC_MV_ACT		(0xC888)
#define RTL931X_L2_TRK_STATIC_MV_LRN		(0xC8BC)
#define RTL931X_L2_UNKN_UC_FLD_PMSK		(0xC8F4)
#define RTL931X_MC_PMASK_FRONT_PORTS		(GENMASK_ULL(RTL931X_CPU_PORT - 1, 0))

/* Source is a group address: action 6:5. Source is all zeros: action 4:3, learn 2 */
#define RTL93XX_L2_CTRL_BAD_SA_MASK		GENMASK(6, 2)
#define RTL93XX_L2_CTRL_BAD_SA_DROP		(BIT(5) | BIT(3))
#define RTL93XX_L2_UC_LM_ACT_MASK		GENMASK(2, 0)
#define RTL93XX_L2_UC_LM_ACT_SHIFT(p)		(((p) % 10) * 3)

#define SALRN_MODE_DISABLED			2
#define SALRN_MODE_HARDWARE			0
#define SALRN_MODE_MASK				0x3
#define SALRN_PORT_SHIFT(p)			((p % 16) * 2)

void otto_l2_port_set_salrn(struct otto_dsa_priv *priv, int port, bool enable)
{
	int shift = SALRN_PORT_SHIFT(port);
	int val = enable ? SALRN_MODE_HARDWARE : SALRN_MODE_DISABLED;

	regmap_write_bits(priv->map, priv->l2->port_new_salrn(port),
			  SALRN_MODE_MASK << shift, val << shift);
}

int otto_l2_get_ageing_time(struct otto_dsa_priv *priv)
{
	u32 val, aging;
	int t, err;

	err = regmap_read(priv->map, priv->l2->ctrl_1, &val);
	if (err)
		return err;
	t = val;

	/* RTL838x uses a high-resolution 23-bit AGE_UNIT where one unit is
	 * 204.8 ms. RTL839x and RTL93xx use a 21-bit AGE_UNIT where one unit
	 * is 600 ms. An AGE_UNIT value of 0 disables dynamic address aging.
	 */
	if (priv->l2->high_res_age) {
		t &= GENMASK(22, 0);
		t = t * 128 / 625;
	} else {
		t &= GENMASK(20, 0);
		t = t * 3 / 5;
	}

	pr_debug("L2 AGING time: %d sec\n", t);
	if (!regmap_read(priv->map, priv->l2->port_aging_out, &aging))
		pr_debug("Dynamic aging for ports: %x\n", aging);

	return t;
}

/* Unknown unicast is flooded to front ports only. See
 * otto_l2_83xx_flood_setup() and the 93xx L2_UNKN_UC_FLD_PMSK setup.
 *
 * A standalone port has CPU-port FDB rows for its own addresses. It drops its
 * lookup misses, or traps them to the CPU in promiscuous mode. A bridged port
 * forwards the miss whatever DSA asks for: the bridge keeps its ports
 * promiscuous as soon as more than one of them learns, and the bridge MAC is
 * a static CPU-port FDB row from assisted learning. The CPU only gets a copy
 * if the port shares a VLAN with a bridge port that the switch cannot reach.
 */
void otto_l2_port_sync_uc_lm(struct otto_dsa_priv *priv, int port)
{
	u32 action;

	if (!priv->l2->set_uc_lm_act)
		return;
	if (port < 0 || port >= priv->r->cpu_port)
		return;
	if (!priv->ports[port].phy && !priv->ports[port].has_pcs)
		return;

	guard(spinlock_bh)(&priv->uc_lm_lock);

	if (priv->ports[port].bridged)
		action = priv->ports[port].uc_copy ? OTTO_L2_ACTION_COPY2CPU :
						     OTTO_L2_ACTION_FORWARD;
	else if (priv->ports[port].host_uc_flood ||
		 (priv->host_uc_missing_ports & BIT_ULL(port)))
		action = OTTO_L2_ACTION_TRAP2CPU;
	else
		action = OTTO_L2_ACTION_DROP;

	priv->l2->set_uc_lm_act(priv, port, action);
}

int otto_l2_table_init(struct otto_dsa_priv *priv)
{
	int hash_rows = otto_table_rows(priv->l2->uc_tbl);
	int cam_rows = otto_table_rows(priv->l2->cam_tbl);

	if (hash_rows < 0)
		return hash_rows;
	if (cam_rows < 0)
		return cam_rows;

	priv->l2_hash_rows = hash_rows;
	priv->l2_rows = hash_rows + cam_rows;

	return 0;
}

static bool otto_l2_in_cam(struct otto_dsa_priv *priv, int idx)
{
	return idx >= priv->l2_hash_rows;
}

/* Read the entry at L2 index @idx and return the seed it is looked up by, or 0
 * if it is not valid. With a position below 4, read_entry_using_hash() reads
 * row (bucket << 2 | pos) on every family, the second hash block of RTL930x and
 * RTL931x included.
 */
u64 otto_l2_read(struct otto_dsa_priv *priv, int idx, struct otto_l2_entry *e)
{
	if (otto_l2_in_cam(priv, idx))
		return priv->l2->read_cam(priv, idx - priv->l2_hash_rows, e);

	return priv->l2->read_entry_using_hash(priv, idx >> 2, idx & 0x3, e);
}

void otto_l2_write(struct otto_dsa_priv *priv, int idx, struct otto_l2_entry *e)
{
	if (otto_l2_in_cam(priv, idx))
		priv->l2->write_cam(priv, idx - priv->l2_hash_rows, e);
	else
		priv->l2->write_entry_using_hash(priv, idx >> 2, idx & 0x3, e);
}

static int otto_l2_hash_index(u32 key, int slot)
{
	return slot > 3 ? ((key >> 14) & 0xffff) | (slot & 3) : ((key << 2) | slot) & 0xffff;
}

/* The readers return the seed of an entry in the low 60 bits */
static bool otto_l2_seed_match(u64 entry, u64 seed)
{
	return (entry & GENMASK_ULL(59, 0)) == seed;
}

/* Look @seed up in its hash bucket, then in the CAM, which takes the entries of
 * a full bucket. An entry stays in the CAM when its bucket frees up, so only a
 * search of the whole CAM finds it absent. Return the L2 index of the entry,
 * read into @e. Otherwise return -ENOENT if @must_exist, else the first free
 * index, in the bucket before the CAM, with @e cleared, or -ENOSPC.
 */
static int otto_l2_lookup(struct otto_dsa_priv *priv, u64 seed, bool must_exist,
			  struct otto_l2_entry *e)
{
	u32 key = priv->l2->hash_key(priv, seed);
	int free_idx = -ENOSPC;
	u64 entry;

	for (int i = 0; i < priv->l2->bucket_size; i++) {
		entry = priv->l2->read_entry_using_hash(priv, key, i, e);
		if (e->valid && otto_l2_seed_match(entry, seed))
			return otto_l2_hash_index(key, i);
		if (!e->valid && free_idx < 0)
			free_idx = otto_l2_hash_index(key, i);
	}

	for (int idx = priv->l2_hash_rows; idx < priv->l2_rows; idx++) {
		entry = otto_l2_read(priv, idx, e);
		if (e->valid && otto_l2_seed_match(entry, seed))
			return idx;
		if (!e->valid && free_idx < 0)
			free_idx = idx;
	}

	if (must_exist)
		return -ENOENT;

	/* The readers of RTL930x and RTL931x return as soon as they see a
	 * clear valid bit, leaving the rest of the last valid entry in @e.
	 */
	memset(e, 0, sizeof(*e));

	return free_idx;
}

/* Return the L2 index of the entry for @seed, read into @e, or -ENOENT */
int otto_l2_find(struct otto_dsa_priv *priv, u64 seed, struct otto_l2_entry *e)
{
	return otto_l2_lookup(priv, seed, true, e);
}

/* Return the L2 index of the entry for @seed, or else of a free one */
int otto_l2_find_slot(struct otto_dsa_priv *priv, u64 seed, struct otto_l2_entry *e)
{
	return otto_l2_lookup(priv, seed, false, e);
}

/* Whether the entry at L2 index @idx, read into @e, is the one for @seed */
bool otto_l2_holds(struct otto_dsa_priv *priv, int idx, u64 seed, struct otto_l2_entry *e)
{
	u64 entry = otto_l2_read(priv, idx, e);

	return e->valid && otto_l2_seed_match(entry, seed);
}

void otto_l2_83xx_flood_setup(struct otto_dsa_priv *priv)
{
	/* RTL8380 and RTL8390 use an index into the portmask table to set the
	 * unknown multicast, broadcast and unknown unicast portmasks, which the
	 * flood flags of the bridge ports change. ALL_PORTS for broadcast and
	 * UNKN_MC include the CPU port. FRONT_PORTS does not, so that unknown
	 * unicast is not sent to the CPU.
	 * On RTL93XX, the portmasks are directly set in the profile and in
	 * L2_UNKN_UC_FLD_PMSK, see e.g. otto_vlan_930x_profile_setup()
	 */
	priv->l2->write_mcast_pmask(MC_PMASK_ALL_PORTS_IDX, ~0);
	priv->l2->write_mcast_pmask(MC_PMASK_UNKN_MC_IDX, ~0);
	priv->l2->write_mcast_pmask(MC_PMASK_FRONT_PORTS_IDX,
				    GENMASK_ULL(priv->r->cpu_port - 1, 0));
}

static void otto_l2_flood_set(struct otto_dsa_priv *priv, int idx, int port, bool enable)
{
	u64 portmask;
	int ret;

	ret = priv->l2->read_mcast_pmask(idx, &portmask);
	if (ret) {
		dev_err(priv->dev, "cannot read multicast portmask %d: %d\n", idx, ret);
		return;
	}

	if (enable)
		portmask |= BIT_ULL(port);
	else
		portmask &= ~BIT_ULL(port);

	priv->l2->write_mcast_pmask(idx, portmask);
}

static void otto_l2_enable_flood(struct otto_dsa_priv *priv, int port, bool enable)
{
	otto_l2_flood_set(priv, MC_PMASK_FRONT_PORTS_IDX, port, enable);
}

static void otto_l2_enable_mcast_flood(struct otto_dsa_priv *priv, int port, bool enable)
{
	otto_l2_flood_set(priv, MC_PMASK_UNKN_MC_IDX, port, enable);
}

static void otto_l2_enable_bcast_flood(struct otto_dsa_priv *priv, int port, bool enable)
{
	otto_l2_flood_set(priv, MC_PMASK_ALL_PORTS_IDX, port, enable);
}

/* Set what happens to a frame on @port, in one of the registers that hold an action
 * for each port: 16 fields of 2 bits on RTL83xx, 10 of 3 bits on RTL93xx, which also
 * know the master CPU of a stack. A family without the register has 0 for @reg.
 */
void otto_l2_port_action_set(struct otto_dsa_priv *priv, u32 reg, int port,
			     enum otto_l2_action action)
{
	u32 bits = priv->l2->port_action_bits;
	u32 ports = 32 / bits;
	u32 shift;

	if (!reg)
		return;

	shift = port % ports * bits;
	regmap_write_bits(priv->map, reg + port / ports * 4,
			  GENMASK(shift + bits - 1, shift), action << shift);
}

/* Whether an L3 next hop can forward to the entry at L2 index @idx */
bool otto_l2_nexthop_reaches(struct otto_dsa_priv *priv, int idx)
{
	return priv->l2->cam_nexthop || !otto_l2_in_cam(priv, idx);
}

static u64 otto_l2_838x_hash_seed(u64 mac, u32 vid)
{
	return mac << 12 | vid;
}

/* Applies the same hash algorithm as the one used currently by the ASIC to the seed
 * and returns a key into the L2 hash table
 */
static u32 otto_l2_838x_hash_key(struct otto_dsa_priv *priv, u64 seed)
{
	u32 ctrl = 0;
	u32 h1, h2, h3, h;

	regmap_read(priv->map, RTL838X_L2_CTRL_0, &ctrl);

	if (ctrl & 1) {
		h1 = (seed >> 11) & 0x7ff;
		h1 = ((h1 & 0x1f) << 6) | ((h1 >> 5) & 0x3f);

		h2 = (seed >> 33) & 0x7ff;
		h2 = ((h2 & 0x3f) << 5) | ((h2 >> 6) & 0x1f);

		h3 = (seed >> 44) & 0x7ff;
		h3 = ((h3 & 0x7f) << 4) | ((h3 >> 7) & 0xf);

		h = h1 ^ h2 ^ h3 ^ ((seed >> 55) & 0x1ff);
		h ^= ((seed >> 22) & 0x7ff) ^ (seed & 0x7ff);
	} else {
		h = ((seed >> 55) & 0x1ff) ^ ((seed >> 44) & 0x7ff) ^
		    ((seed >> 33) & 0x7ff) ^ ((seed >> 22) & 0x7ff) ^
		    ((seed >> 11) & 0x7ff) ^ (seed & 0x7ff);
	}

	return h;
}

static int otto_l2_838x_port_new_salrn(int p)
{
	return RTL838X_L2_PORT_NEW_SALRN(p);
}

/* Fills an L2 entry structure from the SoC registers */
static void otto_l2_838x_fill_entry(u32 r[], struct otto_l2_entry *e)
{
	memset(e, 0, sizeof(*e));

	/* Table contains different entry types, we need to identify the right one:
	 * Check for MC entries, first
	 * In contrast to the RTL93xx SoCs, there is no valid bit, use heuristics to
	 * identify valid entries
	 */
	e->is_ip_mc = !!(r[0] & BIT(22));
	e->is_ipv6_mc = !!(r[0] & BIT(21));
	e->type = L2_INVALID;

	if (!e->is_ip_mc && !e->is_ipv6_mc) {
		e->mac[0] = (r[1] >> 20);
		e->mac[1] = (r[1] >> 12);
		e->mac[2] = (r[1] >> 4);
		e->mac[3] = (r[1] & 0xf) << 4 | (r[2] >> 28);
		e->mac[4] = (r[2] >> 20);
		e->mac[5] = (r[2] >> 12);

		e->rvid = r[2] & 0xfff;
		e->vid = r[0] & 0xfff;

		/* Is it a unicast entry? check multicast bit */
		if (!(e->mac[0] & 1)) {
			e->is_static = !!((r[0] >> 19) & 1);
			e->port = (r[0] >> 12) & 0x1f;
			e->block_da = !!(r[1] & BIT(30));
			e->block_sa = !!(r[1] & BIT(31));
			e->suspended = !!(r[1] & BIT(29));
			e->next_hop = !!(r[1] & BIT(28));
			if (e->next_hop) {
				pr_debug("Found next hop entry, need to read extra data\n");
				e->nh_vlan_target = !!(r[0] & BIT(9));
				e->nh_route_id = r[0] & 0x1ff;
				e->vid = e->rvid;
			}
			e->age = (r[0] >> 17) & 0x3;

			/* With no valid bit, a unicast entry is in use if it ages,
			 * blocks, is static or is a next hop (Realtek GPL SDK, dal_maple_l2.c)
			 */
			e->valid = e->age || e->block_sa || e->block_da ||
				   e->is_static || e->next_hop;
			if (e->valid)
				e->type = L2_UNICAST;
		} else { /* L2 multicast */
			pr_debug("Got L2 MC entry: %08x %08x %08x\n", r[0], r[1], r[2]);
			e->valid = true;
			e->type = L2_MULTICAST;
			e->mc_portmask_index = (r[0] >> 12) & 0x1ff;
		}
	} else { /* IPv4 and IPv6 multicast */
		e->valid = true;
		e->mc_portmask_index = (r[0] >> 12) & 0x1ff;
		e->mc_gip = (r[1] << 20) | (r[2] >> 12);
		e->rvid = r[2] & 0xfff;
	}
	if (e->is_ip_mc)
		e->type = IP4_MULTICAST;
	if (e->is_ipv6_mc)
		e->type = IP6_MULTICAST;
}

/* Fills the 3 SoC table registers r[] with the information of in the otto_l2_entry */
static void otto_l2_838x_fill_row(u32 r[], struct otto_l2_entry *e)
{
	u64 mac = ether_addr_to_u64(e->mac);

	if (!e->valid) {
		r[0] = r[1] = r[2] = 0;
		return;
	}

	r[0] = e->is_ip_mc ? BIT(22) : 0;
	r[0] |= e->is_ipv6_mc ? BIT(21) : 0;

	if (!e->is_ip_mc && !e->is_ipv6_mc) {
		r[1] = mac >> 20;
		r[2] = (mac & 0xfffff) << 12;

		/* Is it a unicast entry? check multicast bit */
		if (!(e->mac[0] & 1)) {
			r[0] |= e->is_static ? BIT(19) : 0;
			r[0] |= (e->port & 0x1f) << 12;
			r[1] |= e->block_da ? BIT(30) : 0;
			r[1] |= e->block_sa ? BIT(31) : 0;
			r[1] |= e->suspended ? BIT(29) : 0;
			r[2] |= e->rvid & 0xfff;
			/* A next hop holds its ROUTING row where others hold the VID */
			if (e->next_hop) {
				r[1] |= BIT(28);
				r[0] |= e->nh_vlan_target ? BIT(9) : 0;
				r[0] |= e->nh_route_id & 0x1ff;
			} else {
				r[0] |= e->vid;
			}
			r[0] |= (e->age & 0x3) << 17;
		} else { /* L2 Multicast */
			r[0] |= (e->mc_portmask_index & 0x1ff) << 12;
			r[2] |= e->rvid & 0xfff;
			r[0] |= e->vid & 0xfff;
			pr_debug("FILL MC: %08x %08x %08x\n", r[0], r[1], r[2]);
		}
	} else { /* IPv4 and IPv6 multicast */
		r[0] |= (e->mc_portmask_index & 0x1ff) << 12;
		r[1] = e->mc_gip >> 20;
		r[2] = e->mc_gip << 12;
		r[2] |= e->rvid;
	}
}

/* Read an L2 UC or MC entry out of a hash bucket of the L2 forwarding table
 * hash is the id of the bucket and pos is the position of the entry in that bucket
 * The data read from the SoC is filled into otto_l2_entry
 */
static u64 otto_l2_838x_read_entry_using_hash(struct otto_dsa_priv *priv,
					      u32 hash, u32 pos, struct otto_l2_entry *e)
{
	u32 r[3];
	u32 idx = (0 << 14) | (hash << 2) | pos; /* Search SRAM, with hash and at pos in bucket */

	/* Access L2 Table 0 */
	otto_table_read(priv->l2->uc_tbl, idx, &r);

	otto_l2_838x_fill_entry(r, e);
	if (!e->valid)
		return 0;

	return (((u64)r[1]) << 32) | (r[2]);  /* mac and vid concatenated as hash seed */
}

static void otto_l2_838x_write_entry_using_hash(struct otto_dsa_priv *priv,
						u32 hash, u32 pos, struct otto_l2_entry *e)
{
	u32 r[3];
	u32 idx = (0 << 14) | (hash << 2) | pos; /* Access SRAM, with hash and at pos in bucket */

	otto_l2_838x_fill_row(r, e);

	/* Access L2 Table 0 */
	otto_table_write(priv->l2->uc_tbl, idx, &r);
}

static u64 otto_l2_838x_read_cam(struct otto_dsa_priv *priv,
				 int idx, struct otto_l2_entry *e)
{
	u32 r[3];

	/* Access L2 Table 1 */
	otto_table_read(priv->l2->cam_tbl, idx, &r);

	otto_l2_838x_fill_entry(r, e);
	if (!e->valid)
		return 0;

	pr_debug("Found in CAM: R1 %x R2 %x R3 %x\n", r[0], r[1], r[2]);

	/* Return MAC with concatenated VID ac concatenated ID */
	return (((u64)r[1]) << 32) | r[2];
}

static void otto_l2_838x_write_cam(struct otto_dsa_priv *priv,
				   int idx, struct otto_l2_entry *e)
{
	u32 r[3];

	otto_l2_838x_fill_row(r, e);

	/* Access L2 Table 1 */
	otto_table_write(priv->l2->cam_tbl, idx, &r);
}

static int otto_l2_838x_read_mcast_pmask(int idx, u64 *portmask)
{
	u32 buf;
	int ret;

	ret = otto_table_read(RTL8380_TBL_MC_PMSK, idx, &buf);
	if (ret)
		return ret;

	*portmask = buf;

	return 0;
}

static void otto_l2_838x_write_mcast_pmask(int idx, u64 portmask)
{
	u32 buf[1] = { ((u32)portmask) & RTL838X_MC_PMASK_ALL_PORTS };

	otto_table_write(RTL8380_TBL_MC_PMSK, idx, &buf);
}

static void otto_l2_838x_learning_setup(struct otto_dsa_priv *priv)
{
	/* Look up the CAM as well, which takes the entries of a full hash bucket */
	regmap_set_bits(priv->map, RTL838X_L2_CTRL_0, RTL838X_L2_CTRL_0_LUTCAM_EN);

	/* Drop frames from an address no station can have, as a Linux bridge does */
	regmap_update_bits(priv->map, RTL838X_L2_CTRL_0,
			   RTL838X_L2_CTRL_0_BAD_SA_MASK, RTL838X_L2_CTRL_0_BAD_SA_DROP);

	/* Broadcast keeps ALL_PORTS (CPU included) so the local stack still
	 * receives flooded BC. Unknown unicast uses FRONT_PORTS so FDB misses
	 * are not DMA'd to the CPU.
	 */
	regmap_write(priv->map, RTL838X_L2_FLD_PMSK,
		     RTL838X_L2_BC_FLD(MC_PMASK_ALL_PORTS_IDX) |
		     RTL838X_L2_UNKN_UC_FLD(MC_PMASK_FRONT_PORTS_IDX));

	/* Enable learning constraint system-wide (bit 0), per-port (bit 1)
	 * and per vlan (bit 2)
	 */
	regmap_write(priv->map, RTL838X_L2_LRN_CONSTRT_EN, 0x7);

	/* Limit learning to maximum: 16k entries, after that just flood (bits 0-1) */
	regmap_write(priv->map, RTL838X_L2_LRN_CONSTRT, (0x3fff << 2) | 0);

	/* Do not trap ARP packets to CPU_PORT */
	regmap_write(priv->map, RTL838X_SPCL_TRAP_ARP_CTRL, 0);
}

static void otto_l2_838x_enable_learning(struct otto_dsa_priv *priv, int port, bool enable)
{
	/* Limit learning to maximum: 16k entries, after that just flood (bits 0-1) */

	/* Force the write, as with the old read/modify/write accessors. */
	regmap_write_bits(priv->map, RTL838X_L2_PORT_LRN_CONSTRT + (port << 2),
			  0x3fff << 2 | 0x3,
			  (enable ? 0x3fff << 2 : 0) | OTTO_L2_ACTION_FORWARD);
}

static void otto_l2_838x_set_uc_lm_act(struct otto_dsa_priv *priv, int port, u32 action)
{
	regmap_write_bits(priv->map, RTL838X_L2_PORT_LM_ACT(port),
			  RTL83XX_L2_UC_LM_ACT_MASK,
			  action & RTL83XX_L2_UC_LM_ACT_MASK);
}

static int otto_l2_838x_fast_age(struct otto_dsa_priv *priv, int port, int vid)
{
	u32 val;
	int err;

	/* STS, PORT_CMP and ENTRY_TYPE: only dynamic unicast entries of the port */
	val = BIT(26) | BIT(23) | BIT(22) | (port << 5);
	if (vid >= 0)
		val |= BIT(24) | (vid << 10);

	err = regmap_write(priv->map, RTL838X_L2_TBL_FLUSH_CTRL, val);
	if (err)
		return err;

	return regmap_read_poll_timeout(priv->map, RTL838X_L2_TBL_FLUSH_CTRL,
					val, !(val & BIT(26)), 0, 0);
}

static int otto_l2_838x_set_ageing_time(struct otto_dsa_priv *priv, unsigned long msec)
{
	u32 val, aging, t;
	int err;

	err = regmap_read(priv->map, priv->l2->ctrl_1, &val);
	if (err)
		return err;
	t = val;

	t &= 0x7FFFFF;
	t = t * 128 / 625; /* Aging time in seconds. 0: L2 aging disabled */
	pr_debug("L2 AGING time: %u sec\n", t);

	t = min_t(u64, div_u64((u64)msec * 625 + 127000, 128000), 0x7FFFFF);
	err = regmap_write_bits(priv->map, priv->l2->ctrl_1, 0x7FFFFF, t);
	if (err)
		return err;
	if (!regmap_read(priv->map, priv->l2->port_aging_out, &aging))
		pr_debug("Dynamic aging for ports: %x\n", aging);

	return 0;
}

/* Hash seed is vid (actually rvid) concatenated with the MAC address */
static u64 otto_l2_839x_hash_seed(u64 mac, u32 vid)
{
	u64 v = vid;

	v <<= 48;
	v |= mac;

	return v;
}

/* Applies the same hash algorithm as the one used currently by the ASIC to the seed
 * and returns a key into the L2 hash table
 */
static u32 otto_l2_839x_hash_key(struct otto_dsa_priv *priv, u64 seed)
{
	u32 ctrl = 0;
	u32 h1, h2, h;

	regmap_read(priv->map, RTL839X_L2_CTRL_0, &ctrl);

	if (ctrl & 1) {
		h1 = (u32)(((seed >> 60) & 0x3f) ^ ((seed >> 54) & 0x3f) ^
			   ((seed >> 36) & 0x3f) ^ ((seed >> 30) & 0x3f) ^
			   ((seed >> 12) & 0x3f) ^ ((seed >> 6) & 0x3f));
		h2 = (u32)(((seed >> 48) & 0x3f) ^ ((seed >> 42) & 0x3f) ^
			   ((seed >> 24) & 0x3f) ^ ((seed >> 18) & 0x3f) ^
			   (seed & 0x3f));
		h = (h1 << 6) | h2;
	} else {
		h = (seed >> 60) ^
		    ((((seed >> 48) & 0x3f) << 6) | ((seed >> 54) & 0x3f)) ^
		    ((seed >> 36) & 0xfff) ^ ((seed >> 24) & 0xfff) ^
		    ((seed >> 12) & 0xfff) ^ (seed & 0xfff);
	}

	return h;
}

static int otto_l2_839x_port_new_salrn(int p)
{
	return RTL839X_L2_PORT_NEW_SALRN(p);
}

static void otto_l2_839x_fill_entry(u32 r[], struct otto_l2_entry *e)
{
	memset(e, 0, sizeof(*e));

	/* Table contains different entry types, we need to identify the right one:
	 * Check for MC entries, first
	 */
	e->is_ip_mc = !!(r[2] & BIT(31));
	e->is_ipv6_mc = !!(r[2] & BIT(30));
	e->type = L2_INVALID;
	if (!e->is_ip_mc && !e->is_ipv6_mc) {
		e->mac[0] = (r[0] >> 12);
		e->mac[1] = (r[0] >> 4);
		e->mac[2] = ((r[1] >> 28) | (r[0] << 4));
		e->mac[3] = (r[1] >> 20);
		e->mac[4] = (r[1] >> 12);
		e->mac[5] = (r[1] >> 4);

		e->vid = (r[2] >> 4) & 0xfff;
		e->rvid = (r[0] >> 20) & 0xfff;

		/* Is it a unicast entry? check multicast bit */
		if (!(e->mac[0] & 1)) {
			e->is_static = !!((r[2] >> 18) & 1);
			e->port = (r[2] >> 24) & 0x3f;
			e->block_da = !!(r[2] & (1 << 19));
			e->block_sa = !!(r[2] & (1 << 20));
			e->suspended = !!(r[2] & (1 << 17));
			e->next_hop = !!(r[2] & (1 << 16));
			if (e->next_hop) {
				pr_debug("Found next hop entry, need to read data\n");
				e->nh_vlan_target = !!(r[2] & BIT(15));
				e->nh_route_id = (r[2] >> 4) & 0x7ff;
				e->vid = e->rvid;
			}
			e->age = (r[2] >> 21) & 0x7;
			e->valid = true;
			if (!(r[2] & 0xc0fd0000)) /* Check for valid entry */
				e->valid = false;
			else
				e->type = L2_UNICAST;
		} else {
			e->valid = true;
			e->type = L2_MULTICAST;
			e->mc_portmask_index = (r[2] >> 6) & 0xfff;
			e->vid = e->rvid;
		}
	} else { /* IPv4 and IPv6 multicast */
		e->vid = e->rvid = (r[0] >> 20) & 0xfff;
		e->mc_gip = r[1];
		e->mc_portmask_index = (r[2] >> 6) & 0xfff;
	}
	if (e->is_ip_mc) {
		e->valid = true;
		e->type = IP4_MULTICAST;
	}
	if (e->is_ipv6_mc) {
		e->valid = true;
		e->type = IP6_MULTICAST;
	}
	/* pr_debug("%s: vid %d, rvid: %d\n", __func__, e->vid, e->rvid); */
}

/* Fills the 3 SoC table registers r[] with the information in the otto_l2_entry */
static void otto_l2_839x_fill_row(u32 r[], struct otto_l2_entry *e)
{
	if (!e->valid) {
		r[0] = r[1] = r[2] = 0;
		return;
	}

	r[2] = e->is_ip_mc ? BIT(31) : 0;
	r[2] |= e->is_ipv6_mc ? BIT(30) : 0;

	if (!e->is_ip_mc  && !e->is_ipv6_mc) {
		r[0] = ((u32)e->mac[0]) << 12;
		r[0] |= ((u32)e->mac[1]) << 4;
		r[0] |= ((u32)e->mac[2]) >> 4;
		r[1] = ((u32)e->mac[2]) << 28;
		r[1] |= ((u32)e->mac[3]) << 20;
		r[1] |= ((u32)e->mac[4]) << 12;
		r[1] |= ((u32)e->mac[5]) << 4;

		if (!(e->mac[0] & 1)) { /* Not multicast */
			r[2] |= e->is_static ? BIT(18) : 0;
			r[0] |= ((u32)e->rvid) << 20;
			r[2] |= e->port << 24;
			r[2] |= e->block_da ? BIT(19) : 0;
			r[2] |= e->block_sa ? BIT(20) : 0;
			r[2] |= e->suspended ? BIT(17) : 0;
			r[2] |= (e->age & 0x7) << 21;
			if (e->next_hop) {
				r[2] |= BIT(16);
				r[2] |= e->nh_vlan_target ? BIT(15) : 0;
				r[2] |= (e->nh_route_id & 0x7ff) << 4;
			} else {
				r[2] |= e->vid << 4;
			}
			pr_debug("Write L2 NH: %08x %08x %08x\n", r[0], r[1], r[2]);
		} else {  /* L2 Multicast */
			r[0] |= ((u32)e->rvid) << 20;
			r[2] |= ((u32)e->mc_portmask_index) << 6;
		}
	} else { /* IPv4 or IPv6 MC entry */
		r[0] = ((u32)e->rvid) << 20;
		r[1] = e->mc_gip;
		r[2] |= ((u32)e->mc_portmask_index) << 6;
	}
}

/* Read an L2 UC or MC entry out of a hash bucket of the L2 forwarding table
 * hash is the id of the bucket and pos is the position of the entry in that bucket
 * The data read from the SoC is filled into otto_l2_entry
 */
static u64 otto_l2_839x_read_entry_using_hash(struct otto_dsa_priv *priv,
					      u32 hash, u32 pos, struct otto_l2_entry *e)
{
	u32 r[3];
	u32 idx = (0 << 14) | (hash << 2) | pos; /* Search SRAM, with hash and at pos in bucket */

	otto_table_read(priv->l2->uc_tbl, idx, &r);

	otto_l2_839x_fill_entry(r, e);
	if (!e->valid)
		return 0;

	return priv->l2->hash_seed(ether_addr_to_u64(&e->mac[0]), e->rvid);
}

static void otto_l2_839x_write_entry_using_hash(struct otto_dsa_priv *priv,
						u32 hash, u32 pos, struct otto_l2_entry *e)
{
	u32 r[3];
	u32 idx = (0 << 14) | (hash << 2) | pos; /* Access SRAM, with hash and at pos in bucket */

	otto_l2_839x_fill_row(r, e);

	otto_table_write(priv->l2->uc_tbl, idx, &r);
}

static u64 otto_l2_839x_read_cam(struct otto_dsa_priv *priv,
				 int idx, struct otto_l2_entry *e)
{
	u32 r[3];

	/* Access L2 Table 1 */
	otto_table_read(priv->l2->cam_tbl, idx, &r);

	otto_l2_839x_fill_entry(r, e);
	if (!e->valid)
		return 0;

	pr_debug("Found in CAM: R1 %x R2 %x R3 %x\n", r[0], r[1], r[2]);

	/* Return MAC with concatenated VID ac concatenated ID */
	return priv->l2->hash_seed(ether_addr_to_u64(&e->mac[0]), e->rvid);
}

static void otto_l2_839x_write_cam(struct otto_dsa_priv *priv,
				   int idx, struct otto_l2_entry *e)
{
	u32 r[3];

	otto_l2_839x_fill_row(r, e);

	/* Access L2 Table 1 */
	otto_table_write(priv->l2->cam_tbl, idx, &r);
}

static int otto_l2_839x_read_mcast_pmask(int idx, u64 *portmask)
{
	u32 buf[2];
	int ret;

	ret = otto_table_read(RTL8390_TBL_MC_PMSK, idx, &buf);
	if (ret)
		return ret;

	*portmask = buf[0];
	*portmask <<= 32;
	*portmask |= buf[1];
	*portmask >>= 11;  /* LSB is bit 11 in data registers */

	return 0;
}

static void otto_l2_839x_write_mcast_pmask(int idx, u64 portmask)
{
	u32 buf[2];

	portmask <<= 11; /* LSB is bit 11 in data registers */
	buf[0] = (u32)(portmask >> 32);
	buf[1] = (u32)(portmask & 0xfffff800);

	otto_table_write(RTL8390_TBL_MC_PMSK, idx, &buf);
}

static void otto_l2_839x_learning_setup(struct otto_dsa_priv *priv)
{
	/* Look up the CAM as well, which takes the entries of a full hash bucket */
	regmap_set_bits(priv->map, RTL839X_L2_CTRL_0, RTL839X_L2_CTRL_0_LUTCAM_EN);

	/* Drop frames from an address no station can have, as a Linux bridge does */
	regmap_update_bits(priv->map, RTL839X_L2_CTRL_0,
			   RTL839X_L2_CTRL_0_BAD_SA_MASK, RTL839X_L2_CTRL_0_BAD_SA_DROP);

	/* Broadcast keeps ALL_PORTS (CPU included). Unknown unicast uses
	 * FRONT_PORTS so FDB misses are not DMA'd to the CPU.
	 */
	regmap_write(priv->map, RTL839X_L2_FLD_PMSK,
		     RTL839X_L2_BC_FLD(MC_PMASK_ALL_PORTS_IDX) |
		     RTL839X_L2_UNKN_UC_FLD(MC_PMASK_FRONT_PORTS_IDX));

	/* Limit learning to maximum: 32k entries, after that just flood (bits 0-1) */
	regmap_write(priv->map, RTL839X_L2_LRN_CONSTRT, (0x7fff << 2) | 0);

	/* Do not trap ARP packets to CPU_PORT */
	regmap_write(priv->map, RTL839X_SPCL_TRAP_ARP_CTRL, 0);
}

static void otto_l2_839x_enable_learning(struct otto_dsa_priv *priv, int port, bool enable)
{
	/* Limit learning to maximum: 32k entries, after that just flood (bits 0-1) */

	regmap_write_bits(priv->map, RTL839X_L2_PORT_LRN_CONSTRT + (port << 2),
			  0x7fff << 2 | 0x3,
			  (enable ? 0x7fff << 2 : 0) | OTTO_L2_ACTION_FORWARD);
}

static void otto_l2_839x_set_uc_lm_act(struct otto_dsa_priv *priv, int port, u32 action)
{
	/* Bits 8 and 9 of this register are DA_BLK_EN and SA_BLK_EN. */
	regmap_write_bits(priv->map, RTL839X_L2_PORT_LM_ACT(port),
			  RTL83XX_L2_UC_LM_ACT_MASK,
			  action & RTL83XX_L2_UC_LM_ACT_MASK);
}

static int otto_l2_839x_fast_age(struct otto_dsa_priv *priv, int port, int vid)
{
	u32 val;
	int err;

	/* STS, PORT_CMP and ENTRY_TYPE: only dynamic unicast entries of the port */
	val = BIT(28) | BIT(25) | BIT(24) | (port << 6);
	if (vid >= 0)
		val |= BIT(26) | (vid << 12);

	err = regmap_write(priv->map, RTL839X_L2_TBL_FLUSH_CTRL, val);
	if (err)
		return err;

	return regmap_read_poll_timeout(priv->map, RTL839X_L2_TBL_FLUSH_CTRL,
					val, !(val & BIT(28)), 0, 0);
}

static int otto_l2_839x_set_ageing_time(struct otto_dsa_priv *priv, unsigned long msec)
{
	u32 val, aging, t;
	int err;

	err = regmap_read(priv->map, priv->l2->ctrl_1, &val);
	if (err)
		return err;
	t = val;

	t &= 0x1FFFFF;
	t = t * 3 / 5; /* Aging time in seconds. 0: L2 aging disabled */
	pr_debug("L2 AGING time: %u sec\n", t);

	t = min_t(u64, div_u64((u64)msec * 5 + 2000, 3000), 0x1FFFFF);
	err = regmap_write_bits(priv->map, priv->l2->ctrl_1, 0x1FFFFF, t);
	if (err)
		return err;
	if (!regmap_read(priv->map, priv->l2->port_aging_out, &aging))
		pr_debug("Dynamic aging for ports: %x\n", aging);

	return 0;
}

static int otto_l2_930x_port_new_salrn(int p)
{
	return RTL930X_L2_PORT_SALRN(p);
}

static void otto_l2_930x_learning_setup(struct otto_dsa_priv *priv)
{
	/* Look up the CAM as well, which takes the entries of a full hash bucket.
	 * Use per-port and per-trunk static move actions instead of the global one.
	 */
	regmap_set_bits(priv->map, RTL930X_L2_CTRL,
			RTL930X_L2_CTRL_LUTCAM_EN | RTL930X_L2_CTRL_L2_STT_MV_REF);

	/* Drop frames from an address no station can have, as a Linux bridge does */
	regmap_update_bits(priv->map, RTL930X_L2_CTRL,
			   RTL93XX_L2_CTRL_BAD_SA_MASK, RTL93XX_L2_CTRL_BAD_SA_DROP);

	/* Portmask for flooding broadcast traffic (CPU included) */
	regmap_write(priv->map, RTL930X_L2_BC_FLD_PMSK, RTL930X_MC_PMASK_ALL_PORTS);

	/* Unknown unicast: front-panel ports only, no CPU soft-trap */
	regmap_write(priv->map, RTL930X_L2_UNKN_UC_FLD_PMSK,
		     RTL930X_MC_PMASK_FRONT_PORTS);

	/* Per-port actions handle bridged static FDB moves; keep global action forwarding. */
	regmap_write_bits(priv->map, RTL930X_L2_GLB_STT_PORT_MV_ACT,
			  GENMASK(2, 0), OTTO_L2_ACTION_FORWARD);

	/* Disable hardware auto-learning on static port moves (matches SDK default). */
	regmap_write(priv->map, RTL930X_L2_GLB_STT_PORT_MV_LRN, 0);
	regmap_write(priv->map, RTL930X_L2_PORT_STATIC_MV_LRN, 0);
	regmap_write(priv->map, RTL930X_L2_TRK_STATIC_MV_LRN, 0);
	regmap_write(priv->map, RTL930X_L2_TRK_STATIC_MV_LRN + 4, 0);

	/* Limit learning to maximum: 32k entries, after that just flood (bits 0-1) */
	regmap_write(priv->map, RTL930X_L2_LRN_CONSTRT_CTRL, (0x7fff << 2) | 0);

	/* TODO: Figure out if this is necessary */
	regmap_set_bits(priv->map, RTL930X_L2_PORT_SABLK_CTRL, GENMASK(priv->r->cpu_port - 1, 0));
	regmap_set_bits(priv->map, RTL930X_L2_PORT_DABLK_CTRL, GENMASK(priv->r->cpu_port - 1, 0));
}

static void otto_l2_930x_enable_learning(struct otto_dsa_priv *priv, int port, bool enable)
{
	/* Limit learning to maximum: 32k entries */
	regmap_write_bits(priv->map, RTL930X_L2_LRN_PORT_CONSTRT_CTRL + port * 4,
			  GENMASK(17, 3), enable ? (0x7ffe << 3) : 0);
}

static void otto_l2_930x_set_uc_lm_act(struct otto_dsa_priv *priv, int port, u32 action)
{
	u32 shift = RTL93XX_L2_UC_LM_ACT_SHIFT(port);

	action &= RTL93XX_L2_UC_LM_ACT_MASK;
	regmap_write_bits(priv->map, RTL930X_L2_PORT_UC_LM_ACT(port),
			  RTL93XX_L2_UC_LM_ACT_MASK << shift, action << shift);
}

static void otto_l2_930x_enable_flood(struct otto_dsa_priv *priv, int port, bool enable)
{
	enum otto_l2_action action = enable ? OTTO_L2_ACTION_FORWARD : OTTO_L2_ACTION_DROP;
	u32 port_mask = BIT(port);
	u32 val;

	val = enable ? port_mask : 0;

	regmap_write_bits(priv->map, RTL930X_L2_LRN_PORT_CONSTRT_CTRL + port * 4,
			  GENMASK(2, 0), action);

	regmap_write_bits(priv->map, RTL930X_L2_UNKN_UC_FLD_PMSK,
			  port_mask, val);
}

static void otto_l2_930x_enable_bcast_flood(struct otto_dsa_priv *priv, int port, bool enable)
{
	u32 port_mask = BIT(port);

	regmap_write_bits(priv->map, RTL930X_L2_BC_FLD_PMSK,
			  port_mask, enable ? port_mask : 0);
}

static u64 otto_l2_930x_hash_seed(u64 mac, u32 vid)
{
	u64 v = vid;

	v <<= 48;
	v |= mac;

	return v;
}

/* Calculate both the block 0 and the block 1 hash by applyingthe same hash
 * algorithm as the one used currently by the ASIC to the seed, and return
 * both hashes in the lower and higher word of the return value since only 12 bit of
 * the hash are significant
 */
static u32 otto_l2_930x_hash_key(struct otto_dsa_priv *priv, u64 seed)
{
	u32 ctrl = 0;
	u32 k0, k1, h1, h2, h;

	regmap_read(priv->map, RTL930X_L2_CTRL, &ctrl);

	k0 = (u32)(((seed >> 55) & 0x1f) ^
		   ((seed >> 44) & 0x7ff) ^
		   ((seed >> 33) & 0x7ff) ^
		   ((seed >> 22) & 0x7ff) ^
		   ((seed >> 11) & 0x7ff) ^
		   (seed & 0x7ff));

	h1 = (seed >> 11) & 0x7ff;
	h1 = ((h1 & 0x1f) << 6) | ((h1 >> 5) & 0x3f);

	h2 = (seed >> 33) & 0x7ff;
	h2 = ((h2 & 0x3f) << 5) | ((h2 >> 6) & 0x3f);

	k1 = (u32)(((seed >> 55) & 0x1f) ^
		   ((seed >> 44) & 0x7ff) ^
		   h2 ^
		   ((seed >> 22) & 0x7ff) ^
		   h1 ^
		   (seed & 0x7ff));

	/* Algorithm choice for block 0 */
	if (ctrl & BIT(0))
		h = k1;
	else
		h = k0;

	/* Algorithm choice for block 1
	 * Since k0 and k1 are < 2048, adding 2048 will offset the hash into the second
	 * half of hash-space
	 * 2048 is in fact the hash-table size 16384 divided by 4 hashes per bucket
	 * divided by 2 to divide the hash space in 2
	 */
	if (ctrl & BIT(1))
		h |= (k1 + 2048) << 16;
	else
		h |= (k0 + 2048) << 16;

	return h;
}

/* Fills an L2 entry structure from the SoC registers */
static void otto_l2_930x_fill_entry(u32 r[], struct otto_l2_entry *e)
{
	memset(e, 0, sizeof(*e));

	pr_debug("In %s valid?\n", __func__);
	e->valid = !!(r[2] & BIT(31));
	if (!e->valid)
		return;

	pr_debug("In %s is valid\n", __func__);
	e->is_ip_mc = false;
	e->is_ipv6_mc = false;

	/* TODO: Is there not a function to copy directly MAC memory? */
	e->mac[0] = (r[0] >> 24);
	e->mac[1] = (r[0] >> 16);
	e->mac[2] = (r[0] >> 8);
	e->mac[3] = r[0];
	e->mac[4] = (r[1] >> 24);
	e->mac[5] = (r[1] >> 16);

	e->next_hop = !!(r[2] & BIT(12));
	e->rvid = r[1] & 0xfff;

	/* Is it a unicast entry? check multicast bit */
	if (!(e->mac[0] & 1)) {
		u32 dest = (r[2] >> 20) & 0x3ff;

		e->type = L2_UNICAST;
		e->is_static = !!(r[2] & BIT(14));
		e->port = dest & 0x3f;
		e->is_trunk = !!(r[2] & BIT(30));
		if (e->is_trunk) {
			e->stack_dev = dest >> 9;
			e->trunk = dest & 0x3f;
		} else {
			e->stack_dev = dest >> 6;
		}

		e->block_da = !!(r[2] & BIT(15));
		e->block_sa = !!(r[2] & BIT(16));
		e->suspended = !!(r[2] & BIT(13));
		e->age = (r[2] >> 17) & 0x7;
		e->valid = true;
		/* the UC_VID field in hardware is used for the VID or for the route id */
		if (e->next_hop) {
			e->nh_route_id = r[2] & 0x7ff;
			e->vid = 0;
		} else {
			e->vid = r[2] & 0xfff;
			e->nh_route_id = 0;
		}
	} else {
		e->valid = true;
		e->type = L2_MULTICAST;
		e->mc_portmask_index = (r[2] >> 16) & 0x3ff;
	}
}

/* Fills the 3 SoC table registers r[] with the information of in the otto_l2_entry */
static void otto_l2_930x_fill_row(u32 r[], struct otto_l2_entry *e)
{
	u32 port;

	if (!e->valid) {
		r[0] = r[1] = r[2] = 0;
		return;
	}

	r[2] = BIT(31);	/* Set valid bit */

	r[0] = ((u32)e->mac[0]) << 24 |
	       ((u32)e->mac[1]) << 16 |
	       ((u32)e->mac[2]) << 8 |
	       ((u32)e->mac[3]);
	r[1] = ((u32)e->mac[4]) << 24 |
	       ((u32)e->mac[5]) << 16 |
	       (e->rvid & 0xfff);

	r[2] |= e->next_hop ? BIT(12) : 0;

	if (e->type == L2_UNICAST) {
		r[2] |= e->is_static ? BIT(14) : 0;
		if (e->is_trunk) {
			r[2] |= BIT(30);
			port = (e->stack_dev & 1) << 9 | (e->trunk & 0x3f);
		} else {
			port = (e->stack_dev & 0xf) << 6;
			port |= e->port & 0x3f;
		}
		r[2] |= port << 20;
		r[2] |= e->block_da ? BIT(15) : 0;
		r[2] |= e->block_sa ? BIT(16) : 0;
		r[2] |= e->suspended ? BIT(13) : 0;
		r[2] |= (e->age & 0x7) << 17;
		/* the UC_VID field in hardware is used for the VID or for the route id */
		if (e->next_hop)
			r[2] |= e->nh_route_id & 0x7ff;
		else
			r[2] |= e->vid & 0xfff;
	} else { /* L2_MULTICAST */
		r[2] |= (e->mc_portmask_index & 0x3ff) << 16;
		r[2] |= e->mc_mac_index & 0x7ff;
	}
}

/* Read an L2 UC or MC entry out of a hash bucket of the L2 forwarding table
 * hash is the id of the bucket and pos is the position of the entry in that bucket
 * The data read from the SoC is filled into otto_l2_entry
 */
static u64 otto_l2_930x_read_entry_using_hash(struct otto_dsa_priv *priv,
					      u32 hash, u32 pos, struct otto_l2_entry *e)
{
	u32 r[3];
	u32 idx;

	pr_debug("%s: hash %08x, pos: %d\n", __func__, hash, pos);

	/* On the RTL93xx, 2 different hash algorithms are used making it a
	 * total of 8 buckets that need to be searched, 4 for each hash-half
	 * Use second hash space when bucket is between 4 and 8
	 */
	if (pos >= 4) {
		pos -= 4;
		hash >>= 16;
	} else {
		hash &= 0xffff;
	}

	idx = (0 << 14) | (hash << 2) | pos; /* Search SRAM, with hash and at pos in bucket */
	pr_debug("%s: NOW hash %08x, pos: %d\n", __func__, hash, pos);

	otto_table_read(priv->l2->uc_tbl, idx, &r);

	otto_l2_930x_fill_entry(r, e);

	pr_debug("%s: valid: %d, nh: %d\n", __func__, e->valid, e->next_hop);
	if (!e->valid)
		return 0;

	return priv->l2->hash_seed(ether_addr_to_u64(e->mac), e->rvid);
}

static void otto_l2_930x_write_entry_using_hash(struct otto_dsa_priv *priv,
						u32 hash, u32 pos, struct otto_l2_entry *e)
{
	u32 r[3];
	u32 idx = (0 << 14) | (hash << 2) | pos; /* Access SRAM, with hash and at pos in bucket */

	pr_debug("%s: hash %d, pos %d\n", __func__, hash, pos);
	pr_debug("%s: index %d -> mac %02x:%02x:%02x:%02x:%02x:%02x\n", __func__, idx,
		 e->mac[0], e->mac[1], e->mac[2], e->mac[3], e->mac[4], e->mac[5]);

	otto_l2_930x_fill_row(r, e);

	otto_table_write(priv->l2->uc_tbl, idx, &r);
}

static u64 otto_l2_930x_read_cam(struct otto_dsa_priv *priv,
				 int idx, struct otto_l2_entry *e)
{
	u32 r[3];

	otto_table_read(priv->l2->cam_tbl, idx, &r);

	otto_l2_930x_fill_entry(r, e);
	if (!e->valid)
		return 0;

	return priv->l2->hash_seed(ether_addr_to_u64(e->mac), e->rvid);
}

static void otto_l2_930x_write_cam(struct otto_dsa_priv *priv,
				   int idx, struct otto_l2_entry *e)
{
	u32 r[3];

	otto_l2_930x_fill_row(r, e);

	/* Access L2 Table 1 */
	otto_table_write(priv->l2->cam_tbl, idx, &r);
}

static int otto_l2_930x_read_mcast_pmask(int idx, u64 *portmask)
{
	u32 buf;
	int ret;

	ret = otto_table_read(RTL9300_TBL_MC_PORTMASK, idx, &buf);
	if (ret)
		return ret;

	buf >>= 3;
	*portmask = buf;

	pr_debug("%s: Index idx %d has portmask %08x\n", __func__, idx, buf);

	return 0;
}

static void otto_l2_930x_write_mcast_pmask(int idx, u64 portmask)
{
	u32 pm = portmask;

	pr_debug("%s: Index idx %d has portmask %08x\n", __func__, idx, pm);
	pm <<= 3;

	otto_table_write(RTL9300_TBL_MC_PORTMASK, idx, &pm);
}

static int otto_l2_930x_fast_age(struct otto_dsa_priv *priv, int port, int vid)
{
	u32 val;
	int err;

	err = regmap_write(priv->map, RTL930X_L2_TBL_FLUSH_CTRL + 4, port << 11);
	if (err)
		return err;

	val = 0;
	val |= BIT(26); /* compare port id */
	val |= BIT(24); /* entry type: dynamic only */
	val |= BIT(30); /* status - trigger flush */
	if (vid >= 0) {
		val |= BIT(28); /* compare VID */
		val |= vid << 12;
	}

	err = regmap_write(priv->map, RTL930X_L2_TBL_FLUSH_CTRL, val);
	if (err)
		return err;

	return regmap_read_poll_timeout(priv->map, RTL930X_L2_TBL_FLUSH_CTRL,
					val, !(val & BIT(30)), 0, 0);
}

static int otto_l2_930x_set_ageing_time(struct otto_dsa_priv *priv, unsigned long msec)
{
	u32 val, aging;
	int t, err;

	err = regmap_read(priv->map, priv->l2->ctrl_1, &val);
	if (err)
		return err;
	t = val;

	t &= 0x1FFFFF;
	t = (t * 7) / 10;
	pr_debug("L2 AGING time: %d sec\n", t);

	t = (msec / 100 + 6) / 7;
	t = t > 0x1FFFFF ? 0x1FFFFF : t;
	err = regmap_write_bits(priv->map, priv->l2->ctrl_1, 0x1FFFFF | t, t);
	if (err)
		return err;
	if (!regmap_read(priv->map, priv->l2->port_aging_out, &aging))
		pr_debug("Dynamic aging for ports: %x\n", aging);

	return 0;
}

static int otto_l2_931x_port_new_salrn(int p)
{
	return RTL931X_L2_PORT_NEW_SALRN(p);
}

static u64 otto_l2_931x_hash_seed(u64 mac, u32 vid)
{
	return (u64)vid << 48 | mac;
}

/* Calculate both the block 0 and the block 1 hash by applyingthe same hash
 * algorithm as the one used currently by the ASIC to the seed, and return
 * both hashes in the lower and higher word of the return value since only 12 bit of
 * the hash are significant.
 */
static u32 otto_l2_931x_hash_key(struct otto_dsa_priv *priv, u64 seed)
{
	u32 ctrl = 0;
	u32 h, h0, h1, h2, h3, h4, k0, k1;

	regmap_read(priv->map, RTL931X_L2_CTRL, &ctrl);

	h0 = seed & 0xfff;
	h1 = (seed >> 12) & 0xfff;
	h2 = (seed >> 24) & 0xfff;
	h3 = (seed >> 36) & 0xfff;
	h4 = (seed >> 48) & 0xfff;
	h4 = ((h4 & 0x7) << 9) | ((h4 >> 3) & 0x1ff);
	k0 = h0 ^ h1 ^ h2 ^ h3 ^ h4;

	h0 = seed & 0xfff;
	h0 = ((h0 & 0x1ff) << 3) | ((h0 >> 9) & 0x7);
	h1 = (seed >> 12) & 0xfff;
	h1 = ((h1 & 0x3f) << 6) | ((h1 >> 6) & 0x3f);
	h2 = (seed >> 24) & 0xfff;
	h3 = (seed >> 36) & 0xfff;
	h3 = ((h3 & 0x3f) << 6) | ((h3 >> 6) & 0x3f);
	h4 = (seed >> 48) & 0xfff;
	k1 = h0 ^ h1 ^ h2 ^ h3 ^ h4;

	/* Algorithm choice for block 0 */
	if (ctrl & BIT(0))
		h = k1;
	else
		h = k0;

	/* Algorithm choice for block 1
	 * Since k0 and k1 are < 4096, adding 4096 will offset the hash into the second
	 * half of hash-space
	 * 4096 is in fact the hash-table size 32768 divided by 4 hashes per bucket
	 * divided by 2 to divide the hash space in 2
	 */
	if (ctrl & BIT(1))
		h |= (k1 + 4096) << 16;
	else
		h |= (k0 + 4096) << 16;

	return h;
}

/* Fills an L2 entry structure from the SoC registers */
static void otto_l2_931x_fill_entry(u32 r[], struct otto_l2_entry *e)
{
	memset(e, 0, sizeof(*e));

	pr_debug("In %s valid?\n", __func__);
	e->valid = !!(r[0] & BIT(31));
	if (!e->valid)
		return;

	pr_debug("%s: entry valid, raw: %08x %08x %08x %08x\n", __func__, r[0], r[1], r[2], r[3]);
	e->is_ip_mc = false;
	e->is_ipv6_mc = false;

	e->mac[0] = r[0] >> 8;
	e->mac[1] = r[0];
	e->mac[2] = r[1] >> 24;
	e->mac[3] = r[1] >> 16;
	e->mac[4] = r[1] >> 8;
	e->mac[5] = r[1];

	e->is_open_flow = !!(r[0] & BIT(30));
	e->is_pe_forward = !!(r[0] & BIT(29));
	e->next_hop = !!(r[2] & BIT(30));
	e->rvid = (r[0] >> 16) & 0xfff;

	/* Is it a unicast entry? check multicast bit */
	if (!(e->mac[0] & 1)) {
		e->type = L2_UNICAST;
		e->is_l2_tunnel = !!(r[2] & BIT(31));
		e->is_static = !!(r[2] & BIT(13));
		e->port = (r[2] >> 19) & 0x3ff;
		/* Check for trunk port */
		if (r[2] & BIT(29)) {
			e->is_trunk = true;
			e->trunk = e->port & 0xff;
		} else {
			e->is_trunk = false;
			e->stack_dev = (e->port >> 6) & 0xf;
			e->port = e->port & 0x3f;
		}

		e->block_da = !!(r[2] & BIT(14));
		e->block_sa = !!(r[2] & BIT(15));
		e->suspended = !!(r[2] & BIT(12));
		e->age = (r[2] >> 16) & 7;

		/* HW doesn't use VID but FID for as key */
		e->vid = (r[0] >> 16) & 0xfff;

		if (e->is_l2_tunnel)
			e->l2_tunnel_id = ((r[2] & 0xff) << 4) | (r[3] >> 28);
		/* TODO: Implement VLAN conversion */
	} else {
		e->type = L2_MULTICAST;
		e->is_local_forward = !!(r[2] & BIT(31));
		e->is_remote_forward = !!(r[2] & BIT(17));
		e->mc_portmask_index = (r[2] >> 18) & 0xfff;
		e->l2_tunnel_list_id = (r[2] >> 4) & 0x1fff;
	}
}

/* Fills the 3 SoC table registers r[] with the information of in the otto_l2_entry */
static void otto_l2_931x_fill_row(u32 r[], struct otto_l2_entry *e)
{
	u32 port;

	if (!e->valid) {
		r[0] = r[1] = r[2] = r[3] = 0;
		return;
	}

	r[3] = 0;

	r[0] = BIT(31); /* Set valid bit */

	r[0] |= ((u32)e->mac[0]) << 8 |
	       ((u32)e->mac[1]);
	r[1] = ((u32)e->mac[2]) << 24 |
	       ((u32)e->mac[3]) << 16 |
		   ((u32)e->mac[4]) << 8 |
		   ((u32)e->mac[5]);

	r[0] |= e->is_open_flow ? BIT(30) : 0;
	r[0] |= e->is_pe_forward ? BIT(29) : 0;
	r[0] |= e->hash_msb ? BIT(28) : 0;
	r[2] = e->next_hop ? BIT(30) : 0;
	r[0] |= (e->rvid & 0xfff) << 16;

	if (e->type == L2_UNICAST) {
		r[2] |= e->is_l2_tunnel ? BIT(31) : 0;
		r[2] |= e->is_static ? BIT(13) : 0;

		if (e->is_trunk) {
			r[2] |= BIT(29);
			port = e->trunk & 0xff;
		} else {
			port = e->port & 0x3f;
			port |= (e->stack_dev & 0xf) << 6;
		}

		r[2] |= (port & 0x3ff) << 19;
		r[2] |= e->block_da ? BIT(14) : 0;
		r[2] |= e->block_sa ? BIT(15) : 0;
		r[2] |= e->suspended ? BIT(12) : 0;
		r[2] |= (e->age & 0x7) << 16;
		if (e->is_l2_tunnel) {
			r[2] |= (e->l2_tunnel_id >> 4) & 0xff;
			r[3] |= (e->l2_tunnel_id & 0xf) << 28;
		}
	} else { /* L2_MULTICAST */
		r[2] |= e->is_local_forward ? BIT(31) : 0;
		r[2] |= (e->mc_portmask_index & 0xfff) << 18;
	}
}

/* Read an L2 UC or MC entry out of a hash bucket of the L2 forwarding table
 * hash is the id of the bucket and pos is the position of the entry in that bucket
 * The data read from the SoC is filled into otto_l2_entry
 */
static u64 otto_l2_931x_read_entry_using_hash(struct otto_dsa_priv *priv,
					      u32 hash, u32 pos, struct otto_l2_entry *e)
{
	u32 r[4];
	u32 idx;

	pr_debug("%s: hash %08x, pos: %d\n", __func__, hash, pos);

	/* On the RTL93xx, 2 different hash algorithms are used making it a total of
	 * 8 buckets that need to be searched, 4 for each hash-half
	 * Use second hash space when bucket is between 4 and 8
	 */
	if (pos >= 4) {
		pos -= 4;
		hash >>= 16;
	} else {
		hash &= 0xffff;
	}

	idx = (0 << 14) | (hash << 2) | pos; /* Search SRAM, with hash and at pos in bucket */
	pr_debug("%s: NOW hash %08x, pos: %d\n", __func__, hash, pos);

	otto_table_read(priv->l2->uc_tbl, idx, &r);

	otto_l2_931x_fill_entry(r, e);

	pr_debug("%s: valid: %d, nh: %d\n", __func__, e->valid, e->next_hop);
	if (!e->valid)
		return 0;

	return priv->l2->hash_seed(ether_addr_to_u64(e->mac), e->rvid);
}

static u64 otto_l2_931x_read_cam(struct otto_dsa_priv *priv,
				 int idx, struct otto_l2_entry *e)
{
	u32 r[4];

	otto_table_read(priv->l2->cam_tbl, idx, &r);
	otto_l2_931x_fill_entry(r, e);
	if (!e->valid)
		return 0;

	return priv->l2->hash_seed(ether_addr_to_u64(e->mac), e->rvid);
}

static void otto_l2_931x_write_cam(struct otto_dsa_priv *priv,
				   int idx, struct otto_l2_entry *e)
{
	u32 r[4];

	otto_l2_931x_fill_row(r, e);

	otto_table_write(priv->l2->cam_tbl, idx, &r);
}

static void otto_l2_931x_write_entry_using_hash(struct otto_dsa_priv *priv,
						u32 hash, u32 pos, struct otto_l2_entry *e)
{
	u32 r[4], ctrl;
	u32 idx = (0 << 14) | (hash << 2) | pos; /* Access SRAM, with hash and at pos in bucket */
	int hash_algo_id;

	pr_debug("%s: hash %d, pos %d\n", __func__, hash, pos);
	pr_debug("%s: index %d -> mac %02x:%02x:%02x:%02x:%02x:%02x\n", __func__, idx,
		 e->mac[0], e->mac[1], e->mac[2], e->mac[3], e->mac[4], e->mac[5]);

	if (regmap_read(priv->map, RTL931X_L2_CTRL, &ctrl))
		return;

	if (idx < 0x4000)
		hash_algo_id = ctrl & BIT(0);
	else
		hash_algo_id = (ctrl & BIT(1)) >> 1;

	if (hash_algo_id == 0)
		e->hash_msb = (e->rvid >> 2) & 0x1;
	else
		e->hash_msb = (e->rvid >> 11) & 0x1;

	otto_l2_931x_fill_row(r, e);
	pr_debug("%s: %d: %08x %08x %08x\n", __func__, idx, r[0], r[1], r[2]);

	otto_table_write(priv->l2->uc_tbl, idx, &r);
}

static void otto_l2_931x_learning_setup(struct otto_dsa_priv *priv)
{
	/* Use per-port and per-trunk static move actions instead of the global one. */
	regmap_set_bits(priv->map, RTL931X_L2_CTRL, RTL931X_L2_CTRL_L2_STT_MV_REF);

	/* Drop frames from an address no station can have, as a Linux bridge does */
	regmap_update_bits(priv->map, RTL931X_L2_CTRL,
			   RTL93XX_L2_CTRL_BAD_SA_MASK, RTL93XX_L2_CTRL_BAD_SA_DROP);

	/* Portmask for flooding broadcast traffic (CPU included) */
	regmap_write(priv->map, RTL931X_L2_BC_FLD_PMSK,
		     upper_32_bits(RTL931X_MC_PMASK_ALL_PORTS));
	regmap_write(priv->map, RTL931X_L2_BC_FLD_PMSK + 4,
		     lower_32_bits(RTL931X_MC_PMASK_ALL_PORTS));

	/* Unknown unicast: front-panel ports only, no CPU soft-trap */
	regmap_write(priv->map, RTL931X_L2_UNKN_UC_FLD_PMSK,
		     upper_32_bits(RTL931X_MC_PMASK_FRONT_PORTS));
	regmap_write(priv->map, RTL931X_L2_UNKN_UC_FLD_PMSK + 4,
		     lower_32_bits(RTL931X_MC_PMASK_FRONT_PORTS));

	/* Per-port actions handle bridged static FDB moves; keep global action forwarding. */
	regmap_write_bits(priv->map, RTL931X_L2_GLB_STT_PORT_MV_ACT,
			  GENMASK(2, 0), OTTO_L2_ACTION_FORWARD);

	/* Disable hardware auto-learning on static port moves (matches SDK default). */
	regmap_write(priv->map, RTL931X_L2_GLB_STT_PORT_MV_LRN, 0);
	regmap_write(priv->map, RTL931X_L2_PORT_STATIC_MV_LRN, 0);
	regmap_write(priv->map, RTL931X_L2_PORT_STATIC_MV_LRN + 4, 0);
	for (int i = 0; i < 4; i++)
		regmap_write(priv->map, RTL931X_L2_TRK_STATIC_MV_LRN + i * 4, 0);

	/* Limit learning to maximum: 64k entries, after that just flood (bits 0-2) */
	regmap_write(priv->map, RTL931X_L2_LRN_CONSTRT_CTRL, (0xffff << 3) | OTTO_L2_ACTION_FORWARD);
}

static void otto_l2_931x_enable_learning(struct otto_dsa_priv *priv, int port, bool enable)
{
	/* Limit learning to maximum: 64k entries */
	regmap_write_bits(priv->map, RTL931X_L2_LRN_PORT_CONSTRT_CTRL + port * 4,
			  GENMASK(18, 3), enable ? (0xfffe << 3) : 0);
}

static void otto_l2_931x_set_uc_lm_act(struct otto_dsa_priv *priv, int port, u32 action)
{
	u32 shift = RTL93XX_L2_UC_LM_ACT_SHIFT(port);

	action &= RTL93XX_L2_UC_LM_ACT_MASK;
	regmap_write_bits(priv->map, RTL931X_L2_PORT_UC_LM_ACT(port),
			  RTL93XX_L2_UC_LM_ACT_MASK << shift, action << shift);
}

static void otto_l2_931x_enable_flood(struct otto_dsa_priv *priv, int port, bool enable)
{
	enum otto_l2_action action = enable ? OTTO_L2_ACTION_FORWARD : OTTO_L2_ACTION_DROP;
	/* RTL931X_L2_UNKN_UC_FLD_PMSK is big-endian */
	u32 port_offset = ((63 - port) / 32) * 4;
	u32 port_mask = BIT(port % 32);
	u32 val;

	val = enable ? port_mask : 0;

	regmap_write_bits(priv->map, RTL931X_L2_LRN_PORT_CONSTRT_CTRL + port * 4,
			  GENMASK(2, 0), action);

	regmap_write_bits(priv->map, RTL931X_L2_UNKN_UC_FLD_PMSK + port_offset,
			  port_mask, val);
}

static void otto_l2_931x_enable_bcast_flood(struct otto_dsa_priv *priv, int port, bool enable)
{
	/* RTL931X_L2_BC_FLD_PMSK is big-endian */
	u32 port_offset = ((63 - port) / 32) * 4;
	u32 port_mask = BIT(port % 32);

	regmap_write_bits(priv->map, RTL931X_L2_BC_FLD_PMSK + port_offset,
			  port_mask, enable ? port_mask : 0);
}

static int otto_l2_931x_read_mcast_pmask(int idx, u64 *portmask)
{
	u32 buf[2];
	int ret;

	ret = otto_table_read(RTL9310_TBL_MC_PMSK, idx, &buf);
	if (ret)
		return ret;

	*portmask = buf[0];
	*portmask <<= 32;
	*portmask |= buf[1];
	*portmask >>= 7;

	pr_debug("%s: Index idx %d has portmask %016llx\n", __func__, idx, *portmask);

	return 0;
}

static void otto_l2_931x_write_mcast_pmask(int idx, u64 portmask)
{
	u64 pm = portmask;
	u32 buf[2];

	pr_debug("%s: Index idx %d has portmask %016llx\n", __func__, idx, pm);
	pm <<= 7;
	buf[0] = pm >> 32;
	buf[1] = pm;

	otto_table_write(RTL9310_TBL_MC_PMSK, idx, &buf);
}

static int otto_l2_931x_set_ageing_time(struct otto_dsa_priv *priv, unsigned long msec)
{
	u32 val, aging;
	int t, err;

	err = regmap_read(priv->map, priv->l2->ctrl_1, &val);
	if (err)
		return err;
	t = val;

	t &= 0x1FFFFF;
	t = (t * 8) / 10;
	pr_debug("L2 AGING time: %d sec\n", t);

	t = (msec / 100 + 7) / 8;
	t = t > 0x1FFFFF ? 0x1FFFFF : t;
	err = regmap_write_bits(priv->map, priv->l2->ctrl_1, 0x1FFFFF | t, t);
	if (err)
		return err;
	if (!regmap_read(priv->map, priv->l2->port_aging_out, &aging))
		pr_debug("Dynamic aging for ports: %x\n", aging);

	return 0;
}

static int otto_l2_931x_fast_age(struct otto_dsa_priv *priv, int port, int vid)
{
	u32 val;
	int err;

	err = regmap_write(priv->map, RTL931X_L2_TBL_FLUSH_CTRL + 4, 0);
	if (err)
		return err;

	val = 0;
	val |= port << 11;
	val |= BIT(24); /* compare port id */
	val |= BIT(22); /* entry type: dynamic only */
	val |= BIT(28); /* status - trigger flush */
	if (vid >= 0) {
		err = regmap_write(priv->map, RTL931X_L2_TBL_FLUSH_CTRL + 4, vid << 20);
		if (err)
			return err;
		val |= BIT(26); /* compare VID */
	}
	err = regmap_write(priv->map, RTL931X_L2_TBL_FLUSH_CTRL, val);
	if (err)
		return err;

	return regmap_read_poll_timeout(priv->map, RTL931X_L2_TBL_FLUSH_CTRL,
					val, !(val & BIT(28)), 0, 0);
}

const struct otto_l2_cfg otto_l2_838x_cfg = {
	.bucket_size = 4,
	.cam_tbl = RTL8380_TBL_L2_CAM_UC,
	.ctrl_1 = RTL838X_L2_CTRL_1,
	.high_res_age = true,
	.port_action_bits = 2,
	.port_aging_out = RTL838X_L2_PORT_AGING_OUT,
	.port_mv_act = RTL838X_L2_PORT_MV_ACT,
	.port_new_sa_fwd = RTL838X_L2_PORT_NEW_SA_FWD,
	.port_static_mv_act = RTL838X_L2_PORT_STATIC_MV_ACT,
	.self_mac_trap_ctrl = RTL838X_SPCL_TRAP_SWITCH_MAC_CTRL,
	.uc_tbl = RTL8380_TBL_L2_UC,

	.enable_bcast_flood = otto_l2_enable_bcast_flood,
	.enable_flood = otto_l2_enable_flood,
	.enable_learning = otto_l2_838x_enable_learning,
	.enable_mcast_flood = otto_l2_enable_mcast_flood,
	.fast_age = otto_l2_838x_fast_age,
	.hash_key = otto_l2_838x_hash_key,
	.hash_seed = otto_l2_838x_hash_seed,
	.learning_setup = otto_l2_838x_learning_setup,
	.port_new_salrn = otto_l2_838x_port_new_salrn,
	.read_cam = otto_l2_838x_read_cam,
	.read_entry_using_hash = otto_l2_838x_read_entry_using_hash,
	.read_mcast_pmask = otto_l2_838x_read_mcast_pmask,
	.set_ageing_time = otto_l2_838x_set_ageing_time,
	.set_uc_lm_act = otto_l2_838x_set_uc_lm_act,
	.write_cam = otto_l2_838x_write_cam,
	.write_entry_using_hash = otto_l2_838x_write_entry_using_hash,
	.write_mcast_pmask = otto_l2_838x_write_mcast_pmask,
};

const struct otto_l2_cfg otto_l2_839x_cfg = {
	.bucket_size = 4,
	.cam_tbl = RTL8390_TBL_L2_CAM_UC,
	.ctrl_1 = RTL839X_L2_CTRL_1,
	.port_action_bits = 2,
	.port_aging_out = RTL839X_L2_PORT_AGING_OUT,
	.port_mv_act = RTL839X_L2_PORT_MV_ACT,
	.port_new_sa_fwd = RTL839X_L2_PORT_NEW_SA_FWD,
	.port_static_mv_act = RTL839X_L2_PORT_STATIC_MV_ACT,
	.self_mac_trap_ctrl = RTL839X_SPCL_TRAP_SWITCH_MAC_CTRL,
	.uc_tbl = RTL8390_TBL_L2_UC,

	.enable_bcast_flood = otto_l2_enable_bcast_flood,
	.enable_flood = otto_l2_enable_flood,
	.enable_learning = otto_l2_839x_enable_learning,
	.enable_mcast_flood = otto_l2_enable_mcast_flood,
	.fast_age = otto_l2_839x_fast_age,
	.hash_key = otto_l2_839x_hash_key,
	.hash_seed = otto_l2_839x_hash_seed,
	.learning_setup = otto_l2_839x_learning_setup,
	.port_new_salrn = otto_l2_839x_port_new_salrn,
	.read_cam = otto_l2_839x_read_cam,
	.read_entry_using_hash = otto_l2_839x_read_entry_using_hash,
	.read_mcast_pmask = otto_l2_839x_read_mcast_pmask,
	.set_ageing_time = otto_l2_839x_set_ageing_time,
	.set_uc_lm_act = otto_l2_839x_set_uc_lm_act,
	.write_cam = otto_l2_839x_write_cam,
	.write_entry_using_hash = otto_l2_839x_write_entry_using_hash,
	.write_mcast_pmask = otto_l2_839x_write_mcast_pmask,
};

const struct otto_l2_cfg otto_l2_930x_cfg = {
	.bucket_size = 8,
	.cam_nexthop = true,
	.cam_tbl = RTL9300_TBL_L2_CAM_UC,
	.ctrl_1 = RTL930X_L2_AGE_CTRL,
	.port_action_bits = 3,
	.port_aging_out = RTL930X_L2_PORT_AGE_CTRL,
	.port_mv_act = RTL930X_L2_PORT_MV_ACT,
	.port_new_sa_fwd = RTL930X_L2_PORT_NEW_SA_FWD,
	.port_static_mv_act = RTL930X_L2_PORT_STATIC_MV_ACT,
	.trk_static_mv_act = RTL930X_L2_TRK_STATIC_MV_ACT,
	.uc_tbl = RTL9300_TBL_L2_UC,

	.enable_bcast_flood = otto_l2_930x_enable_bcast_flood,
	.enable_flood = otto_l2_930x_enable_flood,
	.enable_learning = otto_l2_930x_enable_learning,
	.enable_mcast_flood = otto_vlan_930x_enable_mcast_flood,
	.fast_age = otto_l2_930x_fast_age,
	.hash_key = otto_l2_930x_hash_key,
	.hash_seed = otto_l2_930x_hash_seed,
	.learning_setup = otto_l2_930x_learning_setup,
	.port_new_salrn = otto_l2_930x_port_new_salrn,
	.read_cam = otto_l2_930x_read_cam,
	.read_entry_using_hash = otto_l2_930x_read_entry_using_hash,
	.read_mcast_pmask = otto_l2_930x_read_mcast_pmask,
	.set_ageing_time = otto_l2_930x_set_ageing_time,
	.set_uc_lm_act = otto_l2_930x_set_uc_lm_act,
	.write_cam = otto_l2_930x_write_cam,
	.write_entry_using_hash = otto_l2_930x_write_entry_using_hash,
	.write_mcast_pmask = otto_l2_930x_write_mcast_pmask,
};

const struct otto_l2_cfg otto_l2_931x_cfg = {
	.bucket_size = 8,
	.cam_tbl = RTL9310_TBL_L2_CAM_UC,
	.ctrl_1 = RTL931X_L2_AGE_CTRL,
	.port_action_bits = 3,
	.port_aging_out = RTL931X_L2_PORT_AGE_CTRL,
	.port_mv_act = RTL931X_L2_PORT_MV_ACT,
	.port_new_sa_fwd = RTL931X_L2_PORT_NEW_SA_FWD,
	.port_static_mv_act = RTL931X_L2_PORT_STATIC_MV_ACT,
	.trk_static_mv_act = RTL931X_L2_TRK_STATIC_MV_ACT,
	.uc_tbl = RTL9310_TBL_L2_UC,

	.enable_bcast_flood = otto_l2_931x_enable_bcast_flood,
	.enable_flood = otto_l2_931x_enable_flood,
	.enable_learning = otto_l2_931x_enable_learning,
	.enable_mcast_flood = otto_vlan_931x_enable_mcast_flood,
	.fast_age = otto_l2_931x_fast_age,
	.hash_key = otto_l2_931x_hash_key,
	.hash_seed = otto_l2_931x_hash_seed,
	.learning_setup = otto_l2_931x_learning_setup,
	.port_new_salrn = otto_l2_931x_port_new_salrn,
	.read_cam = otto_l2_931x_read_cam,
	.read_entry_using_hash = otto_l2_931x_read_entry_using_hash,
	.read_mcast_pmask = otto_l2_931x_read_mcast_pmask,
	.set_ageing_time = otto_l2_931x_set_ageing_time,
	.set_uc_lm_act = otto_l2_931x_set_uc_lm_act,
	.write_cam = otto_l2_931x_write_cam,
	.write_entry_using_hash = otto_l2_931x_write_entry_using_hash,
	.write_mcast_pmask = otto_l2_931x_write_mcast_pmask,
};
