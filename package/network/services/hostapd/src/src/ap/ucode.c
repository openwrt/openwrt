#include <sys/un.h>

#include "utils/includes.h"
#include "utils/common.h"
#include "utils/ucode.h"
#include "utils/base64.h"
#include "sta_info.h"
#include "beacon.h"
#include "ieee802_11.h"
#include "hw_features.h"
#include "ap_drv_ops.h"
#include "dfs.h"
#include "acs.h"
#include "ieee802_11_auth.h"
#include "neighbor_db.h"
#include "gas_serv.h"
#ifdef CONFIG_DPP
#include "common/dpp.h"
#include "common/wpa_ctrl.h"
#endif /* CONFIG_DPP */
#include <libubox/uloop.h>

static uc_resource_type_t *global_type, *bss_type, *iface_type;
static struct hapd_interfaces *interfaces;
static uc_value_t *global, *bss_registry, *iface_registry;
static uc_vm_t *vm;

static uc_value_t *
hostapd_ucode_bss_get_uval(struct hostapd_data *hapd)
{
	uc_value_t *val;

	if (hapd->ucode.idx)
		return ucv_get(wpa_ucode_registry_get(bss_registry, hapd->ucode.idx));

	val = uc_resource_new(bss_type, hapd);
	hapd->ucode.idx = wpa_ucode_registry_add(bss_registry, val);

	return val;
}

static uc_value_t *
hostapd_ucode_iface_get_uval(struct hostapd_iface *hapd)
{
	uc_value_t *val;

	if (hapd->ucode.idx)
		return ucv_get(wpa_ucode_registry_get(iface_registry, hapd->ucode.idx));

	val = uc_resource_new(iface_type, hapd);
	hapd->ucode.idx = wpa_ucode_registry_add(iface_registry, val);

	return val;
}

static void
hostapd_ucode_update_bss_list(struct hostapd_iface *iface, uc_value_t *bss)
{
	uc_value_t *list;
	int i;

	list = ucv_object_new(vm);
	for (i = 0; iface->bss && i < iface->num_bss; i++) {
		struct hostapd_data *hapd = iface->bss[i];
		uc_value_t *uval = hostapd_ucode_bss_get_uval(hapd);

		ucv_object_add(list, hapd->conf->iface, uval);
	}
	ucv_object_add(bss, iface->phy, list);
}

static void
hostapd_ucode_update_interfaces(void)
{
	uc_value_t *ifs = ucv_object_new(vm);
	uc_value_t *if_bss = ucv_object_new(vm);
	int i;

	for (i = 0; i < interfaces->count; i++) {
		struct hostapd_iface *iface = interfaces->iface[i];

		ucv_object_add(ifs, iface->phy, hostapd_ucode_iface_get_uval(iface));
		hostapd_ucode_update_bss_list(iface, if_bss);
	}

	ucv_object_add(ucv_prototype_get(global), "interfaces", ifs);
	ucv_object_add(ucv_prototype_get(global), "bss", if_bss);
}

static uc_value_t *
uc_hostapd_add_iface(uc_vm_t *vm, size_t nargs)
{
	uc_value_t *iface = uc_fn_arg(0);
	char *data;
	int ret;

	if (ucv_type(iface) != UC_STRING)
		return ucv_int64_new(-1);

	data = strdup(ucv_string_get(iface));
	ret = hostapd_add_iface(interfaces, data);
	free(data);

	hostapd_ucode_update_interfaces();

	return ucv_int64_new(ret);
}

static struct hostapd_data *
uc_hostapd_mld_partner(struct hostapd_data *hapd)
{
#ifdef CONFIG_IEEE80211BE
	struct hostapd_data *link_bss;

	if (!hapd->conf->mld_ap || !hapd->mld)
		return NULL;

	for_each_mld_link(link_bss, hapd)
		if (link_bss->iface != hapd->iface)
			return link_bss;
#endif /* CONFIG_IEEE80211BE */

	return NULL;
}

static size_t
uc_hostapd_iface_mld_partners(const char *name,
			      struct hostapd_data ***partners)
{
	struct hostapd_iface *iface = NULL;
	struct hostapd_data *partner;
	size_t i, j, first = 0, last = 0, n = 0;

	*partners = NULL;
	for (i = 0; i < interfaces->count; i++) {
		struct hostapd_iface *cur = interfaces->iface[i];

		if (!cur)
			break;

		if (!os_strcmp(cur->phy, name) ||
		    !os_strcmp(cur->conf->bss[0]->iface, name)) {
			iface = cur;
			last = cur->num_bss;
			break;
		}

		for (j = 1; j < cur->num_bss && !iface; j++) {
			if (os_strcmp(cur->conf->bss[j]->iface, name))
				continue;

			iface = cur;
			first = j;
			last = j + 1;
		}

		if (iface)
			break;
	}

	if (!iface)
		return 0;

	*partners = os_calloc(last - first, sizeof(**partners));
	if (!*partners)
		return 0;

	for (i = first; i < last; i++) {
		partner = uc_hostapd_mld_partner(iface->bss[i]);
		if (partner)
			(*partners)[n++] = partner;
	}

	return n;
}

static void
uc_hostapd_mld_beacons_update(struct hostapd_data **partners, size_t n)
{
#ifdef CONFIG_IEEE80211BE
	size_t i;

	for (i = 0; i < n; i++)
		hostapd_mld_beacons_update(partners[i]);
#endif /* CONFIG_IEEE80211BE */
}

static uc_value_t *
uc_hostapd_remove_iface(uc_vm_t *vm, size_t nargs)
{
	uc_value_t *iface = uc_fn_arg(0);
	struct hostapd_data **partners;
	size_t n;

	if (ucv_type(iface) != UC_STRING)
		return NULL;

	n = uc_hostapd_iface_mld_partners(ucv_string_get(iface), &partners);
	hostapd_remove_iface(interfaces, ucv_string_get(iface));
	uc_hostapd_mld_beacons_update(partners, n);
	os_free(partners);
	hostapd_ucode_update_interfaces();

	return NULL;
}

static struct hostapd_vlan *
bss_conf_find_vlan(struct hostapd_bss_config *bss, int id)
{
	struct hostapd_vlan *vlan;

	for (vlan = bss->vlan; vlan; vlan = vlan->next)
		if (vlan->vlan_id == id)
			return vlan;

	return NULL;
}

static int
bss_conf_rename_vlan(struct hostapd_data *hapd, struct hostapd_vlan *vlan,
		     const char *ifname)
{
	if (!strcmp(ifname, vlan->ifname))
		return 0;

	hostapd_drv_if_rename(hapd, WPA_IF_AP_VLAN, vlan->ifname, ifname);
	os_strlcpy(vlan->ifname, ifname, sizeof(vlan->ifname));

	return 0;
}

static int
bss_reload_vlans(struct hostapd_data *hapd, struct hostapd_bss_config *bss)
{
	struct hostapd_bss_config *old_bss = hapd->conf;
	struct hostapd_vlan *vlan, *vlan_new, *wildcard;
	char ifname[IFNAMSIZ + 1], vlan_ifname[IFNAMSIZ + 1], *pos;
	int ret;

	vlan = bss_conf_find_vlan(old_bss, VLAN_ID_WILDCARD);
	wildcard = bss_conf_find_vlan(bss, VLAN_ID_WILDCARD);
	if (!!vlan != !!wildcard)
		return -1;

	if (vlan && wildcard && strcmp(vlan->ifname, wildcard->ifname) != 0)
		strcpy(vlan->ifname, wildcard->ifname);
	else
		wildcard = NULL;

	for (vlan = bss->vlan; vlan; vlan = vlan->next) {
		if (vlan->vlan_id == VLAN_ID_WILDCARD ||
		    vlan->dynamic_vlan > 0)
			continue;

		if (!bss_conf_find_vlan(old_bss, vlan->vlan_id))
			return -1;
	}

	for (vlan = old_bss->vlan; vlan; vlan = vlan->next) {
		if (vlan->vlan_id == VLAN_ID_WILDCARD)
			continue;

		if (vlan->dynamic_vlan == 0) {
			vlan_new = bss_conf_find_vlan(bss, vlan->vlan_id);
			if (!vlan_new)
				return -1;

			if (bss_conf_rename_vlan(hapd, vlan, vlan_new->ifname))
				return -1;

			continue;
		}

		if (!wildcard)
			continue;

		os_strlcpy(ifname, wildcard->ifname, sizeof(ifname));
		pos = os_strchr(ifname, '#');
		if (!pos)
			return -1;

		*pos++ = '\0';
		ret = os_snprintf(vlan_ifname, sizeof(vlan_ifname), "%s%d%s",
				  ifname, vlan->vlan_id, pos);
	        if (os_snprintf_error(sizeof(vlan_ifname), ret))
			return -1;

		if (bss_conf_rename_vlan(hapd, vlan, vlan_ifname))
			return -1;
	}

	return 0;
}

static int
__uc_hostapd_bss_stop(struct hostapd_data *hapd)
{
	struct hostapd_data *tx_bss = hostapd_mbssid_get_tx_bss(hapd);
	struct hostapd_iface *iface = hapd->iface;

	if (!hapd->started)
		return 0;

	/* The BSS would start again on the channel that the switch leaves */
	if (hapd->csa_in_progress || tx_bss->csa_in_progress)
		return -1;

	if (hostapd_mbssid_profile_drop(hapd))
		return -1;

	/* The stop ends a channel switch with no event */
	hostapd_postponed_switches_drop(hapd);
#ifdef NEED_AP_MLME
	hostapd_cleanup_cs_params(hapd);
#endif

	hostapd_bss_deinit_no_free(hapd);
	hostapd_drv_stop_ap(hapd);
	hostapd_bss_link_deinit(hapd);

#ifdef CONFIG_IEEE80211BE
	if (hapd == iface->bss[0] && hapd->conf->mld_ap)
		hostapd_drv_link_remove_keep_bss(hapd);
#endif

	hostapd_free_hapd_data(hapd);
#if defined(NEED_AP_MLME) && defined(CONFIG_IEEE80211AX)
	hostapd_postponed_switches_start(iface);
#endif
	return 0;
}

static int
__uc_hostapd_bss_start(struct hostapd_data *hapd)
{
	struct hostapd_iface *iface = hapd->iface;
	bool first = hapd == iface->bss[0];
	int ret;

	if (hapd->started)
		return 0;

#ifdef CONFIG_IEEE80211BE
	if (hapd->conf->mld_ap)
		first = false;
#endif

	ret = hostapd_setup_bss(hapd, first, true);
	hostapd_neighbor_set_own_report(hapd);
	hostapd_owe_update_trans(iface);

	return ret;
}

static uc_value_t *
uc_hostapd_bss_set_config(uc_vm_t *vm, size_t nargs)
{
	struct hostapd_data *hapd = uc_fn_thisval("hostapd.bss");
	struct hostapd_bss_config *old_bss;
	struct hostapd_iface *iface;
	struct hostapd_config *conf;
	uc_value_t *file = uc_fn_arg(0);
	uc_value_t *index = uc_fn_arg(1);
	uc_value_t *files_only = uc_fn_arg(2);
	unsigned int i, idx = 0;
	int ret = -1;
	bool started, beaconing;

	if (!hapd || ucv_type(file) != UC_STRING)
		goto out;

	if (ucv_type(index) == UC_INTEGER)
		idx = ucv_int64_get(index);

	iface = hapd->iface;
	conf = interfaces->config_read_cb(ucv_string_get(file));
	if (!conf)
		goto out;

	if (idx > conf->num_bss || !conf->bss[idx])
		goto free;

	if (ucv_boolean_get(files_only)) {
		struct hostapd_bss_config *bss = conf->bss[idx];
		struct hostapd_bss_config *old_bss = hapd->conf;

#define swap_field(name)				\
	do {								\
		void *ptr = old_bss->name;		\
		old_bss->name = bss->name;		\
		bss->name = ptr;				\
	} while (0)

		swap_field(ssid.wpa_psk_file);
#ifdef CONFIG_IEEE80211BE
		swap_field(epcs_sta);
		old_bss->num_epcs_sta = bss->num_epcs_sta;
		hostapd_epcs_sta_list_changed(hapd);
#endif /* CONFIG_IEEE80211BE */
		ret = bss_reload_vlans(hapd, bss);
		goto free;
	}

	started = hapd->started;
	beaconing = started && hapd->beacon_set_done;
	if (__uc_hostapd_bss_stop(hapd))
		goto free;

	/*
	 * start_disabled is only meaningful for the initial apsta bring-up. When
	 * re-applying config to a beaconing BSS, clear it so the restart keeps
	 * beaconing instead of silently going quiet.
	 */
	if (beaconing)
		conf->bss[idx]->start_disabled = 0;

	old_bss = hapd->conf;
	for (i = 0; i < iface->conf->num_bss; i++)
		if (iface->conf->bss[i] == hapd->conf)
			iface->conf->bss[i] = conf->bss[idx];
	hapd->conf = conf->bss[idx];
	conf->bss[idx] = old_bss;

	if (hapd == iface->bss[0])
		memcpy(hapd->own_addr, hapd->conf->bssid, ETH_ALEN);

	if (started)
		ret = __uc_hostapd_bss_start(hapd);
	else
		ret = 0;
	hostapd_ucode_update_interfaces();

free:
	hostapd_config_free(conf);
out:
	return ucv_int64_new(ret);
}

static void
hostapd_remove_iface_bss_conf(struct hostapd_config *iconf,
			      struct hostapd_bss_config *conf)
{
	int i;

	for (i = 0; i < iconf->num_bss; i++)
		if (iconf->bss[i] == conf)
			break;

	if (i == iconf->num_bss)
		return;

	for (i++; i < iconf->num_bss; i++)
		iconf->bss[i - 1] = iconf->bss[i];
	iconf->num_bss--;
}


static uc_value_t *
uc_hostapd_bss_delete(uc_vm_t *vm, size_t nargs)
{
	struct hostapd_data *hapd = uc_fn_thisval("hostapd.bss");
	struct hostapd_iface *iface;
	int i, idx;

	if (!hapd)
		return NULL;

	iface = hapd->iface;
	if (iface->num_bss == 1) {
		wpa_printf(MSG_ERROR, "trying to delete last bss of an iface: %s\n", hapd->conf->iface);
		return NULL;
	}

	for (idx = 0; idx < iface->num_bss; idx++)
		if (iface->bss[idx] == hapd)
			break;

	if (idx == iface->num_bss)
		return NULL;

	if (idx && hostapd_mbssid_profile_drop(hapd))
		return ucv_int64_new(-1);

	for (i = idx + 1; i < iface->num_bss; i++)
		iface->bss[i - 1] = iface->bss[i];

	iface->num_bss--;

	iface->bss[0]->interface_added = 0;
	hostapd_drv_set_first_bss(iface->bss[0]);
	hapd->interface_added = 1;

	/* before the STOP_AP, which leaves the transmitted BSS running */
	if (idx)
		hostapd_mbssid_bss_left(iface);

#ifdef CONFIG_IEEE80211BE
	/* The link STOP_AP flushes every station that holds the link */
	if (hapd->conf->mld_ap)
		hostapd_free_link_stas(hapd);
#endif /* CONFIG_IEEE80211BE */

	hostapd_drv_stop_ap(hapd);
	hostapd_bss_deinit(hapd);
#ifdef CONFIG_IEEE80211BE
	if (hapd->conf->mld_ap && hapd->mld)
		hostapd_mld_beacons_update(hapd);
#endif /* CONFIG_IEEE80211BE */
	/* deinit skips these for a bss that never started; both are idempotent */
	hostapd_ucode_free_bss(hapd);
	hostapd_ubus_free_bss(hapd);
	hostapd_remove_iface_bss_conf(iface->conf, hapd->conf);
	hostapd_config_free_bss(hapd->conf);
#ifdef CONFIG_IEEE80211BE
	hostapd_mld_ref_dec(hapd);
#endif
	os_free(hapd);

	hostapd_cleanup_unused_mlds(iface->interfaces);
	hostapd_ucode_update_interfaces();

	return NULL;
}

static uc_value_t *
uc_hostapd_iface_state(uc_vm_t *vm, size_t nargs)
{
#define hapd_state(name) [HAPD_IFACE_##name] = #name
	static const char * const hapd_state_name[] = {
		hapd_state(UNINITIALIZED),
		hapd_state(DISABLED),
		hapd_state(COUNTRY_UPDATE),
		hapd_state(ACS),
		hapd_state(HT_SCAN),
		hapd_state(DFS),
		hapd_state(NO_IR),
		hapd_state(ENABLED),
	};
	struct hostapd_iface *iface = uc_fn_thisval("hostapd.iface");
	const char *state = NULL;

	if (!iface)
		return NULL;

	if (iface->state < ARRAY_SIZE(hapd_state_name))
		state = hapd_state_name[iface->state];
	if (!state)
		state = "unknown";

	return ucv_string_new(state);
}


static uc_value_t *
uc_hostapd_iface_add_bss(uc_vm_t *vm, size_t nargs)
{
	struct hostapd_iface *iface = uc_fn_thisval("hostapd.iface");
	struct hostapd_bss_config *bss, **conf_list;
	struct hostapd_config *conf = NULL;
	struct hostapd_data *hapd, **bss_list;
	uc_value_t *file = uc_fn_arg(0);
	uc_value_t *index = uc_fn_arg(1);
	unsigned int idx = 0;
	uc_value_t *ret = NULL;

	if (!iface || ucv_type(file) != UC_STRING)
		goto out;

	if (ucv_type(index) == UC_INTEGER)
		idx = ucv_int64_get(index);

	conf = interfaces->config_read_cb(ucv_string_get(file));
	if (!conf || idx > conf->num_bss || !conf->bss[idx])
		goto out;

	bss = conf->bss[idx];
	hapd = hostapd_alloc_bss_data(iface, iface->conf, bss);
	if (!hapd)
		goto out;

	hapd->driver = iface->bss[0]->driver;
	hapd->drv_priv = iface->bss[0]->drv_priv;
#ifdef CONFIG_IEEE80211BE
	os_strlcpy(hapd->ctrl_sock_iface, hapd->conf->iface,
		   sizeof(hapd->ctrl_sock_iface));
	if (hapd->conf->mld_ap) {
		hostapd_bss_setup_multi_link(hapd, iface->interfaces);
		hostapd_set_ctrl_sock_iface(hapd);
	}
#endif

	if (interfaces->ctrl_iface_init &&
	    interfaces->ctrl_iface_init(hapd) < 0)
		goto free_hapd;

	bss_list = os_realloc_array(iface->bss, iface->num_bss + 1,
				    sizeof(*iface->bss));
	if (!bss_list)
		goto deinit_ctrl;
	iface->bss = bss_list;

	conf_list = os_realloc_array(iface->conf->bss, iface->conf->num_bss + 1,
				     sizeof(*iface->conf->bss));
	if (!conf_list)
		goto deinit_ctrl;
	iface->conf->bss = conf_list;

	/* hostapd_setup_bss() expects the new BSS in iface->bss[] */
	iface->bss[iface->num_bss++] = hapd;
	iface->conf->bss[iface->conf->num_bss++] = bss;

	if (iface->state == HAPD_IFACE_ENABLED) {
		if (iface->bss[0]->beacon_set_done)
			hapd->conf->start_disabled = 0;
		if (hostapd_setup_bss(hapd, false, true))
			goto remove_bss;
	}

	conf->bss[idx] = NULL;
	ret = hostapd_ucode_bss_get_uval(hapd);
	hostapd_neighbor_set_own_report(hapd);
	hostapd_ucode_update_interfaces();
	hostapd_owe_update_trans(iface);
	goto out;

remove_bss:
	iface->num_bss--;
	iface->conf->num_bss--;
deinit_ctrl:
	hostapd_bss_link_deinit(hapd);
	if (interfaces->ctrl_iface_deinit)
		interfaces->ctrl_iface_deinit(hapd);
free_hapd:
	hostapd_free_hapd_data(hapd);
#ifdef CONFIG_IEEE80211BE
	hostapd_mld_ref_dec(hapd);
#endif
	os_free(hapd);
	hostapd_cleanup_unused_mlds(iface->interfaces);
out:
	hostapd_config_free(conf);
	return ret;
}

static uc_value_t *
uc_hostapd_iface_set_bss_order(uc_vm_t *vm, size_t nargs)
{
	struct hostapd_iface *iface = uc_fn_thisval("hostapd.iface");
	uc_value_t *bss_list = uc_fn_arg(0);
	struct hostapd_data **new_bss;
	struct hostapd_bss_config **new_conf;

	if (!iface)
		return NULL;

	if (ucv_type(bss_list) != UC_ARRAY ||
	    ucv_array_length(bss_list) != iface->num_bss)
		return NULL;

	new_bss = calloc(iface->num_bss, sizeof(*new_bss));
	new_conf = calloc(iface->num_bss, sizeof(*new_conf));
	for (size_t i = 0; i < iface->num_bss; i++) {
		struct hostapd_data *bss;

		bss = ucv_resource_data(ucv_array_get(bss_list, i), "hostapd.bss");
		if (!bss || bss->iface != iface)
			goto free;

		for (size_t k = 0; k < i; k++)
			if (new_bss[k] == bss)
				goto free;

		new_bss[i] = bss;
		new_conf[i] = bss->conf;
	}

	new_bss[0]->interface_added = 0;
	for (size_t i = 1; i < iface->num_bss; i++)
		new_bss[i]->interface_added = 1;

	free(iface->bss);
	iface->bss = new_bss;

	free(iface->conf->bss);
	iface->conf->bss = new_conf;
	iface->conf->num_bss = iface->num_bss;
	hostapd_drv_set_first_bss(iface->bss[0]);

	return ucv_boolean_new(true);

free:
	free(new_bss);
	free(new_conf);
	return NULL;
}

static uc_value_t *
uc_hostapd_bss_ctrl(uc_vm_t *vm, size_t nargs)
{
	struct hostapd_data *hapd = uc_fn_thisval("hostapd.bss");
	uc_value_t *arg = uc_fn_arg(0);
	struct sockaddr_storage from = {};
	static char reply[4096];
	int reply_len;

	if (!hapd || !interfaces->ctrl_iface_recv ||
	    ucv_type(arg) != UC_STRING)
		return NULL;

	reply_len = interfaces->ctrl_iface_recv(hapd, ucv_string_get(arg),
						reply, sizeof(reply),
						&from, sizeof(from));
	if (reply_len < 0)
		return NULL;

	if (reply_len && reply[reply_len - 1] == '\n')
		reply_len--;

	return ucv_string_new_length(reply, reply_len);
}

static uc_value_t *
uc_hostapd_bss_update_beacon(uc_vm_t *vm, size_t nargs)
{
	struct hostapd_data *hapd = uc_fn_thisval("hostapd.bss");

	if (!hapd)
		return NULL;

	return ucv_boolean_new(!ieee802_11_update_beacon(hapd));
}

#ifdef CONFIG_IEEE80211BE
static uc_value_t *
uc_hostapd_link_remove_times(uc_vm_t *vm, struct hostapd_data *hapd)
{
	uc_value_t *ret;

	ret = ucv_object_new(vm);
	ucv_object_add(ret, "removal_ms",
		       ucv_int64_new(hostapd_link_remove_ms(hapd)));
	ucv_object_add(ret, "expiry_ms",
		       ucv_int64_new(hostapd_link_remove_expiry_ms(hapd)));
	ucv_object_add(ret, "timed",
		       ucv_boolean_new(hostapd_link_remove_timed(hapd)));

	return ret;
}

static uc_value_t *
uc_hostapd_bss_link_remove(uc_vm_t *vm, size_t nargs)
{
	struct hostapd_data *hapd = uc_fn_thisval("hostapd.bss");
	uc_value_t *count_arg = uc_fn_arg(0);
	int64_t count;

	if (!hapd || ucv_type(count_arg) != UC_INTEGER)
		return NULL;

	count = ucv_int64_get(count_arg);
	if (count < 0 || count > UINT32_MAX || hostapd_link_remove(hapd, count))
		return NULL;

	return uc_hostapd_link_remove_times(vm, hapd);
}

static uc_value_t *
uc_hostapd_bss_link_remove_times(uc_vm_t *vm, size_t nargs)
{
	struct hostapd_data *hapd = uc_fn_thisval("hostapd.bss");

	if (!hapd)
		return NULL;

	return uc_hostapd_link_remove_times(vm, hapd);
}
#endif /* CONFIG_IEEE80211BE */

static void
uc_hostapd_disable_iface(struct hostapd_iface *iface)
{
	switch (iface->state) {
	case HAPD_IFACE_DISABLED:
		break;
#ifdef CONFIG_ACS
	case HAPD_IFACE_ACS:
		acs_cleanup(iface);
		iface->scan_cb = NULL;
		/* fallthrough */
#endif
	default:
		hostapd_disable_iface(iface);
		break;
	}
}

static uc_value_t *
uc_hostapd_iface_stop(uc_vm_t *vm, size_t nargs)
{
	struct hostapd_iface *iface = uc_fn_thisval("hostapd.iface");
	int i;

	if (!iface)
		return NULL;

	if (iface->state != HAPD_IFACE_ENABLED)
		uc_hostapd_disable_iface(iface);

	for (i = 0; i < iface->num_bss; i++)
		hostapd_bss_stop_ap(iface->bss[i]);

	return NULL;
}

static uc_value_t *
uc_hostapd_iface_start(uc_vm_t *vm, size_t nargs)
{
	struct hostapd_iface *iface = uc_fn_thisval("hostapd.iface");
	uc_value_t *info = uc_fn_arg(0);
	struct hostapd_config *conf;
	bool changed = false;
	uint64_t intval;
	int i;

	if (!iface)
		return NULL;

	if (info && ucv_type(info) != UC_OBJECT)
		return NULL;

	conf = iface->conf;
	for (i = 0; i < iface->num_bss; i++)
		iface->bss[i]->conf->start_disabled = 0;

	/* The end of the CAC sets up the BSSes */
	if (!info && iface->state == HAPD_IFACE_DFS)
		return ucv_boolean_new(true);

	if (!info)
		goto out;

#define UPDATE_VAL(field, name)							\
	do {									\
		intval = ucv_int64_get(ucv_object_get(info, name, NULL));	\
		if (!errno && intval != conf->field) {				\
			conf->field = intval;					\
			changed = true;						\
		}								\
	} while(0)

	UPDATE_VAL(op_class, "op_class");
	UPDATE_VAL(hw_mode, "hw_mode");
	UPDATE_VAL(channel, "channel");
	UPDATE_VAL(secondary_channel, "sec_channel");
	if (!changed &&
	    (iface->bss[0]->beacon_set_done ||
	     iface->state == HAPD_IFACE_DFS))
		return ucv_boolean_new(true);

	intval = ucv_int64_get(ucv_object_get(info, "center_seg0_idx", NULL));
	if (!errno)
		hostapd_set_oper_centr_freq_seg0_idx(conf, intval);

	intval = ucv_int64_get(ucv_object_get(info, "center_seg1_idx", NULL));
	if (!errno)
		hostapd_set_oper_centr_freq_seg1_idx(conf, intval);

	intval = ucv_int64_get(ucv_object_get(info, "oper_chwidth", NULL));
	if (!errno)
		hostapd_set_oper_chwidth(conf, intval);

	intval = ucv_int64_get(ucv_object_get(info, "frequency", NULL));
	if (!errno)
		iface->freq = intval;
	else
		iface->freq = 0;
	conf->acs = 0;

out:
	switch (iface->state) {
	case HAPD_IFACE_ENABLED:
		if (!hostapd_is_dfs_required(iface) ||
			hostapd_is_dfs_chan_available(iface))
			break;
		wpa_printf(MSG_INFO, "DFS CAC required on new channel, restart interface");
		/* fallthrough */
	default:
		uc_hostapd_disable_iface(iface);
		break;
	}

	if (conf->channel && !iface->freq)
		iface->freq = hostapd_hw_get_freq(iface->bss[0], conf->channel);

	if (iface->state != HAPD_IFACE_ENABLED) {
		hostapd_enable_iface(iface);
		return ucv_boolean_new(true);
	}

	for (i = 0; i < iface->num_bss; i++) {
		struct hostapd_data *hapd = iface->bss[i];

		/* A link that an AP removal took out stays here, stopped */
		if (!hapd->started)
			continue;

		hostapd_set_freq(hapd, conf->hw_mode, iface->freq,
				 conf->channel,
				 conf->enable_edmg,
				 conf->edmg_channel,
				 conf->ieee80211n,
				 conf->ieee80211ac,
				 conf->ieee80211ax,
				 conf->ieee80211be,
				 conf->secondary_channel,
				 hostapd_get_oper_chwidth(conf),
				 hostapd_get_oper_centr_freq_seg0_idx(conf),
				 hostapd_get_oper_centr_freq_seg1_idx(conf));

		ieee802_11_set_beacon(hapd);
	}
	hostapd_owe_update_trans(iface);

	return ucv_boolean_new(true);
}

static uc_value_t *
uc_hostapd_iface_switch_channel(uc_vm_t *vm, size_t nargs)
{
	struct hostapd_iface *iface = uc_fn_thisval("hostapd.iface");
	uc_value_t *info = uc_fn_arg(0);
	struct hostapd_config *conf;
	struct csa_settings csa = {};
	uint64_t intval;
	int i, ret = 0;

	if (!iface || ucv_type(info) != UC_OBJECT)
		return NULL;

	conf = iface->conf;
	if ((intval = ucv_int64_get(ucv_object_get(info, "csa_count", NULL))) && !errno)
		csa.cs_count = intval;
	if ((intval = ucv_int64_get(ucv_object_get(info, "sec_channel", NULL))) && !errno)
		csa.freq_params.sec_channel_offset = intval;

	csa.freq_params.ht_enabled = conf->ieee80211n;
	csa.freq_params.vht_enabled = conf->ieee80211ac;
	csa.freq_params.he_enabled = conf->ieee80211ax;
#ifdef CONFIG_IEEE80211BE
	csa.freq_params.eht_enabled = conf->ieee80211be;
#endif
	intval = ucv_int64_get(ucv_object_get(info, "oper_chwidth", NULL));
	if (errno)
		intval = hostapd_get_oper_chwidth(conf);
	switch (intval) {
	case CONF_OPER_CHWIDTH_80MHZ:
	case CONF_OPER_CHWIDTH_80P80MHZ:
		/* 80+80 uses an 80 MHz primary segment plus center_freq2 */
		csa.freq_params.bandwidth = 80;
		break;
	case CONF_OPER_CHWIDTH_160MHZ:
		csa.freq_params.bandwidth = 160;
		break;
	case CONF_OPER_CHWIDTH_320MHZ:
		csa.freq_params.bandwidth = 320;
		break;
	default:
		csa.freq_params.bandwidth = csa.freq_params.sec_channel_offset ? 40 : 20;
		break;
	}

	if ((intval = ucv_int64_get(ucv_object_get(info, "frequency", NULL))) && !errno)
		csa.freq_params.freq = intval;
	if ((intval = ucv_int64_get(ucv_object_get(info, "center_freq1", NULL))) && !errno)
		csa.freq_params.center_freq1 = intval;
	if ((intval = ucv_int64_get(ucv_object_get(info, "center_freq2", NULL))) && !errno)
		csa.freq_params.center_freq2 = intval;
	if (csa.freq_params.bandwidth == 20 && !csa.freq_params.center_freq1)
		csa.freq_params.center_freq1 = csa.freq_params.freq;

	/* mac80211 completes the switch only if every BSS of the radio
	 * takes part */
	for (i = 0; i < iface->num_bss && !ret; i++)
		ret = hostapd_switch_channel(iface->bss[i], &csa);

	intval = ucv_int64_get(ucv_object_get(info, "vht_capab_160", NULL));
	if (!ret && !errno)
		conf->vht_capab_160 = intval & VHT_CAP_160MHZ;

	return ucv_boolean_new(!ret);
}

static uc_value_t *
uc_hostapd_iface_csa_in_progress(uc_vm_t *vm, size_t nargs)
{
	struct hostapd_iface *iface = uc_fn_thisval("hostapd.iface");

	if (!iface)
		return NULL;

	return ucv_boolean_new(hostapd_csa_in_progress(iface));
}

/* A channel switch to a usable DFS channel runs the CAC after the switch */
static uc_value_t *
uc_hostapd_iface_dfs_cac_after_csa(uc_vm_t *vm, size_t nargs)
{
	struct hostapd_iface *iface = uc_fn_thisval("hostapd.iface");

	if (!iface)
		return NULL;

	return ucv_boolean_new(!!(iface->drv_flags2 &
				  WPA_DRIVER_FLAGS2_DFS_CAC_AFTER_CSA));
}

static uc_value_t *
hostapd_ucode_freq_info(int freq, int sec_channel, u8 seg0_idx)
{
	uc_value_t *ret = ucv_object_new(vm);

	ucv_object_add(ret, "frequency", ucv_int64_new(freq));
	ucv_object_add(ret, "sec_channel", ucv_int64_new(sec_channel));
	ucv_object_add(ret, "center_seg0_idx", ucv_int64_new(seg0_idx));

	return ret;
}

/* The channel the interface runs, which a channel switch hostapd made by
 * itself (a radar) moves away from the one its configuration names. */
static uc_value_t *
uc_hostapd_iface_freq_running(uc_vm_t *vm, size_t nargs)
{
	struct hostapd_iface *iface = uc_fn_thisval("hostapd.iface");

	if (!iface || !iface->freq)
		return NULL;

	return hostapd_ucode_freq_info(iface->freq,
				       iface->conf->secondary_channel,
				       hostapd_get_oper_centr_freq_seg0_idx(iface->conf));
}

/* The channel that a running channel switch moves the interface to: the
 * interface keeps the old channel until the switch finishes. */
static struct hostapd_freq_params *
hostapd_ucode_switching_freq(struct hostapd_iface *iface)
{
	size_t i;

	for (i = 0; i < iface->num_bss; i++)
		if (iface->bss[i]->csa_in_progress)
			return &iface->bss[i]->cs_freq_params;

	return NULL;
}

static uc_value_t *
uc_hostapd_iface_freq_switching(uc_vm_t *vm, size_t nargs)
{
	struct hostapd_iface *iface = uc_fn_thisval("hostapd.iface");
	struct hostapd_freq_params *cs;
	u8 seg0_idx = 0;

	if (!iface)
		return NULL;

	cs = hostapd_ucode_switching_freq(iface);
	if (!cs)
		return NULL;

	ieee80211_freq_to_chan(cs->center_freq1, &seg0_idx);
	return hostapd_ucode_freq_info(cs->freq, cs->sec_channel_offset,
				       seg0_idx);
}

static uc_value_t *
hostapd_ucode_cac_get(struct hostapd_iface *iface)
{
	struct hostapd_freq_params *cs = NULL;
	struct os_reltime age;
	u8 op_class = 0, channel = 0;
	int freq = iface->freq;
	uc_value_t *ret;

	if (!iface->cac_started)
		return NULL;

	if (iface->csa_cac)
		cs = hostapd_ucode_switching_freq(iface);
	if (cs)
		freq = cs->freq;

	ieee80211_freq_to_channel_ext(freq,
				      cs ? cs->sec_channel_offset :
				      iface->conf->secondary_channel,
				      cs ? hostapd_chan_width_from_freq_params(cs) :
				      hostapd_get_oper_chwidth(iface->conf),
				      &op_class, &channel);
	os_reltime_age(&iface->dfs_cac_start, &age);

	ret = ucv_object_new(vm);
	ucv_object_add(ret, "freq", ucv_int64_new(freq));
	ucv_object_add(ret, "op_class", ucv_int64_new(op_class));
	ucv_object_add(ret, "channel", ucv_int64_new(channel));
	ucv_object_add(ret, "cac_seconds", ucv_int64_new(iface->dfs_cac_ms / 1000));
	ucv_object_add(ret, "cac_elapsed", ucv_int64_new(age.sec));

	return ret;
}

static uc_value_t *
uc_hostapd_iface_cac(uc_vm_t *vm, size_t nargs)
{
	struct hostapd_iface *iface = uc_fn_thisval("hostapd.iface");

	if (!iface)
		return NULL;

	return hostapd_ucode_cac_get(iface);
}

static int
hostapd_ucode_bss_set_iface(struct hostapd_data *hapd, const char *ifname)
{
	os_strlcpy(hapd->conf->iface, ifname, sizeof(hapd->conf->iface));

	return hostapd_set_ctrl_sock_iface(hapd);
}

static char *
hostapd_ucode_ctrl_iface_path(struct hostapd_data *hapd, const char *ifname)
{
	char cur_ifname[IFNAMSIZ + 1];
	char *path = NULL;

	os_strlcpy(cur_ifname, hapd->conf->iface, sizeof(cur_ifname));
	if (!hostapd_ucode_bss_set_iface(hapd, ifname))
		path = interfaces->ctrl_iface_path(hapd);
	hostapd_ucode_bss_set_iface(hapd, cur_ifname);

	return path;
}

/*
 * Keep the control socket, to which attached monitors are connected, and
 * move its name.
 */
static bool
hostapd_ucode_ctrl_iface_move(struct hostapd_data *hapd, const char *ifname)
{
	char *prev_path, *path;
	bool ret = false;

	if (hapd->ctrl_sock < 0 || !interfaces->ctrl_iface_path)
		return false;

	prev_path = interfaces->ctrl_iface_path(hapd);
	path = hostapd_ucode_ctrl_iface_path(hapd, ifname);
	if (prev_path && path && !link(prev_path, path)) {
		unlink(prev_path);
		ret = true;
	}

	os_free(prev_path);
	os_free(path);

	return ret;
}

static uc_value_t *
uc_hostapd_bss_rename(uc_vm_t *vm, size_t nargs)
{
	struct hostapd_data *hapd = uc_fn_thisval("hostapd.bss");
	uc_value_t *ifname_arg = uc_fn_arg(0);
	uc_value_t *skip_rename = uc_fn_arg(1);
	char prev_ifname[IFNAMSIZ + 1];
	struct sta_info *sta;
	const char *ifname;
	bool moved;
	int ret;

	if (!hapd || ucv_type(ifname_arg) != UC_STRING)
		return NULL;

	os_strlcpy(prev_ifname, hapd->conf->iface, sizeof(prev_ifname));
	ifname = ucv_string_get(ifname_arg);

	if (!ucv_is_truish(skip_rename) &&
	    hostapd_drv_if_rename(hapd, WPA_IF_AP_BSS, NULL, ifname))
		return NULL;

	hostapd_ubus_free_bss(hapd);
	moved = hostapd_ucode_ctrl_iface_move(hapd, ifname);
	if (!moved && interfaces->ctrl_iface_deinit)
		interfaces->ctrl_iface_deinit(hapd);

	for (sta = hapd->sta_list; sta; sta = sta->next) {
		char cur_name[IFNAMSIZ + 1], new_name[IFNAMSIZ + 1];

		if (!sta->wds_vlan_id)
			continue;

		snprintf(cur_name, sizeof(cur_name), "%s.sta%d", prev_ifname,
			 sta->wds_vlan_id);
		snprintf(new_name, sizeof(new_name), "%s.sta%d", ifname,
			 sta->wds_vlan_id);
		hostapd_drv_if_rename(hapd, WPA_IF_AP_VLAN, cur_name, new_name);
	}

	if (!strncmp(hapd->conf->ssid.vlan, hapd->conf->iface, sizeof(hapd->conf->ssid.vlan)))
		os_strlcpy(hapd->conf->ssid.vlan, ifname, sizeof(hapd->conf->ssid.vlan));
	ret = hostapd_ucode_bss_set_iface(hapd, ifname);
	hostapd_ubus_add_bss(hapd);

	hostapd_ucode_update_interfaces();
	hostapd_owe_update_trans(hapd->iface);
	if (!ret && !moved && interfaces->ctrl_iface_init)
		ret = interfaces->ctrl_iface_init(hapd);
	if (ret) {
		wpa_printf(MSG_ERROR, "Failed to setup control interface for %s",
			   hapd->conf->iface);
		return NULL;
	}

	return ucv_boolean_new(true);
}

int hostapd_ucode_sta_auth(struct hostapd_data *hapd, struct sta_info *sta)
{
	char addr[sizeof(MACSTR)];
	uc_value_t *val, *cur;
	int ret = 0;

	if (wpa_ucode_call_prepare("sta_auth"))
		return 0;

	uc_value_push(ucv_string_new(hapd->conf->iface));

	snprintf(addr, sizeof(addr), MACSTR, MAC2STR(sta->addr));
	uc_value_push(ucv_string_new(addr));

	val = wpa_ucode_call(2);

	cur = ucv_object_get(val, "psk", NULL);
	if (ucv_type(cur) == UC_ARRAY) {
		struct hostapd_sta_wpa_psk_short *p, **next;
		size_t len = ucv_array_length(cur);

		next = &sta->psk;
		hostapd_free_psk_list(*next);
		*next = NULL;
		ap_sta_clear_sae_pt(sta);

		for (size_t i = 0; i < len; i++) {
			uc_value_t *cur_psk;
			const char *str;
			size_t str_len;

			cur_psk = ucv_array_get(cur, i);
			if (ucv_type(cur_psk) != UC_STRING)
				continue;
			str = ucv_string_get(cur_psk);
			str_len = strlen(str);
			if (str_len < 8 || str_len > 64)
				continue;

			p = os_zalloc(sizeof(*p));
			if (str_len == 64) {
				if (hexstr2bin(str, p->psk, PMK_LEN) < 0) {
					free(p);
					continue;
				}
			} else {
				p->is_passphrase = 1;
				memcpy(p->passphrase, str, str_len + 1);
			}

			*next = p;
			next = &p->next;
		}
	}

	cur = ucv_object_get(val, "force_psk", NULL);
	sta->use_sta_psk = ucv_is_truish(cur);

	cur = ucv_object_get(val, "status", NULL);
	if (ucv_type(cur) == UC_INTEGER)
		ret = ucv_int64_get(cur);

	ucv_put(val);

	return ret;
}

void hostapd_ucode_sta_connected(struct hostapd_data *hapd, struct sta_info *sta)
{
	char addr[sizeof(MACSTR)];
	uc_value_t *val, *cur;

	if (wpa_ucode_call_prepare("sta_connected"))
		return;

	uc_value_push(ucv_string_new(hapd->conf->iface));

	snprintf(addr, sizeof(addr), MACSTR, MAC2STR(sta->addr));
	uc_value_push(ucv_string_new(addr));

	val = ucv_object_new(vm);
	if (sta->psk_idx)
		ucv_object_add(val, "psk_idx", ucv_int64_new(sta->psk_idx - 1));
	uc_value_push(val);

	val = wpa_ucode_call(3);
	if (ucv_type(val) != UC_OBJECT)
		goto out;

	cur = ucv_object_get(val, "vlan", NULL);
	if (ucv_type(cur) == UC_INTEGER) {
		struct vlan_description vdesc = {
			.notempty = 1,
			.untagged = ucv_int64_get(cur),
		};

		ap_sta_set_vlan(hapd, sta, &vdesc);
		ap_sta_bind_vlan(hapd, sta);
	}

out:
	ucv_put(val);
}

static uc_value_t *
uc_wpa_rkh_derive_key(uc_vm_t *vm, size_t nargs)
{
#ifdef CONFIG_IEEE80211R_AP
	u8 oldkey[16];
	char *oldkey_hex;
	u8 key[SHA256_MAC_LEN];
	size_t key_len = sizeof(key);
	char key_hex[2 * ARRAY_SIZE(key) + 1];
	uc_value_t *val = uc_fn_arg(0);
	int i;

	if (ucv_type(val) != UC_STRING)
		return NULL;

	oldkey_hex = ucv_string_get(val);

	if (!hexstr2bin(oldkey_hex, key, key_len))
		return ucv_string_new_length(oldkey_hex, 2 * ARRAY_SIZE(key));

	if (hexstr2bin(oldkey_hex, oldkey, sizeof(oldkey))) {
		wpa_printf(MSG_ERROR, "Invalid RxKH key: '%s'", oldkey_hex);
		return NULL;
	}

	if (hmac_sha256_kdf(oldkey, sizeof(oldkey), "FT OLDKEY", NULL, 0, key, key_len) < 0) {
		wpa_printf(MSG_ERROR, "Invalid RxKH key: '%s'", oldkey_hex);
		return NULL;
	}

	for (i = 0; i < ARRAY_SIZE(key); i++)
		sprintf(key_hex + 2 * i, "%02x", key[i]);

	return ucv_string_new_length(key_hex, 2 * ARRAY_SIZE(key));
#else
	return NULL;
#endif
}

#ifdef CONFIG_DPP
/* The BSS the caller reached carries the address of its own link. A frame that
 * leaves under the address of one link on the channel of another is not
 * acknowledged, so answer from the link that holds the channel.
 */
static struct hostapd_data *
hostapd_dpp_freq_bss(struct hostapd_data *hapd, unsigned int freq)
{
#ifdef CONFIG_IEEE80211BE
	struct hostapd_data *link;

	if (!hapd->conf->mld_ap)
		return hapd;

	for_each_mld_link(link, hapd)
		if (link->iface->freq == (int)freq)
			return link;
#endif /* CONFIG_IEEE80211BE */

	return hapd;
}

static uc_value_t *
uc_hostapd_bss_dpp_send_action(uc_vm_t *vm, size_t nargs)
{
	struct hostapd_data *hapd = uc_fn_thisval("hostapd.bss");
	uc_value_t *dst_arg = uc_fn_arg(0);
	uc_value_t *freq_arg = uc_fn_arg(1);
	uc_value_t *frame_arg = uc_fn_arg(2);
	struct wpabuf *msg;
	const char *dst_str, *frame_b64;
	unsigned char *frame_data;
	size_t frame_len;
	u8 dst[ETH_ALEN];
	unsigned int freq;
	u8 frame_type;
	int ret;

	if (!hapd || ucv_type(dst_arg) != UC_STRING ||
	    ucv_type(frame_arg) != UC_STRING)
		return NULL;

	dst_str = ucv_string_get(dst_arg);
	if (hwaddr_aton(dst_str, dst))
		return NULL;

	freq = ucv_int64_get(freq_arg);
	if (!freq)
		freq = hapd->iface->freq;
	else
		hapd = hostapd_dpp_freq_bss(hapd, freq);

	frame_b64 = ucv_string_get(frame_arg);
	frame_data = base64_decode(frame_b64, os_strlen(frame_b64), &frame_len);
	if (!frame_data)
		return NULL;

	if (frame_len < 6) {
		os_free(frame_data);
		return NULL;
	}

	frame_type = frame_data[5];
	msg = dpp_alloc_msg(frame_type, frame_len - 6);
	if (!msg) {
		os_free(frame_data);
		return NULL;
	}
	wpabuf_put_data(msg, frame_data + 6, frame_len - 6);
	os_free(frame_data);

	wpa_msg(hapd->msg_ctx, MSG_INFO, DPP_EVENT_TX "dst=" MACSTR
		" freq=%u type=%d", MAC2STR(dst), freq, frame_type);
	ret = hostapd_drv_send_action(hapd, freq, 0, dst,
				      wpabuf_head(msg), wpabuf_len(msg));
	wpabuf_free(msg);

	return ucv_boolean_new(ret == 0);
}

static uc_value_t *
uc_hostapd_bss_dpp_send_gas_resp(uc_vm_t *vm, size_t nargs)
{
	struct hostapd_data *hapd = uc_fn_thisval("hostapd.bss");
	struct hostapd_data *hapd_freq;
	uc_value_t *dst_arg = uc_fn_arg(0);
	uc_value_t *token_arg = uc_fn_arg(1);
	uc_value_t *data_arg = uc_fn_arg(2);
	uc_value_t *freq_arg = uc_fn_arg(3);
	const char *dst_str, *data_b64;
	unsigned char *data;
	size_t data_len;
	struct wpabuf *buf;
	u8 dst[ETH_ALEN];
	u8 dialog_token;
	int freq;

	if (!hapd || ucv_type(dst_arg) != UC_STRING ||
	    ucv_type(token_arg) != UC_INTEGER ||
	    ucv_type(data_arg) != UC_STRING)
		return NULL;

	dst_str = ucv_string_get(dst_arg);
	if (hwaddr_aton(dst_str, dst))
		return NULL;

	dialog_token = ucv_int64_get(token_arg);

	data_b64 = ucv_string_get(data_arg);
	data = base64_decode(data_b64, os_strlen(data_b64), &data_len);
	if (!data)
		return NULL;

	buf = wpabuf_alloc_copy(data, data_len);
	os_free(data);
	if (!buf)
		return NULL;

	hapd_freq = hapd;
	freq = ucv_int64_get(freq_arg);
	if (freq)
		hapd_freq = hostapd_dpp_freq_bss(hapd, freq);
	else
		freq = hapd->iface->freq;

	/* The dialog is held by the link that received the request. */
	if (gas_serv_dpp_resp_fill(hapd, dst, dialog_token, buf) == 0 ||
	    (hapd_freq != hapd &&
	     gas_serv_dpp_resp_fill(hapd_freq, dst, dialog_token, buf) == 0))
		return ucv_boolean_new(true);

	gas_serv_req_dpp_processing(hapd_freq, dst, dialog_token, 0, buf, freq);

	return ucv_boolean_new(true);
}

int hostapd_ucode_dpp_rx_action(struct hostapd_data *hapd, const u8 *src,
				u8 frame_type, unsigned int freq,
				const u8 *data, size_t data_len)
{
	uc_value_t *val;
	char addr[18];
	char *frame_b64;
	size_t frame_b64_len;
	int ret = 0;

	if (wpa_ucode_call_prepare("dpp_rx_action"))
		return 0;

	os_snprintf(addr, sizeof(addr), MACSTR, MAC2STR(src));
	frame_b64 = base64_encode_no_lf(data, data_len, &frame_b64_len);
	if (!frame_b64) {
		ucv_put(wpa_ucode_call(0));
		return 0;
	}

	uc_value_push(ucv_string_new(hapd->conf->iface));
	uc_value_push(ucv_string_new(addr));
	uc_value_push(ucv_int64_new(frame_type));
	uc_value_push(ucv_int64_new(freq));
	uc_value_push(ucv_string_new(frame_b64));
	os_free(frame_b64);

	val = wpa_ucode_call(5);
	ret = ucv_is_truish(val);
	ucv_put(val);

	return ret;
}

struct wpabuf *hostapd_ucode_dpp_gas_req(struct hostapd_data *hapd,
					 const u8 *sa, u8 dialog_token,
					 const u8 *query, size_t query_len,
					 unsigned int freq)
{
	uc_value_t *val;
	char addr[18];
	char *query_b64;
	size_t query_b64_len;
	struct wpabuf *ret = NULL;

	if (wpa_ucode_call_prepare("dpp_rx_gas"))
		return NULL;

	os_snprintf(addr, sizeof(addr), MACSTR, MAC2STR(sa));
	query_b64 = base64_encode_no_lf(query, query_len, &query_b64_len);
	if (!query_b64) {
		ucv_put(wpa_ucode_call(0));
		return NULL;
	}

	uc_value_push(ucv_string_new(hapd->conf->iface));
	uc_value_push(ucv_string_new(addr));
	uc_value_push(ucv_int64_new(dialog_token));
	uc_value_push(ucv_string_new(query_b64));
	uc_value_push(ucv_int64_new(freq));
	os_free(query_b64);

	val = wpa_ucode_call(5);
	/*
	 * true: the response comes later through dpp_send_gas_resp(); the empty
	 * buffer has gas_serv_req_dpp_processing() hold a dialog for it.
	 */
	if (ucv_boolean_get(val)) {
		ret = wpabuf_alloc(0);
	} else if (ucv_type(val) == UC_STRING) {
		const char *resp_b64 = ucv_string_get(val);
		size_t resp_len;
		unsigned char *resp_data;

		resp_data = base64_decode(resp_b64, os_strlen(resp_b64),
					  &resp_len);
		if (resp_data) {
			ret = wpabuf_alloc_copy(resp_data, resp_len);
			os_free(resp_data);
		}
	}
	ucv_put(val);

	return ret;
}
#endif /* CONFIG_DPP */

void hostapd_ucode_wps_m7_rx(struct hostapd_data *hapd, const u8 *addr,
			      const u8 *data, size_t data_len,
			      struct wpabuf **m8_encr_extra, int *skip_cred)
{
	uc_value_t *val, *obj;
	char addr_str[18];
	char *data_b64;
	size_t data_b64_len;

	if (wpa_ucode_call_prepare("wps_m7_rx"))
		return;

	os_snprintf(addr_str, sizeof(addr_str), MACSTR, MAC2STR(addr));
	data_b64 = base64_encode_no_lf(data, data_len, &data_b64_len);
	if (!data_b64) {
		ucv_put(wpa_ucode_call(0));
		return;
	}

	uc_value_push(ucv_string_new(hapd->conf->iface));
	uc_value_push(ucv_string_new(addr_str));
	uc_value_push(ucv_string_new(data_b64));
	os_free(data_b64);

	val = wpa_ucode_call(3);
	if (ucv_type(val) != UC_OBJECT)
		goto out;

	obj = ucv_object_get(val, "skip_cred", NULL);
	if (ucv_is_truish(obj))
		*skip_cred = 1;

	obj = ucv_object_get(val, "data", NULL);
	if (ucv_type(obj) == UC_STRING) {
		const char *extra_b64 = ucv_string_get(obj);
		unsigned char *extra;
		size_t extra_len;

		extra = base64_decode(extra_b64, os_strlen(extra_b64),
				      &extra_len);
		if (extra) {
			*m8_encr_extra = wpabuf_alloc_copy(extra, extra_len);
			os_free(extra);
		}
	}

out:
	ucv_put(val);
}

int hostapd_ucode_init(struct hapd_interfaces *ifaces)
{
	static const uc_function_list_t global_fns[] = {
		{ "printf",	uc_wpa_printf },
		{ "getpid", uc_wpa_getpid },
		{ "sha1", uc_wpa_sha1 },
		{ "rkh_derive_key", uc_wpa_rkh_derive_key },
		{ "freq_info", uc_wpa_freq_info },
		{ "add_iface", uc_hostapd_add_iface },
		{ "remove_iface", uc_hostapd_remove_iface },
		{ "udebug_set", uc_wpa_udebug_set },
	};
	static const uc_function_list_t bss_fns[] = {
		{ "ctrl", uc_hostapd_bss_ctrl },
		{ "update_beacon", uc_hostapd_bss_update_beacon },
		{ "set_config", uc_hostapd_bss_set_config },
		{ "rename", uc_hostapd_bss_rename },
		{ "delete", uc_hostapd_bss_delete },
#ifdef CONFIG_IEEE80211BE
		{ "link_remove", uc_hostapd_bss_link_remove },
		{ "link_remove_times", uc_hostapd_bss_link_remove_times },
#endif /* CONFIG_IEEE80211BE */
#ifdef CONFIG_DPP
		{ "dpp_send_action", uc_hostapd_bss_dpp_send_action },
		{ "dpp_send_gas_resp", uc_hostapd_bss_dpp_send_gas_resp },
#endif /* CONFIG_DPP */
	};
	static const uc_function_list_t iface_fns[] = {
		{ "state", uc_hostapd_iface_state },
		{ "set_bss_order", uc_hostapd_iface_set_bss_order },
		{ "add_bss", uc_hostapd_iface_add_bss },
		{ "stop", uc_hostapd_iface_stop },
		{ "start", uc_hostapd_iface_start },
		{ "switch_channel", uc_hostapd_iface_switch_channel },
		{ "csa_in_progress", uc_hostapd_iface_csa_in_progress },
		{ "dfs_cac_after_csa", uc_hostapd_iface_dfs_cac_after_csa },
		{ "freq_running", uc_hostapd_iface_freq_running },
		{ "freq_switching", uc_hostapd_iface_freq_switching },
		{ "cac", uc_hostapd_iface_cac },
	};

	interfaces = ifaces;
	vm = wpa_ucode_create_vm();

	global_type = uc_type_declare(vm, "hostapd.global", global_fns, NULL);
	bss_type = uc_type_declare(vm, "hostapd.bss", bss_fns, NULL);
	iface_type = uc_type_declare(vm, "hostapd.iface", iface_fns, NULL);

	bss_registry = ucv_array_new(vm);
	uc_vm_registry_set(vm, "hostap.bss_registry", bss_registry);

	iface_registry = ucv_array_new(vm);
	uc_vm_registry_set(vm, "hostap.iface_registry", iface_registry);

	global = wpa_ucode_global_init("hostapd", global_type);
	hostapd_ucode_update_interfaces();

	if (wpa_ucode_run(HOSTAPD_UC_PATH "hostapd.uc"))
		goto free_vm;

	return 0;

free_vm:
	wpa_ucode_free_vm();
	return -1;
}

void hostapd_ucode_free(void)
{
	if (wpa_ucode_call_prepare("shutdown") == 0)
		ucv_put(wpa_ucode_call(0));
	wpa_ucode_free_vm();
}

void hostapd_ucode_free_iface(struct hostapd_iface *iface)
{
	ucv_put(wpa_ucode_registry_remove(iface_registry, iface->ucode.idx));
}

void hostapd_ucode_forget_bss(struct hostapd_data *hapd)
{
	ucv_put(wpa_ucode_registry_remove(bss_registry, hapd->ucode.idx));
	hapd->ucode.idx = 0;
}

void hostapd_ucode_bss_cb(struct hostapd_data *hapd, const char *type)
{
	uc_value_t *val;

	if (wpa_ucode_call_prepare(type))
		return;

	val = hostapd_ucode_bss_get_uval(hapd);
	uc_value_push(ucv_string_new(hapd->iface->phy));
	uc_value_push(ucv_string_new(hapd->conf->iface));
	uc_value_push(ucv_get(val));
	ucv_put(wpa_ucode_call(3));
	ucv_put(val);
}

void hostapd_ucode_cac_start(struct hostapd_iface *iface)
{
	if (wpa_ucode_call_prepare("cac_start"))
		return;

	uc_value_push(ucv_string_new(iface->phy));
	uc_value_push(hostapd_ucode_cac_get(iface));
	ucv_put(wpa_ucode_call(2));
}

void hostapd_ucode_free_bss(struct hostapd_data *hapd)
{
	uc_value_t *val;

	val = wpa_ucode_registry_remove(bss_registry, hapd->ucode.idx);
	if (!val)
		return;

	hapd->ucode.idx = 0;
	if (wpa_ucode_call_prepare("bss_remove"))
		return;

	uc_value_push(ucv_string_new(hapd->iface->phy));
	uc_value_push(ucv_string_new(hapd->conf->iface));
	uc_value_push(ucv_get(val));
	ucv_put(wpa_ucode_call(3));

	ucv_put(val);
}

#ifdef CONFIG_APUP
void hostapd_ucode_apup_newpeer(struct hostapd_data *hapd, const char *ifname)
{
	uc_value_t *val;

	if (wpa_ucode_call_prepare("apup_newpeer"))
		return;

	val = hostapd_ucode_bss_get_uval(hapd);
	uc_value_push(ucv_string_new(hapd->conf->iface)); // BSS ifname
	uc_value_push(ucv_get(val));
	uc_value_push(ucv_string_new(ifname)); // APuP peer ifname
	ucv_put(wpa_ucode_call(2));
	ucv_put(val);
}
#endif // def CONFIG_APUP
