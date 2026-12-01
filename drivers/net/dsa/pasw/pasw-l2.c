// SPDX-License-Identifier: GPL-2.0-only

#include <linux/etherdevice.h>
#include <linux/if_bridge.h>
#include <linux/seq_file.h>
#include <linux/dsa/tag_pasw.h>

#include "pasw.h"
#include "pasw-abi.h"
#include "pasw-clk.h"
#include "pasw-l2.h"

void pasw_l2_iter_init(struct pasw *sw, struct pasw_l2_iter *iter,
		       const struct pasw_l2_match *match)
{
	*iter = (struct pasw_l2_iter) {
		.next_idx = 0,

		.hash = {
			.aging      = { .table = pasw_table(sw, l2_aging)      },
			.aging_stat = { .table = pasw_table(sw, l2_aging_stat) },
			.addr       = { .table = pasw_table(sw, l2_da_hash)    },
		},
		.coll = {
			.aging      = { .table = pasw_table(sw, l2_coll_aging)      },
			.aging_stat = { .table = pasw_table(sw, l2_coll_aging_stat) },
			.addr       = { .table = pasw_table(sw, l2_coll)            },
		},

		.entry = &iter->hash,

		.dst   = { .table = pasw_table(sw, l2_dst) },

		.match = match,
	};
}

static bool pasw_l2_iter_next_idx(struct pasw *sw, struct pasw_l2_iter *iter)
{
	u32 idx = iter->next_idx++;

	iter->dst.idx = idx;

	if (idx < pasw_table(sw, l2_da_hash)->len) {
		iter->hash.aging.idx = iter->hash.aging_stat.idx = iter->hash.addr.idx = idx;
		iter->entry = &iter->hash;
		return true;
	}

	idx -= pasw_table(sw, l2_da_hash)->len;
	if (idx < pasw_table(sw, l2_coll)->len) {
		iter->coll.aging.idx = iter->coll.aging_stat.idx = iter->coll.addr.idx = idx;
		iter->entry = &iter->coll;
		return true;
	}

	return false;
}

int pasw_l2_iter_next(struct pasw *sw, struct pasw_l2_iter *iter)
{
	int err, status;
	u32 hash, way;

	while (pasw_l2_iter_next_idx(sw, iter)) {
		if (iter->entry == &iter->hash) {
			pasw_table_hashway(pasw_table(sw, l2_da_hash),
					   iter->dst.idx, &hash, &way);

			if (iter->match->hash.match && hash != iter->match->hash.val)
				continue;
			if (iter->match->way.match && way != iter->match->way.val)
				continue;
		}

		err = pasw_row_load(&iter->entry->aging, sw);
		if (err)
			return err;

		status = pasw_row_geti(&iter->entry->aging, &pasw_t(sw, l2_aging)->status);
		if (!(BIT(status) & iter->match->status))
			continue;

		err = pasw_row_load(&iter->dst, sw);
		if (err)
			return err;

		/* TODO: Lookup portmask in multicast table when !uc */
		if (iter->match->port.match &&
		    (!pasw_row_geti(&iter->dst, &pasw_t(sw, l2_dst)->uc) ||
		     (pasw_row_geti(&iter->dst, &pasw_t(sw, l2_dst)->dst)
		      != iter->match->port.val)))
			continue;

		err = pasw_row_load(&iter->entry->addr, sw);
		err = err ? : pasw_row_load(&iter->entry->aging_stat, sw);
		if (err)
			return err;

		return 1;
	}

	return 0;
}

static int pasw_l2_iter_store_invalidate(struct pasw *sw, struct pasw_l2_iter *iter)
{
	int err;

	err = pasw_row_set(&iter->entry->aging, &pasw_t(sw, l2_aging)->status, PASW_L2_INVALID);
	err = err ? : pasw_row_set(&iter->entry->aging_stat, &pasw_t(sw, l2_aging_stat)->valid, 0);

	err = err ? : pasw_row_store(&iter->entry->aging, sw);
	err = err ? : pasw_row_store(&iter->entry->aging_stat, sw);
	return err;
}

static int pasw_l2_iter_store(struct pasw *sw, struct pasw_l2_iter *iter)
{
	int err;

	err = pasw_row_store(&iter->dst, sw);
	err = err ? : pasw_row_store(&iter->entry->addr, sw);
	err = err ? : pasw_row_store(&iter->entry->aging, sw);
	err = err ? : pasw_row_store(&iter->entry->aging_stat, sw);
	return err;
}

static int pasw_l2_set_hw_learn_age(struct pasw *sw, bool enable)
{
	int err;

	err = pasw_var_set(sw, &sw->abi->var.l2_aging, enable ? 1 : 0);
	err = err ? : pasw_var_set(sw, &sw->abi->var.l2_learning, enable ? 1 : 0);
	err = err ? : pasw_var_set(sw, &sw->abi->var.l2_da_hit, enable ? 1 : 0);
	return err;
}

static int pasw_l2_flush(struct pasw *sw, const struct pasw_l2_match *match)
{
	struct pasw_l2_iter iter;
	int err;

	err = pasw_l2_set_hw_learn_age(sw, false);
	if (err)
		return err;

	pasw_l2_iter_init(sw, &iter, match);
	while ((err = pasw_l2_iter_next(sw, &iter)) == 1) {
		err = pasw_l2_iter_store_invalidate(sw, &iter);
		if (err)
			break;
	}

	if (err)
		goto err_reenable;

	return pasw_l2_set_hw_learn_age(sw, true);

err_reenable:
	pasw_l2_set_hw_learn_age(sw, true);
	return err;
}

int pasw_l2_flush_port(struct pasw *sw, int port, bool inc_static)
{
	struct pasw_l2_match match = {
		.status = PASW_L2_VALID_BITS | (inc_static ? PASW_L2_STATIC_BIT : 0),
		.port = {
			.match = true,
			.val = port,
		}
	};

	return pasw_l2_flush(sw, &match);
}

static int pasw_l2_flush_all(struct pasw *sw)
{
	struct pasw_l2_match match = {
		.status = PASW_L2_VALID_BITS | PASW_L2_STATIC_BIT,
	};

	return pasw_l2_flush(sw, &match);
}

static u32 pasw_l2_hash(struct pasw *sw, u16 gid, u64 addr)
{
	DECLARE_BITMAP(key, 64);

	bitmap_from_u64(key, addr | ((u64)gid << 48));
	return pasw_table_hash(pasw_table(sw, l2_da_hash), key, 49);
}

static int __pasw_l2_fdb_del(struct pasw *sw, struct pasw_l2_match *match,
			     u16 gid, u64 addr)
{
	struct pasw_l2_iter iter;
	int cgid, err;
	u64 caddr;

	match->hash.match = true;
	match->hash.val = pasw_l2_hash(sw, gid, addr);

	pasw_l2_iter_init(sw, &iter, match);
	while ((err = pasw_l2_iter_next(sw, &iter)) == 1) {
		cgid = pasw_row_geti(&iter.entry->addr, &pasw_t(sw, l2_da_hash)->gid);
		if (cgid != gid)
			continue;

		pasw_row_get(&iter.entry->addr,
			     &pasw_t(sw, l2_da_hash)->mac_addr, &caddr);
		if (caddr != addr)
			continue;

		return pasw_l2_iter_store_invalidate(sw, &iter);
	}

	return err ? : -ENOENT;
}

static int __pasw_l2_fdb_del_learned(struct pasw *sw, u16 gid, u64 addr)
{
	struct pasw_l2_match match = {
		.status = PASW_L2_VALID_BITS,
	};
	int err;

	err = __pasw_l2_fdb_del(sw, &match, gid, addr);
	if (err == -ENOENT)
		err = 0;

	return err;
}

static int __pasw_l2_fdb_add_static(struct pasw *sw, int port, u16 gid, const u8 *addr)
{
	u64 addr64 = ether_addr_to_u64(addr);
	struct pasw_l2_match match = {
		.status = PASW_L2_INVALID_BIT,
		.hash = {
			.match = true,
			.val = pasw_l2_hash(sw, gid, addr64),
		},
	};
	struct pasw_l2_iter iter;
	int err;

	err = pasw_l2_set_hw_learn_age(sw, false);
	err = err ? : __pasw_l2_fdb_del_learned(sw, gid, addr64);
	if (err)
		return err;

	pasw_l2_iter_init(sw, &iter, &match);
	while ((err = pasw_l2_iter_next(sw, &iter)) == 1) {
		err = pasw_row_set(&iter.entry->addr, &pasw_t(sw, l2_da_hash)->gid, gid);
		err = err ? : pasw_row_set(&iter.entry->addr,
					   &pasw_t(sw, l2_da_hash)->mac_addr, addr64);

		err = err ? : pasw_row_set(&iter.dst, &pasw_t(sw, l2_dst)->uc, 1);
		err = err ? : pasw_row_set(&iter.dst, &pasw_t(sw, l2_dst)->dst, port);

		err = err ? : pasw_row_set(&iter.entry->aging,
					   &pasw_t(sw, l2_aging)->status,
					   PASW_L2_STATIC);
		err = err ? : pasw_row_set(&iter.entry->aging_stat,
					   &pasw_t(sw, l2_aging_stat)->valid, 1);
		err = err ? : pasw_l2_iter_store(sw, &iter);
		err = err ? : pasw_l2_set_hw_learn_age(sw, true);
		goto out_enable;
	}

	err = -ENOSPC;

out_enable:
	if (err)
		pasw_l2_set_hw_learn_age(sw, true);
	else
		err = pasw_l2_set_hw_learn_age(sw, true);

	return err;
}

/* The reserved groups always go to the CPU only, see
 * pasw_l2_trap_reserved_mc().
 */
int pasw_l2_fdb_add_static(struct pasw *sw, int port, u16 gid, const u8 *addr)
{
	if (pasw_is_reserved_mc(addr))
		return port == sw->abi->attr.cpu_port ? 0 : -EBUSY;

	return __pasw_l2_fdb_add_static(sw, port, gid, addr);
}

int pasw_l2_fdb_del_static(struct pasw *sw, int port, u16 gid, const u8 *addr)
{
	struct pasw_l2_match match = {
		.status = PASW_L2_STATIC_BIT,
		.port = {
			.match = true,
			.val = port,
		},
	};
	int err;

	if (pasw_is_reserved_mc(addr))
		return 0;

	err = pasw_l2_set_hw_learn_age(sw, false);
	if (err)
		return err;

	err = __pasw_l2_fdb_del(sw, &match, gid, ether_addr_to_u64(addr));
	if (err)
		pasw_l2_set_hw_learn_age(sw, true);
	else
		err = pasw_l2_set_hw_learn_age(sw, true);

	return err;
}

int pasw_l2_set_aging_time(struct pasw *sw, unsigned int msecs)
{
#define PASW_L2_AGE_CNT 20
	struct pasw_row age_time = { .table = pasw_table(sw, l2_age_time) };
	struct pasw_tick *tick = pasw_tick_get(sw, 0);
	unsigned long ticks;
	int err;

	err = pasw_row_load(&age_time, sw);
	err = err ? : pasw_row_set(&age_time, &pasw_t(sw, l2_age_time)->age_cnt,
				   PASW_L2_AGE_CNT);
	if (err)
		return err;

	/* HW ages out entries in age_cnt*tick_cnt ticks */
	msecs /= PASW_L2_AGE_CNT;

	ticks = pasw_tick_ticks(tick, msecs * NSEC_PER_MSEC);
	if (!ticks || !pasw_field_fits(&pasw_t(sw, l2_age_time)->tick_cnt, ticks))
		return -ERANGE;

	err = pasw_row_set(&age_time, &pasw_t(sw, l2_age_time)->tick_cnt, ticks);
	return err ? :pasw_row_store(&age_time, sw);
}

static void pasw_l2_show_replica(struct seq_file *s, struct pasw *sw,
				 const struct pasw_row *row, const char *name)
{
	int diff = pasw_row_cmp_replica(row, sw);

	if (diff)
		seq_printf(s, " %s%s", diff < 0 ? "?" : "!", name);
}

/* Lists every entry in use. Learned entries show their age status.
 * Replicas that differ from their primary are marked with a "!", ones
 * that could not be read with a "?".
 */
int pasw_l2_show(struct seq_file *s, struct pasw *sw)
{
	struct pasw_l2_match match = {
		.status = PASW_L2_VALID_BITS | PASW_L2_RESERVED_BIT | PASW_L2_STATIC_BIT,
	};
	const struct pasw_t_l2_da_hash *ta = pasw_t(sw, l2_da_hash);
	const struct pasw_t_l2_dst *td = pasw_t(sw, l2_dst);
	int err, status, gid;
	struct pasw_l2_iter iter;
	u32 hash, way, dst;
	char loc[16], st[8];
	u8 addr[ETH_ALEN];
	u64 addr64;

	seq_puts(s, "IDX    LOCATION  STATUS  GID  ADDRESS            DESTINATION  REPLICAS\n");

	pasw_l2_iter_init(sw, &iter, &match);
	while ((err = pasw_l2_iter_next(sw, &iter)) == 1) {
		status = pasw_row_geti(&iter.entry->aging, &pasw_t(sw, l2_aging)->status);
		gid = pasw_row_geti(&iter.entry->addr, &ta->gid);
		pasw_row_get(&iter.entry->addr, &ta->mac_addr, &addr64);
		u64_to_ether_addr(addr64, addr);

		if (iter.entry == &iter.hash) {
			pasw_table_hashway(pasw_table(sw, l2_da_hash), iter.dst.idx, &hash, &way);
			snprintf(loc, sizeof(loc), "%02x:%u", hash, way);
		} else {
			snprintf(loc, sizeof(loc), "coll %u", iter.entry->addr.idx);
		}

		if (status == PASW_L2_STATIC)
			strscpy(st, "static");
		else if (status == PASW_L2_RESERVED)
			strscpy(st, "rsvd");
		else
			snprintf(st, sizeof(st), "%d", status);

		seq_printf(s, "0x%03x  %-8s  %-6s  %3d  %pM  ", iter.dst.idx, loc, st, gid, addr);

		dst = pasw_row_geti(&iter.dst, &td->dst);
		if (pasw_row_geti(&iter.dst, &td->pkt_drop))
			seq_printf(s, "%-11s", "drop");
		else if (pasw_row_geti(&iter.dst, &td->uc))
			seq_printf(s, "port%-7u", dst);
		else
			seq_printf(s, "mc%-9u", dst);

		/* Only the tables of the hash entries have replicas */
		pasw_l2_show_replica(s, sw, &iter.entry->addr, "sa");
		pasw_l2_show_replica(s, sw, &iter.entry->aging_stat, "aging-stat");
		pasw_l2_show_replica(s, sw, &iter.dst, "dst");

		seq_putc(s, '\n');
	}

	return err;
}

/* Bridges decide which of the IEEE reserved groups to forward. On
 * standalone ports, every frame goes to the CPU anyway.
 */
static int pasw_l2_trap_reserved_mc(struct pasw *sw)
{
	u8 addr[ETH_ALEN];
	int err, i;

	ether_addr_copy(addr, eth_reserved_addr_base);
	for (i = 0; i < PASW_NR_RESERVED_MC; i++, addr[5]++) {
		err = __pasw_l2_fdb_add_static(sw, sw->abi->attr.cpu_port, 0, addr);
		if (err)
			return err;
	}

	return 0;
}

int pasw_l2_setup(struct pasw *sw)
{
	unsigned int aging_time = jiffies_to_msecs(BR_DEFAULT_AGEING_TIME);
	int err;

	err = pasw_l2_flush_all(sw);
	err = err ? : pasw_l2_set_aging_time(sw, aging_time);
	err = err ? : pasw_l2_trap_reserved_mc(sw);
	return err;
}
