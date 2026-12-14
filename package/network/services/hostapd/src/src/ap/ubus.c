/*
 * hostapd / ubus support
 * Copyright (c) 2013, Felix Fietkau <nbd@nbd.name>
 *
 * This software may be distributed under the terms of the BSD license.
 * See README for more details.
 */

#include "utils/includes.h"
#include "utils/common.h"
#include "utils/eloop.h"
#include "utils/wpabuf.h"
#include "common/ieee802_11_defs.h"
#include "common/hw_features_common.h"
#include "common/wpa_common.h"
#include "hostapd.h"
#include "neighbor_db.h"
#include "wps_hostapd.h"
#include "sta_info.h"
#include "ieee802_11.h"
#include "ubus.h"
#include "ap_drv_ops.h"
#include "beacon.h"
#include "rrm.h"
#include "wnm_ap.h"
#include "wpa_auth.h"
#include "taxonomy.h"
#include "airtime_policy.h"
#include "hw_features.h"
#include "base64.h"
#include "robust_av.h"
#include "scs.h"

static struct ubus_context *ctx;
static struct blob_buf b;
static int ctx_ref;

/*
 * Objects whose add waits for a ubus connection. Each holds a reference, so
 * the context and its reconnect timer stay until the object is added.
 */
static DEFINE_DL_LIST(ubus_pending);

#ifdef CONFIG_IEEE80211BE
/*
 * The links of an AP MLD share one interface name, and so one object, which
 * lives from the first link to the last.
 */
struct hostapd_ubus_mld {
	struct dl_list list;
	struct hostapd_mld *mld;
	struct hostapd_data *links[MAX_NUM_MLD_LINKS];
	struct hostapd_ubus_bss ubus;
	struct blob_attr *nr_list;
};

static DEFINE_DL_LIST(ubus_mlds);

static struct hostapd_ubus_mld *hostapd_ubus_mld_get(struct hostapd_mld *mld)
{
	struct hostapd_ubus_mld *umld;

	dl_list_for_each(umld, &ubus_mlds, struct hostapd_ubus_mld, list)
		if (umld->mld == mld)
			return umld;

	return NULL;
}

static struct hostapd_data *hostapd_ubus_mld_hapd(struct hostapd_ubus_mld *umld)
{
	struct hostapd_data *fbss = umld->mld->fbss;
	unsigned int i;

	if (fbss && fbss->ubus.mld_link)
		return fbss;

	for (i = 0; i < MAX_NUM_MLD_LINKS; i++)
		if (umld->links[i])
			return umld->links[i];

	return NULL;
}
#endif /* CONFIG_IEEE80211BE */

static inline struct hostapd_data *get_hapd_from_object(struct ubus_object *obj)
{
	struct hostapd_ubus_bss *ubus = container_of(obj, struct hostapd_ubus_bss, obj);

#ifdef CONFIG_IEEE80211BE
	if (ubus->mld)
		return hostapd_ubus_mld_hapd(container_of(ubus, struct hostapd_ubus_mld, ubus));
#endif /* CONFIG_IEEE80211BE */

	return container_of(ubus, struct hostapd_data, ubus);
}

static inline struct hostapd_ubus_bss *hostapd_ubus_obj_state(struct ubus_object *obj)
{
	return container_of(obj, struct hostapd_ubus_bss, obj);
}

static struct hostapd_ubus_bss *hostapd_ubus_state(struct hostapd_data *hapd)
{
#ifdef CONFIG_IEEE80211BE
	struct hostapd_ubus_mld *umld;

	if (hapd->ubus.mld_link && (umld = hostapd_ubus_mld_get(hapd->mld)))
		return &umld->ubus;
#endif /* CONFIG_IEEE80211BE */

	return &hapd->ubus;
}

struct ubus_banned_client {
	struct avl_node avl;
	u8 addr[ETH_ALEN];
	u16 status;
};

static void ubus_connect_timeout(void *eloop_data, void *user_ctx);
static void ubus_reconnect_timeout(void *eloop_data, void *user_ctx);

static void hostapd_ubus_ref_inc(void)
{
	ctx_ref++;
}

static void hostapd_ubus_ref_dec(void)
{
	ctx_ref--;
	if (ctx_ref)
		return;

	eloop_cancel_timeout(ubus_connect_timeout, NULL, NULL);
	if (!ctx)
		return;

	eloop_cancel_timeout(ubus_reconnect_timeout, ctx, NULL);
	uloop_fd_delete(&ctx->sock);
	ubus_free(ctx);
	ctx = NULL;
}

static void hostapd_ubus_pending_flush(void)
{
	struct hostapd_ubus_bss *ubus, *tmp;

	dl_list_for_each_safe(ubus, tmp, &ubus_pending, struct hostapd_ubus_bss,
			      pending) {
		if (ubus_add_object(ctx, &ubus->obj) && ctx->sock.eof)
			return;

		dl_list_del(&ubus->pending);
		if (!ubus->obj.id)
			hostapd_ubus_ref_dec();
	}
}

static void ubus_reconnect_timeout(void *eloop_data, void *user_ctx)
{
	if (ubus_reconnect(ctx, NULL)) {
		eloop_register_timeout(1, 0, ubus_reconnect_timeout, ctx, NULL);
		return;
	}

	ubus_add_uloop(ctx);
	hostapd_ubus_pending_flush();
}

static void hostapd_ubus_connection_lost(struct ubus_context *ctx)
{
	uloop_fd_delete(&ctx->sock);
	eloop_register_timeout(1, 0, ubus_reconnect_timeout, ctx, NULL);
}

static bool hostapd_ubus_init(void)
{
	if (ctx)
		return true;

	eloop_add_uloop();
	ctx = ubus_connect(NULL);
	if (!ctx)
		return false;

	ctx->connection_lost = hostapd_ubus_connection_lost;
	ubus_add_uloop(ctx);
	eloop_cancel_timeout(ubus_connect_timeout, NULL, NULL);
	hostapd_ubus_pending_flush();

	return true;
}

static void ubus_connect_timeout(void *eloop_data, void *user_ctx)
{
	if (!hostapd_ubus_init())
		eloop_register_timeout(1, 0, ubus_connect_timeout, NULL, NULL);
}

void hostapd_ubus_add_iface(struct hostapd_iface *iface)
{
	if (!hostapd_ubus_init())
		return;
}

void hostapd_ubus_free_iface(struct hostapd_iface *iface)
{
	if (!ctx)
		return;
}

static void
hostapd_bss_del_ban(void *eloop_data, void *user_ctx)
{
	struct ubus_banned_client *ban = eloop_data;
	struct hostapd_ubus_bss *ubus = user_ctx;

	avl_delete(&ubus->banned, &ban->avl);
	os_free(ban);
}

static void
hostapd_bss_flush_bans(struct hostapd_ubus_bss *ubus)
{
	struct ubus_banned_client *ban, *tmp;

	avl_for_each_element_safe(&ubus->banned, ban, avl, tmp) {
		eloop_cancel_timeout(hostapd_bss_del_ban, ban, ubus);
		hostapd_bss_del_ban(ban, ubus);
	}
}

static void
hostapd_bss_ban_client(struct hostapd_ubus_bss *ubus, u8 *addr, int time,
		       u16 status)
{
	struct ubus_banned_client *ban;

	if (time < 0)
		time = 0;

	ban = avl_find_element(&ubus->banned, addr, ban, avl);
	if (!ban) {
		if (!time)
			return;

		ban = os_zalloc(sizeof(*ban));
		memcpy(ban->addr, addr, sizeof(ban->addr));
		ban->avl.key = ban->addr;
		avl_insert(&ubus->banned, &ban->avl);
	} else {
		eloop_cancel_timeout(hostapd_bss_del_ban, ban, ubus);
		if (!time) {
			hostapd_bss_del_ban(ban, ubus);
			return;
		}
	}

	ban->status = status;
	eloop_register_timeout(time / 1000, (time % 1000) * 1000,
			       hostapd_bss_del_ban, ban, ubus);
}

static int
hostapd_bss_reload(struct ubus_context *ctx, struct ubus_object *obj,
		   struct ubus_request_data *req, const char *method,
		   struct blob_attr *msg)
{
	struct hostapd_data *hapd = get_hapd_from_object(obj);

	return hostapd_reload_config(hapd->iface);
}


static void
hostapd_parse_vht_map_blobmsg(uint16_t map)
{
	char label[4];
	int16_t val;
	int i;

	for (i = 0; i < 8; i++) {
		snprintf(label, 4, "%dss", i + 1);

		val = (map & (BIT(1) | BIT(0))) + 7;
		blobmsg_add_u16(&b, label, val == 10 ? -1 : val);
		map = map >> 2;
	}
}

static void
hostapd_parse_vht_capab_blobmsg(struct ieee80211_vht_capabilities *vhtc)
{
	void *supported_mcs;
	void *map;
	int i;

	static const struct {
		const char *name;
		uint32_t flag;
	} vht_capas[] = {
		{ "su_beamformee", VHT_CAP_SU_BEAMFORMEE_CAPABLE },
		{ "mu_beamformee", VHT_CAP_MU_BEAMFORMEE_CAPABLE },
	};

	for (i = 0; i < ARRAY_SIZE(vht_capas); i++)
		blobmsg_add_u8(&b, vht_capas[i].name,
				!!(vhtc->vht_capabilities_info & vht_capas[i].flag));

	supported_mcs = blobmsg_open_table(&b, "mcs_map");

	/* RX map */
	map = blobmsg_open_table(&b, "rx");
	hostapd_parse_vht_map_blobmsg(le_to_host16(vhtc->vht_supported_mcs_set.rx_map));
	blobmsg_close_table(&b, map);

	/* TX map */
	map = blobmsg_open_table(&b, "tx");
	hostapd_parse_vht_map_blobmsg(le_to_host16(vhtc->vht_supported_mcs_set.tx_map));
	blobmsg_close_table(&b, map);

	blobmsg_close_table(&b, supported_mcs);
}

static void
hostapd_parse_capab_blobmsg(struct sta_info *sta)
{
	void *r, *v;

	v = blobmsg_open_table(&b, "capabilities");

	if (sta->vht_capabilities) {
		r = blobmsg_open_table(&b, "vht");
		hostapd_parse_vht_capab_blobmsg(sta->vht_capabilities);
		blobmsg_close_table(&b, r);
	}

	/* ToDo: Add HT / HE capability parsing */

	blobmsg_close_table(&b, v);
}

static void
blobmsg_add_macaddr(struct blob_buf *buf, const char *name, const u8 *addr)
{
	char *s;

	s = blobmsg_alloc_string_buffer(buf, name, 20);
	sprintf(s, MACSTR, MAC2STR(addr));
	blobmsg_add_string_buffer(buf);
}

static int
blobmsg_add_hex(struct blob_buf *buf, const char *name, const u8 *data,
		size_t len)
{
	char *s;

	s = blobmsg_alloc_string_buffer(buf, name, 2 * len + 1);
	if (!s)
		return -1;

	wpa_snprintf_hex(s, 2 * len + 1, data, len);
	blobmsg_add_string_buffer(buf);

	return 0;
}

#ifdef CONFIG_IEEE80211BE
static void
hostapd_ubus_neg_ttlm_add(const struct eht_neg_ttlm *ttlm)
{
	void *map;
	int tid;

	map = blobmsg_open_array(&b, "downlink");
	for (tid = 0; tid < EHT_TTLM_NUM_TIDS; tid++)
		blobmsg_add_u32(&b, NULL, ttlm->dlink[tid]);
	blobmsg_close_array(&b, map);

	map = blobmsg_open_array(&b, "uplink");
	for (tid = 0; tid < EHT_TTLM_NUM_TIDS; tid++)
		blobmsg_add_u32(&b, NULL, ttlm->ulink[tid]);
	blobmsg_close_array(&b, map);
}
#endif /* CONFIG_IEEE80211BE */

/* The accepted links are read from the station of the association link */
static void
hostapd_ubus_sta_mld_add(struct hostapd_data *hapd, struct sta_info *sta)
{
#ifdef CONFIG_IEEE80211BE
	struct hostapd_data *assoc_hapd;
	struct sta_info *assoc_sta;
	void *links, *l, *ttlm;
	unsigned int i;
	u16 eml_capa;

	assoc_sta = hostapd_ml_get_assoc_sta(hapd, sta, &assoc_hapd);
	if (!assoc_sta || !hapd->mld)
		return;

	eml_capa = assoc_sta->mld_info.common_info.eml_capa;
	blobmsg_add_macaddr(&b, "ap_mld_address", hapd->mld->mld_addr);
	blobmsg_add_u32(&b, "assoc_link_id", assoc_sta->mld_assoc_link_id);
	blobmsg_add_u8(&b, "epcs", assoc_sta->epcs_enabled);
	blobmsg_add_u8(&b, "emlsr", !!(eml_capa & EHT_ML_EML_CAPA_EMLSR_SUPP));
	blobmsg_add_u8(&b, "emlmr", !!(eml_capa & EHT_ML_EML_CAPA_EMLMR_SUPP));
	links = blobmsg_open_array(&b, "links");
	for (i = 0; i < MAX_NUM_MLD_LINKS; i++) {
		struct mld_link_info *link = &assoc_sta->mld_info.links[i];

		if (!link->valid || link->status != WLAN_STATUS_SUCCESS)
			continue;

		l = blobmsg_open_table(&b, NULL);
		blobmsg_add_u32(&b, "link_id", i);
		blobmsg_add_macaddr(&b, "address", link->peer_addr);
		blobmsg_add_macaddr(&b, "bssid", link->local_addr);
		if (link->nstr_bitmap_len == 2)
			blobmsg_add_u32(&b, "nstr_bitmap",
					WPA_GET_LE16(link->nstr_bitmap));
		else if (link->nstr_bitmap_len == 1)
			blobmsg_add_u32(&b, "nstr_bitmap", link->nstr_bitmap[0]);
		blobmsg_close_table(&b, l);
	}
	blobmsg_close_array(&b, links);

	if (assoc_sta->neg_ttlm_valid) {
		ttlm = blobmsg_open_table(&b, "ttlm");
		hostapd_ubus_neg_ttlm_add(&assoc_sta->neg_ttlm);
		blobmsg_close_table(&b, ttlm);
	}
#endif /* CONFIG_IEEE80211BE */
}

static void
hostapd_ubus_sta_security_add(struct sta_info *sta)
{
	struct wpa_state_machine *sm = sta->wpa_sm;
	int akm, pairwise, proto;
	const char *auth_alg;
	void *security;

	if (!(sta->flags & WLAN_STA_AUTHORIZED) || !sm)
		return;

	akm = wpa_auth_sta_key_mgmt(sm);
	pairwise = wpa_auth_get_pairwise(sm);
	proto = wpa_auth_sta_wpa_version(sm);
	if (akm <= 0 || pairwise <= 0 || !proto)
		return;

	security = blobmsg_open_table(&b, "security");
	blobmsg_add_string(&b, "akm", wpa_key_mgmt_txt(akm, proto));
	blobmsg_add_string(&b, "pairwise_cipher", wpa_cipher_txt(pairwise));
	auth_alg = ap_sta_auth_alg_txt(sta->auth_alg);
	if (auth_alg)
		blobmsg_add_string(&b, "auth_alg", auth_alg);
	blobmsg_close_table(&b, security);
}

/* A non-AP MLD is listed once, with the station of its association link. */
static void
hostapd_bss_clients_add(struct hostapd_data *hapd)
{
	struct hostap_sta_driver_data sta_driver_data;
	struct sta_info *sta;
	void *c;
	char mac_buf[20];
	static const struct {
		const char *name;
		uint32_t flag;
	} sta_flags[] = {
		{ "auth", WLAN_STA_AUTH },
		{ "assoc", WLAN_STA_ASSOC },
		{ "authorized", WLAN_STA_AUTHORIZED },
		{ "preauth", WLAN_STA_PREAUTH },
		{ "wds", WLAN_STA_WDS },
		{ "wmm", WLAN_STA_WMM },
		{ "ht", WLAN_STA_HT },
		{ "vht", WLAN_STA_VHT },
		{ "he", WLAN_STA_HE },
		{ "wps", WLAN_STA_WPS },
		{ "mfp", WLAN_STA_MFP },
	};

	for (sta = hapd->sta_list; sta; sta = sta->next) {
		void *r;
		int i;

		if (hostapd_sta_is_link_sta(hapd, sta))
			continue;

		sprintf(mac_buf, MACSTR, MAC2STR(sta->addr));
		c = blobmsg_open_table(&b, mac_buf);
		for (i = 0; i < ARRAY_SIZE(sta_flags); i++)
			blobmsg_add_u8(&b, sta_flags[i].name,
				       !!(sta->flags & sta_flags[i].flag));

#ifdef CONFIG_MBO
		blobmsg_add_u8(&b, "mbo", !!(sta->cell_capa));
#endif

		r = blobmsg_open_array(&b, "rrm");
		for (i = 0; i < ARRAY_SIZE(sta->rrm_enabled_capa); i++)
			blobmsg_add_u32(&b, "", sta->rrm_enabled_capa[i]);
		blobmsg_close_array(&b, r);

		r = blobmsg_open_array(&b, "extended_capabilities");
		/* Check if client advertises extended capabilities */
		if (sta->ext_capability && sta->ext_capability[0] > 0) {
			for (i = 0; i < sta->ext_capability[0]; i++) {
				blobmsg_add_u32(&b, "", sta->ext_capability[1 + i]);
			}
		}
		blobmsg_close_array(&b, r);

		blobmsg_add_u32(&b, "aid", sta->aid);
#ifdef CONFIG_TAXONOMY
		r = blobmsg_alloc_string_buffer(&b, "signature", 1024);
		if (retrieve_sta_taxonomy(hapd, sta, r, 1024) > 0)
			blobmsg_add_string_buffer(&b);
#endif

		/* Driver information */
		if (hostapd_drv_read_sta_data(hapd, &sta_driver_data, sta->addr) >= 0) {
			r = blobmsg_open_table(&b, "bytes");
			blobmsg_add_u64(&b, "rx", sta_driver_data.rx_bytes);
			blobmsg_add_u64(&b, "tx", sta_driver_data.tx_bytes);
			blobmsg_close_table(&b, r);
			r = blobmsg_open_table(&b, "airtime");
			blobmsg_add_u64(&b, "rx", sta_driver_data.rx_airtime);
			blobmsg_add_u64(&b, "tx", sta_driver_data.tx_airtime);
			blobmsg_close_table(&b, r);
			r = blobmsg_open_table(&b, "packets");
			blobmsg_add_u32(&b, "rx", sta_driver_data.rx_packets);
			blobmsg_add_u32(&b, "tx", sta_driver_data.tx_packets);
			blobmsg_close_table(&b, r);
			r = blobmsg_open_table(&b, "rate");
			/* Rate in kbits */
			blobmsg_add_u32(&b, "rx", sta_driver_data.current_rx_rate * 100);
			blobmsg_add_u32(&b, "tx", sta_driver_data.current_tx_rate * 100);
			blobmsg_close_table(&b, r);
			blobmsg_add_u32(&b, "signal", sta_driver_data.signal);
		}

		hostapd_ubus_sta_security_add(sta);
		hostapd_parse_capab_blobmsg(sta);
		hostapd_ubus_sta_mld_add(hapd, sta);

		blobmsg_close_table(&b, c);
	}
}

static int
hostapd_bss_get_clients(struct ubus_context *ctx, struct ubus_object *obj,
			struct ubus_request_data *req, const char *method,
			struct blob_attr *msg)
{
	struct hostapd_data *hapd = get_hapd_from_object(obj);
	void *list;

	blob_buf_init(&b, 0);
	blobmsg_add_u32(&b, "freq", hapd->iface->freq);
	list = blobmsg_open_table(&b, "clients");
#ifdef CONFIG_IEEE80211BE
	if (hostapd_ubus_obj_state(obj)->mld) {
		struct hostapd_data *link_bss;

		for_each_mld_link(link_bss, hapd)
			hostapd_bss_clients_add(link_bss);
	} else
#endif /* CONFIG_IEEE80211BE */
		hostapd_bss_clients_add(hapd);
	blobmsg_close_array(&b, list);
	ubus_send_reply(ctx, req, b.head);

	return 0;
}

static int
hostapd_bss_get_features(struct ubus_context *ctx, struct ubus_object *obj,
			struct ubus_request_data *req, const char *method,
			struct blob_attr *msg)
{
	struct hostapd_data *hapd = get_hapd_from_object(obj);

	blob_buf_init(&b, 0);
	blobmsg_add_u8(&b, "ht_supported", ht_supported(hapd->iface->hw_features));
	blobmsg_add_u8(&b, "vht_supported", vht_supported(hapd->iface->hw_features));
	/* switch_chan widens a radio set up narrower to 160 MHz */
	blobmsg_add_u8(&b, "csa160", 1);
#ifdef CONFIG_WPS
	blobmsg_add_u8(&b, "wps_link_start", 1);
	blobmsg_add_u8(&b, "wps_link_cancel", 1);
#endif /* CONFIG_WPS */
	ubus_send_reply(ctx, req, b.head);

	return 0;
}

/* bss_color is -1 while BSS Color is disabled; he_bss_color holds the
 * colour in either case. */
static void
hostapd_bss_color_add(struct hostapd_data *hapd)
{
#ifdef CONFIG_IEEE80211AX
	struct hostapd_iface *iface = hapd->iface;
	void *colors;
	int i;

	blobmsg_add_u32(&b, "bss_color", iface->conf->he_op.he_bss_color_disabled ? -1 :
					 iface->conf->he_op.he_bss_color);
	blobmsg_add_u32(&b, "he_bss_color", iface->conf->he_op.he_bss_color);
	blobmsg_add_u8(&b, "bss_color_partial", !!iface->conf->he_op.he_bss_color_partial);

	colors = blobmsg_open_array(&b, "bss_colors_in_use");
	for (i = 1; i < 64; i++)
		if (iface->bss_colors_in_use & BIT_ULL(i))
			blobmsg_add_u32(&b, NULL, i);
	blobmsg_close_array(&b, colors);
#else
	blobmsg_add_u32(&b, "bss_color", -1);
#endif
}

/* A ubus integer is signed and a colour bitmap uses bit 63, so each SRG
 * bitmap is the value with bit n for colour or partial BSSID n, as 16 hex
 * digits. The element holds it little-endian. */
static void
hostapd_spr_add(struct hostapd_data *hapd)
{
#ifdef CONFIG_IEEE80211AX
	struct spatial_reuse *spr = &hapd->iface->conf->spr;

	blobmsg_add_u32(&b, "he_spr_sr_control", spr->sr_control);
	blobmsg_add_u32(&b, "he_spr_non_srg_obss_pd_max_offset",
			spr->non_srg_obss_pd_max_offset);
	blobmsg_add_u32(&b, "he_spr_srg_obss_pd_min_offset",
			spr->srg_obss_pd_min_offset);
	blobmsg_add_u32(&b, "he_spr_srg_obss_pd_max_offset",
			spr->srg_obss_pd_max_offset);
	blobmsg_printf(&b, "he_spr_srg_bss_colors", "%016llx",
		       (unsigned long long) WPA_GET_LE64(spr->srg_bss_color_bitmap));
	blobmsg_printf(&b, "he_spr_srg_partial_bssid", "%016llx",
		       (unsigned long long) WPA_GET_LE64(spr->srg_partial_bssid_bitmap));
#endif
}

#ifdef CONFIG_IEEE80211BE
static const char * const adv_ttlm_state_names[] = {
	[HOSTAPD_ADV_TTLM_NONE] = "none",
	[HOSTAPD_ADV_TTLM_REQUESTED] = "requested",
	[HOSTAPD_ADV_TTLM_ESTABLISHED] = "established",
};

static void
hostapd_bss_adv_ttlm_add(struct hostapd_data *hapd)
{
	struct hostapd_mld *mld = hapd->mld;
	void *t;

	t = blobmsg_open_table(&b, "adv_ttlm");
	blobmsg_add_string(&b, "state", adv_ttlm_state_names[mld->adv_ttlm_state]);
	if (mld->adv_ttlm_state != HOSTAPD_ADV_TTLM_NONE) {
		blobmsg_add_u32(&b, "links", mld->adv_ttlm_links);
		blobmsg_add_u32(&b, "duration", mld->adv_ttlm_duration);
	}
	blobmsg_close_table(&b, t);
}
#endif /* CONFIG_IEEE80211BE */

static void
hostapd_bss_status_links_add(struct ubus_object *obj)
{
#ifdef CONFIG_IEEE80211BE
	struct hostapd_ubus_mld *umld;
	void *links, *l;
	unsigned int i;

	if (!hostapd_ubus_obj_state(obj)->mld)
		return;

	umld = container_of(hostapd_ubus_obj_state(obj), struct hostapd_ubus_mld, ubus);
	links = blobmsg_open_array(&b, "links");
	for (i = 0; i < MAX_NUM_MLD_LINKS; i++) {
		struct hostapd_data *link_bss = umld->links[i];

		if (!link_bss)
			continue;

		l = blobmsg_open_table(&b, NULL);
		blobmsg_add_u32(&b, "link_id", link_bss->mld_link_id);
		blobmsg_printf(&b, "bssid", MACSTR, MAC2STR(link_bss->own_addr));
		blobmsg_add_u32(&b, "freq", link_bss->iface->freq);
		if (link_bss->adv_ttlm_started)
			blobmsg_add_u32(&b, "adv_ttlm_switch_tsf",
					link_bss->adv_ttlm_switch_tsf);
		hostapd_bss_color_add(link_bss);
		hostapd_spr_add(link_bss);
		blobmsg_close_table(&b, l);
	}
	blobmsg_close_array(&b, links);

	for (i = 0; i < MAX_NUM_MLD_LINKS; i++) {
		if (!umld->links[i] || !umld->links[i]->mld)
			continue;

		hostapd_bss_adv_ttlm_add(umld->links[i]);
		break;
	}
#endif /* CONFIG_IEEE80211BE */
}

static int
hostapd_bss_get_status(struct ubus_context *ctx, struct ubus_object *obj,
		       struct ubus_request_data *req, const char *method,
		       struct blob_attr *msg)
{
	struct hostapd_data *hapd = get_hapd_from_object(obj);
	void *airtime_table, *dfs_table, *rrm_table, *wnm_table;
	struct os_reltime now;
	char ssid[SSID_MAX_LEN + 1];
	char phy_name[17];
	size_t ssid_len = SSID_MAX_LEN;
	u8 channel = 0, op_class = 0;

	if (hapd->conf->ssid.ssid_len < SSID_MAX_LEN)
		ssid_len = hapd->conf->ssid.ssid_len;

	ieee80211_freq_to_channel_ext(hapd->iface->freq,
				      hapd->iconf->secondary_channel,
				      hostapd_get_oper_chwidth(hapd->iconf),
				      &op_class, &channel);

	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "driver", hapd->driver->name);
	blobmsg_add_string(&b, "status", hostapd_state_text(hapd->iface->state));
	blobmsg_printf(&b, "bssid", MACSTR, MAC2STR(hapd->own_addr));

	memset(ssid, 0, SSID_MAX_LEN + 1);
	memcpy(ssid, hapd->conf->ssid.ssid, ssid_len);
	blobmsg_add_string(&b, "ssid", ssid);

	blobmsg_add_u32(&b, "freq", hapd->iface->freq);
	blobmsg_add_u32(&b, "channel", channel);
	blobmsg_add_u32(&b, "op_class", op_class);
	blobmsg_add_u32(&b, "beacon_interval", hapd->iconf->beacon_int);
	hostapd_bss_color_add(hapd);
	hostapd_spr_add(hapd);
	hostapd_bss_status_links_add(obj);

	snprintf(phy_name, 17, "%s", hapd->iface->phy);
	blobmsg_add_string(&b, "phy", phy_name);

	/* RRM */
	rrm_table = blobmsg_open_table(&b, "rrm");
	blobmsg_add_u64(&b, "neighbor_report_tx", hapd->openwrt_stats.rrm.neighbor_report_tx);
	blobmsg_close_table(&b, rrm_table);

	/* WNM */
	wnm_table = blobmsg_open_table(&b, "wnm");
	blobmsg_add_u64(&b, "bss_transition_query_rx", hapd->openwrt_stats.wnm.bss_transition_query_rx);
	blobmsg_add_u64(&b, "bss_transition_request_tx", hapd->openwrt_stats.wnm.bss_transition_request_tx);
	blobmsg_add_u64(&b, "bss_transition_response_rx", hapd->openwrt_stats.wnm.bss_transition_response_rx);
	blobmsg_close_table(&b, wnm_table);

	/* Airtime */
	airtime_table = blobmsg_open_table(&b, "airtime");
	blobmsg_add_u64(&b, "time", hapd->iface->last_channel_time);
	blobmsg_add_u64(&b, "time_busy", hapd->iface->last_channel_time_busy);
	blobmsg_add_u16(&b, "utilization", hapd->iface->channel_utilization);
	blobmsg_close_table(&b, airtime_table);

	/* DFS */
	dfs_table = blobmsg_open_table(&b, "dfs");
	blobmsg_add_u32(&b, "cac_seconds", hapd->iface->dfs_cac_ms / 1000);
	blobmsg_add_u8(&b, "cac_active", !!(hapd->iface->cac_started));
	os_reltime_age(&hapd->iface->dfs_cac_start, &now);
	blobmsg_add_u32(&b, "cac_seconds_left",
			hapd->iface->cac_started ? hapd->iface->dfs_cac_ms / 1000 - now.sec : 0);
	blobmsg_close_table(&b, dfs_table);

	ubus_send_reply(ctx, req, b.head);

	return 0;
}

enum {
	NOTIFY_RESPONSE,
	__NOTIFY_MAX
};

static const struct blobmsg_policy notify_policy[__NOTIFY_MAX] = {
	[NOTIFY_RESPONSE] = { "notify_response", BLOBMSG_TYPE_INT32 },
};

static int
hostapd_notify_response(struct ubus_context *ctx, struct ubus_object *obj,
			struct ubus_request_data *req, const char *method,
			struct blob_attr *msg)
{
	struct blob_attr *tb[__NOTIFY_MAX];

	blobmsg_parse(notify_policy, __NOTIFY_MAX, tb,
		      blob_data(msg), blob_len(msg));

	if (!tb[NOTIFY_RESPONSE])
		return UBUS_STATUS_INVALID_ARGUMENT;

	hostapd_ubus_obj_state(obj)->notify_response =
		blobmsg_get_u32(tb[NOTIFY_RESPONSE]);

	return UBUS_STATUS_OK;
}

enum {
	BTQ_ANSWER,
	__BTQ_MAX
};

static const struct blobmsg_policy btq_policy[__BTQ_MAX] = {
	[BTQ_ANSWER] = { "answer", BLOBMSG_TYPE_BOOL },
};

/* A subscriber that answers a BSS Transition Management Query itself, as an
 * EasyMesh agent does, needs hostapd to send no BTM Request of its own.
 * notify_response gives it that as well, but it also makes every probe,
 * authentication and association notification wait for the subscriber. */
static int
hostapd_bss_transition_query_answer(struct ubus_context *ctx,
				    struct ubus_object *obj,
				    struct ubus_request_data *req,
				    const char *method, struct blob_attr *msg)
{
	struct blob_attr *tb[__BTQ_MAX];

	blobmsg_parse(btq_policy, __BTQ_MAX, tb, blob_data(msg), blob_len(msg));

	if (!tb[BTQ_ANSWER])
		return UBUS_STATUS_INVALID_ARGUMENT;

	hostapd_ubus_obj_state(obj)->answer_bss_transition_query =
		blobmsg_get_bool(tb[BTQ_ANSWER]);

	return UBUS_STATUS_OK;
}

/* The flag belongs to the subscriber that set it. Once none is left, hostapd
 * answers a query again, and a later subscriber has to ask for it itself. */
static void
hostapd_bss_subscribe_cb(struct ubus_context *ctx, struct ubus_object *obj)
{
	if (!obj->has_subscribers)
		hostapd_ubus_obj_state(obj)->answer_bss_transition_query = false;
}

enum {
	DEL_CLIENT_ADDR,
	DEL_CLIENT_REASON,
	DEL_CLIENT_DEAUTH,
	DEL_CLIENT_BAN_TIME,
	DEL_CLIENT_BAN_STATUS,
	DEL_CLIENT_BAN_ONLY,
	DEL_CLIENT_DEAUTH_NOW,
	DEL_CLIENT_SILENT,
	__DEL_CLIENT_MAX
};

/* A station associates over one link of an AP MLD, and every affiliated link
 * can hold an entry for it while only the association link says where it is
 * listening. A ubus method of the AP MLD's object runs on the first link of
 * the AP MLD, which is not necessarily that link, so prefer
 * the link the station associated over: a frame sent from any other link is
 * transmitted on a channel the station is not on. Returns the BSS holding the
 * station, or `hapd` when no link has it. */
static struct hostapd_data *hostapd_ubus_sta_bss(struct hostapd_data *hapd,
						 const u8 *addr,
						 struct sta_info **sta)
{
#ifdef CONFIG_IEEE80211BE
	struct hostapd_data *link_bss, *any_bss = NULL;
	struct sta_info *any_sta = NULL;
#endif

	*sta = ap_get_sta(hapd, addr);

#ifdef CONFIG_IEEE80211BE
	if (!hapd->conf->mld_ap || !hapd->mld)
		return hapd;

	if (*sta) {
		if ((*sta)->mld_assoc_link_id == hapd->mld_link_id)
			return hapd;

		any_bss = hapd;
		any_sta = *sta;
	}

	for_each_mld_link(link_bss, hapd) {
		struct sta_info *link_sta;

		if (link_bss == hapd)
			continue;

		link_sta = ap_get_sta(link_bss, addr);
		if (!link_sta)
			continue;

		if (link_sta->mld_assoc_link_id == link_bss->mld_link_id) {
			*sta = link_sta;
			return link_bss;
		}

		if (!any_sta) {
			any_bss = link_bss;
			any_sta = link_sta;
		}
	}

	*sta = any_sta;
	return any_bss ? any_bss : hapd;
#else /* CONFIG_IEEE80211BE */
	return hapd;
#endif /* CONFIG_IEEE80211BE */
}

/*
 * A driver can hold a Disassociation for a station in power save until it
 * wakes, but send a Deauthentication at once, which the station then misses.
 */
#define HOSTAPD_UBUS_DEAUTH_DELAY 2

struct hostapd_ubus_deauth {
	struct dl_list list;
	struct hostapd_data *hapd;
	u8 addr[ETH_ALEN];
	u16 reason;
};

static DEFINE_DL_LIST(ubus_deauth_pending);

static bool hostapd_ubus_same_bss(struct hostapd_data *hapd1,
				  struct hostapd_data *hapd2)
{
#ifdef CONFIG_IEEE80211BE
	if (hostapd_is_ml_partner(hapd1, hapd2))
		return true;
#endif /* CONFIG_IEEE80211BE */

	return hapd1 == hapd2;
}

static struct hostapd_ubus_deauth *
hostapd_ubus_deauth_get(struct hostapd_data *hapd, const u8 *addr)
{
	struct hostapd_ubus_deauth *pending;

	if (!addr)
		return NULL;

	dl_list_for_each(pending, &ubus_deauth_pending,
			 struct hostapd_ubus_deauth, list)
		if (ether_addr_equal(pending->addr, addr) &&
		    hostapd_ubus_same_bss(pending->hapd, hapd))
			return pending;

	return NULL;
}

static void hostapd_ubus_deauth_timeout(void *eloop_data, void *user_ctx);

static void hostapd_ubus_deauth_free(struct hostapd_ubus_deauth *pending)
{
	eloop_cancel_timeout(hostapd_ubus_deauth_timeout, pending, NULL);
	dl_list_del(&pending->list);
	os_free(pending);
}

/*
 * A station that does not acknowledge the Disassociation stays in the
 * driver with its keys until the Deauthentication, so that frame goes
 * protected: a station with MFP drops an unprotected one.
 */
static void hostapd_ubus_deauth_mark(struct hostapd_data *hapd,
				     const u8 *addr, bool follows)
{
	struct sta_info *sta;

#ifdef CONFIG_IEEE80211BE
	if (hapd->conf->mld_ap && hapd->mld) {
		struct hostapd_data *link_bss;

		for_each_mld_link(link_bss, hapd) {
			sta = ap_get_sta(link_bss, addr);
			if (sta)
				sta->deauth_follows_disassoc = follows;
		}
		return;
	}
#endif /* CONFIG_IEEE80211BE */

	sta = ap_get_sta(hapd, addr);
	if (sta)
		sta->deauth_follows_disassoc = follows;
}

static void hostapd_ubus_deauth_cancel(struct hostapd_data *hapd,
				       const u8 *addr)
{
	struct hostapd_ubus_deauth *pending;

	pending = hostapd_ubus_deauth_get(hapd, addr);
	if (!pending)
		return;

	hostapd_ubus_deauth_mark(pending->hapd, pending->addr, false);
	hostapd_ubus_deauth_free(pending);
}

static void hostapd_ubus_deauth_flush(struct hostapd_data *hapd)
{
	struct hostapd_ubus_deauth *pending, *tmp;

	dl_list_for_each_safe(pending, tmp, &ubus_deauth_pending,
			      struct hostapd_ubus_deauth, list)
		if (pending->hapd == hapd)
			hostapd_ubus_deauth_free(pending);
}

static void hostapd_ubus_deauth_send(struct hostapd_data *hapd,
				     const u8 *addr, u16 reason)
{
	struct sta_info *sta;

	hapd = hostapd_ubus_sta_bss(hapd, addr, &sta);
	if (!sta || (sta->flags & WLAN_STA_ASSOC))
		return;

	hostapd_drv_sta_deauth(hapd, addr, reason);
	ap_sta_deauthenticate(hapd, sta, reason);
}

static void hostapd_ubus_deauth_timeout(void *eloop_data, void *user_ctx)
{
	struct hostapd_ubus_deauth *pending = eloop_data;

	dl_list_del(&pending->list);
	hostapd_ubus_deauth_send(pending->hapd, pending->addr, pending->reason);
	os_free(pending);
}

static void hostapd_ubus_deauth_queue(struct hostapd_data *hapd,
				      const u8 *addr, u16 reason)
{
	struct hostapd_ubus_deauth *pending;

	hostapd_ubus_deauth_cancel(hapd, addr);

	pending = os_zalloc(sizeof(*pending));
	if (pending) {
		pending->hapd = hapd;
		os_memcpy(pending->addr, addr, ETH_ALEN);
		pending->reason = reason;
		if (!eloop_register_timeout(HOSTAPD_UBUS_DEAUTH_DELAY, 0,
					    hostapd_ubus_deauth_timeout,
					    pending, NULL)) {
			dl_list_add_tail(&ubus_deauth_pending, &pending->list);
			hostapd_ubus_deauth_mark(hapd, addr, true);
			return;
		}
		os_free(pending);
	}

	hostapd_ubus_deauth_send(hapd, addr, reason);
}

static const struct blobmsg_policy del_policy[__DEL_CLIENT_MAX] = {
	[DEL_CLIENT_ADDR] = { "addr", BLOBMSG_TYPE_STRING },
	[DEL_CLIENT_REASON] = { "reason", BLOBMSG_TYPE_INT32 },
	[DEL_CLIENT_DEAUTH] = { "deauth", BLOBMSG_TYPE_INT8 },
	[DEL_CLIENT_BAN_TIME] = { "ban_time", BLOBMSG_TYPE_INT32 },
	[DEL_CLIENT_BAN_STATUS] = { "ban_status", BLOBMSG_TYPE_INT32 },
	[DEL_CLIENT_BAN_ONLY] = { "ban_only", BLOBMSG_TYPE_INT8 },
	[DEL_CLIENT_DEAUTH_NOW] = { "deauth_now", BLOBMSG_TYPE_INT8 },
	[DEL_CLIENT_SILENT] = { "silent", BLOBMSG_TYPE_INT8 },
};

static void
hostapd_bss_client_disconnect(struct hostapd_data *hapd, const u8 *addr,
			      int reason, bool deauth, bool deauth_now)
{
	const u8 bcast[ETH_ALEN] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	struct hostapd_ubus_deauth *pending;
	struct hostapd_data *sta_bss;
	struct sta_info *sta;

	sta_bss = hostapd_ubus_sta_bss(hapd, addr, &sta);
	pending = hostapd_ubus_deauth_get(sta_bss, addr);
	if (deauth && deauth_now) {
		/* The mark stays: the Deauthentication follows at once */
		if (pending)
			hostapd_ubus_deauth_free(pending);
	} else if (deauth && sta && (sta->flags & WLAN_STA_ASSOC)) {
		hostapd_drv_sta_disassoc(sta_bss, addr, reason);
		ap_sta_disassociate(sta_bss, sta, reason);
		hostapd_ubus_deauth_queue(sta_bss, addr, reason);
		return;
	} else if (deauth && pending) {
		/* The pending Deauthentication keeps its time and reason */
		return;
	}

	if (deauth)
		hostapd_drv_sta_deauth(sta_bss, addr, reason);
	else
		hostapd_drv_sta_disassoc(sta_bss, addr, reason);

	if (sta) {
		if (deauth)
			ap_sta_deauthenticate(sta_bss, sta, reason);
		else
			ap_sta_disassociate(sta_bss, sta, reason);
	} else if (memcmp(addr, bcast, ETH_ALEN) == 0) {
		hostapd_free_stas_all_links(hapd);
	}
}

/* The path of a disassociation that the driver reports: no frame goes */
static void
hostapd_bss_client_drop(struct hostapd_data *hapd, const u8 *addr)
{
	struct hostapd_data *sta_bss;
	struct sta_info *sta;

	if (is_broadcast_ether_addr(addr)) {
		hostapd_free_stas_all_links(hapd);
		return;
	}

	sta_bss = hostapd_ubus_sta_bss(hapd, addr, &sta);
	hostapd_notif_disassoc(sta_bss, addr);
}

static int
hostapd_bss_del_client(struct ubus_context *ctx, struct ubus_object *obj,
			struct ubus_request_data *req, const char *method,
			struct blob_attr *msg)
{
	struct blob_attr *tb[__DEL_CLIENT_MAX];
	struct hostapd_data *hapd = get_hapd_from_object(obj);
	bool deauth = false, deauth_now = false, silent = false, ban_only = false;
	int reason = WLAN_REASON_UNSPECIFIED;
	u32 ban_status = WLAN_STATUS_AP_UNABLE_TO_HANDLE_NEW_STA;
	u8 addr[ETH_ALEN];

	blobmsg_parse(del_policy, __DEL_CLIENT_MAX, tb, blob_data(msg), blob_len(msg));

	if (!tb[DEL_CLIENT_ADDR])
		return UBUS_STATUS_INVALID_ARGUMENT;

	if (hwaddr_aton(blobmsg_data(tb[DEL_CLIENT_ADDR]), addr))
		return UBUS_STATUS_INVALID_ARGUMENT;

	/* A ban answers the station with this Status Code, and 0 admits it. */
	if (tb[DEL_CLIENT_BAN_STATUS]) {
		ban_status = blobmsg_get_u32(tb[DEL_CLIENT_BAN_STATUS]);
		if (!ban_status || ban_status > 0xffff)
			return UBUS_STATUS_INVALID_ARGUMENT;
	}

	if (tb[DEL_CLIENT_REASON])
		reason = blobmsg_get_u32(tb[DEL_CLIENT_REASON]);

	if (tb[DEL_CLIENT_DEAUTH])
		deauth = blobmsg_get_bool(tb[DEL_CLIENT_DEAUTH]);

	if (tb[DEL_CLIENT_DEAUTH_NOW])
		deauth_now = blobmsg_get_bool(tb[DEL_CLIENT_DEAUTH_NOW]);

	if (tb[DEL_CLIENT_SILENT])
		silent = blobmsg_get_bool(tb[DEL_CLIENT_SILENT]);

	if (tb[DEL_CLIENT_BAN_ONLY])
		ban_only = blobmsg_get_bool(tb[DEL_CLIENT_BAN_ONLY]);

	if (silent && !ban_only)
		hostapd_bss_client_drop(hapd, addr);
	else if (!ban_only)
		hostapd_bss_client_disconnect(hapd, addr, reason, deauth,
					      deauth_now);

	if (tb[DEL_CLIENT_BAN_TIME])
		hostapd_bss_ban_client(hostapd_ubus_obj_state(obj), addr,
				       blobmsg_get_u32(tb[DEL_CLIENT_BAN_TIME]),
				       ban_status);

	return 0;
}

static int
hostapd_bss_list_bans(struct ubus_context *ctx, struct ubus_object *obj,
		      struct ubus_request_data *req, const char *method,
		      struct blob_attr *msg)
{
	struct ubus_banned_client *ban;
	void *c;

	blob_buf_init(&b, 0);
	c = blobmsg_open_array(&b, "clients");
	avl_for_each_element(&hostapd_ubus_obj_state(obj)->banned, ban, avl)
		blobmsg_add_macaddr(&b, NULL, ban->addr);
	blobmsg_close_array(&b, c);
	ubus_send_reply(ctx, req, b.head);

	return 0;
}

static struct hostapd_data *
hostapd_ubus_link_hapd(struct ubus_object *obj, int link_id)
{
#ifdef CONFIG_IEEE80211BE
	struct hostapd_ubus_mld *umld;
	unsigned int i;

	if (!hostapd_ubus_obj_state(obj)->mld)
		return NULL;

	umld = container_of(hostapd_ubus_obj_state(obj), struct hostapd_ubus_mld, ubus);
	for (i = 0; i < MAX_NUM_MLD_LINKS; i++)
		if (umld->links[i] && umld->links[i]->mld_link_id == link_id)
			return umld->links[i];
#endif /* CONFIG_IEEE80211BE */

	return NULL;
}

#ifdef CONFIG_WPS
enum {
	WPS_LINK_ID,
	__WPS_LINK_MAX
};

static const struct blobmsg_policy wps_link_policy[__WPS_LINK_MAX] = {
	[WPS_LINK_ID] = { "link_id", BLOBMSG_TYPE_INT32 },
};

/* Each link of an AP MLD is a BSS of its own, and with wps_independent the
 * push button reaches the BSS it is pressed on alone. */
static struct hostapd_data *
hostapd_ubus_wps_hapd(struct ubus_object *obj, struct blob_attr *msg)
{
	struct blob_attr *tb[__WPS_LINK_MAX];

	blobmsg_parse(wps_link_policy, __WPS_LINK_MAX, tb, blob_data(msg), blob_len(msg));

	if (!tb[WPS_LINK_ID])
		return get_hapd_from_object(obj);

	return hostapd_ubus_link_hapd(obj, blobmsg_get_u32(tb[WPS_LINK_ID]));
}

static int
hostapd_bss_wps_start(struct ubus_context *ctx, struct ubus_object *obj,
			struct ubus_request_data *req, const char *method,
			struct blob_attr *msg)
{
	struct hostapd_data *hapd = hostapd_ubus_wps_hapd(obj, msg);
	int rc;

	if (!hapd)
		return UBUS_STATUS_NOT_FOUND;

	rc = hostapd_wps_button_pushed(hapd, NULL);

	if (rc != 0)
		return UBUS_STATUS_NOT_SUPPORTED;

	return 0;
}


static const char * pbc_status_enum_str(enum pbc_status status)
{
	switch (status) {
	case WPS_PBC_STATUS_DISABLE:
		return "Disabled";
	case WPS_PBC_STATUS_ACTIVE:
		return "Active";
	case WPS_PBC_STATUS_TIMEOUT:
		return "Timed-out";
	case WPS_PBC_STATUS_OVERLAP:
		return "Overlap";
	default:
		return "Unknown";
	}
}

static int
hostapd_bss_wps_status(struct ubus_context *ctx, struct ubus_object *obj,
			struct ubus_request_data *req, const char *method,
			struct blob_attr *msg)
{
	struct hostapd_data *hapd = get_hapd_from_object(obj);

	blob_buf_init(&b, 0);

	blobmsg_add_string(&b, "pbc_status", pbc_status_enum_str(hapd->wps_stats.pbc_status));
	blobmsg_add_string(&b, "last_wps_result",
			   (hapd->wps_stats.status == WPS_STATUS_SUCCESS ?
			    "Success":
			    (hapd->wps_stats.status == WPS_STATUS_FAILURE ?
			     "Failed" : "None")));

	/* If status == Failure - Add possible Reasons */
	if(hapd->wps_stats.status == WPS_STATUS_FAILURE &&
	   hapd->wps_stats.failure_reason > 0)
		blobmsg_add_string(&b, "reason", wps_ei_str(hapd->wps_stats.failure_reason));

	if (hapd->wps_stats.status)
		blobmsg_printf(&b, "peer_address", MACSTR, MAC2STR(hapd->wps_stats.peer_addr));

	ubus_send_reply(ctx, req, b.head);

	return 0;
}

static int
hostapd_bss_wps_cancel(struct ubus_context *ctx, struct ubus_object *obj,
			struct ubus_request_data *req, const char *method,
			struct blob_attr *msg)
{
	struct hostapd_data *hapd = hostapd_ubus_wps_hapd(obj, msg);
	int rc;

	if (!hapd)
		return UBUS_STATUS_NOT_FOUND;

	rc = hostapd_wps_cancel(hapd);

	if (rc != 0)
		return UBUS_STATUS_NOT_SUPPORTED;

	return 0;
}
#endif /* CONFIG_WPS */

static int
hostapd_bss_update_beacon(struct ubus_context *ctx, struct ubus_object *obj,
			struct ubus_request_data *req, const char *method,
			struct blob_attr *msg)
{
	struct hostapd_data *hapd = get_hapd_from_object(obj);

	if (ieee802_11_update_beacon(hapd))
		return UBUS_STATUS_NOT_SUPPORTED;

	return 0;
}

enum {
	CONFIG_IFACE,
	CONFIG_FILE,
	__CONFIG_MAX
};

enum {
	CSA_FREQ,
	CSA_BCN_COUNT,
	CSA_CENTER_FREQ1,
	CSA_CENTER_FREQ2,
	CSA_BANDWIDTH,
	CSA_SEC_CHANNEL_OFFSET,
	CSA_HT,
	CSA_VHT,
	CSA_HE,
	CSA_BLOCK_TX,
	CSA_FORCE,
	__CSA_MAX
};

static const struct blobmsg_policy csa_policy[__CSA_MAX] = {
	[CSA_FREQ] = { "freq", BLOBMSG_TYPE_INT32 },
	[CSA_BCN_COUNT] = { "bcn_count", BLOBMSG_TYPE_INT32 },
	[CSA_CENTER_FREQ1] = { "center_freq1", BLOBMSG_TYPE_INT32 },
	[CSA_CENTER_FREQ2] = { "center_freq2", BLOBMSG_TYPE_INT32 },
	[CSA_BANDWIDTH] = { "bandwidth", BLOBMSG_TYPE_INT32 },
	[CSA_SEC_CHANNEL_OFFSET] = { "sec_channel_offset", BLOBMSG_TYPE_INT32 },
	[CSA_HT] = { "ht", BLOBMSG_TYPE_BOOL },
	[CSA_VHT] = { "vht", BLOBMSG_TYPE_BOOL },
	[CSA_HE] = { "he", BLOBMSG_TYPE_BOOL },
	[CSA_BLOCK_TX] = { "block_tx", BLOBMSG_TYPE_BOOL },
	[CSA_FORCE] = { "force", BLOBMSG_TYPE_BOOL },
};


static void switch_chan_fallback_cb(void *eloop_data, void *user_ctx)
{
	struct hostapd_iface *iface = eloop_data;
	struct hostapd_freq_params *freq_params = user_ctx;

	hostapd_switch_channel_fallback(iface, freq_params);
}

#ifdef NEED_AP_MLME
static bool
hostapd_switch_chan_keeps_block(struct hostapd_iface *iface,
				const struct hostapd_freq_params *params,
				int conf_bandwidth)
{
	int conf_center_freq1 = iface->freq +
		5 * (hostapd_get_oper_centr_freq_seg0_idx(iface->conf) -
		     iface->conf->channel);

	return params->bandwidth == conf_bandwidth &&
	       params->center_freq1 == conf_center_freq1;
}

static bool
hostapd_switch_chan_punct_valid(const struct hostapd_freq_params *params)
{
	int start_freq = params->center_freq1 - params->bandwidth / 2;

	if (!params->eht_enabled)
		return false;

	if (params->freq < start_freq ||
	    params->freq >= start_freq + params->bandwidth)
		return false;

	return is_punct_bitmap_valid(params->bandwidth,
				     (params->freq - start_freq) / 20,
				     params->punct_bitmap);
}

static int
hostapd_switch_chan(struct ubus_context *ctx, struct ubus_object *obj,
		    struct ubus_request_data *req, const char *method,
		    struct blob_attr *msg)
{
	struct blob_attr *tb[__CSA_MAX];
	struct hostapd_data *hapd = get_hapd_from_object(obj);
	struct hostapd_config *iconf = hapd->iface->conf;
	struct hostapd_freq_params *freq_params;
	struct hostapd_hw_modes *mode = hapd->iface->current_mode;
	struct csa_settings css = {
		.freq_params = {
			.ht_enabled = iconf->ieee80211n,
			.vht_enabled = iconf->ieee80211ac,
			.he_enabled = iconf->ieee80211ax,
			.sec_channel_offset = iconf->secondary_channel,
		}
	};
	u8 chwidth = hostapd_get_oper_chwidth(iconf);
	u32 vht_capab_160 = iconf->vht_capab_160;
	struct hostapd_channel_info info;
	int conf_bandwidth;
	u8 seg0 = 0, seg1 = 0;
	int ret = UBUS_STATUS_OK;
	int i;

	blobmsg_parse(csa_policy, __CSA_MAX, tb, blob_data(msg), blob_len(msg));

	if (!tb[CSA_FREQ])
		return UBUS_STATUS_INVALID_ARGUMENT;

	switch (chwidth) {
	case CONF_OPER_CHWIDTH_USE_HT:
		if (iconf->secondary_channel)
			css.freq_params.bandwidth = 40;
		else
			css.freq_params.bandwidth = 20;
		break;
	case CONF_OPER_CHWIDTH_160MHZ:
		css.freq_params.bandwidth = 160;
		break;
	case CONF_OPER_CHWIDTH_320MHZ:
		css.freq_params.bandwidth = 320;
		break;
	default:
		css.freq_params.bandwidth = 80;
		break;
	}
	conf_bandwidth = css.freq_params.bandwidth;

	css.freq_params.freq = blobmsg_get_u32(tb[CSA_FREQ]);

#define SET_CSA_SETTING(name, field, type) \
	do { \
		if (tb[name]) \
			css.field = blobmsg_get_ ## type(tb[name]); \
	} while(0)

	SET_CSA_SETTING(CSA_BCN_COUNT, cs_count, u32);
	SET_CSA_SETTING(CSA_CENTER_FREQ1, freq_params.center_freq1, u32);
	SET_CSA_SETTING(CSA_CENTER_FREQ2, freq_params.center_freq2, u32);
	SET_CSA_SETTING(CSA_BANDWIDTH, freq_params.bandwidth, u32);
	SET_CSA_SETTING(CSA_SEC_CHANNEL_OFFSET, freq_params.sec_channel_offset, u32);
	SET_CSA_SETTING(CSA_HT, freq_params.ht_enabled, bool);
	SET_CSA_SETTING(CSA_VHT, freq_params.vht_enabled, bool);
	SET_CSA_SETTING(CSA_HE, freq_params.he_enabled, bool);
	SET_CSA_SETTING(CSA_BLOCK_TX, block_tx, bool);
	css.freq_params.eht_enabled = iconf->ieee80211be &&
				      css.freq_params.he_enabled;

	css.freq_params.channel = hostapd_hw_get_channel(hapd, css.freq_params.freq);
	if (!css.freq_params.channel)
		return UBUS_STATUS_NOT_SUPPORTED;

	switch (css.freq_params.bandwidth) {
	case 320:
		chwidth = CONF_OPER_CHWIDTH_320MHZ;
		break;
	case 160:
		chwidth = CONF_OPER_CHWIDTH_160MHZ;
		break;
	case 80:
		chwidth = css.freq_params.center_freq2 ? CONF_OPER_CHWIDTH_80P80MHZ : CONF_OPER_CHWIDTH_80MHZ;
		break;
	default:
		chwidth = CONF_OPER_CHWIDTH_USE_HT;
		break;
	}

	if (css.freq_params.center_freq1 &&
	    ieee80211_freq_to_chan(css.freq_params.center_freq1, &seg0) == NUM_HOSTAPD_MODES)
		return UBUS_STATUS_INVALID_ARGUMENT;
	if (css.freq_params.center_freq2 &&
	    ieee80211_freq_to_chan(css.freq_params.center_freq2, &seg1) == NUM_HOSTAPD_MODES)
		return UBUS_STATUS_INVALID_ARGUMENT;

	/*
	 * wifi-scripts leave the 160 MHz VHT capabilities out of the
	 * configuration of a radio set up narrower than 160 MHz, so that it
	 * does not advertise them at the narrower width. For a switch to 160
	 * or 80+80 MHz take those of the hardware, as a configuration at
	 * 160 MHz does: the end of the switch applies them, and a switch to a
	 * narrower width clears them again.
	 */
	if ((chwidth == CONF_OPER_CHWIDTH_160MHZ ||
	     chwidth == CONF_OPER_CHWIDTH_80P80MHZ) && mode &&
	    !(vht_capab_160 & VHT_CAP_SUPP_CHAN_WIDTH_MASK))
		vht_capab_160 = mode->vht_capab & VHT_CAP_160MHZ;

	info = (struct hostapd_channel_info) {
		.mode = iconf->hw_mode,
		.freq = css.freq_params.freq,
		.channel = css.freq_params.channel,
		.edmg.enabled = iconf->enable_edmg,
		.edmg.channel = iconf->edmg_channel,
		.ht.enabled = css.freq_params.ht_enabled,
		.vht.enabled = css.freq_params.vht_enabled,
		.he.enabled = css.freq_params.he_enabled,
		.eht.enabled = css.freq_params.eht_enabled,
		.ht.sec_channel_offset = css.freq_params.sec_channel_offset,
		.oper_chwidth = chwidth,
		.center_segment0 = seg0,
		.center_segment1 = seg1,
		.vht.caps = iconf->vht_capab | vht_capab_160,
		.he.cap = mode ? &mode->he_capab[IEEE80211_MODE_AP] : NULL,
		.eht.cap = mode ? &mode->eht_capab[IEEE80211_MODE_AP] : NULL,
		.eht.punct_bitmap = hostapd_get_punct_bitmap(hapd, false),
	};
	if (hostapd_set_freq_params(&css.freq_params, &info))
		return UBUS_STATUS_INVALID_ARGUMENT;

	if (css.freq_params.punct_bitmap &&
	    !hostapd_switch_chan_keeps_block(hapd->iface, &css.freq_params,
					     conf_bandwidth)) {
		info.eht.punct_bitmap = 0;
		if (hostapd_set_freq_params(&css.freq_params, &info))
			return UBUS_STATUS_INVALID_ARGUMENT;
	}

	if (css.freq_params.punct_bitmap &&
	    !hostapd_switch_chan_punct_valid(&css.freq_params))
		return UBUS_STATUS_INVALID_ARGUMENT;

	for (i = 0; i < hapd->iface->num_bss && !ret; i++) {
		struct hostapd_data *bss = hapd->iface->bss[i];

		if (hostapd_switch_channel(bss, &css) != 0)
			ret = UBUS_STATUS_NOT_SUPPORTED;
	}

	if (!ret || !tb[CSA_FORCE] || !blobmsg_get_bool(tb[CSA_FORCE])) {
		if (!ret)
			iconf->vht_capab_160 = vht_capab_160;
		return ret;
	}

	iconf->vht_capab_160 = vht_capab_160;
	freq_params = malloc(sizeof(*freq_params));
	memcpy(freq_params, &css.freq_params, sizeof(*freq_params));
	eloop_register_timeout(0, 1, switch_chan_fallback_cb,
			       hapd->iface, freq_params);

	return 0;
#undef SET_CSA_SETTING
}
#endif

enum {
	VENDOR_ELEMENTS,
	__VENDOR_ELEMENTS_MAX
};

static const struct blobmsg_policy ve_policy[__VENDOR_ELEMENTS_MAX] = {
	/* vendor elements are provided as hex-string */
	[VENDOR_ELEMENTS] = { "vendor_elements", BLOBMSG_TYPE_STRING },
};

static int
hostapd_vendor_elements(struct ubus_context *ctx, struct ubus_object *obj,
			struct ubus_request_data *req, const char *method,
			struct blob_attr *msg)
{
	struct blob_attr *tb[__VENDOR_ELEMENTS_MAX];
	struct hostapd_data *hapd = get_hapd_from_object(obj);
	struct hostapd_bss_config *bss = hapd->conf;
	struct wpabuf *elems;
	const char *pos;
	size_t len;

	blobmsg_parse(ve_policy, __VENDOR_ELEMENTS_MAX, tb,
		      blob_data(msg), blob_len(msg));

	if (!tb[VENDOR_ELEMENTS])
		return UBUS_STATUS_INVALID_ARGUMENT;

	pos = blobmsg_data(tb[VENDOR_ELEMENTS]);
	len = os_strlen(pos);
	if (len & 0x01)
			return UBUS_STATUS_INVALID_ARGUMENT;

	len /= 2;
	if (len == 0) {
		wpabuf_free(bss->vendor_elements);
		bss->vendor_elements = NULL;
		return 0;
	}

	elems = wpabuf_alloc(len);
	if (elems == NULL)
		return 1;

	if (hexstr2bin(pos, wpabuf_put(elems, len), len)) {
		wpabuf_free(elems);
		return UBUS_STATUS_INVALID_ARGUMENT;
	}

	wpabuf_free(bss->vendor_elements);
	bss->vendor_elements = elems;

	/* update beacons if vendor elements were set successfully */
	if (ieee802_11_update_beacons(hapd->iface) != 0)
		return UBUS_STATUS_NOT_SUPPORTED;
	return UBUS_STATUS_OK;
}

#ifdef CONFIG_ROBUST_AV
enum {
	DSCP_REQ_ADDR,
	DSCP_REQ_ELEMENTS,
	DSCP_REQ_RESET,
	__DSCP_REQ_MAX
};

static const struct blobmsg_policy dscp_req_policy[__DSCP_REQ_MAX] = {
	[DSCP_REQ_ADDR] = { "addr", BLOBMSG_TYPE_STRING },
	[DSCP_REQ_ELEMENTS] = { "elements", BLOBMSG_TYPE_STRING },
	[DSCP_REQ_RESET] = { "reset", BLOBMSG_TYPE_BOOL },
};

static int
hostapd_dscp_policy_request(struct ubus_context *ctx, struct ubus_object *obj,
			    struct ubus_request_data *req, const char *method,
			    struct blob_attr *msg)
{
	struct blob_attr *tb[__DSCP_REQ_MAX];
	struct hostapd_data *hapd = get_hapd_from_object(obj);
	struct sta_info *sta;
	const char *hex;
	u8 addr[ETH_ALEN];
	u8 *elems;
	size_t len;
	bool reset;
	int ret;

	blobmsg_parse(dscp_req_policy, __DSCP_REQ_MAX, tb,
		      blob_data(msg), blob_len(msg));

	if (!tb[DSCP_REQ_ADDR] || !tb[DSCP_REQ_ELEMENTS] ||
	    hwaddr_aton(blobmsg_data(tb[DSCP_REQ_ADDR]), addr))
		return UBUS_STATUS_INVALID_ARGUMENT;

	hex = blobmsg_data(tb[DSCP_REQ_ELEMENTS]);
	len = os_strlen(hex);
	if (len & 1)
		return UBUS_STATUS_INVALID_ARGUMENT;
	len /= 2;

	reset = tb[DSCP_REQ_RESET] && blobmsg_get_bool(tb[DSCP_REQ_RESET]);

	hapd = hostapd_ubus_sta_bss(hapd, addr, &sta);
	if (!sta)
		return UBUS_STATUS_NOT_FOUND;

	elems = os_malloc(len + 1);
	if (!elems)
		return UBUS_STATUS_UNKNOWN_ERROR;

	if (hexstr2bin(hex, elems, len)) {
		os_free(elems);
		return UBUS_STATUS_INVALID_ARGUMENT;
	}

	ret = hostapd_send_dscp_policy_request_raw(hapd, sta, reset, elems,
						   len);
	os_free(elems);

	if (ret == -EOPNOTSUPP)
		return UBUS_STATUS_NOT_SUPPORTED;
	if (ret == -EINVAL)
		return UBUS_STATUS_INVALID_ARGUMENT;
	if (ret < 0)
		return UBUS_STATUS_UNKNOWN_ERROR;

	blob_buf_init(&b, 0);
	blobmsg_add_u32(&b, "dialog_token", ret);
	ubus_send_reply(ctx, req, b.head);

	return UBUS_STATUS_OK;
}

/* Without a type, so that a list of another type is refused and not left out */
static const struct blobmsg_policy robust_av_disallow_policy[__HOSTAPD_ROBUST_AV_MAX] = {
	[HOSTAPD_ROBUST_AV_MSCS] = { "mscs", BLOBMSG_TYPE_UNSPEC },
	[HOSTAPD_ROBUST_AV_SCS] = { "scs", BLOBMSG_TYPE_UNSPEC },
};

/* Returns: the addresses of the list as one array, or NULL for an empty list */
static int
hostapd_robust_av_list_parse(struct blob_attr *attr, u8 **list, size_t *num)
{
	struct blob_attr *cur;
	size_t n = 0;
	int rem;

	*list = NULL;
	*num = 0;
	if (!attr)
		return 0;

	if (blobmsg_type(attr) != BLOBMSG_TYPE_ARRAY)
		return -1;

	blobmsg_for_each_attr(cur, attr, rem) {
		if (blobmsg_type(cur) != BLOBMSG_TYPE_STRING)
			return -1;
		n++;
	}

	if (!n)
		return 0;

	*list = os_calloc(n, ETH_ALEN);
	if (!*list)
		return -1;

	blobmsg_for_each_attr(cur, attr, rem) {
		if (hwaddr_aton(blobmsg_data(cur), *list + *num * ETH_ALEN)) {
			os_free(*list);
			*list = NULL;
			*num = 0;
			return -1;
		}
		(*num)++;
	}

	return 0;
}

static void
hostapd_robust_av_list_set(struct hostapd_data *hapd,
			   enum hostapd_robust_av_kind kind,
			   const u8 *list, size_t num)
{
	struct hostapd_ubus_bss *ubus = &hapd->ubus;

	os_free(ubus->robust_av_disallow[kind]);
	ubus->robust_av_disallow[kind] = num ?
		os_memdup(list, num * ETH_ALEN) : NULL;
	ubus->robust_av_disallow_num[kind] =
		ubus->robust_av_disallow[kind] ? num : 0;
}

/* EasyMesh 6.1, 20.2.4: the MSCS and SCS Disallowed STA Lists of a BSS */
static int
hostapd_robust_av_disallow(struct ubus_context *ctx, struct ubus_object *obj,
			   struct ubus_request_data *req, const char *method,
			   struct blob_attr *msg)
{
	struct blob_attr *tb[__HOSTAPD_ROBUST_AV_MAX];
	struct hostapd_data *hapd = get_hapd_from_object(obj);
	u8 *list[__HOSTAPD_ROBUST_AV_MAX] = {};
	size_t num[__HOSTAPD_ROBUST_AV_MAX];
	int ret = UBUS_STATUS_OK;
	int i;

	blobmsg_parse(robust_av_disallow_policy, __HOSTAPD_ROBUST_AV_MAX, tb,
		      blob_data(msg), blob_len(msg));

	for (i = 0; i < __HOSTAPD_ROBUST_AV_MAX; i++) {
		if (hostapd_robust_av_list_parse(tb[i], &list[i], &num[i])) {
			ret = UBUS_STATUS_INVALID_ARGUMENT;
			goto out;
		}
	}

	for (i = 0; i < __HOSTAPD_ROBUST_AV_MAX; i++) {
#ifdef CONFIG_IEEE80211BE
		if (hostapd_ubus_obj_state(obj)->mld) {
			struct hostapd_data *link_bss;

			for_each_mld_link(link_bss, hapd)
				hostapd_robust_av_list_set(link_bss, i, list[i],
							   num[i]);
			continue;
		}
#endif /* CONFIG_IEEE80211BE */
		hostapd_robust_av_list_set(hapd, i, list[i], num[i]);
	}

out:
	for (i = 0; i < __HOSTAPD_ROBUST_AV_MAX; i++)
		os_free(list[i]);

	return ret;
}

enum {
	ROBUST_AV_CONF_ADDR,
	ROBUST_AV_CONF_CLIENT,
	ROBUST_AV_CONF_KIND,
	ROBUST_AV_CONF_ELEMENT,
	__ROBUST_AV_CONF_MAX
};

static const struct blobmsg_policy robust_av_conf_policy[__ROBUST_AV_CONF_MAX] = {
	[ROBUST_AV_CONF_ADDR] = { "addr", BLOBMSG_TYPE_STRING },
	[ROBUST_AV_CONF_CLIENT] = { "client", BLOBMSG_TYPE_STRING },
	[ROBUST_AV_CONF_KIND] = { "kind", BLOBMSG_TYPE_STRING },
	[ROBUST_AV_CONF_ELEMENT] = { "element", BLOBMSG_TYPE_STRING },
};

static int
hostapd_robust_av_kind_parse(struct blob_attr *attr,
			     enum hostapd_robust_av_kind *kind)
{
	const char *name = blobmsg_get_string(attr);

	if (!os_strcmp(name, "scs"))
		*kind = HOSTAPD_ROBUST_AV_SCS;
	else if (!os_strcmp(name, "mscs"))
		*kind = HOSTAPD_ROBUST_AV_MSCS;
	else
		return -1;

	return 0;
}

/*
 * EasyMesh 6.1, 20.2.4: an SCS or MSCS rule of the Controller for a station,
 * the peer itself or a host behind the 4-address peer. Replies the status
 * code of the driver, or busy where the SCSID belongs to a request of the
 * station.
 */
static int
hostapd_robust_av_configure_call(struct ubus_context *ctx,
				 struct ubus_object *obj,
				 struct ubus_request_data *req,
				 const char *method, struct blob_attr *msg)
{
	struct blob_attr *tb[__ROBUST_AV_CONF_MAX];
	struct hostapd_data *hapd = get_hapd_from_object(obj);
	enum hostapd_robust_av_kind kind;
	struct sta_info *sta;
	u8 addr[ETH_ALEN], client[ETH_ALEN];
	const char *hex;
	u8 *elem;
	size_t len;
	u16 status;
	int ret;

	blobmsg_parse(robust_av_conf_policy, __ROBUST_AV_CONF_MAX, tb,
		      blob_data(msg), blob_len(msg));

	if (!tb[ROBUST_AV_CONF_ADDR] || !tb[ROBUST_AV_CONF_KIND] ||
	    !tb[ROBUST_AV_CONF_ELEMENT] ||
	    hwaddr_aton(blobmsg_data(tb[ROBUST_AV_CONF_ADDR]), addr) ||
	    hostapd_robust_av_kind_parse(tb[ROBUST_AV_CONF_KIND], &kind))
		return UBUS_STATUS_INVALID_ARGUMENT;

	if (tb[ROBUST_AV_CONF_CLIENT] &&
	    (hwaddr_aton(blobmsg_data(tb[ROBUST_AV_CONF_CLIENT]), client) ||
	     is_zero_ether_addr(client) || is_multicast_ether_addr(client)))
		return UBUS_STATUS_INVALID_ARGUMENT;

	hex = blobmsg_data(tb[ROBUST_AV_CONF_ELEMENT]);
	len = os_strlen(hex);
	if (!len || (len & 1))
		return UBUS_STATUS_INVALID_ARGUMENT;
	len /= 2;

	elem = os_malloc(len);
	if (!elem)
		return UBUS_STATUS_UNKNOWN_ERROR;

	if (hexstr2bin(hex, elem, len)) {
		os_free(elem);
		return UBUS_STATUS_INVALID_ARGUMENT;
	}

	hapd = hostapd_ubus_sta_bss(hapd, addr, &sta);
	ret = hostapd_robust_av_configure(hapd, addr,
					  tb[ROBUST_AV_CONF_CLIENT] ? client : NULL,
					  kind, elem, len, &status);
	os_free(elem);

	if (ret == -ENOENT)
		return UBUS_STATUS_NOT_FOUND;
	if (ret == -EINVAL)
		return UBUS_STATUS_INVALID_ARGUMENT;
	if (ret == -EOPNOTSUPP)
		return UBUS_STATUS_NOT_SUPPORTED;
	if (ret < 0 && ret != -EBUSY)
		return UBUS_STATUS_UNKNOWN_ERROR;

	blob_buf_init(&b, 0);
	if (ret == -EBUSY)
		blobmsg_add_u8(&b, "busy", 1);
	else
		blobmsg_add_u32(&b, "status", status);
	ubus_send_reply(ctx, req, b.head);

	return UBUS_STATUS_OK;
}

bool hostapd_ubus_robust_av_disallowed(struct hostapd_data *hapd,
				       enum hostapd_robust_av_kind kind,
				       const u8 *addr)
{
	struct hostapd_ubus_bss *ubus = &hapd->ubus;
	size_t i;

	for (i = 0; i < ubus->robust_av_disallow_num[kind]; i++)
		if (ether_addr_equal(ubus->robust_av_disallow[kind] +
				     i * ETH_ALEN, addr))
			return true;

	return false;
}

#endif /* CONFIG_ROBUST_AV */

static void
hostapd_rrm_print_nr(struct hostapd_neighbor_entry *nr)
{
	char *str;

	blobmsg_printf(&b, "", MACSTR, MAC2STR(nr->bssid));

	str = blobmsg_alloc_string_buffer(&b, "", nr->ssid.ssid_len + 1);
	memcpy(str, nr->ssid.ssid, nr->ssid.ssid_len);
	str[nr->ssid.ssid_len] = 0;
	blobmsg_add_string_buffer(&b);

	blobmsg_add_hex(&b, "", wpabuf_head_u8(nr->nr), wpabuf_len(nr->nr));
}

enum {
	BSS_MGMT_EN_NEIGHBOR,
	BSS_MGMT_EN_BEACON,
	BSS_MGMT_EN_LINK_MEASUREMENT,
#ifdef CONFIG_WNM_AP
	BSS_MGMT_EN_BSS_TRANSITION,
#endif
	__BSS_MGMT_EN_MAX
};

static bool
__hostapd_bss_mgmt_enable_f(struct hostapd_data *hapd, int flag)
{
	struct hostapd_bss_config *bss = hapd->conf;
	uint32_t flags;

	switch (flag) {
	case BSS_MGMT_EN_NEIGHBOR:
		if (bss->radio_measurements[0] &
		    WLAN_RRM_CAPS_NEIGHBOR_REPORT)
			return false;

		bss->radio_measurements[0] |=
			WLAN_RRM_CAPS_NEIGHBOR_REPORT;
		hostapd_neighbor_set_own_report(hapd);
		return true;
	case BSS_MGMT_EN_BEACON:
		flags = WLAN_RRM_CAPS_BEACON_REPORT_PASSIVE |
			WLAN_RRM_CAPS_BEACON_REPORT_ACTIVE |
			WLAN_RRM_CAPS_BEACON_REPORT_TABLE;

		if ((bss->radio_measurements[0] & flags) == flags)
			return false;

		bss->radio_measurements[0] |= (u8) flags;
		return true;
	case BSS_MGMT_EN_LINK_MEASUREMENT:
		flags = WLAN_RRM_CAPS_LINK_MEASUREMENT;

		if ((bss->radio_measurements[0] & flags) == flags)
			return false;

		bss->radio_measurements[0] |= (u8) flags;
		return true;
#ifdef CONFIG_WNM_AP
	case BSS_MGMT_EN_BSS_TRANSITION:
		if (bss->bss_transition)
			return false;

		bss->bss_transition = 1;
		return true;
#endif
	}

	return false;
}

static void
__hostapd_bss_mgmt_enable(struct hostapd_data *hapd, uint32_t flags)
{
	bool update = false;
	int i;

	for (i = 0; i < __BSS_MGMT_EN_MAX; i++) {
		if (!(flags & (1 << i)))
			continue;

		update |= __hostapd_bss_mgmt_enable_f(hapd, i);
	}

	if (update)
		ieee802_11_update_beacons(hapd->iface);
}

static void
hostapd_ubus_mgmt_enable(struct ubus_object *obj, struct hostapd_data *hapd,
			 uint32_t flags)
{
#ifdef CONFIG_IEEE80211BE
	if (hostapd_ubus_obj_state(obj)->mld) {
		struct hostapd_data *link_bss;

		hostapd_ubus_obj_state(obj)->mgmt_flags |= flags;
		for_each_mld_link(link_bss, hapd)
			__hostapd_bss_mgmt_enable(link_bss, flags);
		return;
	}
#endif /* CONFIG_IEEE80211BE */

	__hostapd_bss_mgmt_enable(hapd, flags);
}


static const struct blobmsg_policy bss_mgmt_enable_policy[__BSS_MGMT_EN_MAX] = {
	[BSS_MGMT_EN_NEIGHBOR] = { "neighbor_report", BLOBMSG_TYPE_BOOL },
	[BSS_MGMT_EN_BEACON] = { "beacon_report", BLOBMSG_TYPE_BOOL },
	[BSS_MGMT_EN_LINK_MEASUREMENT] = { "link_measurement", BLOBMSG_TYPE_BOOL },
#ifdef CONFIG_WNM_AP
	[BSS_MGMT_EN_BSS_TRANSITION] = { "bss_transition", BLOBMSG_TYPE_BOOL },
#endif
};

static int
hostapd_bss_mgmt_enable(struct ubus_context *ctx, struct ubus_object *obj,
		   struct ubus_request_data *req, const char *method,
		   struct blob_attr *msg)

{
	struct hostapd_data *hapd = get_hapd_from_object(obj);
	struct blob_attr *tb[__BSS_MGMT_EN_MAX];
	uint32_t flags = 0;
	int i;

	blobmsg_parse(bss_mgmt_enable_policy, __BSS_MGMT_EN_MAX, tb, blob_data(msg), blob_len(msg));

	for (i = 0; i < ARRAY_SIZE(tb); i++) {
		if (!tb[i] || !blobmsg_get_bool(tb[i]))
			continue;

		flags |= (1 << i);
	}

	hostapd_ubus_mgmt_enable(obj, hapd, flags);

	return 0;
}


static void
hostapd_rrm_nr_enable(struct ubus_object *obj, struct hostapd_data *hapd)
{
	hostapd_ubus_mgmt_enable(obj, hapd, 1 << BSS_MGMT_EN_NEIGHBOR);
}

static int
hostapd_rrm_nr_get_own(struct ubus_context *ctx, struct ubus_object *obj,
		       struct ubus_request_data *req, const char *method,
		       struct blob_attr *msg)
{
	struct hostapd_data *hapd = get_hapd_from_object(obj);
	struct hostapd_neighbor_entry *nr;
	void *c;

	hostapd_rrm_nr_enable(obj, hapd);

	nr = hostapd_neighbor_get(hapd, hapd->own_addr, NULL);
	if (!nr)
		return UBUS_STATUS_NOT_FOUND;

	blob_buf_init(&b, 0);

	c = blobmsg_open_array(&b, "value");
	hostapd_rrm_print_nr(nr);
	blobmsg_close_array(&b, c);

	ubus_send_reply(ctx, req, b.head);

	return 0;
}

static int
hostapd_rrm_nr_list(struct ubus_context *ctx, struct ubus_object *obj,
		    struct ubus_request_data *req, const char *method,
		    struct blob_attr *msg)
{
	struct hostapd_data *hapd = get_hapd_from_object(obj);
	struct hostapd_neighbor_entry *nr;
	void *c;

	hostapd_rrm_nr_enable(obj, hapd);
	blob_buf_init(&b, 0);

	c = blobmsg_open_array(&b, "list");
	dl_list_for_each(nr, &hapd->nr_db, struct hostapd_neighbor_entry, list) {
		void *cur;

		if (!memcmp(nr->bssid, hapd->own_addr, ETH_ALEN))
			continue;

		cur = blobmsg_open_array(&b, NULL);
		hostapd_rrm_print_nr(nr);
		blobmsg_close_array(&b, cur);
	}
	blobmsg_close_array(&b, c);

	ubus_send_reply(ctx, req, b.head);

	return 0;
}

enum {
	NR_SET_LIST,
	__NR_SET_LIST_MAX
};

static const struct blobmsg_policy nr_set_policy[__NR_SET_LIST_MAX] = {
	[NR_SET_LIST] = { "list", BLOBMSG_TYPE_ARRAY },
};


static void
hostapd_rrm_nr_clear(struct hostapd_data *hapd)
{
	struct hostapd_neighbor_entry *nr;

restart:
	dl_list_for_each(nr, &hapd->nr_db, struct hostapd_neighbor_entry, list) {
		if (!memcmp(nr->bssid, hapd->own_addr, ETH_ALEN))
			continue;

		hostapd_neighbor_remove(hapd, nr->bssid, &nr->ssid);
		goto restart;
	}
}

static int
hostapd_rrm_nr_set_list(struct hostapd_data *hapd, struct blob_attr *list)
{
	static const struct blobmsg_policy nr_e_policy[] = {
		{ .type = BLOBMSG_TYPE_STRING },
		{ .type = BLOBMSG_TYPE_STRING },
		{ .type = BLOBMSG_TYPE_STRING },
	};
	struct blob_attr *tb[ARRAY_SIZE(nr_e_policy)];
	struct blob_attr *cur;
	int rem;

	hostapd_rrm_nr_clear(hapd);
	blobmsg_for_each_attr(cur, list, rem) {
		struct wpa_ssid_value ssid;
		struct wpabuf *data;
		u8 bssid[ETH_ALEN];
		char *s, *nr_s;

		blobmsg_parse_array(nr_e_policy, ARRAY_SIZE(nr_e_policy), tb, blobmsg_data(cur), blobmsg_data_len(cur));
		if (!tb[0] || !tb[1] || !tb[2])
			goto invalid;

		/* Neighbor Report binary */
		nr_s = blobmsg_get_string(tb[2]);
		data = wpabuf_parse_bin(nr_s);
		if (!data)
			goto invalid;

		/* BSSID */
		s = blobmsg_get_string(tb[0]);
		if (strlen(s) == 0) {
			/* Copy BSSID from neighbor report */
			if (hwaddr_compact_aton(nr_s, bssid))
				goto invalid_free;
		} else if (hwaddr_aton(s, bssid)) {
			goto invalid_free;
		}

		/* SSID */
		s = blobmsg_get_string(tb[1]);
		if (strlen(s) == 0) {
			/* Copy SSID from hostapd BSS conf */
			memcpy(&ssid, &hapd->conf->ssid, sizeof(ssid));
		} else {
			ssid.ssid_len = strlen(s);
			if (ssid.ssid_len > sizeof(ssid.ssid))
				goto invalid_free;

			memcpy(&ssid, s, ssid.ssid_len);
		}

		hostapd_neighbor_set(hapd, bssid, &ssid, data, NULL, NULL, 0, 0);
		wpabuf_free(data);
		continue;

invalid_free:
		wpabuf_free(data);
invalid:
		return UBUS_STATUS_INVALID_ARGUMENT;
	}

	return 0;
}

#ifdef CONFIG_IEEE80211BE
/* The object keeps the list for the links that join later */
static int
hostapd_rrm_nr_set_mld(struct hostapd_ubus_mld *umld, struct hostapd_data *hapd,
		       struct blob_attr *list)
{
	struct hostapd_data *link_bss;
	int ret;

	for_each_mld_link(link_bss, hapd) {
		ret = hostapd_rrm_nr_set_list(link_bss, list);
		if (ret)
			return ret;
	}

	free(umld->nr_list);
	umld->nr_list = blob_memdup(list);

	return 0;
}
#endif /* CONFIG_IEEE80211BE */

static int
hostapd_rrm_nr_set(struct ubus_context *ctx, struct ubus_object *obj,
		   struct ubus_request_data *req, const char *method,
		   struct blob_attr *msg)
{
	struct hostapd_data *hapd = get_hapd_from_object(obj);
	struct blob_attr *tb_l[__NR_SET_LIST_MAX];

	hostapd_rrm_nr_enable(obj, hapd);

	blobmsg_parse(nr_set_policy, __NR_SET_LIST_MAX, tb_l, blob_data(msg), blob_len(msg));
	if (!tb_l[NR_SET_LIST])
		return UBUS_STATUS_INVALID_ARGUMENT;

#ifdef CONFIG_IEEE80211BE
	if (hostapd_ubus_obj_state(obj)->mld)
		return hostapd_rrm_nr_set_mld(
			container_of(hostapd_ubus_obj_state(obj),
				     struct hostapd_ubus_mld, ubus),
			hapd, tb_l[NR_SET_LIST]);
#endif /* CONFIG_IEEE80211BE */

	return hostapd_rrm_nr_set_list(hapd, tb_l[NR_SET_LIST]);
}

enum {
	BEACON_REQ_ADDR,
	BEACON_REQ_MODE,
	BEACON_REQ_OP_CLASS,
	BEACON_REQ_CHANNEL,
	BEACON_REQ_DURATION,
	BEACON_REQ_BSSID,
	BEACON_REQ_SSID,
	BEACON_REQ_REPORTING_DETAIL,
	BEACON_REQ_CHANNEL_REPORTS,
	BEACON_REQ_ELEMENT_LIST,
	BEACON_REQ_LAST_INDICATION,
	__BEACON_REQ_MAX,
};

static const struct blobmsg_policy beacon_req_policy[__BEACON_REQ_MAX] = {
	[BEACON_REQ_ADDR] = { "addr", BLOBMSG_TYPE_STRING },
	[BEACON_REQ_OP_CLASS] = { "op_class", BLOBMSG_TYPE_INT32 },
	[BEACON_REQ_CHANNEL] = { "channel", BLOBMSG_TYPE_INT32 },
	[BEACON_REQ_DURATION] = { "duration", BLOBMSG_TYPE_INT32 },
	[BEACON_REQ_MODE] = { "mode", BLOBMSG_TYPE_INT32 },
	[BEACON_REQ_BSSID] = { "bssid", BLOBMSG_TYPE_STRING },
	[BEACON_REQ_SSID] = { "ssid", BLOBMSG_TYPE_STRING },
	[BEACON_REQ_REPORTING_DETAIL] = { "reporting_detail", BLOBMSG_TYPE_INT32 },
	[BEACON_REQ_CHANNEL_REPORTS] = { "channel_reports", BLOBMSG_TYPE_ARRAY },
	[BEACON_REQ_ELEMENT_LIST] = { "element_list", BLOBMSG_TYPE_ARRAY },
	[BEACON_REQ_LAST_INDICATION] = { "last_indication", BLOBMSG_TYPE_BOOL },
};

enum {
	BEACON_REQ_CR_OP_CLASS,
	BEACON_REQ_CR_CHANNELS,
	__BEACON_REQ_CR_MAX,
};

static const struct blobmsg_policy beacon_req_cr_policy[__BEACON_REQ_CR_MAX] = {
	[BEACON_REQ_CR_OP_CLASS] = { "op_class", BLOBMSG_TYPE_UNSPEC },
	[BEACON_REQ_CR_CHANNELS] = { "channels", BLOBMSG_TYPE_ARRAY },
};

static bool
beacon_req_octet_valid(struct blob_attr *attr)
{
	switch (blobmsg_type(attr)) {
	case BLOBMSG_TYPE_INT8:
	case BLOBMSG_TYPE_INT16:
	case BLOBMSG_TYPE_INT32:
	case BLOBMSG_TYPE_INT64:
		return blobmsg_cast_u64(attr) <= 255;
	default:
		return false;
	}
}

/* One AP Channel Report subelement per operating class. A station answers a
 * request on channel 255 by measuring the channels these name, and rejects it
 * where neither the request nor the AP's Beacon carries a channel report
 * (802.11-2024 11.10.9.1.1). With req NULL, only the length is returned, or
 * -1 for a value that does not fit an octet. */
static int
hostapd_rrm_beacon_req_channel_reports(struct wpabuf *req,
				       struct blob_attr *reports)
{
	struct blob_attr *tb[__BEACON_REQ_CR_MAX];
	struct blob_attr *cur, *chan;
	int rem, crem, n, len = 0;

	blobmsg_for_each_attr(cur, reports, rem) {
		if (blobmsg_type(cur) != BLOBMSG_TYPE_TABLE)
			continue;

		blobmsg_parse(beacon_req_cr_policy, __BEACON_REQ_CR_MAX, tb,
			      blobmsg_data(cur), blobmsg_data_len(cur));
		if (!tb[BEACON_REQ_CR_OP_CLASS] || !tb[BEACON_REQ_CR_CHANNELS])
			continue;

		if (!beacon_req_octet_valid(tb[BEACON_REQ_CR_OP_CLASS]))
			return -1;

		n = 0;
		blobmsg_for_each_attr(chan, tb[BEACON_REQ_CR_CHANNELS], crem) {
			if (!beacon_req_octet_valid(chan))
				return -1;
			n++;
		}
		if (!n || n > 254)
			continue;

		len += 3 + n;
		if (!req)
			continue;

		wpabuf_put_u8(req, WLAN_BEACON_REQUEST_SUBELEM_AP_CHANNEL);
		wpabuf_put_u8(req, 1 + n);
		wpabuf_put_u8(req, blobmsg_cast_u64(tb[BEACON_REQ_CR_OP_CLASS]));
		blobmsg_for_each_attr(chan, tb[BEACON_REQ_CR_CHANNELS], crem)
			wpabuf_put_u8(req, blobmsg_cast_u64(chan));
	}

	return len;
}

static int
hostapd_rrm_beacon_req(struct ubus_context *ctx, struct ubus_object *obj,
		       struct ubus_request_data *ureq, const char *method,
		       struct blob_attr *msg)
{
	struct hostapd_data *hapd = get_hapd_from_object(obj);
	struct blob_attr *tb[__BEACON_REQ_MAX];
	struct blob_attr *cur, *elem;
	struct sta_info *sta;
	struct wpabuf *req;
	u8 bssid[ETH_ALEN] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	u8 addr[ETH_ALEN];
	int rem, ret;
	int buf_len = 13;
	int reporting_detail = 255;
	int n_elements = 0;
	int cr_len;
	bool last_indication;

	blobmsg_parse(beacon_req_policy, __BEACON_REQ_MAX, tb, blob_data(msg), blob_len(msg));

	if (!tb[BEACON_REQ_ADDR] || !tb[BEACON_REQ_MODE] || !tb[BEACON_REQ_DURATION] ||
	    !tb[BEACON_REQ_OP_CLASS] || !tb[BEACON_REQ_CHANNEL])
		return UBUS_STATUS_INVALID_ARGUMENT;

	if (tb[BEACON_REQ_SSID])
		buf_len += blobmsg_data_len(tb[BEACON_REQ_SSID]) + 2 - 1;

	if (tb[BEACON_REQ_CHANNEL_REPORTS]) {
		cr_len = hostapd_rrm_beacon_req_channel_reports(NULL,
					tb[BEACON_REQ_CHANNEL_REPORTS]);
		if (cr_len < 0)
			return UBUS_STATUS_INVALID_ARGUMENT;
		buf_len += cr_len;
	}

	if (hwaddr_aton(blobmsg_data(tb[BEACON_REQ_ADDR]), addr))
		return UBUS_STATUS_INVALID_ARGUMENT;

	if (tb[BEACON_REQ_BSSID] &&
	    hwaddr_aton(blobmsg_data(tb[BEACON_REQ_BSSID]), bssid))
		return UBUS_STATUS_INVALID_ARGUMENT;

	if (tb[BEACON_REQ_REPORTING_DETAIL])
		reporting_detail = blobmsg_get_u32(tb[BEACON_REQ_REPORTING_DETAIL]);

	/* 802.11-2024 9.4.2.19.7 names the elements of the Reported Frame Body
	 * with a Request subelement only where Reporting Detail equals 1. */
	if (reporting_detail == 1 && tb[BEACON_REQ_ELEMENT_LIST])
		blobmsg_for_each_attr(elem, tb[BEACON_REQ_ELEMENT_LIST], rem)
			n_elements++;
	if (n_elements > 255)
		return UBUS_STATUS_INVALID_ARGUMENT;
	if (n_elements)
		buf_len += 2 + n_elements;

	if (reporting_detail >= 0 && reporting_detail < 3)
		buf_len += 3;

	last_indication = tb[BEACON_REQ_LAST_INDICATION] &&
			  blobmsg_get_bool(tb[BEACON_REQ_LAST_INDICATION]);
	if (last_indication)
		buf_len += 3;

	/* hostapd_send_beacon_req() puts 3 + this length into the one octet
	 * Length of the Measurement Request element. */
	if (buf_len > 252)
		return UBUS_STATUS_INVALID_ARGUMENT;

	req = wpabuf_alloc(buf_len);
	if (!req)
		return UBUS_STATUS_UNKNOWN_ERROR;

	/* 1: regulatory class */
	wpabuf_put_u8(req, blobmsg_get_u32(tb[BEACON_REQ_OP_CLASS]));

	/* 2: channel number */
	wpabuf_put_u8(req, blobmsg_get_u32(tb[BEACON_REQ_CHANNEL]));

	/* 3-4: randomization interval */
	wpabuf_put_le16(req, 0);

	/* 5-6: duration */
	wpabuf_put_le16(req, blobmsg_get_u32(tb[BEACON_REQ_DURATION]));

	/* 7: mode */
	wpabuf_put_u8(req, blobmsg_get_u32(tb[BEACON_REQ_MODE]));

	/* 8-13: BSSID */
	wpabuf_put_data(req, bssid, ETH_ALEN);

	if ((cur = tb[BEACON_REQ_SSID]) != NULL) {
		wpabuf_put_u8(req, WLAN_BEACON_REQUEST_SUBELEM_SSID);
		wpabuf_put_u8(req, blobmsg_data_len(cur) - 1);
		wpabuf_put_data(req, blobmsg_data(cur), blobmsg_data_len(cur) - 1);
	}

	/* as per 9-106 */
	if (reporting_detail >= 0 && reporting_detail < 3) {
		/* as per 9-104 */
		wpabuf_put_u8(req, WLAN_BEACON_REQUEST_SUBELEM_DETAIL);
		wpabuf_put_u8(req, 1);
		wpabuf_put_u8(req, reporting_detail);
	}

	if (n_elements) {
		wpabuf_put_u8(req, WLAN_BEACON_REQUEST_SUBELEM_REQUEST);
		wpabuf_put_u8(req, n_elements);
		blobmsg_for_each_attr(elem, tb[BEACON_REQ_ELEMENT_LIST], rem)
			wpabuf_put_u8(req, blobmsg_cast_u64(elem));
	}

	if (tb[BEACON_REQ_CHANNEL_REPORTS])
		hostapd_rrm_beacon_req_channel_reports(req,
					tb[BEACON_REQ_CHANNEL_REPORTS]);

	/* The station marks the reports in the last frame of its response to this
	 * request (802.11-2024 9.4.2.19.7, 11.10.9.1). */
	if (last_indication) {
		wpabuf_put_u8(req, WLAN_BEACON_REQUEST_SUBELEM_LAST_INDICATION);
		wpabuf_put_u8(req, 1);
		wpabuf_put_u8(req, 1);
	}

	hapd = hostapd_ubus_sta_bss(hapd, addr, &sta);
	ret = hostapd_send_beacon_req(hapd, addr, 0, req);
	wpabuf_free(req);
	if (ret < 0)
		return -ret;

	/* The station answers with this Dialog Token (802.11-2024 9.6.6.3),
	 * which is what ties a beacon-report to the request. */
	blob_buf_init(&b, 0);
	blobmsg_add_u32(&b, "dialog_token", ret);
	ubus_send_reply(ctx, ureq, b.head);

	return 0;
}

enum {
	LM_REQ_ADDR,
	LM_REQ_TX_POWER_USED,
	LM_REQ_TX_POWER_MAX,
	__LM_REQ_MAX,
};

static const struct blobmsg_policy lm_req_policy[__LM_REQ_MAX] = {
	[LM_REQ_ADDR] = { "addr", BLOBMSG_TYPE_STRING },
	[LM_REQ_TX_POWER_USED] = { "tx-power-used", BLOBMSG_TYPE_INT32 },
	[LM_REQ_TX_POWER_MAX] = { "tx-power-max", BLOBMSG_TYPE_INT32 },
};

static int
hostapd_rrm_lm_req(struct ubus_context *ctx, struct ubus_object *obj,
		   struct ubus_request_data *ureq, const char *method,
		   struct blob_attr *msg)
{
	struct hostapd_data *hapd = get_hapd_from_object(obj);
	struct blob_attr *tb[__LM_REQ_MAX];
	struct sta_info *sta;
	struct wpabuf *buf;
	u8 addr[ETH_ALEN];
	int ret;
	int8_t txp_used, txp_max;

	txp_used = 0;
	txp_max = 0;

	blobmsg_parse(lm_req_policy, __LM_REQ_MAX, tb, blob_data(msg), blob_len(msg));

	if (!tb[LM_REQ_ADDR])
		return UBUS_STATUS_INVALID_ARGUMENT;

	if (tb[LM_REQ_TX_POWER_USED])
		txp_used = (int8_t) blobmsg_get_u32(tb[LM_REQ_TX_POWER_USED]);

	if (tb[LM_REQ_TX_POWER_MAX])
		txp_max = (int8_t) blobmsg_get_u32(tb[LM_REQ_TX_POWER_MAX]);

	if (hwaddr_aton(blobmsg_data(tb[LM_REQ_ADDR]), addr))
		return UBUS_STATUS_INVALID_ARGUMENT;

	hapd = hostapd_ubus_sta_bss(hapd, addr, &sta);

	buf = wpabuf_alloc(5);
	if (!buf)
		return UBUS_STATUS_UNKNOWN_ERROR;

	wpabuf_put_u8(buf, WLAN_ACTION_RADIO_MEASUREMENT);
	wpabuf_put_u8(buf, WLAN_RRM_LINK_MEASUREMENT_REQUEST);
	wpabuf_put_u8(buf, UBUS_LMR_TOKEN);
	/* TX-Power used */
	wpabuf_put_u8(buf, txp_used);
	/* Max TX Power */
	wpabuf_put_u8(buf, txp_max);

	ret = hostapd_drv_send_action(hapd, hapd->iface->freq, 0, addr,
				      wpabuf_head(buf), wpabuf_len(buf));

	wpabuf_free(buf);
	if (ret < 0)
		return -ret;

	return 0;
}


static struct ubus_object *hostapd_ubus_notify_obj(struct hostapd_data *hapd)
{
	return &hostapd_ubus_state(hapd)->obj;
}

int hostapd_ubus_handle_link_measurement(struct hostapd_data *hapd, const u8 *data, size_t len)
{
	struct ubus_object *obj = hostapd_ubus_notify_obj(hapd);
	const struct ieee80211_mgmt *mgmt = (const struct ieee80211_mgmt *) data;
	const u8 *pos, *end;
	u8 token;

	end = data + len;
	token = mgmt->u.action.u.rrm.dialog_token;
	pos = mgmt->u.action.u.rrm.variable;

	if (end - pos < 8)
		return false; /* We will not handle this LMR, passing to upstream handler. */

	if (!obj->has_subscribers || token != UBUS_LMR_TOKEN
	    || (hapd->link_mesr_req_active && token == hapd->link_measurement_req_token))
		return false;

	blob_buf_init(&b, 0);
	blobmsg_add_macaddr(&b, "address", mgmt->sa);
	blobmsg_add_u16(&b, "dialog-token", token);
	blobmsg_add_u16(&b, "rx-antenna-id", pos[4]);
	blobmsg_add_u16(&b, "tx-antenna-id", pos[5]);
	blobmsg_add_u16(&b, "rcpi", pos[6]);
	blobmsg_add_u16(&b, "rsni", pos[7]);

	ubus_notify(ctx, obj, "link-measurement-report", b.head, -1);
	return true;
}


#ifdef CONFIG_WNM_AP

/* IEEE Std 802.11be-2024, 9.6.13.9 reserves the Link Removal Imminent field
 * unless the sending AP is affiliated with an AP MLD of several APs. */
static bool
hostapd_bss_tr_link_removal_valid(struct hostapd_data *hapd)
{
#ifdef CONFIG_IEEE80211BE
	return hapd->conf->mld_ap && hapd->mld && hapd->mld->num_links > 1;
#else
	return false;
#endif
}

static int
hostapd_bss_tr_send(struct hostapd_data *hapd, u8 *addr, bool disassoc_imminent, bool abridged,
		    bool link_removal_imminent, u16 disassoc_timer, u8 validity_period, u8 dialog_token,
		    struct blob_attr *neighbors, bool mbo, u8 mbo_reason, u8 cell_pref,
		    u16 reassoc_delay)
{
	struct blob_attr *cur;
	struct sta_info *sta;
	int nr_len = 0;
	int rem;
	int ret;
	u8 *nr = NULL;
	u8 req_mode = 0;
	u8 mbo_buf[10];
	size_t mbo_len = 0;

	hapd = hostapd_ubus_sta_bss(hapd, addr, &sta);
	if (!sta)
		return UBUS_STATUS_NOT_FOUND;

#ifdef CONFIG_MBO
	/* Only describe the transition in MBO terms when the caller asked for
	 * it. Building the attributes unconditionally put whatever the caller
	 * left unset into the frame. */
	if (mbo) {
		u8 *mbo_pos = mbo_buf;

		if (mbo_reason > MBO_TRANSITION_REASON_PREMIUM_AP)
			return UBUS_STATUS_INVALID_ARGUMENT;

		if (cell_pref != MBO_CELL_PREF_EXCLUDED &&
		    cell_pref != MBO_CELL_PREF_NO_USE &&
		    cell_pref != MBO_CELL_PREF_USE)
			return UBUS_STATUS_INVALID_ARGUMENT;

		if (reassoc_delay && !disassoc_imminent)
			return UBUS_STATUS_INVALID_ARGUMENT;

		*mbo_pos++ = MBO_ATTR_ID_TRANSITION_REASON;
		*mbo_pos++ = 1;
		*mbo_pos++ = mbo_reason;
		*mbo_pos++ = MBO_ATTR_ID_CELL_DATA_PREF;
		*mbo_pos++ = 1;
		*mbo_pos++ = cell_pref;

		if (reassoc_delay) {
			*mbo_pos++ = MBO_ATTR_ID_ASSOC_RETRY_DELAY;
			*mbo_pos++ = 2;
			WPA_PUT_LE16(mbo_pos, reassoc_delay);
			mbo_pos += 2;
		}

		mbo_len = mbo_pos - mbo_buf;
	}
#endif

	if (neighbors) {
		u8 *nr_cur;

		if (blobmsg_check_array(neighbors,
					BLOBMSG_TYPE_STRING) < 0)
			return UBUS_STATUS_INVALID_ARGUMENT;

		blobmsg_for_each_attr(cur, neighbors, rem) {
			int len = strlen(blobmsg_get_string(cur));

			if (len % 2)
				return UBUS_STATUS_INVALID_ARGUMENT;

			nr_len += (len / 2) + 2;
		}

		if (nr_len) {
			nr = os_zalloc(nr_len);
			if (!nr)
				return UBUS_STATUS_UNKNOWN_ERROR;
		}

		nr_cur = nr;
		blobmsg_for_each_attr(cur, neighbors, rem) {
			int len = strlen(blobmsg_get_string(cur)) / 2;

			*nr_cur++ = WLAN_EID_NEIGHBOR_REPORT;
			*nr_cur++ = (u8) len;
			if (hexstr2bin(blobmsg_data(cur), nr_cur, len)) {
				os_free(nr);
				return UBUS_STATUS_INVALID_ARGUMENT;
			}

			nr_cur += len;
		}
	}

	if (nr)
		req_mode |= WNM_BSS_TM_REQ_PREF_CAND_LIST_INCLUDED;

	if (abridged)
		req_mode |= WNM_BSS_TM_REQ_ABRIDGED;

	if (disassoc_imminent)
		req_mode |= WNM_BSS_TM_REQ_DISASSOC_IMMINENT;

	if (link_removal_imminent && hostapd_bss_tr_link_removal_valid(hapd))
		req_mode |= WNM_BSS_TM_REQ_LINK_REMOVAL_IMMINENT;
	else if (link_removal_imminent)
		wpa_printf(MSG_DEBUG, "%s: BSS TM Request to " MACSTR
			   ": Link Removal Imminent cleared, the AP is in no AP MLD of several links",
			   hapd->conf->iface, MAC2STR(sta->addr));

	ret = wnm_send_bss_tm_req(hapd, sta, req_mode, disassoc_timer, validity_period, NULL,
				  dialog_token, NULL, nr, nr_len, mbo_len ? mbo_buf : NULL, mbo_len);
	os_free(nr);

	return ret ? UBUS_STATUS_UNKNOWN_ERROR : 0;
}

enum {
	BSS_TR_ADDR,
	BSS_TR_DA_IMMINENT,
	BSS_TR_DA_TIMER,
	BSS_TR_VALID_PERIOD,
	BSS_TR_NEIGHBORS,
	BSS_TR_ABRIDGED,
	BSS_TR_DIALOG_TOKEN,
	BSS_TR_LINK_REMOVAL_IMMINENT,
#ifdef CONFIG_MBO
	BSS_TR_MBO_REASON,
	BSS_TR_CELL_PREF,
	BSS_TR_REASSOC_DELAY,
#endif
	__BSS_TR_DISASSOC_MAX
};

static const struct blobmsg_policy bss_tr_policy[__BSS_TR_DISASSOC_MAX] = {
	[BSS_TR_ADDR] = { "addr", BLOBMSG_TYPE_STRING },
	[BSS_TR_DA_IMMINENT] = { "disassociation_imminent", BLOBMSG_TYPE_BOOL },
	[BSS_TR_DA_TIMER] = { "disassociation_timer", BLOBMSG_TYPE_INT32 },
	[BSS_TR_VALID_PERIOD] = { "validity_period", BLOBMSG_TYPE_INT32 },
	[BSS_TR_NEIGHBORS] = { "neighbors", BLOBMSG_TYPE_ARRAY },
	[BSS_TR_ABRIDGED] = { "abridged", BLOBMSG_TYPE_BOOL },
	[BSS_TR_DIALOG_TOKEN] = { "dialog_token", BLOBMSG_TYPE_INT32 },
	[BSS_TR_LINK_REMOVAL_IMMINENT] = { "link_removal_imminent", BLOBMSG_TYPE_BOOL },
#ifdef CONFIG_MBO
	[BSS_TR_MBO_REASON] = { "mbo_reason", BLOBMSG_TYPE_INT32 },
	[BSS_TR_CELL_PREF] = { "cell_pref", BLOBMSG_TYPE_INT32 },
	[BSS_TR_REASSOC_DELAY] = { "reassoc_delay", BLOBMSG_TYPE_INT32 },
#endif
};

static int
hostapd_bss_transition_request(struct ubus_context *ctx, struct ubus_object *obj,
			       struct ubus_request_data *ureq, const char *method,
			       struct blob_attr *msg)
{
	struct hostapd_data *hapd = get_hapd_from_object(obj);
	struct blob_attr *tb[__BSS_TR_DISASSOC_MAX];
	u32 da_timer = 0;
	u32 valid_period = 0;
	u8 addr[ETH_ALEN];
	u32 dialog_token = 1;
	bool abridged;
	bool da_imminent;
	bool link_removal_imminent;
	bool mbo = false;
	u32 mbo_reason = MBO_TRANSITION_REASON_UNSPECIFIED;
	u32 cell_pref = MBO_CELL_PREF_NO_USE;
	u32 reassoc_delay = 0;

	blobmsg_parse(bss_tr_policy, __BSS_TR_DISASSOC_MAX, tb, blob_data(msg), blob_len(msg));

	if (!tb[BSS_TR_ADDR])
		return UBUS_STATUS_INVALID_ARGUMENT;

	if (hwaddr_aton(blobmsg_data(tb[BSS_TR_ADDR]), addr))
		return UBUS_STATUS_INVALID_ARGUMENT;

	if (tb[BSS_TR_DA_TIMER])
		da_timer = blobmsg_get_u32(tb[BSS_TR_DA_TIMER]);

	if (tb[BSS_TR_VALID_PERIOD])
		valid_period = blobmsg_get_u32(tb[BSS_TR_VALID_PERIOD]);

	if (tb[BSS_TR_DIALOG_TOKEN])
		dialog_token = blobmsg_get_u32(tb[BSS_TR_DIALOG_TOKEN]);

	da_imminent = !!(tb[BSS_TR_DA_IMMINENT] && blobmsg_get_bool(tb[BSS_TR_DA_IMMINENT]));
	abridged = !!(tb[BSS_TR_ABRIDGED] && blobmsg_get_bool(tb[BSS_TR_ABRIDGED]));
	link_removal_imminent = !!(tb[BSS_TR_LINK_REMOVAL_IMMINENT] &&
				   blobmsg_get_bool(tb[BSS_TR_LINK_REMOVAL_IMMINENT]));

#ifdef CONFIG_MBO
	if (tb[BSS_TR_MBO_REASON]) {
		mbo_reason = blobmsg_get_u32(tb[BSS_TR_MBO_REASON]);
		mbo = true;
	}

	if (tb[BSS_TR_CELL_PREF]) {
		cell_pref = blobmsg_get_u32(tb[BSS_TR_CELL_PREF]);
		mbo = true;
	}

	if (tb[BSS_TR_REASSOC_DELAY]) {
		reassoc_delay = blobmsg_get_u32(tb[BSS_TR_REASSOC_DELAY]);
		mbo = true;
	}

	if (mbo_reason > 0xff || cell_pref > 0xff || reassoc_delay > 0xffff)
		return UBUS_STATUS_INVALID_ARGUMENT;
#endif

	if (dialog_token > 0xff || valid_period > 0xff || da_timer > 0xffff)
		return UBUS_STATUS_INVALID_ARGUMENT;

	return hostapd_bss_tr_send(hapd, addr, da_imminent, abridged, link_removal_imminent,
				   da_timer, valid_period, dialog_token, tb[BSS_TR_NEIGHBORS], mbo, mbo_reason, cell_pref,
				   reassoc_delay);
}
#endif

#ifdef CONFIG_AIRTIME_POLICY
enum {
	UPDATE_AIRTIME_STA,
	UPDATE_AIRTIME_WEIGHT,
	__UPDATE_AIRTIME_MAX,
};


static const struct blobmsg_policy airtime_policy[__UPDATE_AIRTIME_MAX] = {
	[UPDATE_AIRTIME_STA] = { "sta", BLOBMSG_TYPE_STRING },
	[UPDATE_AIRTIME_WEIGHT] = { "weight", BLOBMSG_TYPE_INT32 },
};

static int
hostapd_bss_update_airtime(struct ubus_context *ctx, struct ubus_object *obj,
			   struct ubus_request_data *ureq, const char *method,
			   struct blob_attr *msg)
{
	struct hostapd_data *hapd = get_hapd_from_object(obj);
	struct blob_attr *tb[__UPDATE_AIRTIME_MAX];
	struct sta_info *sta = NULL;
	u8 addr[ETH_ALEN];
	int weight;

	blobmsg_parse(airtime_policy, __UPDATE_AIRTIME_MAX, tb, blob_data(msg), blob_len(msg));

	if (!tb[UPDATE_AIRTIME_WEIGHT])
		return UBUS_STATUS_INVALID_ARGUMENT;

	weight = blobmsg_get_u32(tb[UPDATE_AIRTIME_WEIGHT]);

	if (!tb[UPDATE_AIRTIME_STA]) {
		if (!weight)
			return UBUS_STATUS_INVALID_ARGUMENT;

		hapd->conf->airtime_weight = weight;
		return 0;
	}

	if (hwaddr_aton(blobmsg_data(tb[UPDATE_AIRTIME_STA]), addr))
		return UBUS_STATUS_INVALID_ARGUMENT;

	hapd = hostapd_ubus_sta_bss(hapd, addr, &sta);
	if (!sta)
		return UBUS_STATUS_NOT_FOUND;

	sta->dyn_airtime_weight = weight;
	airtime_policy_new_sta(hapd, sta);

	return 0;
}
#endif

#ifdef CONFIG_TAXONOMY
static const struct blobmsg_policy addr_policy[] = {
	{ "address", BLOBMSG_TYPE_STRING }
};

static bool
hostapd_add_b64_data(const char *name, const struct wpabuf *buf)
{
	char *str;

	if (!buf)
		return false;

	str = blobmsg_alloc_string_buffer(&b, name, B64_ENCODE_LEN(wpabuf_len(buf)));
	b64_encode(wpabuf_head(buf), wpabuf_len(buf), str, B64_ENCODE_LEN(wpabuf_len(buf)));
	blobmsg_add_string_buffer(&b);

	return true;
}

static bool hostapd_sta_has_ies(struct sta_info *sta)
{
	return sta && (sta->probe_ie_taxonomy || sta->assoc_ie_taxonomy ||
		       sta->assoc_frame_taxonomy);
}

/* Only the link a non-AP MLD associated over runs the association through, so
 * the frames are recorded on that link's station entry while every other link
 * holds one without them. Walk the affiliated links to find the entry that has
 * them. */
static struct sta_info *hostapd_get_sta_ies_sta(struct hostapd_data *hapd,
						const u8 *addr)
{
	struct sta_info *sta = ap_get_sta(hapd, addr);
#ifdef CONFIG_IEEE80211BE
	struct hostapd_data *link_bss;

	if (hostapd_sta_has_ies(sta) || !hapd->conf->mld_ap || !hapd->mld)
		return sta;

	for_each_mld_link(link_bss, hapd) {
		struct sta_info *link_sta;

		if (link_bss == hapd)
			continue;

		link_sta = ap_get_sta(link_bss, addr);
		if (hostapd_sta_has_ies(link_sta))
			return link_sta;
	}
#endif /* CONFIG_IEEE80211BE */

	return sta;
}

static int
hostapd_bss_get_sta_ies(struct ubus_context *ctx, struct ubus_object *obj,
			struct ubus_request_data *req, const char *method,
			struct blob_attr *msg)
{
	struct hostapd_data *hapd = get_hapd_from_object(obj);
	struct blob_attr *tb;
	struct sta_info *sta;
	u8 addr[ETH_ALEN];

	blobmsg_parse(addr_policy, 1, &tb, blobmsg_data(msg), blobmsg_len(msg));

	if (!tb || hwaddr_aton(blobmsg_data(tb), addr))
		return UBUS_STATUS_INVALID_ARGUMENT;

	sta = hostapd_get_sta_ies_sta(hapd, addr);
	if (!hostapd_sta_has_ies(sta))
		return UBUS_STATUS_NOT_FOUND;

	blob_buf_init(&b, 0);
	hostapd_add_b64_data("probe_ie", sta->probe_ie_taxonomy);
	hostapd_add_b64_data("assoc_ie", sta->assoc_ie_taxonomy);
	hostapd_add_b64_data("assoc_frame", sta->assoc_frame_taxonomy);
	ubus_send_reply(ctx, req, b.head);

	return 0;
}
#endif


#ifdef CONFIG_IEEE80211BE
enum {
	ADV_TTLM_LINKS,
	ADV_TTLM_DURATION,
	ADV_TTLM_SWITCH_TIME,
	__ADV_TTLM_MAX
};

static const struct blobmsg_policy adv_ttlm_policy[__ADV_TTLM_MAX] = {
	[ADV_TTLM_LINKS] = { "links", BLOBMSG_TYPE_INT32 },
	[ADV_TTLM_DURATION] = { "duration", BLOBMSG_TYPE_INT32 },
	[ADV_TTLM_SWITCH_TIME] = { "switch_time", BLOBMSG_TYPE_INT32 },
};

static int
hostapd_bss_ttlm_advertise(struct ubus_context *ctx, struct ubus_object *obj,
			   struct ubus_request_data *req, const char *method,
			   struct blob_attr *msg)
{
	struct hostapd_data *hapd = get_hapd_from_object(obj);
	struct blob_attr *tb[__ADV_TTLM_MAX];
	u32 links, switch_time = 0;
	int ret;

	blobmsg_parse(adv_ttlm_policy, __ADV_TTLM_MAX, tb, blob_data(msg), blob_len(msg));

	if (!tb[ADV_TTLM_LINKS] || !tb[ADV_TTLM_DURATION])
		return UBUS_STATUS_INVALID_ARGUMENT;

	links = blobmsg_get_u32(tb[ADV_TTLM_LINKS]);
	if (links > 0xffff)
		return UBUS_STATUS_INVALID_ARGUMENT;

	if (tb[ADV_TTLM_SWITCH_TIME])
		switch_time = blobmsg_get_u32(tb[ADV_TTLM_SWITCH_TIME]);

	ret = hostapd_adv_ttlm_request(hapd, links, switch_time,
				       blobmsg_get_u32(tb[ADV_TTLM_DURATION]));
	switch (ret) {
	case 0:
		return 0;
	case -EINVAL:
		return UBUS_STATUS_INVALID_ARGUMENT;
	case -EOPNOTSUPP:
		return UBUS_STATUS_NOT_SUPPORTED;
	default:
		return UBUS_STATUS_UNKNOWN_ERROR;
	}
}

enum {
	NEG_TTLM_NEGOTIATION,
	NEG_TTLM_MAPPINGS,
	__NEG_TTLM_MAX
};

static const struct blobmsg_policy neg_ttlm_policy[__NEG_TTLM_MAX] = {
	[NEG_TTLM_NEGOTIATION] = { "negotiation", BLOBMSG_TYPE_BOOL },
	[NEG_TTLM_MAPPINGS] = { "mappings", BLOBMSG_TYPE_ARRAY },
};

enum {
	NEG_TTLM_PREF_ADDR,
	NEG_TTLM_PREF_DEFAULT,
	NEG_TTLM_PREF_LINKS,
	__NEG_TTLM_PREF_MAX
};

static const struct blobmsg_policy neg_ttlm_pref_policy[__NEG_TTLM_PREF_MAX] = {
	[NEG_TTLM_PREF_ADDR] = { "addr", BLOBMSG_TYPE_STRING },
	[NEG_TTLM_PREF_DEFAULT] = { "default", BLOBMSG_TYPE_BOOL },
	[NEG_TTLM_PREF_LINKS] = { "links", BLOBMSG_TYPE_ARRAY },
};

static int
hostapd_neg_ttlm_pref_parse(void *data, size_t len,
			    struct hostapd_neg_ttlm_pref *pref)
{
	struct blob_attr *tb[__NEG_TTLM_PREF_MAX], *cur;
	int rem, tid = 0;
	u32 links;

	blobmsg_parse(neg_ttlm_pref_policy, __NEG_TTLM_PREF_MAX, tb, data, len);

	os_memset(pref, 0, sizeof(*pref));
	if (!tb[NEG_TTLM_PREF_ADDR] ||
	    hwaddr_aton(blobmsg_data(tb[NEG_TTLM_PREF_ADDR]), pref->addr))
		return -1;

	pref->dflt = tb[NEG_TTLM_PREF_DEFAULT] &&
		blobmsg_get_bool(tb[NEG_TTLM_PREF_DEFAULT]);
	if (pref->dflt)
		return tb[NEG_TTLM_PREF_LINKS] ? -1 : 0;

	if (!tb[NEG_TTLM_PREF_LINKS])
		return -1;

	blobmsg_for_each_attr(cur, tb[NEG_TTLM_PREF_LINKS], rem) {
		if (tid == EHT_TTLM_NUM_TIDS ||
		    blobmsg_type(cur) != BLOBMSG_TYPE_INT32)
			return -1;

		links = blobmsg_get_u32(cur);
		if (!links || links > 0xffff)
			return -1;

		pref->links[tid++] = links;
	}

	return tid == EHT_TTLM_NUM_TIDS ? 0 : -1;
}

static int
hostapd_bss_ttlm_negotiation(struct ubus_context *ctx, struct ubus_object *obj,
			     struct ubus_request_data *req, const char *method,
			     struct blob_attr *msg)
{
	struct hostapd_neg_ttlm_pref pref[HOSTAPD_NEG_TTLM_PREF_MAX];
	struct hostapd_data *hapd = get_hapd_from_object(obj);
	struct blob_attr *tb[__NEG_TTLM_MAX], *cur;
	bool enabled = true;
	size_t num = 0;
	int rem;

	blobmsg_parse(neg_ttlm_policy, __NEG_TTLM_MAX, tb, blob_data(msg), blob_len(msg));

	if (tb[NEG_TTLM_NEGOTIATION])
		enabled = blobmsg_get_bool(tb[NEG_TTLM_NEGOTIATION]);

	if (tb[NEG_TTLM_MAPPINGS]) {
		blobmsg_for_each_attr(cur, tb[NEG_TTLM_MAPPINGS], rem) {
			if (num == HOSTAPD_NEG_TTLM_PREF_MAX ||
			    blobmsg_type(cur) != BLOBMSG_TYPE_TABLE ||
			    hostapd_neg_ttlm_pref_parse(blobmsg_data(cur),
							blobmsg_data_len(cur),
							&pref[num]))
				return UBUS_STATUS_INVALID_ARGUMENT;
			num++;
		}
	}

	if (hostapd_neg_ttlm_policy_set(hapd, enabled, pref, num))
		return UBUS_STATUS_NOT_SUPPORTED;

	return 0;
}

enum {
	STA_ADDR,
	__STA_ADDR_MAX
};

static const struct blobmsg_policy sta_addr_policy[__STA_ADDR_MAX] = {
	[STA_ADDR] = { "addr", BLOBMSG_TYPE_STRING },
};

static int hostapd_ubus_errno_status(int ret)
{
	switch (ret) {
	case -ENOENT:
		return UBUS_STATUS_NOT_FOUND;
	case -EPERM:
		return UBUS_STATUS_PERMISSION_DENIED;
	case -EOPNOTSUPP:
		return UBUS_STATUS_NOT_SUPPORTED;
	case -EINVAL:
		return UBUS_STATUS_INVALID_ARGUMENT;
	default:
		return ret < 0 ? UBUS_STATUS_UNKNOWN_ERROR : UBUS_STATUS_OK;
	}
}

/* IEEE Std 802.11be-2024, 35.3.7.2.3: a TID-To-Link Mapping Request of the AP
 * MLD to the associated non-AP MLD addr. The reply holds its Dialog Token; the
 * neg-ttlm notification carries the outcome. */
static int
hostapd_bss_ttlm_request(struct ubus_context *ctx, struct ubus_object *obj,
			 struct ubus_request_data *req, const char *method,
			 struct blob_attr *msg)
{
	struct hostapd_data *hapd = get_hapd_from_object(obj);
	struct hostapd_neg_ttlm_pref ttlm;
	struct sta_info *sta;
	int ret;

	if (hostapd_neg_ttlm_pref_parse(blob_data(msg), blob_len(msg), &ttlm))
		return UBUS_STATUS_INVALID_ARGUMENT;

	hapd = hostapd_ubus_sta_bss(hapd, ttlm.addr, &sta);
	ret = hostapd_neg_ttlm_request(hapd, &ttlm);
	if (ret < 0)
		return hostapd_ubus_errno_status(ret);

	blob_buf_init(&b, 0);
	blobmsg_add_u32(&b, "dialog_token", ret);
	ubus_send_reply(ctx, req, b.head);

	return UBUS_STATUS_OK;
}

static int
hostapd_bss_ttlm_teardown(struct ubus_context *ctx, struct ubus_object *obj,
			  struct ubus_request_data *req, const char *method,
			  struct blob_attr *msg)
{
	struct hostapd_data *hapd = get_hapd_from_object(obj);
	struct blob_attr *tb[__STA_ADDR_MAX];
	struct sta_info *sta;
	u8 addr[ETH_ALEN];

	blobmsg_parse(sta_addr_policy, __STA_ADDR_MAX, tb, blob_data(msg),
		      blob_len(msg));

	if (!tb[STA_ADDR] || hwaddr_aton(blobmsg_data(tb[STA_ADDR]), addr))
		return UBUS_STATUS_INVALID_ARGUMENT;

	hapd = hostapd_ubus_sta_bss(hapd, addr, &sta);
	return hostapd_ubus_errno_status(
		hostapd_neg_ttlm_teardown_request(hapd, addr));
}

enum {
	EPCS_ADDR,
	EPCS_EDCA_BE,
	EPCS_EDCA_BK,
	EPCS_EDCA_VI,
	EPCS_EDCA_VO,
	__EPCS_MAX
};

/* The edca_<ac> keys in ACI order */
static const struct blobmsg_policy epcs_policy[__EPCS_MAX] = {
	[EPCS_ADDR] = { "addr", BLOBMSG_TYPE_STRING },
	[EPCS_EDCA_BE] = { "edca_be", BLOBMSG_TYPE_STRING },
	[EPCS_EDCA_BK] = { "edca_bk", BLOBMSG_TYPE_STRING },
	[EPCS_EDCA_VI] = { "edca_vi", BLOBMSG_TYPE_STRING },
	[EPCS_EDCA_VO] = { "edca_vo", BLOBMSG_TYPE_STRING },
};

/* IEEE Std 802.11be-2024, 35.16.2.2.3 and 35.16.3.3.1: the EPCS procedures
 * that the AP MLD starts for the associated non-AP MLD addr. A request replies
 * its Dialog Token; the epcs notification carries the outcome. */
static int
hostapd_bss_epcs(struct ubus_context *ctx, struct ubus_object *obj,
		 struct ubus_request_data *req, const char *method,
		 struct blob_attr *msg)
{
	struct hostapd_data *hapd = get_hapd_from_object(obj);
	struct hostapd_epcs_edca edca = {};
	struct blob_attr *tb[__EPCS_MAX];
	struct sta_info *sta;
	u8 addr[ETH_ALEN];
	int aci, ret;

	blobmsg_parse(epcs_policy, __EPCS_MAX, tb, blob_data(msg),
		      blob_len(msg));

	if (!tb[EPCS_ADDR] || hwaddr_aton(blobmsg_data(tb[EPCS_ADDR]), addr))
		return UBUS_STATUS_INVALID_ARGUMENT;

	for (aci = 0; aci < WMM_AC_NUM; aci++) {
		if (tb[EPCS_EDCA_BE + aci] &&
		    hostapd_epcs_edca_parse(
			    blobmsg_get_string(tb[EPCS_EDCA_BE + aci]), aci,
			    &edca))
			return UBUS_STATUS_INVALID_ARGUMENT;
	}

	hapd = hostapd_ubus_sta_bss(hapd, addr, &sta);
	if (!os_strcmp(method, "epcs_request"))
		ret = hostapd_epcs_request(hapd, addr, &edca);
	else if (!os_strcmp(method, "epcs_update"))
		ret = hostapd_epcs_update(hapd, addr, &edca);
	else
		ret = hostapd_epcs_teardown_request(hapd, addr);

	if (ret < 0 || os_strcmp(method, "epcs_request"))
		return hostapd_ubus_errno_status(ret);

	blob_buf_init(&b, 0);
	blobmsg_add_u32(&b, "dialog_token", ret);
	ubus_send_reply(ctx, req, b.head);

	return UBUS_STATUS_OK;
}
#endif /* CONFIG_IEEE80211BE */

#ifdef CONFIG_IEEE80211AX
enum {
	BTWT_LINK_ID,
	BTWT_ID,
	BTWT_DURATION,
	BTWT_MANTISSA,
	BTWT_EXPONENT,
	BTWT_TRIGGER,
	BTWT_FLOW_TYPE,
	BTWT_RECOMMENDATION,
	BTWT_DL_TID,
	BTWT_UL_TID,
	__BTWT_MAX
};

static const struct blobmsg_policy btwt_policy[__BTWT_MAX] = {
	[BTWT_LINK_ID] = { "link_id", BLOBMSG_TYPE_INT32 },
	[BTWT_ID] = { "id", BLOBMSG_TYPE_INT32 },
	[BTWT_DURATION] = { "duration", BLOBMSG_TYPE_INT32 },
	[BTWT_MANTISSA] = { "mantissa", BLOBMSG_TYPE_INT32 },
	[BTWT_EXPONENT] = { "exponent", BLOBMSG_TYPE_INT32 },
	[BTWT_TRIGGER] = { "trigger", BLOBMSG_TYPE_BOOL },
	[BTWT_FLOW_TYPE] = { "flow_type", BLOBMSG_TYPE_BOOL },
	[BTWT_RECOMMENDATION] = { "recommendation", BLOBMSG_TYPE_INT32 },
	[BTWT_DL_TID] = { "dl_tid", BLOBMSG_TYPE_INT32 },
	[BTWT_UL_TID] = { "ul_tid", BLOBMSG_TYPE_INT32 },
};

/* A schedule belongs to one link of an AP MLD, so the object of an AP MLD
 * needs the link and the object of a BSS takes none */
static struct hostapd_data *
hostapd_ubus_btwt_hapd(struct ubus_object *obj, struct blob_attr *link_id,
		       int *status)
{
	struct hostapd_data *hapd;

	*status = UBUS_STATUS_INVALID_ARGUMENT;
	if (!hostapd_ubus_obj_state(obj)->mld)
		return link_id ? NULL : get_hapd_from_object(obj);

	if (!link_id)
		return NULL;

	hapd = hostapd_ubus_link_hapd(obj, blobmsg_get_u32(link_id));
	if (!hapd)
		*status = UBUS_STATUS_NOT_FOUND;

	return hapd;
}

static int hostapd_ubus_btwt_status(int ret)
{
	switch (ret) {
	case 0:
		return 0;
	case -EINVAL:
	case -EEXIST:
	case -EBUSY:
	case -EALREADY:
		return UBUS_STATUS_INVALID_ARGUMENT;
	case -ENOENT:
		return UBUS_STATUS_NOT_FOUND;
	case -EOPNOTSUPP:
		return UBUS_STATUS_NOT_SUPPORTED;
	default:
		return UBUS_STATUS_UNKNOWN_ERROR;
	}
}

static bool hostapd_ubus_btwt_u8(struct blob_attr *attr, u32 max, u8 *val)
{
	u32 v;

	if (!attr)
		return true;

	v = blobmsg_get_u32(attr);
	if (v > max)
		return false;

	*val = v;
	return true;
}

static int
hostapd_bss_btwt_add(struct ubus_context *ctx, struct ubus_object *obj,
		     struct ubus_request_data *req, const char *method,
		     struct blob_attr *msg)
{
	struct blob_attr *tb[__BTWT_MAX];
	struct broadcast_twt_param param = {
		.persist = HOSTAPD_BTWT_PERSISTENCE,
	};
	struct hostapd_data *hapd;
	int status;
	u32 mantissa;

	blobmsg_parse(btwt_policy, __BTWT_MAX, tb, blob_data(msg), blob_len(msg));

	hapd = hostapd_ubus_btwt_hapd(obj, tb[BTWT_LINK_ID], &status);
	if (!hapd)
		return status;

	if (!tb[BTWT_ID] || !tb[BTWT_DURATION] || !tb[BTWT_MANTISSA] ||
	    !tb[BTWT_EXPONENT])
		return UBUS_STATUS_INVALID_ARGUMENT;

	mantissa = blobmsg_get_u32(tb[BTWT_MANTISSA]);
	if (mantissa > 0xffff ||
	    !hostapd_ubus_btwt_u8(tb[BTWT_ID], 255, &param.id) ||
	    !hostapd_ubus_btwt_u8(tb[BTWT_DURATION], 255, &param.min_wake_dur) ||
	    !hostapd_ubus_btwt_u8(tb[BTWT_EXPONENT], 255, &param.wake_intv_exp) ||
	    !hostapd_ubus_btwt_u8(tb[BTWT_RECOMMENDATION], 255,
				  &param.recommendation))
		return UBUS_STATUS_INVALID_ARGUMENT;

	if (param.recommendation == TWT_BCAST_RECOMMENDATION_RTWT) {
		param.dl_tids = 0xff;
		param.ul_tids = 0xff;
	} else if (tb[BTWT_DL_TID] || tb[BTWT_UL_TID]) {
		return UBUS_STATUS_INVALID_ARGUMENT;
	}

	if (!hostapd_ubus_btwt_u8(tb[BTWT_DL_TID], 255, &param.dl_tids) ||
	    !hostapd_ubus_btwt_u8(tb[BTWT_UL_TID], 255, &param.ul_tids))
		return UBUS_STATUS_INVALID_ARGUMENT;

	param.wake_intv_mantissa = mantissa;
	if (tb[BTWT_TRIGGER])
		param.trigger = blobmsg_get_bool(tb[BTWT_TRIGGER]);
	if (tb[BTWT_FLOW_TYPE])
		param.flow_type = blobmsg_get_bool(tb[BTWT_FLOW_TYPE]);

	return hostapd_ubus_btwt_status(hostapd_btwt_add(hapd, &param,
							 HOSTAPD_BTWT_SOURCE_UBUS));
}

static int
hostapd_bss_btwt_del(struct ubus_context *ctx, struct ubus_object *obj,
		     struct ubus_request_data *req, const char *method,
		     struct blob_attr *msg)
{
	struct blob_attr *tb[__BTWT_MAX];
	struct hostapd_data *hapd;
	int status;
	u8 id;

	blobmsg_parse(btwt_policy, __BTWT_MAX, tb, blob_data(msg), blob_len(msg));

	hapd = hostapd_ubus_btwt_hapd(obj, tb[BTWT_LINK_ID], &status);
	if (!hapd)
		return status;

	if (!tb[BTWT_ID] || !hostapd_ubus_btwt_u8(tb[BTWT_ID], 255, &id))
		return UBUS_STATUS_INVALID_ARGUMENT;

	return hostapd_ubus_btwt_status(hostapd_btwt_del(hapd, id,
							 HOSTAPD_BTWT_SOURCE_UBUS));
}

static const char *hostapd_ubus_btwt_source(struct hostapd_btwt *entry)
{
	if (entry->configured)
		return "config";

	return entry->demand ? "demand" : "runtime";
}

static void hostapd_ubus_btwt_list_bss(struct hostapd_data *hapd)
{
	struct hostapd_btwt *entry;
	void *t;

	dl_list_for_each(entry, &hapd->btwt_sp_list, struct hostapd_btwt,
			 list) {
		struct broadcast_twt_param *param = &entry->param;

		t = blobmsg_open_table(&b, NULL);
#ifdef CONFIG_IEEE80211BE
		if (hapd->conf->mld_ap)
			blobmsg_add_u32(&b, "link_id", hapd->mld_link_id);
#endif /* CONFIG_IEEE80211BE */
		blobmsg_add_u32(&b, "id", param->id);
		blobmsg_add_u32(&b, "duration", param->min_wake_dur);
		blobmsg_add_u32(&b, "mantissa", param->wake_intv_mantissa);
		blobmsg_add_u32(&b, "exponent", param->wake_intv_exp);
		blobmsg_add_u8(&b, "trigger", param->trigger);
		blobmsg_add_u8(&b, "flow_type", param->flow_type);
		blobmsg_add_u32(&b, "recommendation", param->recommendation);
		blobmsg_add_u32(&b, "persistence", param->persist);
		blobmsg_add_string(&b, "source", hostapd_ubus_btwt_source(entry));
		blobmsg_add_u8(&b, "active", entry->active);
		blobmsg_add_u8(&b, "terminating", entry->ending);
		if (param->recommendation == TWT_BCAST_RECOMMENDATION_RTWT) {
			blobmsg_add_u32(&b, "dl_tid", param->dl_tids);
			blobmsg_add_u32(&b, "ul_tid", param->ul_tids);
			blobmsg_add_u32(&b, "members", entry->members);
		}
		blobmsg_close_table(&b, t);
	}
}

static int
hostapd_bss_btwt_list(struct ubus_context *ctx, struct ubus_object *obj,
		      struct ubus_request_data *req, const char *method,
		      struct blob_attr *msg)
{
	struct hostapd_data *hapd = get_hapd_from_object(obj);
	void *a;

	blob_buf_init(&b, 0);
	a = blobmsg_open_array(&b, "schedules");
#ifdef CONFIG_IEEE80211BE
	if (hostapd_ubus_obj_state(obj)->mld) {
		struct hostapd_ubus_mld *umld;
		unsigned int i;

		umld = container_of(hostapd_ubus_obj_state(obj),
				    struct hostapd_ubus_mld, ubus);
		for (i = 0; i < MAX_NUM_MLD_LINKS; i++)
			if (umld->links[i])
				hostapd_ubus_btwt_list_bss(umld->links[i]);
		hapd = NULL;
	}
#endif /* CONFIG_IEEE80211BE */
	if (hapd)
		hostapd_ubus_btwt_list_bss(hapd);
	blobmsg_close_array(&b, a);
	ubus_send_reply(ctx, req, b.head);

	return 0;
}
#endif /* CONFIG_IEEE80211AX */

static const struct ubus_method bss_methods[] = {
	UBUS_METHOD_NOARG("reload", hostapd_bss_reload),
	UBUS_METHOD_NOARG("get_clients", hostapd_bss_get_clients),
#ifdef CONFIG_TAXONOMY
	UBUS_METHOD("get_sta_ies", hostapd_bss_get_sta_ies, addr_policy),
#endif
	UBUS_METHOD_NOARG("get_status", hostapd_bss_get_status),
	UBUS_METHOD("del_client", hostapd_bss_del_client, del_policy),
#ifdef CONFIG_AIRTIME_POLICY
	UBUS_METHOD("update_airtime", hostapd_bss_update_airtime, airtime_policy),
#endif
	UBUS_METHOD_NOARG("list_bans", hostapd_bss_list_bans),
#ifdef CONFIG_WPS
	UBUS_METHOD("wps_start", hostapd_bss_wps_start, wps_link_policy),
	UBUS_METHOD_NOARG("wps_status", hostapd_bss_wps_status),
	UBUS_METHOD("wps_cancel", hostapd_bss_wps_cancel, wps_link_policy),
#endif
	UBUS_METHOD_NOARG("update_beacon", hostapd_bss_update_beacon),
	UBUS_METHOD_NOARG("get_features", hostapd_bss_get_features),
#ifdef CONFIG_IEEE80211BE
	UBUS_METHOD("ttlm_advertise", hostapd_bss_ttlm_advertise, adv_ttlm_policy),
	UBUS_METHOD("ttlm_negotiation", hostapd_bss_ttlm_negotiation, neg_ttlm_policy),
	UBUS_METHOD("ttlm_request", hostapd_bss_ttlm_request, neg_ttlm_pref_policy),
	UBUS_METHOD("ttlm_teardown", hostapd_bss_ttlm_teardown, sta_addr_policy),
	UBUS_METHOD("epcs_request", hostapd_bss_epcs, epcs_policy),
	UBUS_METHOD("epcs_update", hostapd_bss_epcs, epcs_policy),
	UBUS_METHOD("epcs_teardown", hostapd_bss_epcs, sta_addr_policy),
#endif
#ifdef NEED_AP_MLME
	UBUS_METHOD("switch_chan", hostapd_switch_chan, csa_policy),
#endif
	UBUS_METHOD("set_vendor_elements", hostapd_vendor_elements, ve_policy),
#ifdef CONFIG_IEEE80211AX
	UBUS_METHOD("btwt_add", hostapd_bss_btwt_add, btwt_policy),
	UBUS_METHOD("btwt_del", hostapd_bss_btwt_del, btwt_policy),
	UBUS_METHOD_NOARG("btwt_list", hostapd_bss_btwt_list),
#endif /* CONFIG_IEEE80211AX */
#ifdef CONFIG_ROBUST_AV
	UBUS_METHOD("dscp_policy_request", hostapd_dscp_policy_request, dscp_req_policy),
	UBUS_METHOD("robust_av_disallow", hostapd_robust_av_disallow, robust_av_disallow_policy),
	UBUS_METHOD("robust_av_configure", hostapd_robust_av_configure_call, robust_av_conf_policy),
#endif
	UBUS_METHOD("notify_response", hostapd_notify_response, notify_policy),
	UBUS_METHOD("bss_transition_query_answer", hostapd_bss_transition_query_answer, btq_policy),
	UBUS_METHOD("bss_mgmt_enable", hostapd_bss_mgmt_enable, bss_mgmt_enable_policy),
	UBUS_METHOD_NOARG("rrm_nr_get_own", hostapd_rrm_nr_get_own),
	UBUS_METHOD_NOARG("rrm_nr_list", hostapd_rrm_nr_list),
	UBUS_METHOD("rrm_nr_set", hostapd_rrm_nr_set, nr_set_policy),
	UBUS_METHOD("rrm_beacon_req", hostapd_rrm_beacon_req, beacon_req_policy),
	UBUS_METHOD("link_measurement_req", hostapd_rrm_lm_req, lm_req_policy),
#ifdef CONFIG_WNM_AP
	UBUS_METHOD("bss_transition_request", hostapd_bss_transition_request, bss_tr_policy),
#endif
};

static struct ubus_object_type bss_object_type =
	UBUS_OBJECT_TYPE("hostapd_bss", bss_methods);

static int avl_compare_macaddr(const void *k1, const void *k2, void *ptr)
{
	return memcmp(k1, k2, ETH_ALEN);
}

static int
hostapd_wired_get_clients(struct ubus_context *ctx, struct ubus_object *obj,
			  struct ubus_request_data *req, const char *method,
			  struct blob_attr *msg)
{
	struct hostapd_data *hapd = get_hapd_from_object(obj);
	struct sta_info *sta;
	void *list, *c;
	char mac_buf[20];
	static const struct {
		const char *name;
		uint32_t flag;
	} sta_flags[] = {
		{ "authorized", WLAN_STA_AUTHORIZED },
	};

	blob_buf_init(&b, 0);
	list = blobmsg_open_table(&b, "clients");
	for (sta = hapd->sta_list; sta; sta = sta->next) {
		int i;

		sprintf(mac_buf, MACSTR, MAC2STR(sta->addr));
		c = blobmsg_open_table(&b, mac_buf);
		for (i = 0; i < ARRAY_SIZE(sta_flags); i++)
			blobmsg_add_u8(&b, sta_flags[i].name,
				       !!(sta->flags & sta_flags[i].flag));

		blobmsg_close_table(&b, c);
	}
	blobmsg_close_array(&b, list);
	ubus_send_reply(ctx, req, b.head);

	return 0;
}

static int
hostapd_wired_get_status(struct ubus_context *ctx, struct ubus_object *obj,
			 struct ubus_request_data *req, const char *method,
			 struct blob_attr *msg)
{
	struct hostapd_data *hapd = get_hapd_from_object(obj);
	char iface_name[17];

	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "driver", hapd->driver->name);
	blobmsg_add_string(&b, "status", hostapd_state_text(hapd->iface->state));

	snprintf(iface_name, 17, "%s", hapd->iface->phy);
	blobmsg_add_string(&b, "iface", iface_name);

	ubus_send_reply(ctx, req, b.head);

	return 0;
}

static int
hostapd_wired_del_clients(struct ubus_context *ctx, struct ubus_object *obj,
			  struct ubus_request_data *req, const char *method,
			  struct blob_attr *msg)
{
	struct hostapd_data *hapd = get_hapd_from_object(obj);

	hostapd_free_stas(hapd);

	return 0;
}

static const struct ubus_method wired_methods[] = {
	UBUS_METHOD_NOARG("reload", hostapd_bss_reload),
	UBUS_METHOD_NOARG("get_clients", hostapd_wired_get_clients),
	UBUS_METHOD_NOARG("del_clients", hostapd_wired_del_clients),
	UBUS_METHOD_NOARG("get_status", hostapd_wired_get_status),
};

static struct ubus_object_type wired_object_type =
	UBUS_OBJECT_TYPE("hostapd_wired", wired_methods);

static void hostapd_ubus_obj_add(struct hostapd_ubus_bss *ubus, const char *ifname,
				 bool wired)
{
	struct ubus_object *obj = &ubus->obj;
	char *name;

	if (asprintf(&name, "hostapd.%s", ifname) < 0)
		return;

	avl_init(&ubus->banned, avl_compare_macaddr, false, NULL);
	obj->name = name;
	if (wired) {
		obj->type = &wired_object_type;
		obj->methods = wired_object_type.methods;
		obj->n_methods = wired_object_type.n_methods;
	} else {
		obj->type = &bss_object_type;
		obj->methods = bss_object_type.methods;
		obj->n_methods = bss_object_type.n_methods;
		obj->subscribe_cb = hostapd_bss_subscribe_cb;
	}

	if (ctx && !ubus_add_object(ctx, obj)) {
		hostapd_ubus_ref_inc();
		return;
	}

	if (ctx && !ctx->sock.eof)
		return;

	dl_list_add_tail(&ubus_pending, &ubus->pending);
	hostapd_ubus_ref_inc();
	if (!ctx && !eloop_is_timeout_registered(ubus_connect_timeout, NULL, NULL))
		eloop_register_timeout(1, 0, ubus_connect_timeout, NULL, NULL);
}

static void hostapd_ubus_obj_free(struct hostapd_ubus_bss *ubus)
{
	struct ubus_object *obj = &ubus->obj;
	char *name = (char *) obj->name;

	if (ubus->pending.next) {
		dl_list_del(&ubus->pending);
		hostapd_ubus_ref_dec();
	} else if (ctx && obj->id) {
		ubus_remove_object(ctx, obj);
		hostapd_ubus_ref_dec();
	}

	if (name)
		hostapd_bss_flush_bans(ubus);

	free(name);
	obj->name = NULL;
}

#ifdef CONFIG_IEEE80211BE
/* Each link holds a copy of the disallow lists of the AP MLD */
static void hostapd_ubus_mld_robust_av_copy(struct hostapd_ubus_mld *umld,
					    struct hostapd_data *hapd)
{
#ifdef CONFIG_ROBUST_AV
	struct hostapd_ubus_bss *other;
	unsigned int i;
	int kind;

	for (i = 0; i < MAX_NUM_MLD_LINKS; i++) {
		if (umld->links[i] && umld->links[i] != hapd)
			break;
	}
	if (i == MAX_NUM_MLD_LINKS)
		return;

	other = &umld->links[i]->ubus;
	for (kind = 0; kind < __HOSTAPD_ROBUST_AV_MAX; kind++)
		hostapd_robust_av_list_set(hapd, kind,
					   other->robust_av_disallow[kind],
					   other->robust_av_disallow_num[kind]);
#endif /* CONFIG_ROBUST_AV */
}

static bool hostapd_ubus_mld_add_link(struct hostapd_data *hapd)
{
	struct hostapd_ubus_mld *umld;
	unsigned int i;

	if (!hapd->conf->mld_ap || !hapd->mld)
		return false;

	if (hapd->ubus.mld_link)
		return true;

	umld = hostapd_ubus_mld_get(hapd->mld);
	if (!umld) {
		umld = os_zalloc(sizeof(*umld));
		if (!umld)
			return true;

		umld->mld = hapd->mld;
		umld->ubus.mld = true;
		dl_list_add(&ubus_mlds, &umld->list);
		hostapd_ubus_obj_add(&umld->ubus, hapd->conf->iface, false);
	}

	for (i = 0; i < MAX_NUM_MLD_LINKS && umld->links[i]; i++)
		;
	if (i == MAX_NUM_MLD_LINKS)
		return true;

	hostapd_ubus_mld_robust_av_copy(umld, hapd);

	umld->links[i] = hapd;
	hapd->ubus.mld_link = true;

	if (umld->ubus.mgmt_flags)
		__hostapd_bss_mgmt_enable(hapd, umld->ubus.mgmt_flags);
	if (umld->nr_list)
		hostapd_rrm_nr_set_list(hapd, umld->nr_list);

	return true;
}

static bool hostapd_ubus_mld_free_link(struct hostapd_data *hapd)
{
	struct hostapd_ubus_mld *umld;
	bool last = true;
	unsigned int i;

	if (!hapd->ubus.mld_link)
		return false;

	hapd->ubus.mld_link = false;
	umld = hostapd_ubus_mld_get(hapd->mld);
	if (!umld)
		return true;

	for (i = 0; i < MAX_NUM_MLD_LINKS; i++) {
		if (umld->links[i] == hapd)
			umld->links[i] = NULL;
		else if (umld->links[i])
			last = false;
	}

	if (!last)
		return true;

	hostapd_ubus_obj_free(&umld->ubus);
	dl_list_del(&umld->list);
	free(umld->nr_list);
	os_free(umld);

	return true;
}
#endif /* CONFIG_IEEE80211BE */

void hostapd_ubus_add_bss(struct hostapd_data *hapd)
{
#ifdef CONFIG_MESH
	if (hapd->conf->mesh & MESH_ENABLED)
		return;
#endif

	hostapd_ubus_init();

#ifdef CONFIG_IEEE80211BE
	if (hostapd_ubus_mld_add_link(hapd))
		return;
#endif /* CONFIG_IEEE80211BE */

	hostapd_ubus_obj_add(&hapd->ubus, hapd->conf->iface,
			     !strcmp(hapd->driver->name, "wired"));
}

void hostapd_ubus_free_bss(struct hostapd_data *hapd)
{
	int i;

	hostapd_ubus_deauth_flush(hapd);

	for (i = 0; i < __HOSTAPD_ROBUST_AV_MAX; i++) {
		os_free(hapd->ubus.robust_av_disallow[i]);
		hapd->ubus.robust_av_disallow[i] = NULL;
		hapd->ubus.robust_av_disallow_num[i] = 0;
	}

#ifdef CONFIG_MESH
	if (hapd->conf->mesh & MESH_ENABLED)
		return;
#endif

#ifdef CONFIG_IEEE80211BE
	if (hostapd_ubus_mld_free_link(hapd))
		return;
#endif /* CONFIG_IEEE80211BE */

	hostapd_ubus_obj_free(&hapd->ubus);
}

static void
hostapd_ubus_vlan_action(struct hostapd_data *hapd, struct hostapd_vlan *vlan,
			 const char *action)
{
	struct ubus_object *obj = hostapd_ubus_notify_obj(hapd);
	struct vlan_description *desc = &vlan->vlan_desc;
	void *c;
	int i;

	if (!obj->has_subscribers)
		return;

	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "ifname", vlan->ifname);
	blobmsg_add_string(&b, "bridge", vlan->bridge);
	blobmsg_add_u32(&b, "vlan_id", vlan->vlan_id);

	if (desc->notempty) {
		blobmsg_add_u32(&b, "untagged", desc->untagged);
		c = blobmsg_open_array(&b, "tagged");
		for (i = 0; i < ARRAY_SIZE(desc->tagged) && desc->tagged[i]; i++)
			blobmsg_add_u32(&b, "", desc->tagged[i]);
		blobmsg_close_array(&b, c);
	}

	ubus_notify(ctx, obj, action, b.head, -1);
}

void hostapd_ubus_add_vlan(struct hostapd_data *hapd, struct hostapd_vlan *vlan)
{
	hostapd_ubus_vlan_action(hapd, vlan, "vlan_add");
}

void hostapd_ubus_remove_vlan(struct hostapd_data *hapd, struct hostapd_vlan *vlan)
{
	hostapd_ubus_vlan_action(hapd, vlan, "vlan_remove");
}

struct ubus_event_req {
	struct ubus_notify_request nreq;
	int resp;
};

static void
ubus_event_cb(struct ubus_notify_request *req, int idx, int ret)
{
	struct ubus_event_req *ureq = container_of(req, struct ubus_event_req, nreq);

	ureq->resp = ret;
}

static u16 hostapd_ubus_ban_status(struct hostapd_data *hapd, const u8 *addr)
{
	struct ubus_banned_client *ban;

	if (!addr)
		return 0;

	ban = avl_find_element(&hostapd_ubus_state(hapd)->banned, addr, ban, avl);
	return ban ? ban->status : 0;
}

static int hostapd_ubus_request_status(struct hostapd_data *hapd,
				       struct hostapd_ubus_request *req,
				       const u8 *link_addr)
{
	const u8 bcast[ETH_ALEN] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	const char *types[HOSTAPD_UBUS_TYPE_MAX] = {
		[HOSTAPD_UBUS_PROBE_REQ] = "probe",
		[HOSTAPD_UBUS_AUTH_REQ] = "auth",
		[HOSTAPD_UBUS_ASSOC_REQ] = "assoc",
	};
	const char *type = "mgmt";
	struct ubus_event_req ureq = {};
	struct ubus_object *obj = hostapd_ubus_notify_obj(hapd);
	const u8 *addr;
	u16 ban_status;

	addr = req->mld_addr ? req->mld_addr : link_addr;

	ban_status = hostapd_ubus_ban_status(hapd, req->mld_addr);
	if (!ban_status)
		ban_status = hostapd_ubus_ban_status(hapd, link_addr);
	if (!ban_status)
		ban_status = hostapd_ubus_ban_status(hapd, bcast);
	if (ban_status)
		return ban_status;

	if (!obj->has_subscribers)
		return WLAN_STATUS_SUCCESS;

	if (req->type < ARRAY_SIZE(types))
		type = types[req->type];

	blob_buf_init(&b, 0);
	blobmsg_add_macaddr(&b, "address", addr);
	blobmsg_add_string(&b, "ifname", hapd->conf->iface);
	if (req->mgmt_frame)
		blobmsg_add_macaddr(&b, "target", req->mgmt_frame->da);
	if (req->ssi_signal)
		blobmsg_add_u32(&b, "signal", req->ssi_signal);
	blobmsg_add_u32(&b, "freq", hapd->iface->freq);

	if (req->elems) {
		if(req->elems->ht_capabilities)
		{
			struct ieee80211_ht_capabilities *ht_capabilities;
			void *ht_cap, *ht_cap_mcs_set, *mcs_set;


			ht_capabilities = (struct ieee80211_ht_capabilities*) req->elems->ht_capabilities;
			ht_cap = blobmsg_open_table(&b, "ht_capabilities");
			blobmsg_add_u16(&b, "ht_capabilities_info", ht_capabilities->ht_capabilities_info);
			ht_cap_mcs_set = blobmsg_open_table(&b, "supported_mcs_set");
			blobmsg_add_u16(&b, "a_mpdu_params", ht_capabilities->a_mpdu_params);
			blobmsg_add_u16(&b, "ht_extended_capabilities", ht_capabilities->ht_extended_capabilities);
			blobmsg_add_u32(&b, "tx_bf_capability_info", ht_capabilities->tx_bf_capability_info);
			blobmsg_add_u16(&b, "asel_capabilities", ht_capabilities->asel_capabilities);
			mcs_set = blobmsg_open_array(&b, "supported_mcs_set");
			for (int i = 0; i < 16; i++) {
				blobmsg_add_u16(&b, NULL, (u16) ht_capabilities->supported_mcs_set[i]);
			}
			blobmsg_close_array(&b, mcs_set);
			blobmsg_close_table(&b, ht_cap_mcs_set);
			blobmsg_close_table(&b, ht_cap);
		}
		if(req->elems->vht_capabilities)
		{
			struct ieee80211_vht_capabilities *vht_capabilities;
			void *vht_cap, *vht_cap_mcs_set;

			vht_capabilities = (struct ieee80211_vht_capabilities*) req->elems->vht_capabilities;
			vht_cap = blobmsg_open_table(&b, "vht_capabilities");
			blobmsg_add_u32(&b, "vht_capabilities_info", vht_capabilities->vht_capabilities_info);
			vht_cap_mcs_set = blobmsg_open_table(&b, "vht_supported_mcs_set");
			blobmsg_add_u16(&b, "rx_map", vht_capabilities->vht_supported_mcs_set.rx_map);
			blobmsg_add_u16(&b, "rx_highest", vht_capabilities->vht_supported_mcs_set.rx_highest);
			blobmsg_add_u16(&b, "tx_map", vht_capabilities->vht_supported_mcs_set.tx_map);
			blobmsg_add_u16(&b, "tx_highest", vht_capabilities->vht_supported_mcs_set.tx_highest);
			blobmsg_close_table(&b, vht_cap_mcs_set);
			blobmsg_close_table(&b, vht_cap);
		}
	}

	if (!hostapd_ubus_state(hapd)->notify_response) {
		ubus_notify(ctx, obj, type, b.head, -1);
		return WLAN_STATUS_SUCCESS;
	}

	if (ubus_notify_async(ctx, obj, type, b.head, &ureq.nreq))
		return WLAN_STATUS_SUCCESS;

	ureq.nreq.status_cb = ubus_event_cb;
	ubus_complete_request(ctx, &ureq.nreq.req, 100);

	if (ureq.resp)
		return ureq.resp;

	return WLAN_STATUS_SUCCESS;
}

int hostapd_ubus_handle_event(struct hostapd_data *hapd, struct hostapd_ubus_request *req)
{
	const u8 *link_addr = req->mgmt_frame ? req->mgmt_frame->sa : req->addr;
	int status;

	status = hostapd_ubus_request_status(hapd, req, link_addr);

	/* A pending Deauthentication would end the new association */
	if (status == WLAN_STATUS_SUCCESS &&
	    req->type != HOSTAPD_UBUS_PROBE_REQ) {
		hostapd_ubus_deauth_cancel(hapd, req->mld_addr);
		hostapd_ubus_deauth_cancel(hapd, link_addr);
	}

	return status;
}

void hostapd_ubus_notify(struct hostapd_data *hapd, const char *type, const u8 *addr)
{
	struct ubus_object *obj = hostapd_ubus_notify_obj(hapd);

	if (!obj->has_subscribers)
		return;

	if (!addr)
		return;

	blob_buf_init(&b, 0);
	blobmsg_add_macaddr(&b, "address", addr);
	blobmsg_add_string(&b, "ifname", hapd->conf->iface);

	ubus_notify(ctx, obj, type, b.head, -1);
}

/* The links of an AP MLD share one object, on which the station of the
 * association link stands for the non-AP MLD. */
void hostapd_ubus_notify_sta(struct hostapd_data *hapd, const char *type,
			     struct sta_info *sta)
{
	if (hostapd_sta_is_link_sta(hapd, sta))
		return;

	hostapd_ubus_notify(hapd, type, sta->addr);
}

/* `frame`: the body of the frame that rsn_error names. `status`: the Status
 * Code of the reply to the station, 0 where it gets none. `reason`: the Reason
 * Code of the frame that ends the connection where a driver with its own SME
 * accepted it, 0 otherwise. */
static void
hostapd_ubus_notify_connect_failure(struct hostapd_data *hapd, const char *type,
				    const u8 *addr, u16 status, u16 reason,
				    enum hostapd_ubus_rsn_error rsn_error,
				    const u8 *frame, size_t len)
{
	struct ubus_object *obj = hostapd_ubus_notify_obj(hapd);

	if (!obj->has_subscribers)
		return;

	if (!addr)
		return;

	blob_buf_init(&b, 0);
	blobmsg_add_macaddr(&b, "address", addr);
	blobmsg_add_string(&b, "ifname", hapd->conf->iface);
	blobmsg_add_macaddr(&b, "bssid", hapd->own_addr);
#ifdef CONFIG_IEEE80211BE
	if (hapd->conf->mld_ap)
		blobmsg_add_u32(&b, "link_id", hapd->mld_link_id);
#endif /* CONFIG_IEEE80211BE */
	if (status)
		blobmsg_add_u32(&b, "status", status);
	if (reason)
		blobmsg_add_u32(&b, "reason", reason);
	if (rsn_error != HOSTAPD_UBUS_RSN_ERROR_NONE)
		blobmsg_add_u32(&b, "rsn_error", rsn_error);
	if (frame && len && blobmsg_add_hex(&b, "frame", frame, len))
		return;

	ubus_notify(ctx, obj, type, b.head, -1);
}

void hostapd_ubus_notify_key_mismatch(struct hostapd_data *hapd, const u8 *addr,
				      u16 status,
				      enum hostapd_ubus_rsn_error rsn_error,
				      const u8 *frame, size_t len)
{
	hostapd_ubus_notify_connect_failure(hapd, "key-mismatch", addr, status,
					    0, rsn_error, frame, len);
}

void hostapd_ubus_notify_connect_refused(struct hostapd_data *hapd,
					 const u8 *addr, u16 status,
					 u16 reason,
					 enum hostapd_ubus_rsn_error rsn_error,
					 const u8 *frame, size_t len)
{
	hostapd_ubus_notify_connect_failure(hapd, "connect-refused", addr,
					    status, reason, rsn_error, frame,
					    len);
}

/* A non-AP MLD is known by its MLD MAC address, which is what get_clients and
 * the station table report, while the entry held by an affiliated link carries
 * the address of that link alone. Name the station the same way everywhere. */
static const u8 *hostapd_ubus_sta_addr(struct hostapd_data *hapd,
				       struct sta_info *sta)
{
#ifdef CONFIG_IEEE80211BE
	if (ap_sta_is_mld(hapd, sta) &&
	    !is_zero_ether_addr(sta->mld_info.common_info.mld_addr))
		return sta->mld_info.common_info.mld_addr;
#endif /* CONFIG_IEEE80211BE */

	return sta->addr;
}

void hostapd_ubus_notify_authorized(struct hostapd_data *hapd, struct sta_info *sta,
				    const char *auth_alg)
{
	struct ubus_object *obj = hostapd_ubus_notify_obj(hapd);

	if (!obj->has_subscribers || hostapd_sta_is_link_sta(hapd, sta))
		return;

	blob_buf_init(&b, 0);
	blobmsg_add_macaddr(&b, "address", hostapd_ubus_sta_addr(hapd, sta));
	if (sta->vlan_id)
		blobmsg_add_u32(&b, "vlan", sta->vlan_id);
	blobmsg_add_string(&b, "ifname", hapd->conf->iface);
	if (auth_alg)
		blobmsg_add_string(&b, "auth-alg", auth_alg);
	if (sta->bandwidth[0] || sta->bandwidth[1]) {
		void *r = blobmsg_open_array(&b, "rate-limit");

		blobmsg_add_u32(&b, "", sta->bandwidth[0]);
		blobmsg_add_u32(&b, "", sta->bandwidth[1]);
		blobmsg_close_array(&b, r);
	}
	hostapd_ubus_sta_mld_add(hapd, sta);

	ubus_notify(ctx, obj, "sta-authorized", b.head, -1);
}

void hostapd_ubus_notify_sta_links(struct hostapd_data *hapd, struct sta_info *sta)
{
	struct ubus_object *obj = hostapd_ubus_notify_obj(hapd);

	if (!obj->has_subscribers)
		return;

	blob_buf_init(&b, 0);
	blobmsg_add_macaddr(&b, "address", hostapd_ubus_sta_addr(hapd, sta));
	blobmsg_add_string(&b, "ifname", hapd->conf->iface);
	hostapd_ubus_sta_mld_add(hapd, sta);

	ubus_notify(ctx, obj, "sta-links-changed", b.head, -1);
}

static void
hostapd_ubus_beacon_report_add(struct rrm_measurement_beacon_report *rep,
			       size_t len)
{
	char *encoded;

	blobmsg_add_u16(&b, "op-class", rep->op_class);
	blobmsg_add_u16(&b, "channel", rep->channel);
	blobmsg_add_u64(&b, "start-time", rep->start_time);
	blobmsg_add_u16(&b, "duration", rep->duration);
	blobmsg_add_u16(&b, "report-info", rep->report_info);
	blobmsg_add_u16(&b, "rcpi", rep->rcpi);
	blobmsg_add_u16(&b, "rsni", rep->rsni);
	blobmsg_add_macaddr(&b, "bssid", rep->bssid);
	blobmsg_add_u16(&b, "antenna-id", rep->antenna_id);
	blobmsg_add_u32(&b, "parent-tsf", rep->parent_tsf);
	encoded = base64_encode(rep, len, NULL);
	if (encoded) {
		blobmsg_add_string(&b, "report", encoded);
		os_free(encoded);
	}
}

/* rep is NULL for a report without a Measurement Report field */
void hostapd_ubus_notify_beacon_report(
	struct hostapd_data *hapd, const u8 *addr, u8 token, u8 meas_token,
	u8 rep_mode, struct rrm_measurement_beacon_report *rep, size_t len)
{
	struct ubus_object *obj = hostapd_ubus_notify_obj(hapd);

	if (!obj->has_subscribers)
		return;

	if (!addr)
		return;

	blob_buf_init(&b, 0);
	blobmsg_add_macaddr(&b, "address", addr);
	blobmsg_add_u32(&b, "token", token);
	blobmsg_add_u32(&b, "measurement-token", meas_token);
	/* The Dialog Token counts per BSS, and the links of an AP MLD share
	 * the interface name. */
	blobmsg_add_string(&b, "ifname", hapd->conf->iface);
	blobmsg_add_u16(&b, "rep-mode", rep_mode);
	if (rep)
		hostapd_ubus_beacon_report_add(rep, len);
	ubus_notify(ctx, obj, "beacon-report", b.head, -1);
}

void hostapd_ubus_notify_radar_detected(struct hostapd_iface *iface, int frequency,
					int chan_width, int cf1, int cf2)
{
	struct hostapd_data *hapd;
	int i;

	if (!ctx)
		return;

	blob_buf_init(&b, 0);
	blobmsg_add_u16(&b, "frequency", frequency);
	blobmsg_add_u16(&b, "width", chan_width);
	blobmsg_add_u16(&b, "center1", cf1);
	blobmsg_add_u16(&b, "center2", cf2);

	for (i = 0; i < iface->num_bss; i++) {
		hapd = iface->bss[i];
		ubus_notify(ctx, hostapd_ubus_notify_obj(hapd), "radar-detected", b.head, -1);
	}
}

#ifdef CONFIG_WNM_AP
static void hostapd_ubus_notify_bss_transition_add_candidate_list(
	const u8 *candidate_list, u16 candidate_list_len)
{
	char *cl_str;
	int i;

	if (candidate_list_len == 0)
		return;

	cl_str = blobmsg_alloc_string_buffer(&b, "candidate-list", candidate_list_len * 2 + 1);
	for (i = 0; i < candidate_list_len; i++)
		snprintf(&cl_str[i*2], 3, "%02X", candidate_list[i]);
	blobmsg_add_string_buffer(&b);

}
#endif

void hostapd_ubus_notify_bss_transition_response(
	struct hostapd_data *hapd, const u8 *addr, u8 dialog_token, u8 status_code,
	u8 bss_termination_delay, const u8 *target_bssid,
	const u8 *candidate_list, u16 candidate_list_len)
{
#ifdef CONFIG_WNM_AP
	struct ubus_object *obj = hostapd_ubus_notify_obj(hapd);

	if (!obj->has_subscribers)
		return;

	if (!addr)
		return;

	blob_buf_init(&b, 0);
	blobmsg_add_macaddr(&b, "address", addr);
	blobmsg_add_u32(&b, "dialog-token", dialog_token);
	blobmsg_add_u32(&b, "status-code", status_code);
	blobmsg_add_u32(&b, "bss-termination-delay", bss_termination_delay);
	if (target_bssid)
		blobmsg_add_macaddr(&b, "target-bssid", target_bssid);

	hostapd_ubus_notify_bss_transition_add_candidate_list(candidate_list, candidate_list_len);

	ubus_notify(ctx, obj, "bss-transition-response", b.head, -1);
#endif
}

int hostapd_ubus_notify_bss_transition_query(
	struct hostapd_data *hapd, const u8 *addr, u8 dialog_token, u8 reason,
	const u8 *candidate_list, u16 candidate_list_len)
{
#ifdef CONFIG_WNM_AP
	struct ubus_object *obj = hostapd_ubus_notify_obj(hapd);
	struct ubus_event_req ureq = {};

	if (!obj->has_subscribers)
		return 0;

	if (!addr)
		return 0;

	blob_buf_init(&b, 0);
	blobmsg_add_macaddr(&b, "address", addr);
	blobmsg_add_u32(&b, "dialog-token", dialog_token);
	blobmsg_add_u32(&b, "reason", reason);
	hostapd_ubus_notify_bss_transition_add_candidate_list(candidate_list, candidate_list_len);

	if (hostapd_ubus_obj_state(obj)->answer_bss_transition_query) {
		ubus_notify(ctx, obj, "bss-transition-query", b.head, -1);
		return 1;
	}

	if (!hostapd_ubus_state(hapd)->notify_response) {
		ubus_notify(ctx, obj, "bss-transition-query", b.head, -1);
		return 0;
	}

	if (ubus_notify_async(ctx, obj, "bss-transition-query", b.head, &ureq.nreq))
		return 0;

	ureq.nreq.status_cb = ubus_event_cb;
	ubus_complete_request(ctx, &ureq.nreq.req, 100);

	return ureq.resp;
#else
	return 0;
#endif
}

/* `body` starts at the Category octet of the Action frame */
void hostapd_ubus_notify_action_frame(struct hostapd_data *hapd,
				      const char *type, const u8 *addr,
				      const u8 *body, size_t body_len)
{
	struct ubus_object *obj = hostapd_ubus_notify_obj(hapd);

	if (!obj->has_subscribers)
		return;

	if (!addr || !body || !body_len)
		return;

	blob_buf_init(&b, 0);
	blobmsg_add_macaddr(&b, "address", addr);
	blobmsg_add_string(&b, "ifname", hapd->conf->iface);
	blobmsg_add_string(&b, "type", type);
	if (blobmsg_add_hex(&b, "frame", body, body_len))
		return;

	ubus_notify(ctx, obj, "action-frame", b.head, -1);
}

#ifdef CONFIG_ROBUST_AV
/*
 * One descriptor of an MSCS or SCS request that hostapd accepted, a removal
 * request whatever its status, or a rule that hostapd removed itself
 * (autonomous). `element` is the whole descriptor element. `sta` is the
 * station entry of the association link of a non-AP MLD. `configured` marks
 * the removal of a configured rule, not of a request of the station.
 */
void hostapd_ubus_notify_robust_av(struct hostapd_data *hapd,
				   struct sta_info *sta,
				   enum hostapd_robust_av_kind kind,
				   const u8 *elem, size_t elem_len,
				   u16 status, bool autonomous,
				   bool configured)
{
	struct ubus_object *obj = hostapd_ubus_notify_obj(hapd);

	if (!obj->has_subscribers)
		return;

	blob_buf_init(&b, 0);
	blobmsg_add_macaddr(&b, "address", hostapd_ubus_sta_addr(hapd, sta));
	blobmsg_add_string(&b, "ifname", hapd->conf->iface);
	blobmsg_add_macaddr(&b, "bssid", hapd->own_addr);
#ifdef CONFIG_IEEE80211BE
	if (ap_sta_is_mld(hapd, sta) && hapd->mld)
		blobmsg_add_macaddr(&b, "ap_mld_address", hapd->mld->mld_addr);
#endif /* CONFIG_IEEE80211BE */
	blobmsg_add_string(&b, "kind",
			   kind == HOSTAPD_ROBUST_AV_MSCS ? "mscs" : "scs");
	if (blobmsg_add_hex(&b, "element", elem, elem_len))
		return;
	blobmsg_add_u32(&b, "status", status);
	blobmsg_add_u8(&b, "autonomous", autonomous);
	if (configured)
		blobmsg_add_u8(&b, "configured", 1);

	ubus_notify(ctx, obj, "robust-av", b.head, -1);
}
#endif /* CONFIG_ROBUST_AV */

#ifdef CONFIG_IEEE80211BE
void hostapd_ubus_notify_epcs(struct hostapd_data *hapd, struct sta_info *sta,
			      const char *cause, const char *initiator,
			      u16 status)
{
	struct ubus_object *obj = hostapd_ubus_notify_obj(hapd);

	if (!obj->has_subscribers)
		return;

	blob_buf_init(&b, 0);
	blobmsg_add_macaddr(&b, "address", sta->addr);
	blobmsg_add_string(&b, "ifname", hapd->conf->iface);
	if (hapd->mld)
		blobmsg_add_macaddr(&b, "ap_mld_address", hapd->mld->mld_addr);
	blobmsg_add_string(&b, "state",
			   sta->epcs_enabled ? "enabled" : "torn-down");
	blobmsg_add_string(&b, "cause", cause);
	if (initiator)
		blobmsg_add_string(&b, "initiator", initiator);
	blobmsg_add_u32(&b, "status", status);

	ubus_notify(ctx, obj, "epcs", b.head, -1);
}
#endif /* CONFIG_IEEE80211BE */

#ifdef CONFIG_APUP
void hostapd_ubus_notify_apup_newpeer(
	struct hostapd_data *hapd, const u8 *addr, const char *ifname)
{
	struct ubus_object *obj = hostapd_ubus_notify_obj(hapd);

	if (!obj->has_subscribers)
		return;

	blob_buf_init(&b, 0);
	blobmsg_add_macaddr(&b, "address", addr);
	blobmsg_add_string(&b, "ifname", ifname);

	ubus_notify(ctx, obj, "apup-newpeer", b.head, -1);
}
#endif // def CONFIG_APUP

void hostapd_ubus_notify_csa(struct hostapd_data *hapd, int freq)
{
	struct ubus_object *obj = hostapd_ubus_notify_obj(hapd);

	if (!obj->has_subscribers)
		return;

	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "ifname", hapd->conf->iface);
	blobmsg_add_u32(&b, "freq", freq);
	blobmsg_printf(&b, "bssid", MACSTR, MAC2STR(hapd->own_addr));

	ubus_notify(ctx, obj, "channel-switch", b.head, -1);
}

void hostapd_ubus_notify_bss_color(struct hostapd_data *hapd)
{
	struct ubus_object *obj = hostapd_ubus_notify_obj(hapd);

	if (!obj->has_subscribers)
		return;

	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "ifname", hapd->conf->iface);
	blobmsg_printf(&b, "bssid", MACSTR, MAC2STR(hapd->own_addr));
#ifdef CONFIG_IEEE80211BE
	if (hapd->conf->mld_ap)
		blobmsg_add_u32(&b, "link_id", hapd->mld_link_id);
#endif /* CONFIG_IEEE80211BE */

	ubus_notify(ctx, obj, "bss-color-change", b.head, -1);
}

#ifdef CONFIG_IEEE80211BE
void hostapd_ubus_notify_adv_ttlm(struct hostapd_data *hapd)
{
	struct ubus_object *obj = hostapd_ubus_notify_obj(hapd);

	if (!obj->has_subscribers || !hapd->mld)
		return;

	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "ifname", hapd->conf->iface);
	blobmsg_printf(&b, "mld_addr", MACSTR, MAC2STR(hapd->mld->mld_addr));
	blobmsg_add_string(&b, "state",
			   adv_ttlm_state_names[hapd->mld->adv_ttlm_state]);

	ubus_notify(ctx, obj, "adv-ttlm", b.head, -1);
}

void hostapd_ubus_notify_neg_ttlm(struct hostapd_data *hapd,
				  struct sta_info *sta, const char *cause,
				  const char *initiator, u16 status,
				  const u8 *elem, size_t elem_len)
{
	struct ubus_object *obj = hostapd_ubus_notify_obj(hapd);

	if (!obj->has_subscribers)
		return;

	blob_buf_init(&b, 0);
	blobmsg_add_macaddr(&b, "address", sta->addr);
	blobmsg_add_string(&b, "ifname", hapd->conf->iface);
	if (hapd->mld)
		blobmsg_add_macaddr(&b, "ap_mld_address", hapd->mld->mld_addr);
	blobmsg_add_string(&b, "state",
			   sta->neg_ttlm_valid ? "negotiated" : "default");
	if (sta->neg_ttlm_valid)
		hostapd_ubus_neg_ttlm_add(&sta->neg_ttlm);
	blobmsg_add_string(&b, "cause", cause);
	if (initiator)
		blobmsg_add_string(&b, "initiator", initiator);
	blobmsg_add_u32(&b, "status", status);
	if (elem_len && blobmsg_add_hex(&b, "element", elem, elem_len))
		return;

	ubus_notify(ctx, obj, "neg-ttlm", b.head, -1);
}
#endif /* CONFIG_IEEE80211BE */

#ifdef CONFIG_IEEE80211AX
void hostapd_ubus_notify_btwt(struct hostapd_data *hapd, u8 id, bool add,
			      const char *source)
{
	struct ubus_object *obj = hostapd_ubus_notify_obj(hapd);

	if (!obj->has_subscribers)
		return;

	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "ifname", hapd->conf->iface);
#ifdef CONFIG_IEEE80211BE
	if (hapd->conf->mld_ap)
		blobmsg_add_u32(&b, "link_id", hapd->mld_link_id);
#endif /* CONFIG_IEEE80211BE */
	blobmsg_add_u32(&b, "id", id);
	blobmsg_add_string(&b, "action", add ? "add" : "del");
	blobmsg_add_string(&b, "source", source);

	ubus_notify(ctx, obj, "btwt", b.head, -1);
}
#endif /* CONFIG_IEEE80211AX */
