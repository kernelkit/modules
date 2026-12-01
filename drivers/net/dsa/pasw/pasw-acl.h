/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _PASW_ACL_H
#define _PASW_ACL_H

#include "pasw-abi.h"

struct netlink_ext_ack;
struct seq_file;

/* Rules from earlier owners take precedence */
enum pasw_acl_owner {
	PASW_ACL_TC,
};

struct pasw_acl_action {
	bool cpu;
	bool drop;
	bool redirect;
	bool force_queue;
	u8 port;
	u8 queue;
};

/* A field with a zero mask is not matched */
struct pasw_acl_rule {
	enum pasw_acl_owner owner;
	unsigned long cookie;
	u32 prio;		/* within an owner, lower wins */
	int port;		/* -1: every user port */

	u64 val[__MAX_PASW_ACL_FIELDS];
	u64 mask[__MAX_PASW_ACL_FIELDS];

	struct pasw_acl_action act;
};

int pasw_acl_add(struct pasw *sw, const struct pasw_acl_rule *rule,
		 struct netlink_ext_ack *extack);
void pasw_acl_del(struct pasw *sw, enum pasw_acl_owner owner, unsigned long cookie, int port);

int pasw_acl_show(struct seq_file *s, struct pasw *sw);
int pasw_acl_setup(struct pasw *sw);

#endif	/* _PASW_ACL_H */
