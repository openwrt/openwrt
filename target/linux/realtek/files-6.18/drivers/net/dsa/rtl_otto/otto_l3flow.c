// SPDX-License-Identifier: GPL-2.0-only
/* Conntrack-approved IPv4/IPv6 flows, routed by the RTL930x VACL/L3 engine. */

#include <linux/kref.h>
#include <net/flow_offload.h>
#include <net/net_namespace.h>

#include "otto_l3flow.h"
#include "otto_l3.h"
#include "otto_pie.h"

struct otto_l3flow_ctrl {
	struct kref refs;
	struct mutex lock;	/* flows and state, taken before the L3 resource_lock */
	struct otto_dsa_priv *priv;
	bool enabled;
};

struct otto_l3flow_block {
	struct otto_l3flow_ctrl *ctrl;
	struct net *net;
	unsigned int port_refs[57];
};

static LIST_HEAD(otto_l3flow_block_list);

static struct otto_l3flow_ctrl *otto_l3flow_ctrl_get(struct otto_dsa_priv *priv)
{
	struct otto_l3flow_ctrl *ctrl;

	guard(mutex)(&priv->reg_mutex);
	ctrl = priv->flow_ctrl;
	if (ctrl)
		kref_get(&ctrl->refs);
	return ctrl;
}

static void otto_l3flow_ctrl_free(struct kref *ref)
{
	struct otto_l3flow_ctrl *ctrl = container_of(ref, struct otto_l3flow_ctrl, refs);

	mutex_destroy(&ctrl->lock);
	kfree(ctrl);
}

static int otto_l3flow_cb(enum tc_setup_type type, void *type_data, void *cb_priv)
{
	struct otto_l3flow_block *block = cb_priv;
	struct otto_l3flow_ctrl *ctrl = block->ctrl;

	if (type != TC_SETUP_CLSFLOWER)
		return -EOPNOTSUPP;
	guard(mutex)(&ctrl->lock);
	if (!ctrl->priv)
		return -ENODEV;
	if (!ctrl->enabled)
		return -EOPNOTSUPP;
	if (READ_ONCE(ctrl->priv->flow_pie_failed))
		return -EIO;
	return -EOPNOTSUPP;
}

static void otto_l3flow_block_release(void *cb_priv)
{
	struct otto_l3flow_block *block = cb_priv;
	struct otto_l3flow_ctrl *ctrl = block->ctrl;

	put_net(block->net);
	kref_put(&ctrl->refs, otto_l3flow_ctrl_free);
	kfree(block);
	module_put(THIS_MODULE);
}

static int otto_l3flow_setup_block(struct otto_l3flow_ctrl *ctrl, int port,
				   struct flow_block_offload *f)
{
	struct flow_block_cb *cb;
	struct otto_l3flow_block *block;

	mutex_lock(&ctrl->lock);
	if (!ctrl->priv && f->command == FLOW_BLOCK_BIND) {
		mutex_unlock(&ctrl->lock);
		return -ENODEV;
	}
	mutex_unlock(&ctrl->lock);
	f->driver_block_list = &otto_l3flow_block_list;
	cb = flow_block_cb_lookup(f->block, otto_l3flow_cb, ctrl);
	switch (f->command) {
	case FLOW_BLOCK_BIND:
		if (cb) {
			block = cb->cb_priv;
			block->port_refs[port]++;
			flow_block_cb_incref(cb);
			return 0;
		}
		block = kzalloc(sizeof(*block), GFP_KERNEL);
		if (!block)
			return -ENOMEM;
		if (!try_module_get(THIS_MODULE)) {
			kfree(block);
			return -ENODEV;
		}
		block->ctrl = ctrl;
		block->net = get_net(f->net);
		block->port_refs[port] = 1;
		kref_get(&ctrl->refs);
		cb = flow_block_cb_alloc(otto_l3flow_cb, ctrl, block, otto_l3flow_block_release);
		if (IS_ERR(cb)) {
			otto_l3flow_block_release(block);
			return PTR_ERR(cb);
		}
		flow_block_cb_incref(cb);
		flow_block_cb_add(cb, f);
		list_add_tail(&cb->driver_list, &otto_l3flow_block_list);
		return 0;
	case FLOW_BLOCK_UNBIND:
		if (!cb)
			return -ENOENT;
		block = cb->cb_priv;
		if (!block->port_refs[port])
			return -ENOENT;
		block->port_refs[port]--;
		if (!flow_block_cb_decref(cb)) {
			flow_block_cb_remove(cb, f);
			list_del(&cb->driver_list);
		}
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

int otto_l3flow_setup_tc(struct dsa_switch *ds, int port,
			 enum tc_setup_type type, void *type_data)
{
	struct otto_dsa_priv *priv = ds->priv;
	struct flow_block_offload *f = type_data;
	struct otto_l3flow_ctrl *ctrl;
	int err;

	if (type != TC_SETUP_FT ||
	    f->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS ||
	    !net_eq(f->net, &init_net))
		return -EOPNOTSUPP;
	ctrl = otto_l3flow_ctrl_get(priv);
	if (!ctrl)
		return -EOPNOTSUPP;
	err = otto_l3flow_setup_block(ctrl, port, f);
	kref_put(&ctrl->refs, otto_l3flow_ctrl_free);
	return err;
}

int otto_l3flow_init(struct otto_dsa_priv *priv)
{
	struct otto_l3flow_ctrl *ctrl;

	/* Keep bindings alive while disabled so an existing nft hardware
	 * flowtable can start offloading when the parameter is enabled later.
	 */
	if (!priv->pie->rule_id_is_log_counter || priv->pie->n_blocks != 16)
		return 0;
	ctrl = kzalloc(sizeof(*ctrl), GFP_KERNEL);
	if (!ctrl)
		return -ENOMEM;
	kref_init(&ctrl->refs);
	mutex_init(&ctrl->lock);
	ctrl->priv = priv;
	mutex_lock(&priv->reg_mutex);
	priv->flow_ctrl = ctrl;
	mutex_unlock(&priv->reg_mutex);
	return 0;
}

/* The L3 transition prepares the classifier while ordinary route forwarding
 * is still enabled. Do not admit connections until every FIB row is safe.
 * Caller holds RTNL, but no resource or register lock.
 */
int otto_l3flow_prepare(struct otto_dsa_priv *priv)
{
	struct otto_l3flow_ctrl *ctrl = otto_l3flow_ctrl_get(priv);
	int err;

	if (!ctrl)
		return -EOPNOTSUPP;
	mutex_lock(&ctrl->lock);
	err = ctrl->priv ? otto_pie_930x_flow_init(priv) : -ENODEV;
	mutex_unlock(&ctrl->lock);
	kref_put(&ctrl->refs, otto_l3flow_ctrl_free);
	return err;
}

int otto_l3flow_set_enabled(struct otto_dsa_priv *priv, bool enabled)
{
	struct otto_l3flow_ctrl *ctrl = otto_l3flow_ctrl_get(priv);
	int err = 0;

	if (!ctrl)
		return -EOPNOTSUPP;
	mutex_lock(&ctrl->lock);
	if (!ctrl->priv) {
		err = -ENODEV;
		goto out;
	}
	if (enabled) {
		err = otto_pie_930x_flow_init(priv);
		if (!err)
			ctrl->enabled = true;
	} else {
		ctrl->enabled = false;
		/* Also undo a prepare that never opened the admission gate. */
		err = otto_pie_930x_flow_cleanup(priv);
	}
out:
	mutex_unlock(&ctrl->lock);
	kref_put(&ctrl->refs, otto_l3flow_ctrl_free);
	return err;
}

void otto_l3flow_cleanup(struct otto_dsa_priv *priv)
{
	struct otto_l3flow_ctrl *ctrl;

	mutex_lock(&priv->reg_mutex);
	ctrl = priv->flow_ctrl;
	priv->flow_ctrl = NULL;
	mutex_unlock(&priv->reg_mutex);
	if (!ctrl)
		return;
	mutex_lock(&ctrl->lock);
	ctrl->enabled = false;
	otto_pie_930x_flow_cleanup(priv);
	ctrl->priv = NULL;
	mutex_unlock(&ctrl->lock);
	kref_put(&ctrl->refs, otto_l3flow_ctrl_free);
}
