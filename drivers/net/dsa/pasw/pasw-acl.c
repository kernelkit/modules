// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bitmap.h>
#include <linux/bitops.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/netlink.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/sort.h>

#include "pasw.h"
#include "pasw-abi.h"
#include "pasw-acl.h"

struct pasw_acl_node {
	struct list_head list;
	struct pasw_acl_rule rule;
};

#define PASW_ACL_KEY_MAX 256

struct pasw_acl_entry {
	bool valid;
	DECLARE_BITMAP(key, PASW_ACL_KEY_MAX);
	DECLARE_BITMAP(mask, PASW_ACL_KEY_MAX);
	struct pasw_acl_action act;

	/* Only for debugfs */
	enum pasw_acl_owner owner;
	unsigned long cookie;
};

/* All ports share one key layout. Entries from different layouts could
 * otherwise match each other's packets, as the valid bits only count
 * the selected fields.
 */
struct pasw_acl_state {
	u16 layout;
	struct pasw_acl_entry *tcam, *small, *large;
};

struct pasw_acls {
	struct mutex lock;
	struct list_head rules;	/* in order of precedence */
	unsigned int nr_rules;

	u8 order[__MAX_PASW_ACL_FIELDS];	/* supported fields, by select bit */
	u8 nr_fields;
	u16 avail;

	struct pasw_acl_state cur, next;
};

struct pasw_acl_cand {
	struct pasw_acl_entry e;
	bool tcam;
};

typedef int (*pasw_acl_store_fn)(struct pasw *sw, u32 idx, const struct pasw_acl_entry *old,
				 const struct pasw_acl_entry *e);

static u8 pasw_acl_width(struct pasw *sw, u8 fid)
{
	return sw->abi->attr.acl_fields[fid].width;
}

static u16 pasw_acl_rule_fields(const struct pasw_acl_rule *r)
{
	u16 fields = 0;
	u8 fid;

	for (fid = 0; fid < __MAX_PASW_ACL_FIELDS; fid++) {
		if (r->mask[fid])
			fields |= BIT(fid);
	}

	return fields;
}

static u32 pasw_acl_select(struct pasw *sw, u16 layout)
{
	unsigned long fields = layout;
	u32 sel = 0;
	u8 fid;

	for_each_set_bit(fid, &fields, __MAX_PASW_ACL_FIELDS)
		sel |= BIT(sw->abi->attr.acl_fields[fid].sel);

	return sel;
}

/* One valid bit per possible field, then the fields in the layout */
static unsigned int pasw_acl_layout_bits(struct pasw *sw, u16 layout)
{
	unsigned int bits = sw->abi->attr.acl_max_fields;
	unsigned long fields = layout;
	u8 fid;

	for_each_set_bit(fid, &fields, __MAX_PASW_ACL_FIELDS)
		bits += pasw_acl_width(sw, fid);

	return bits;
}

static int pasw_acl_layout_check(struct pasw *sw, u16 layout,
				 struct netlink_ext_ack *extack)
{

	if (layout & ~sw->acls->avail) {
		NL_SET_ERR_MSG_MOD(extack, "The ACL does not support matching on this field");
		return -EOPNOTSUPP;
	}

	if (hweight16(layout) > sw->abi->attr.acl_max_fields) {
		NL_SET_ERR_MSG_FMT_MOD(extack, "The ACL can match on at most %u key fields",
				       sw->abi->attr.acl_max_fields);
		return -EOPNOTSUPP;
	}

	if (pasw_acl_layout_bits(sw, layout) > sw->abi->attr.acl_key_bits) {
		NL_SET_ERR_MSG_FMT_MOD(extack, "The ACL key fields do not fit in %u bits",
				       sw->abi->attr.acl_key_bits);
		return -EOPNOTSUPP;
	}

	return 0;
}

static void pasw_acl_bits_write(unsigned long *map, u64 val, unsigned int start,
				unsigned int nbits)
{
	bitmap_write(map, lower_32_bits(val), start, min(nbits, 32U));
	if (nbits > 32)
		bitmap_write(map, upper_32_bits(val), start + 32, nbits - 32);
}

/* The key starts with one valid bit per possible field, followed by
 * the selected fields in select bit order. A rule matches the valid
 * bit of each field it matches on. Returns true when the rule matches
 * every bit of the key.
 */
static bool pasw_acl_encode(struct pasw *sw, u16 layout, const struct pasw_acl_rule *r,
			    unsigned long *key, unsigned long *mask)
{
	unsigned int off = sw->abi->attr.acl_max_fields, vbit = 0;
	struct pasw_acls *acls = sw->acls;
	bool exact = true;
	u8 fid, i, width;
	u64 m, full;

	bitmap_zero(key, PASW_ACL_KEY_MAX);
	bitmap_zero(mask, PASW_ACL_KEY_MAX);
	for (i = 0; i < acls->nr_fields; i++) {
		fid = acls->order[i];
		if (!(layout & BIT(fid)))
			continue;

		width = pasw_acl_width(sw, fid);
		full = GENMASK_ULL(width - 1, 0);
		m = r->mask[fid] & full;
		exact &= m == full;

		if (m) {
			__set_bit(vbit, key);
			__set_bit(vbit, mask);
			pasw_acl_bits_write(key, r->val[fid] & m, off, width);
			pasw_acl_bits_write(mask, m, off, width);
		}

		off += width;
		vbit++;
	}

	return exact;
}

static bool pasw_acl_entry_eq(const struct pasw_acl_entry *a, const struct pasw_acl_entry *b)
{
	return a->valid == b->valid &&
		bitmap_equal(a->key, b->key, PASW_ACL_KEY_MAX) &&
		bitmap_equal(a->mask, b->mask, PASW_ACL_KEY_MAX) &&
		!memcmp(&a->act, &b->act, sizeof(a->act));
}

static void pasw_acl_state_clear(struct pasw *sw, struct pasw_acl_state *st)
{
	st->layout = 0;
	memset(st->tcam, 0, pasw_table(sw, acl_tcam)->len * sizeof(*st->tcam));
	memset(st->small, 0, pasw_table(sw, acl_small)->len * sizeof(*st->small));
	memset(st->large, 0, pasw_table(sw, acl_large)->len * sizeof(*st->large));
}

static struct pasw_acl_entry *pasw_acl_hash_slot(const struct pasw_table *t,
						  struct pasw_acl_entry *tab, unsigned int key_bits,
						  const unsigned long *key, bool *taken)
{
	u32 per = t->len / t->ways, hash, way;
	struct pasw_acl_entry *free = NULL, *e;

	hash = pasw_table_hash(t, key, key_bits);
	for (way = 0; way < t->ways; way++) {
		e = &tab[way * per + hash];
		if (e->valid && bitmap_equal(e->key, key, PASW_ACL_KEY_MAX))
			*taken = true;
		else if (!e->valid && !free)
			free = e;
	}

	return free;
}

static bool pasw_acl_overlaps(const struct pasw_acl_entry *wild, const struct pasw_acl_entry *exact)
{
	DECLARE_BITMAP(masked, PASW_ACL_KEY_MAX);

	bitmap_and(masked, exact->key, wild->mask, PASW_ACL_KEY_MAX);
	return bitmap_equal(masked, wild->key, PASW_ACL_KEY_MAX);
}

static int pasw_acl_plan(struct pasw *sw, struct pasw_acl_state *st,
			 struct netlink_ext_ack *extack)
{
	struct pasw_acls *acls = sw->acls;
	struct pasw_acl_cand *cands, *c;
	struct pasw_acl_entry *slot;
	struct pasw_acl_node *n;
	unsigned int ntcam = 0;
	int nr = 0, i, j, err;
	bool taken;

	pasw_acl_state_clear(sw, st);

	list_for_each_entry(n, &acls->rules, list)
		st->layout |= pasw_acl_rule_fields(&n->rule);

	err = pasw_acl_layout_check(sw, st->layout, extack);
	if (err)
		return err;

	cands = kcalloc(acls->nr_rules, sizeof(*cands), GFP_KERNEL);
	if (!cands)
		return -ENOMEM;

	list_for_each_entry(n, &acls->rules, list) {
		c = &cands[nr++];
		c->tcam = !pasw_acl_encode(sw, st->layout, &n->rule, c->e.key, c->e.mask);
		c->e.valid = true;
		c->e.act = n->rule.act;
		c->e.owner = n->rule.owner;
		c->e.cookie = n->rule.cookie;
	}

	/* The TCAM wins over the hash tables, so an exact entry must go
	 * to the TCAM if a wildcard entry with lower precedence would
	 * also match it.
	 */
	for (i = nr - 1; i >= 0; i--) {
		if (cands[i].tcam)
			continue;

		for (j = i + 1; j < nr; j++) {
			if (cands[j].tcam && pasw_acl_overlaps(&cands[j].e, &cands[i].e)) {
				cands[i].tcam = true;
				break;
			}
		}
	}

	for (i = 0, c = cands; i < nr; i++, c++) {
		if (c->tcam)
			continue;

		taken = false;
		slot = pasw_acl_hash_slot(pasw_table(sw, acl_small), st->small,
					  sw->abi->attr.acl_key_bits, c->e.key, &taken);
		slot = pasw_acl_hash_slot(pasw_table(sw, acl_large), st->large,
					  sw->abi->attr.acl_key_bits, c->e.key, &taken) ? : slot;

		/* An earlier rule with the same key shadows this one */
		if (taken)
			continue;

		if (slot)
			*slot = c->e;
		else
			c->tcam = true;
	}

	for (i = 0, c = cands; i < nr; i++, c++) {
		if (!c->tcam)
			continue;

		if (ntcam == pasw_table(sw, acl_tcam)->len) {
			NL_SET_ERR_MSG_MOD(extack, "The ACL TCAM is full");
			err = -ENOSPC;
			break;
		}

		st->tcam[ntcam++] = c->e;
	}

	kfree(cands);
	return err;
}

#define pasw_acl_row_set_action(_row, _t, _act)				\
	({								\
		const struct pasw_acl_action *__act = (_act);		\
		int __err;						\
									\
		__err = pasw_row_set(_row, &(_t)->send_to_cpu, __act->cpu); \
		__err = __err ? : pasw_row_set(_row, &(_t)->drop_enable, __act->drop); \
		__err = __err ? : pasw_row_set(_row, &(_t)->send_to_port, __act->redirect); \
		__err = __err ? : pasw_row_set(_row, &(_t)->dest_port, __act->port); \
		__err = __err ? : pasw_row_set(_row, &(_t)->force_queue, __act->force_queue); \
		__err = __err ? : pasw_row_set(_row, &(_t)->e_queue, __act->queue); \
		__err;							\
	})

static int pasw_acl_store_hash(struct pasw *sw, const struct pasw_t_acl_small *t, u32 idx,
			       const struct pasw_acl_entry *e)
{
	struct pasw_row row = { .table = &t->table, .idx = idx };
	int err = 0;

	if (e->valid) {
		err = pasw_row_set(&row, &t->valid, 1);
		err = err ? : pasw_row_set_bits(&row, &t->compare_data, e->key);
		err = err ? : pasw_acl_row_set_action(&row, t, &e->act);
	}

	return err ? : pasw_row_store(&row, sw);
}

static int pasw_acl_store_small(struct pasw *sw, u32 idx, const struct pasw_acl_entry *old,
				const struct pasw_acl_entry *e)
{
	return pasw_acl_store_hash(sw, pasw_t(sw, acl_small), idx, e);
}

static int pasw_acl_store_large(struct pasw *sw, u32 idx, const struct pasw_acl_entry *old,
				const struct pasw_acl_entry *e)
{
	return pasw_acl_store_hash(sw, pasw_t(sw, acl_large), idx, e);
}

/* The TCAM compares against the stored data without applying the mask,
 * so the key must already be masked, which pasw_acl_encode() does.
 * Invalidate the old entry and write the answer before the new one
 * becomes valid.
 */
static int pasw_acl_store_tcam(struct pasw *sw, u32 idx, const struct pasw_acl_entry *old,
			       const struct pasw_acl_entry *e)
{
	const struct pasw_t_acl_tcam_ans *ta = pasw_t(sw, acl_tcam_ans);
	const struct pasw_t_acl_tcam *t = pasw_t(sw, acl_tcam);
	struct pasw_row row = { .table = &t->table, .idx = idx };
	struct pasw_row ans = { .table = &ta->table, .idx = idx };
	int err = 0;

	if (old->valid)
		err = pasw_row_store(&row, sw);

	if (err || !e->valid)
		return err;

	err = pasw_acl_row_set_action(&ans, ta, &e->act);
	err = err ? : pasw_row_store(&ans, sw);
	err = err ? : pasw_row_set_bits(&row, &t->mask, e->mask);
	err = err ? : pasw_row_set_bits(&row, &t->compare_data, e->key);
	err = err ? : pasw_row_set(&row, &t->valid, 1);
	return err ? : pasw_row_store(&row, sw);
}

static int pasw_acl_store_table(struct pasw *sw, struct pasw_acl_entry *cur,
				const struct pasw_acl_entry *next, u32 len,
				pasw_acl_store_fn store)
{
	int err;
	u32 i;

	for (i = 0; i < len; i++) {
		if (!pasw_acl_entry_eq(&cur[i], &next[i])) {
			err = store(sw, i, &cur[i], &next[i]);
			if (err)
				return err;
		}

		cur[i] = next[i];
	}

	return 0;
}

static int pasw_acl_store(struct pasw *sw)
{
	const struct pasw_t_src_port *tsp = pasw_t(sw, src_port);
	const struct pasw_t_acl_rule *tr = pasw_t(sw, acl_rule);
	struct pasw_acl_state *cur = &sw->acls->cur;
	struct pasw_acl_state *next = &sw->acls->next;
	struct dsa_port *dp;
	struct pasw_row row;
	int err;

	err = pasw_acl_store_table(sw, cur->tcam, next->tcam, pasw_table(sw, acl_tcam)->len,
				   pasw_acl_store_tcam);
	err = err ? : pasw_acl_store_table(sw, cur->small, next->small,
					   pasw_table(sw, acl_small)->len, pasw_acl_store_small);
	err = err ? : pasw_acl_store_table(sw, cur->large, next->large,
					   pasw_table(sw, acl_large)->len, pasw_acl_store_large);
	if (err || cur->layout == next->layout)
		return err;

	row = (struct pasw_row) { .table = &tr->table };
	err = pasw_row_set(&row, &tr->field_select_bitmask, pasw_acl_select(sw, next->layout));
	err = err ? : pasw_row_store(&row, sw);
	if (err)
		return err;

	if (!cur->layout != !next->layout) {
		dsa_switch_for_each_user_port(dp, &sw->ds) {
			row = (struct pasw_row) { .table = &tsp->table, .idx = dp->index };
			err = pasw_row_load(&row, sw);
			err = err ? : pasw_row_set(&row, &tsp->acl_rule, 0);
			err = err ? : pasw_row_set(&row, &tsp->use_acl, !!next->layout);
			err = err ? : pasw_row_store(&row, sw);
			if (err)
				return err;
		}
	}

	cur->layout = next->layout;
	return 0;
}

static int pasw_acl_commit(struct pasw *sw, struct netlink_ext_ack *extack)
{
	int err;

	lockdep_assert_held(&sw->acls->lock);

	err = pasw_acl_plan(sw, &sw->acls->next, extack);
	return err ? : pasw_acl_store(sw);
}

static struct pasw_acl_node *pasw_acl_find(struct pasw_acls *acls, enum pasw_acl_owner owner,
					   unsigned long cookie, int port)
{
	struct pasw_acl_node *n;

	list_for_each_entry(n, &acls->rules, list) {
		if (n->rule.owner == owner && n->rule.cookie == cookie && n->rule.port == port)
			return n;
	}

	return NULL;
}

static bool pasw_acl_before(const struct pasw_acl_rule *a, const struct pasw_acl_rule *b)
{
	if (a->owner != b->owner)
		return a->owner < b->owner;

	return a->prio < b->prio;
}

int pasw_acl_add(struct pasw *sw, const struct pasw_acl_rule *rule,
		 struct netlink_ext_ack *extack)
{
	struct pasw_acls *acls = sw->acls;
	struct pasw_acl_node *new, *n;
	struct pasw_acl_rule *r;
	int err;

	if (!acls) {
		NL_SET_ERR_MSG_MOD(extack, "The switch has no ACL engine");
		return -EOPNOTSUPP;
	}

	new = kzalloc(sizeof(*new), GFP_KERNEL);
	if (!new)
		return -ENOMEM;

	r = &new->rule;
	*r = *rule;
	if (r->port >= 0) {
		r->val[PASW_ACL_FIELDS_SPORT] = r->port;
		r->mask[PASW_ACL_FIELDS_SPORT] = ~0ULL;
	}

	mutex_lock(&acls->lock);

	if (pasw_acl_find(acls, rule->owner, rule->cookie, rule->port)) {
		err = -EEXIST;
		goto err_free;
	}

	list_for_each_entry(n, &acls->rules, list) {
		if (pasw_acl_before(rule, &n->rule))
			break;
	}
	list_add_tail(&new->list, &n->list);
	acls->nr_rules++;

	err = pasw_acl_commit(sw, extack);
	if (err) {
		list_del(&new->list);
		acls->nr_rules--;
		pasw_acl_commit(sw, NULL);
		goto err_free;
	}

	mutex_unlock(&acls->lock);
	return 0;

err_free:
	mutex_unlock(&acls->lock);
	kfree(new);
	return err;
}

void pasw_acl_del(struct pasw *sw, enum pasw_acl_owner owner, unsigned long cookie, int port)
{
	struct pasw_acls *acls = sw->acls;
	struct pasw_acl_node *n;
	int err;

	if (!acls)
		return;

	mutex_lock(&acls->lock);

	n = pasw_acl_find(acls, owner, cookie, port);
	if (n) {
		list_del(&n->list);
		acls->nr_rules--;
		kfree(n);

		err = pasw_acl_commit(sw, NULL);
		if (err)
			dev_err(sw->dev, "Failed to remove ACL rule: %pe\n", ERR_PTR(err));
	}

	mutex_unlock(&acls->lock);
}

static void pasw_acl_show_table(struct seq_file *s, const char *name, unsigned int bits,
				const struct pasw_acl_entry *e, u32 len)
{
	u32 i;

	for (i = 0; i < len; i++, e++) {
		if (!e->valid)
			continue;

		seq_printf(s, "%-5s %3u  key %*pb mask %*pb  cpu %d drop %d redirect %d/%u queue %d/%u  owner %d cookie %lx\n",
			   name, i, bits, e->key, bits, e->mask, e->act.cpu, e->act.drop,
			   e->act.redirect, e->act.port, e->act.force_queue, e->act.queue,
			   e->owner, e->cookie);
	}
}

int pasw_acl_show(struct seq_file *s, struct pasw *sw)
{
	struct pasw_acls *acls = sw->acls;
	struct pasw_acl_state *cur;
	unsigned int bits;

	if (!acls)
		return 0;

	mutex_lock(&acls->lock);
	cur = &acls->cur;
	bits = pasw_acl_layout_bits(sw, cur->layout);

	seq_printf(s, "fields %#06x select %#06x\n", cur->layout, pasw_acl_select(sw, cur->layout));
	pasw_acl_show_table(s, "tcam", bits, cur->tcam, pasw_table(sw, acl_tcam)->len);
	pasw_acl_show_table(s, "small", bits, cur->small, pasw_table(sw, acl_small)->len);
	pasw_acl_show_table(s, "large", bits, cur->large, pasw_table(sw, acl_large)->len);

	mutex_unlock(&acls->lock);
	return 0;
}

static int pasw_acl_state_alloc(struct pasw *sw, struct pasw_acl_state *st)
{
	struct device *dev = sw->dev;

	st->tcam = devm_kcalloc(dev, pasw_table(sw, acl_tcam)->len, sizeof(*st->tcam), GFP_KERNEL);
	st->small = devm_kcalloc(dev, pasw_table(sw, acl_small)->len, sizeof(*st->small), GFP_KERNEL);
	st->large = devm_kcalloc(dev, pasw_table(sw, acl_large)->len, sizeof(*st->large), GFP_KERNEL);

	return st->tcam && st->small && st->large ? 0 : -ENOMEM;
}

static int pasw_acl_cmp_sel(const void *a, const void *b, const void *priv)
{
	const struct pasw *sw = priv;

	return sw->abi->attr.acl_fields[*(const u8 *)a].sel -
		sw->abi->attr.acl_fields[*(const u8 *)b].sel;
}

/* Start from empty tables, the core is not reset when the driver is
 * reloaded.
 */
static int pasw_acl_clear_hw(struct pasw *sw)
{
	const struct pasw_table *tabs[] = {
		pasw_table(sw, acl_tcam), pasw_table(sw, acl_tcam_ans),
		pasw_table(sw, acl_small), pasw_table(sw, acl_large),
		pasw_table(sw, acl_rule),
	};
	const struct pasw_t_src_port *tsp = pasw_t(sw, src_port);
	const struct pasw_t_acl_mask *tm = pasw_t(sw, acl_mask);
	DECLARE_BITMAP(ones, PASW_ACL_KEY_MAX);
	struct pasw_row row;
	unsigned int t;
	int err;
	u32 i;

	for (t = 0; t < ARRAY_SIZE(tabs); t++) {
		err = pasw_table_clear(sw, tabs[t]);
		if (err)
			return err;
	}

	for (i = 0; i < tsp->table.len; i++) {
		row = (struct pasw_row) { .table = &tsp->table, .idx = i };
		err = pasw_row_load(&row, sw);
		err = err ? : pasw_row_set(&row, &tsp->use_acl, 0);
		err = err ? : pasw_row_store(&row, sw);
		if (err)
			return err;
	}

	bitmap_fill(ones, PASW_ACL_KEY_MAX);
	row = (struct pasw_row) { .table = &tm->table };
	err = pasw_row_set_bits(&row, &tm->mask_small, ones);
	err = err ? : pasw_row_set_bits(&row, &tm->mask_large, ones);
	err = err ? : pasw_row_store(&row, sw);
	if (err)
		return err;

	/* Prefer the TCAM when a key hits in several tables */
	row = (struct pasw_row) { .table = pasw_table(sw, acl_sel) };
	return pasw_row_store(&row, sw);
}

int pasw_acl_setup(struct pasw *sw)
{
	struct pasw_acls *acls;
	int err;
	u8 fid;

	if (!pasw_table_ok(pasw_table(sw, acl_rule)) ||
	    !pasw_table_ok(pasw_table(sw, acl_mask)) ||
	    !pasw_table_ok(pasw_table(sw, acl_sel)) ||
	    !pasw_table_ok(pasw_table(sw, acl_small)) ||
	    !pasw_table_ok(pasw_table(sw, acl_large)) ||
	    !pasw_table_ok(pasw_table(sw, acl_tcam)) ||
	    !pasw_table_ok(pasw_table(sw, acl_tcam_ans)) ||
	    !pasw_field_ok(&pasw_t(sw, src_port)->use_acl) ||
	    !pasw_field_ok(&pasw_t(sw, src_port)->acl_rule) ||
	    !sw->abi->attr.acl_max_fields)
		return 0;

	if (sw->abi->attr.acl_key_bits > PASW_ACL_KEY_MAX) {
		dev_warn(sw->dev, "ACL keys of %u bits are not supported\n",
			 sw->abi->attr.acl_key_bits);
		return 0;
	}

	acls = devm_kzalloc(sw->dev, sizeof(*acls), GFP_KERNEL);
	if (!acls)
		return -ENOMEM;

	mutex_init(&acls->lock);
	INIT_LIST_HEAD(&acls->rules);

	for (fid = 0; fid < __MAX_PASW_ACL_FIELDS; fid++) {
		if (!pasw_acl_width(sw, fid))
			continue;

		acls->avail |= BIT(fid);
		acls->order[acls->nr_fields++] = fid;
	}
	sort_r(acls->order, acls->nr_fields, sizeof(acls->order[0]), pasw_acl_cmp_sel, NULL, sw);

	err = pasw_acl_state_alloc(sw, &acls->cur);
	err = err ? : pasw_acl_state_alloc(sw, &acls->next);
	err = err ? : pasw_acl_clear_hw(sw);
	if (err)
		return err;

	sw->acls = acls;
	return 0;
}
