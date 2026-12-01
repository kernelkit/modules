// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bitfield.h>

/* Provide compat definitions of field_{prep,get} for older
 * kernels (< 6.19)
 */
#ifndef field_prep
#define field_prep(mask, val)						\
	({								\
		__auto_type __mask = (mask);				\
		typeof(__mask) __val = (val);				\
		unsigned int __shift = BITS_PER_TYPE(__mask) <= 32 ?	\
				       __ffs(__mask) : __ffs64(__mask);	\
		(__val << __shift) & __mask;				\
	})
#endif	/* field_prep */

#ifndef field_get
#define field_get(mask, reg)						\
	({								\
		__auto_type __mask = (mask);				\
		typeof(__mask) __reg =  (reg);				\
		unsigned int __shift = BITS_PER_TYPE(__mask) <= 32 ?	\
				       __ffs(__mask) : __ffs64(__mask);	\
		(__reg & __mask) >> __shift;				\
	})

#endif	/* field_get */

#include <linux/bitmap.h>
#include <linux/bug.h>
#include <linux/regmap.h>

#include "pasw.h"
#include "pasw-abi.h"

u32 pasw_hash(const unsigned long *key, unsigned int key_bits, u8 hash_bits)
{
	unsigned int i;
	u32 hash = 0;

	for (i = 0; i < key_bits; i += hash_bits)
		hash ^= bitmap_read(key, i, min_t(unsigned int, hash_bits, key_bits - i));

	return hash;
}

static u64 pasw_field_get(const u32 *word, const struct pasw_field *f)
{
	unsigned int shift_hi;

	BUG_ON(!pasw_field_ok(f));

	if (likely(!f->mask_hi))
		return field_get(f->mask, word[f->offs]);

	/* When a field crosses a word boundary, we know that the
	 * lower part goes all the way up to the MSB
	 */
	shift_hi = 32 - __ffs(f->mask);

	return ((u64)field_get(f->mask_hi, word[f->offs + 1]) << shift_hi) |
		(u64)field_get(f->mask, word[f->offs]);
}

static void pasw_field_set(u32 *word, const struct pasw_field *f, u64 val)
{
	u32 lo, hi;

	BUG_ON(!pasw_field_ok(f));

	lo = field_prep(f->mask, (u32)val);
	word[f->offs] = (word[f->offs] & ~f->mask) | lo;

	if (likely(!f->mask_hi))
		return;

	val >>= 32 - __ffs(f->mask);
	hi = field_prep(f->mask_hi, (u32)val);
	word[f->offs+1] = (word[f->offs+1] & ~f->mask_hi) | hi;
}

static void pasw_field_mod(u32 *word, const struct pasw_field *f, u64 clr, u64 set)
{
	pasw_field_set(word, f, (pasw_field_get(word, f) & ~clr) | set);
}

bool pasw_field_fits(const struct pasw_field *f, u64 val)
{
	u32 word[2] = { 0, 0 };

	pasw_field_set(word, f, val);
	return pasw_field_get(word, f) == val;
}

int pasw_var_get(struct pasw *sw, const struct pasw_var *v, u32 *val)
{
	u32 word;
	int err;

	if (!pasw_var_ok(v))
		return -EOPNOTSUPP;


	err = regmap_read(sw->regs, v->reg, &word);
	if (err)
		return err;

	*val = (u32)pasw_field_get(&word, &v->field);
	return 0;
}

int pasw_var_set(struct pasw *sw, const struct pasw_var *v, u32 val)
{
	u32 word;
	int err;

	if (!pasw_var_ok(v))
		return -EOPNOTSUPP;

	err = regmap_read(sw->regs, v->reg, &word);
	if (err)
		return err;

	pasw_field_set(&word, &v->field, val);

	err = regmap_write(sw->regs, v->reg, word);
	if (err)
		return err;

	return 0;
}

int pasw_var_mod(struct pasw *sw, const struct pasw_var *v, u32 clr, u32 set)
{
	u32 word;
	int err;

	if (!pasw_var_ok(v))
		return -EOPNOTSUPP;

	err = regmap_read(sw->regs, v->reg, &word);
	if (err)
		return err;

	pasw_field_mod(&word, &v->field, clr, set);

	err = regmap_write(sw->regs, v->reg, word);
	if (err)
		return err;

	return 0;
}

u32 pasw_table_hash(const struct pasw_table *t, const unsigned long *key, unsigned int key_bits)
{
	u32 hash_bits;

	BUG_ON(t->ways < 2);

	hash_bits = __fls((t->len / t->ways) - 1) + 1;
	return pasw_hash(key, key_bits, hash_bits);
}

void pasw_table_hashway(const struct pasw_table *t, u32 idx, u32 *hash, u32 *way)
{
	u32 hash_mask, way_mask;

	BUG_ON(t->ways < 2);

	hash_mask = (t->len / t->ways) - 1;
	way_mask = (t->ways - 1) << (__fls(hash_mask) + 1);

	*hash = field_get(hash_mask, idx);
	*way = field_get(way_mask, idx);
}

static u32 pasw_row_reg(const struct pasw_row *row, u32 base)
{
	return base + row->idx * row->table->stride;
}

int pasw_row_load(struct pasw_row *row, struct pasw *sw)
{
	const struct pasw_table *t = row->table;

	if (!pasw_table_ok(t))
		return -EOPNOTSUPP;

	return regmap_bulk_read(sw->regs, pasw_row_reg(row, t->reg), row->word, t->words);
}

/* Returns 1 if the row's replica differs from it, 0 if it matches or
 * the table has no replica.
 */
int pasw_row_cmp_replica(const struct pasw_row *row, struct pasw *sw)
{
	const struct pasw_table *t = row->table;
	u32 word[__PASW_ROW_WORDS];
	int err;

	if (!pasw_table_ok(t))
		return -EOPNOTSUPP;

	if (!t->replica_reg)
		return 0;

	err = regmap_bulk_read(sw->regs, pasw_row_reg(row, t->replica_reg), word, t->words);
	if (err)
		return err;

	return !!memcmp(word, row->word, t->words * sizeof(*word));
}

int pasw_row_store(const struct pasw_row *row, struct pasw *sw)
{
	const struct pasw_table *t = row->table;
	int err;

	if (!pasw_table_ok(t))
		return -EOPNOTSUPP;

	err = regmap_bulk_write(sw->regs, pasw_row_reg(row, t->reg), row->word, t->words);
	if (err)
		return err;

	if (t->replica_reg)
		err = regmap_bulk_write(sw->regs, pasw_row_reg(row, t->replica_reg),
					row->word, t->words);

	return err;
}

int pasw_table_clear(struct pasw *sw, const struct pasw_table *t)
{
	size_t n = t->len * t->stride;
	u32 *zero;
	int err;

	if (!pasw_table_ok(t))
		return -EOPNOTSUPP;

	zero = kcalloc(n, sizeof(*zero), GFP_KERNEL);
	if (!zero)
		return -ENOMEM;

	err = regmap_bulk_write(sw->regs, t->reg, zero, n);
	if (!err && t->replica_reg)
		err = regmap_bulk_write(sw->regs, t->replica_reg, zero, n);

	kfree(zero);
	return err;
}

int pasw_row_get(const struct pasw_row *row, const struct pasw_field *field, u64 *val)
{
	const struct pasw_table *t = row->table;

	if (!pasw_table_ok(t) || !pasw_field_ok(field))
		return -EOPNOTSUPP;

	*val = pasw_field_get(row->word, field);
	return 0;
}

int pasw_row_geti(const struct pasw_row *row, const struct pasw_field *field)
{
	u64 val;
	int err;

	err = pasw_row_get(row, field, &val);
	return err ? : (int)(val & 0x7fffffff);
}

int pasw_row_set(struct pasw_row *row, const struct pasw_field *field, u64 val)
{
	const struct pasw_table *t = row->table;

	if (!pasw_table_ok(t) || !pasw_field_ok(field))
		return -EOPNOTSUPP;

	pasw_field_set(row->word, field, val);
	return 0;
}

int pasw_row_mod(struct pasw_row *row, const struct pasw_field *field, u64 clr, u64 set)
{
	const struct pasw_table *t = row->table;

	if (!pasw_table_ok(t) || !pasw_field_ok(field))
		return -EOPNOTSUPP;

	pasw_field_mod(row->word, field, clr, set);
	return 0;
}

#define PASW_ROW_BITS (__PASW_ROW_WORDS * 32)

int pasw_row_set_bits(struct pasw_row *row, const struct pasw_bits *b, const unsigned long *val)
{
	DECLARE_BITMAP(word, PASW_ROW_BITS);
	unsigned int i, n;

	if (!pasw_table_ok(row->table) || !pasw_bits_ok(b))
		return -EOPNOTSUPP;

	bitmap_from_arr32(word, row->word, PASW_ROW_BITS);
	for (i = 0; i < b->width; i += BITS_PER_LONG) {
		n = min_t(unsigned int, BITS_PER_LONG, b->width - i);
		bitmap_write(word, bitmap_read(val, i, n), b->start + i, n);
	}
	bitmap_to_arr32(row->word, word, PASW_ROW_BITS);

	return 0;
}

