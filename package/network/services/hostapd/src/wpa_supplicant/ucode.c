#include "utils/includes.h"
#include "utils/common.h"
#include "utils/ucode.h"
#include "utils/base64.h"
#include "drivers/driver.h"
#include "ap/hostapd.h"
#include "common/sae.h"
#include "rsn_supp/wpa.h"
#include "wpa_supplicant_i.h"
#include "wps_supplicant.h"
#include "ctrl_iface.h"
#include "config.h"
#include "bss.h"
#include "driver_i.h"
#include "ucode.h"
#include "offchannel.h"
#ifdef CONFIG_DPP
#include "common/dpp.h"
#include "common/wpa_ctrl.h"
#include "common/gas.h"
#endif /* CONFIG_DPP */

static struct wpa_global *wpa_global;
static uc_resource_type_t *global_type, *iface_type;
static uc_value_t *global, *iface_registry;
static uc_vm_t *vm;

static uc_value_t *
wpas_ucode_iface_get_uval(struct wpa_supplicant *wpa_s)
{
	uc_value_t *val;

	if (wpa_s->ucode.idx)
		return ucv_get(wpa_ucode_registry_get(iface_registry, wpa_s->ucode.idx));

	val = uc_resource_new(iface_type, wpa_s);
	wpa_s->ucode.idx = wpa_ucode_registry_add(iface_registry, val);

	return val;
}

static void
wpas_ucode_update_interfaces(void)
{
	uc_value_t *ifs = ucv_object_new(vm);
	struct wpa_supplicant *wpa_s;

	for (wpa_s = wpa_global->ifaces; wpa_s; wpa_s = wpa_s->next)
		ucv_object_add(ifs, wpa_s->ifname, wpas_ucode_iface_get_uval(wpa_s));

	ucv_object_add(ucv_prototype_get(global), "interfaces", ifs);
}

static uc_value_t *
wpas_ucode_bss_get_uval(struct wpa_bss *bss)
{
	uc_value_t *val;

	val = ucv_object_new(vm);
	ucv_object_add(val, "freq", ucv_int64_new(bss->freq));
	ucv_object_add(val, "ssid", ucv_string_new_length(bss->ssid, bss->ssid_len));
	ucv_object_add(val, "snr", ucv_int64_new(bss->snr));
	ucv_object_add(val, "signal", ucv_int64_new(bss->level));
	ucv_object_add(val, "noise", ucv_int64_new(bss->noise));

	return val;
}

void wpas_ucode_add_bss(struct wpa_supplicant *wpa_s)
{
	if (wpa_ucode_call_prepare("iface_add"))
		return;

	uc_value_push(ucv_string_new(wpa_s->ifname));
	uc_value_push(wpas_ucode_iface_get_uval(wpa_s));
	ucv_put(wpa_ucode_call(2));
}

void wpas_ucode_free_bss(struct wpa_supplicant *wpa_s)
{
	uc_value_t *val;

	val = wpa_ucode_registry_remove(iface_registry, wpa_s->ucode.idx);
	if (!val)
		return;

	wpa_s->ucode.idx = 0;
	if (wpa_ucode_call_prepare("iface_remove"))
		return;

	uc_value_push(ucv_string_new(wpa_s->ifname));
	uc_value_push(ucv_get(val));
	ucv_put(wpa_ucode_call(2));
	ucv_put(val);
}

bool wpas_ucode_bss_allowed(struct wpa_supplicant *wpa_s, struct wpa_bss *bss)
{
	uc_value_t *val;
	bool ret = true;

	if (wpa_ucode_call_prepare("bss_allowed"))
		return true;

	uc_value_push(ucv_string_new(wpa_s->ifname));
	uc_value_push(wpas_ucode_bss_get_uval(bss));
	val = wpa_ucode_call(2);

	if (ucv_type(val) == UC_BOOLEAN)
		ret = ucv_boolean_get(val);
	ucv_put(val);

	return ret;
}

void wpas_ucode_update_state(struct wpa_supplicant *wpa_s)
{
	const char *state;
	uc_value_t *val;

	val = wpa_ucode_registry_get(iface_registry, wpa_s->ucode.idx);
	if (!val)
		return;

	if (wpa_ucode_call_prepare("state"))
		return;

	state = wpa_supplicant_state_txt(wpa_s->wpa_state);
	uc_value_push(ucv_string_new(wpa_s->ifname));
	uc_value_push(ucv_get(val));
	uc_value_push(ucv_string_new(state));
	ucv_put(wpa_ucode_call(3));
}

/* The width of the contiguous segment that holds the primary channel */
static int wpas_ucode_ch_width(enum chan_width width)
{
	if (width == CHAN_WIDTH_80P80)
		return 80;

	return channel_width_to_int(width);
}

void wpas_ucode_event(struct wpa_supplicant *wpa_s, int event, union wpa_event_data *data)
{
	uc_value_t *val;

	if (event != EVENT_CH_SWITCH_STARTED &&
	    event != EVENT_LINK_CH_SWITCH_STARTED)
		return;

	val = wpa_ucode_registry_get(iface_registry, wpa_s->ucode.idx);
	if (!val)
		return;

	if (wpa_ucode_call_prepare("event"))
		return;

	uc_value_push(ucv_string_new(wpa_s->ifname));
	uc_value_push(ucv_get(val));
	uc_value_push(ucv_string_new(event_to_string(event)));
	val = ucv_object_new(vm);
	uc_value_push(ucv_get(val));

	ucv_object_add(val, "csa_count", ucv_int64_new(data->ch_switch.count));
	ucv_object_add(val, "frequency", ucv_int64_new(data->ch_switch.freq));
	ucv_object_add(val, "sec_chan_offset", ucv_int64_new(data->ch_switch.ch_offset));
	ucv_object_add(val, "center_freq1", ucv_int64_new(data->ch_switch.cf1));
	ucv_object_add(val, "center_freq2", ucv_int64_new(data->ch_switch.cf2));
	ucv_object_add(val, "ch_width",
		       ucv_int64_new(wpas_ucode_ch_width(data->ch_switch.ch_width)));
	if (event == EVENT_LINK_CH_SWITCH_STARTED)
		ucv_object_add(val, "link_id", ucv_int64_new(data->ch_switch.link_id));

	ucv_put(wpa_ucode_call(4));
}

void wpas_ucode_ctrl_event(struct wpa_supplicant *wpa_s, const char *str, size_t len)
{
	uc_value_t *val;

#define _EV_PREFIX "CTRL-EVENT-"
	if (strncmp(str, _EV_PREFIX, sizeof(_EV_PREFIX) - 1) != 0)
		return;

	val = wpa_ucode_registry_get(iface_registry, wpa_s->ucode.idx);
	if (!val)
		return;

	if (wpa_ucode_call_prepare("ctrl_event"))
		return;

	uc_value_push(ucv_string_new(wpa_s->ifname));
	uc_value_push(ucv_get(val));
	uc_value_push(ucv_string_new_length(str, len));
	ucv_put(wpa_ucode_call(3));
}

void wpas_ucode_wps_complete(struct wpa_supplicant *wpa_s,
			     const struct wps_credential *cred)
{
#ifdef CONFIG_WPS
	uc_value_t *val;
	char *encryption;

	if (!cred)
		return;

	switch (cred->auth_type) {
	case WPS_AUTH_WPAPSK | WPS_AUTH_WPA2PSK:
	case WPS_AUTH_WPA2PSK:
		encryption = "psk2";
		break;
	case WPS_AUTH_WPAPSK:
		encryption = "psk";
		break;
	case WPS_AUTH_OPEN:
		encryption = "none";
		break;
	default:
		wpa_printf(MSG_DEBUG, "WPS: Ignored credentials for "
			   "unsupported authentication type 0x%x",
			   cred->auth_type);
		return;
	}

	if (cred->auth_type != WPS_AUTH_OPEN &&
	    (cred->key_len < 8 || cred->key_len > 2 * PMK_LEN)) {
		wpa_printf(MSG_ERROR, "WPS: Reject PSK credential with "
			   "invalid Network Key length %lu",
			   (unsigned long) cred->key_len);
		return;
	}

	val = wpa_ucode_registry_get(iface_registry, wpa_s->ucode.idx);
	if (!val)
		return;

	if (wpa_ucode_call_prepare("wps_credentials"))
		return;

	uc_value_push(ucv_string_new(wpa_s->ifname));
	uc_value_push(ucv_get(val));

	val = ucv_object_new(vm);
	uc_value_push(val);

	ucv_object_add(val, "encryption", ucv_string_new(encryption));
	ucv_object_add(val, "ssid", ucv_string_new_length(cred->ssid, cred->ssid_len));
	ucv_object_add(val, "key", ucv_string_new_length(cred->key, cred->key_len));

	ucv_put(wpa_ucode_call(3));
#endif /* CONFIG_WPS */
}

static uc_value_t *
uc_wpas_iface_wps_set_m7(uc_vm_t *vm, size_t nargs)
{
	struct wpa_supplicant *wpa_s = uc_fn_thisval("wpas.iface");
	uc_value_t *data_arg = uc_fn_arg(0);
	const char *data_b64;
	unsigned char *data;
	size_t data_len;

	if (!wpa_s || !wpa_s->wps)
		return NULL;

	wpabuf_free(wpa_s->wps->m7_encr_extra);
	wpa_s->wps->m7_encr_extra = NULL;

	if (ucv_type(data_arg) != UC_STRING)
		return ucv_boolean_new(true);

	data_b64 = ucv_string_get(data_arg);
	data = base64_decode(data_b64, os_strlen(data_b64), &data_len);
	if (!data)
		return NULL;

	wpa_s->wps->m7_encr_extra = wpabuf_alloc_copy(data, data_len);
	os_free(data);

	return ucv_boolean_new(wpa_s->wps->m7_encr_extra != NULL);
}

int wpas_ucode_wps_m8_rx(struct wpa_supplicant *wpa_s,
			  const u8 *data, size_t data_len)
{
	uc_value_t *val;
	char *data_b64;
	size_t data_b64_len;
	int ret = 0;

	if (wpa_ucode_call_prepare("wps_m8_rx"))
		return 0;

	data_b64 = base64_encode_no_lf(data, data_len, &data_b64_len);
	if (!data_b64) {
		ucv_put(wpa_ucode_call(0));
		return 0;
	}

	uc_value_push(ucv_string_new(wpa_s->ifname));
	val = wpa_ucode_registry_get(iface_registry, wpa_s->ucode.idx);
	uc_value_push(ucv_get(val));
	uc_value_push(ucv_string_new(data_b64));
	os_free(data_b64);

	val = wpa_ucode_call(3);
	ret = ucv_is_truish(val);
	ucv_put(val);

	return ret;
}

#ifdef CONFIG_DPP
int wpas_ucode_dpp_rx_action(struct wpa_supplicant *wpa_s, const u8 *src,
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

	uc_value_push(ucv_string_new(wpa_s->ifname));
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

int wpas_ucode_dpp_gas_rx(struct wpa_supplicant *wpa_s, const u8 *src,
			  const u8 *data, size_t data_len, unsigned int freq)
{
	uc_value_t *val;
	char addr[18];
	char *gas_b64;
	size_t gas_b64_len;
	int ret = 0;

	if (data_len < 2)
		return 0;

	if (wpa_ucode_call_prepare("dpp_rx_gas"))
		return 0;

	os_snprintf(addr, sizeof(addr), MACSTR, MAC2STR(src));
	gas_b64 = base64_encode_no_lf(data, data_len, &gas_b64_len);
	if (!gas_b64) {
		ucv_put(wpa_ucode_call(0));
		return 0;
	}

	uc_value_push(ucv_string_new(wpa_s->ifname));
	uc_value_push(ucv_string_new(addr));
	uc_value_push(ucv_int64_new(freq));
	uc_value_push(ucv_string_new(gas_b64));
	os_free(gas_b64);

	val = wpa_ucode_call(4);
	ret = ucv_is_truish(val);
	ucv_put(val);

	return ret;
}

/* IEEE 802.11be 35.3.2: on a link between two MLDs the TA is the address of
 * the affiliated STA, not the MLD address. Between the start of the ML
 * authentication and the association event a link has a BSSID and no
 * address yet. */
static const u8 *
dpp_tx_src_get(struct wpa_supplicant *wpa_s, const u8 *dst)
{
	int i;

	for_each_link(wpa_s->valid_links, i)
		if (ether_addr_equal(wpa_s->links[i].bssid, dst) &&
		    !is_zero_ether_addr(wpa_s->links[i].addr))
			return wpa_s->links[i].addr;

	return wpa_s->own_addr;
}

static uc_value_t *
uc_wpas_iface_dpp_send_action(uc_vm_t *vm, size_t nargs)
{
	struct wpa_supplicant *wpa_s = uc_fn_thisval("wpas.iface");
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

	if (!wpa_s || ucv_type(dst_arg) != UC_STRING ||
	    ucv_type(frame_arg) != UC_STRING)
		return NULL;

	dst_str = ucv_string_get(dst_arg);
	if (hwaddr_aton(dst_str, dst))
		return NULL;

	freq = ucv_int64_get(freq_arg);
	if (!freq)
		freq = wpa_s->assoc_freq;

	frame_b64 = ucv_string_get(frame_arg);
	frame_data = base64_decode(frame_b64, os_strlen(frame_b64), &frame_len);
	if (!frame_data)
		return NULL;

	if (frame_len < DPP_HDR_LEN) {
		os_free(frame_data);
		return NULL;
	}

	frame_type = frame_data[5];
	msg = dpp_alloc_msg(frame_type, frame_len - DPP_HDR_LEN);
	if (!msg) {
		os_free(frame_data);
		return NULL;
	}
	wpabuf_put_data(msg, frame_data + DPP_HDR_LEN, frame_len - DPP_HDR_LEN);
	os_free(frame_data);

	wpa_msg(wpa_s, MSG_INFO, DPP_EVENT_TX "dst=" MACSTR " freq=%u type=%d",
		MAC2STR(dst), freq, frame_type);
	ret = offchannel_send_action(wpa_s, freq, dst,
				     dpp_tx_src_get(wpa_s, dst),
				     broadcast_ether_addr,
				     wpabuf_head(msg), wpabuf_len(msg),
				     500, NULL, 0);
	wpabuf_free(msg);

	return ucv_boolean_new(ret == 0);
}

static uc_value_t *
uc_wpas_iface_dpp_send_gas_req(uc_vm_t *vm, size_t nargs)
{
	struct wpa_supplicant *wpa_s = uc_fn_thisval("wpas.iface");
	uc_value_t *dst_arg = uc_fn_arg(0);
	uc_value_t *freq_arg = uc_fn_arg(1);
	uc_value_t *data_arg = uc_fn_arg(2);
	uc_value_t *token_arg = uc_fn_arg(3);
	const char *dst_str, *data_b64;
	unsigned char *data;
	size_t data_len;
	u8 dst[ETH_ALEN];
	unsigned int freq;
	u8 dialog_token;
	struct wpabuf *buf;
	int ret;

	if (!wpa_s || ucv_type(dst_arg) != UC_STRING ||
	    ucv_type(data_arg) != UC_STRING)
		return NULL;

	dst_str = ucv_string_get(dst_arg);
	if (hwaddr_aton(dst_str, dst))
		return NULL;

	freq = ucv_int64_get(freq_arg);
	if (!freq)
		freq = wpa_s->assoc_freq;

	dialog_token = ucv_int64_get(token_arg);
	if (!dialog_token)
		dialog_token = 1;

	data_b64 = ucv_string_get(data_arg);
	data = base64_decode(data_b64, os_strlen(data_b64), &data_len);
	if (!data)
		return NULL;

	buf = gas_build_initial_req(dialog_token, data_len);
	if (!buf) {
		os_free(data);
		return NULL;
	}
	wpabuf_put_data(buf, data, data_len);
	os_free(data);

	ret = offchannel_send_action(wpa_s, freq, dst,
				     dpp_tx_src_get(wpa_s, dst),
				     broadcast_ether_addr, wpabuf_head(buf),
				     wpabuf_len(buf), 500, NULL, 0);
	wpabuf_free(buf);

	return ucv_boolean_new(ret == 0);
}

/*
 * hostapd defers a DPP config response above gas_frag_limit to a GAS comeback
 * exchange. dpp_send_action() cannot request it, as it rebuilds the frame as a
 * DPP message instead of a plain public action frame.
 */
static uc_value_t *
uc_wpas_iface_dpp_send_gas_comeback_req(uc_vm_t *vm, size_t nargs)
{
	struct wpa_supplicant *wpa_s = uc_fn_thisval("wpas.iface");
	uc_value_t *dst_arg = uc_fn_arg(0);
	uc_value_t *freq_arg = uc_fn_arg(1);
	uc_value_t *token_arg = uc_fn_arg(2);
	const char *dst_str;
	u8 dst[ETH_ALEN];
	unsigned int freq;
	u8 dialog_token;
	struct wpabuf *buf;
	int ret;

	if (!wpa_s || ucv_type(dst_arg) != UC_STRING)
		return NULL;

	dst_str = ucv_string_get(dst_arg);
	if (hwaddr_aton(dst_str, dst))
		return NULL;

	freq = ucv_int64_get(freq_arg);
	if (!freq)
		freq = wpa_s->assoc_freq;

	dialog_token = ucv_int64_get(token_arg);
	if (!dialog_token)
		return NULL;

	buf = gas_build_comeback_req(dialog_token);
	if (!buf)
		return NULL;

	ret = offchannel_send_action(wpa_s, freq, dst,
				     dpp_tx_src_get(wpa_s, dst),
				     broadcast_ether_addr, wpabuf_head(buf),
				     wpabuf_len(buf), 500, NULL, 0);
	wpabuf_free(buf);

	return ucv_boolean_new(ret == 0);
}
#endif /* CONFIG_DPP */

static uc_value_t *
uc_wpas_add_iface(uc_vm_t *vm, size_t nargs)
{
	uc_value_t *info = uc_fn_arg(0);
	uc_value_t *driver = ucv_object_get(info, "driver", NULL);
	uc_value_t *ifname = ucv_object_get(info, "iface", NULL);
	uc_value_t *bridge = ucv_object_get(info, "bridge", NULL);
	uc_value_t *config = ucv_object_get(info, "config", NULL);
	uc_value_t *ctrl = ucv_object_get(info, "ctrl", NULL);
	struct wpa_interface iface;
	int ret = -1;

	if (ucv_type(info) != UC_OBJECT)
		goto out;

	iface = (struct wpa_interface){
		.driver = "nl80211",
		.ifname = ucv_string_get(ifname),
		.bridge_ifname = ucv_string_get(bridge),
		.confname = ucv_string_get(config),
		.ctrl_interface = ucv_string_get(ctrl),
	};

	if (driver) {
		const char *drvname;
		if (ucv_type(driver) != UC_STRING)
			goto out;

		iface.driver = NULL;
		drvname = ucv_string_get(driver);
		for (int i = 0; wpa_drivers[i]; i++) {
			if (!strcmp(drvname, wpa_drivers[i]->name))
				iface.driver = wpa_drivers[i]->name;
		}

		if (!iface.driver)
			goto out;
	}

	if (!iface.ifname || !iface.confname)
		goto out;

	ret = wpa_supplicant_add_iface(wpa_global, &iface, 0) ? 0 : -1;
	wpas_ucode_update_interfaces();

out:
	return ucv_int64_new(ret);
}

static uc_value_t *
uc_wpas_remove_iface(uc_vm_t *vm, size_t nargs)
{
	struct wpa_supplicant *wpa_s = NULL;
	uc_value_t *ifname_arg = uc_fn_arg(0);
	const char *ifname = ucv_string_get(ifname_arg);
	int ret = -1;

	if (!ifname)
		goto out;

	for (wpa_s = wpa_global->ifaces; wpa_s; wpa_s = wpa_s->next)
		if (!strcmp(wpa_s->ifname, ifname))
			break;

	if (!wpa_s)
		goto out;

	ret = wpa_supplicant_remove_iface(wpa_global, wpa_s, 0);
	wpas_ucode_update_interfaces();

out:
	return ucv_int64_new(ret);
}

static void
uc_wpas_iface_status_bss(uc_value_t *ret, struct wpa_bss *bss)
{
	int sec_chan = 0;
	const u8 *ie;

	ie = wpa_bss_get_ie(bss, WLAN_EID_HT_OPERATION);
	if (ie && ie[1] >= 2) {
		const struct ieee80211_ht_operation *ht_oper;
		int sec;

		ht_oper = (const void *) (ie + 2);
		sec = ht_oper->ht_param & HT_INFO_HT_PARAM_SECONDARY_CHNL_OFF_MASK;
		if (sec == HT_INFO_HT_PARAM_SECONDARY_CHNL_ABOVE)
			sec_chan = 1;
		else if (sec == HT_INFO_HT_PARAM_SECONDARY_CHNL_BELOW)
			sec_chan = -1;
	}

	ucv_object_add(ret, "sec_chan_offset", ucv_int64_new(sec_chan));
	ucv_object_add(ret, "frequency", ucv_int64_new(bss->freq));
}

/* The element of the BSS entry can be older than the channel the link uses */
static void
uc_wpas_iface_status_chandef(uc_value_t *ret, struct wpa_supplicant *wpa_s,
			     int link_id, struct wpa_bss *bss)
{
	struct wpa_channel_info ci;

	if (wpa_drv_channel_info(wpa_s, link_id, &ci) ||
	    ci.frequency != (u32) bss->freq)
		return;

	ucv_object_add(ret, "ch_width",
		       ucv_int64_new(wpas_ucode_ch_width(ci.chanwidth)));
	if (ci.chanwidth == CHAN_WIDTH_20_NOHT ||
	    ci.chanwidth == CHAN_WIDTH_20 ||
	    ci.chanwidth == CHAN_WIDTH_40)
		ucv_object_add(ret, "sec_chan_offset",
			       ucv_int64_new(ci.sec_channel));
}

static void
uc_wpas_iface_status_multi_ap(uc_vm_t *vm, uc_value_t *ret, struct wpa_supplicant *wpa_s)
{
	struct multi_ap_params *multi_ap = &wpa_s->multi_ap;
	uc_value_t *obj;

	if (!wpa_s->multi_ap_ie)
		return;

	obj = ucv_object_new(vm);
	ucv_object_add(ret, "multi_ap", obj);

	ucv_object_add(obj, "profile", ucv_int64_new(multi_ap->profile));
	ucv_object_add(obj, "capability", ucv_int64_new(multi_ap->capability));
	ucv_object_add(obj, "vlanid", ucv_int64_new(multi_ap->vlanid));
}

static uc_value_t *
uc_wpas_iface_status(uc_vm_t *vm, size_t nargs)
{
	struct wpa_supplicant *wpa_s = uc_fn_thisval("wpas.iface");
	bool chandef = ucv_is_truish(uc_fn_arg(0));
	struct wpa_bss *bss;
	uc_value_t *ret;

	if (!wpa_s)
		return NULL;

	chandef = chandef && wpa_s->wpa_state == WPA_COMPLETED;
	ret = ucv_object_new(vm);

	ucv_object_add(ret, "state", ucv_string_new(wpa_supplicant_state_txt(wpa_s->wpa_state)));

	bss = wpa_s->current_bss;
	if (bss)
		uc_wpas_iface_status_bss(ret, bss);
	if (bss && chandef)
		uc_wpas_iface_status_chandef(ret, wpa_s, -1, bss);

	if (wpa_s->valid_links) {
		unsigned int valid_links = wpa_s->valid_links;
		uc_value_t *link, *links;

		links = ucv_array_new(vm);

		for (size_t i = 0;
		     valid_links && i < ARRAY_SIZE(wpa_s->links);
			 i++, valid_links >>= 1) {
			bss = wpa_s->links[i].bss;

			if (!(valid_links & 1) || !bss)
				continue;

			link = ucv_object_new(vm);
			uc_wpas_iface_status_bss(link, bss);
			if (chandef)
				uc_wpas_iface_status_chandef(link, wpa_s, i, bss);
			ucv_array_set(links, i, link);
		}

		ucv_object_add(ret, "links", links);
	}

	if (wpa_s->wpa_state == WPA_COMPLETED)
		uc_wpas_iface_status_multi_ap(vm, ret, wpa_s);

#ifdef CONFIG_MESH
	if (wpa_s->ifmsh) {
		struct hostapd_iface *ifmsh = wpa_s->ifmsh;

		ucv_object_add(ret, "sec_chan_offset", ucv_int64_new(ifmsh->conf->secondary_channel));
		ucv_object_add(ret, "frequency", ucv_int64_new(ifmsh->freq));

		if (chandef) {
			struct wpa_channel_info ci;

			if (!wpa_drv_channel_info(wpa_s, -1, &ci) &&
			    ci.frequency == (u32) ifmsh->freq)
				ucv_object_add(ret, "ch_width",
					       ucv_int64_new(wpas_ucode_ch_width(ci.chanwidth)));
		}
	}
#endif

	return ret;
}

static uc_value_t *
uc_wpas_iface_ctrl(uc_vm_t *vm, size_t nargs)
{
	struct wpa_supplicant *wpa_s = uc_fn_thisval("wpas.iface");
	uc_value_t *arg = uc_fn_arg(0);
	size_t reply_len;
	uc_value_t *ret;
	char *reply;

	if (!wpa_s || ucv_type(arg) != UC_STRING)
		return NULL;

	reply = wpa_supplicant_ctrl_iface_process(wpa_s, ucv_string_get(arg), &reply_len);
	if (reply_len < 0)
		return NULL;

	if (reply_len && reply[reply_len - 1] == '\n')
		reply_len--;

	ret = ucv_string_new_length(reply, reply_len);
	free(reply);

	return ret;
}

static uc_value_t *
uc_wpas_iface_config(uc_vm_t *vm, size_t nargs)
{
	struct wpa_supplicant *wpa_s = uc_fn_thisval("wpas.iface");
	uc_value_t *arg = uc_fn_arg(0);
	uc_value_t *val = uc_fn_arg(1);
	uc_value_t *ret = NULL;
	bool get = nargs == 1;
	const char *name;
	size_t len = 0;

	if (!wpa_s || ucv_type(arg) != UC_STRING)
		return NULL;

	name = ucv_string_get(arg);
	if (!strcmp(name, "freq_list")) {
		if (get) {
			int *cur = wpa_s->conf->freq_list;
			if (!cur)
				return NULL;

			ret = ucv_array_new(vm);
			while (*cur)
				ucv_array_set(ret, len++, ucv_int64_new(*(cur++)));
		} else {
			size_t len = ucv_array_length(val);
			int *freq_list;

			if (ucv_type(val) != UC_ARRAY)
				return NULL;

			freq_list = calloc(len + 1, sizeof(*freq_list));
			for (size_t i = 0; i < len; i++) {
				uc_value_t *cur = ucv_array_get(val, i);

				if (ucv_type(cur) != UC_INTEGER) {
					free(freq_list);
					return NULL;
				}

				freq_list[i] = ucv_int64_get(cur);
			}

			free(wpa_s->conf->freq_list);
			wpa_s->conf->freq_list = freq_list;
			ret = ucv_boolean_new(true);
		}
	}

	return ret;
}

#ifdef CONFIG_SAE
static bool
uc_wpas_sae_password_equal(struct wpa_ssid *a, struct wpa_ssid *b)
{
	const char *pw_a = a->sae_password ? a->sae_password : a->passphrase;
	const char *pw_b = b->sae_password ? b->sae_password : b->passphrase;

	return pw_a && pw_b && !os_strcmp(pw_a, pw_b);
}
#endif /* CONFIG_SAE */

static const char *
uc_wpas_network_mismatch(struct wpa_supplicant *wpa_s, struct wpa_ssid *ssid)
{
	struct wpa_ssid *cur = wpa_s->current_ssid;
	int pmf = wpas_get_ssid_pmf(wpa_s, ssid);
	int pmf_used = wpa_sm_pmf_enabled(wpa_s->wpa);

	if (cur->ssid_len != ssid->ssid_len ||
	    os_memcmp(cur->ssid, ssid->ssid, ssid->ssid_len) != 0)
		return "SSID";
	if (!(ssid->key_mgmt & wpa_s->key_mgmt))
		return "AKM";
	if (!(ssid->proto & wpa_s->wpa_proto))
		return "protocol";
	if (!(ssid->pairwise_cipher & wpa_s->pairwise_cipher) ||
	    !(ssid->group_cipher & wpa_s->group_cipher))
		return "cipher";
	if ((pmf == MGMT_FRAME_PROTECTION_REQUIRED && !pmf_used) ||
	    (pmf == NO_MGMT_FRAME_PROTECTION && pmf_used))
		return "PMF";
	if (cur->ext_psk || ssid->ext_psk)
		return "external password";
	if (wpa_key_mgmt_wpa_psk_no_sae(wpa_s->key_mgmt) &&
	    (!cur->psk_set || !ssid->psk_set ||
	     os_memcmp(cur->psk, ssid->psk, PMK_LEN) != 0))
		return "PSK";
#ifdef CONFIG_SAE
	if (wpa_key_mgmt_sae(wpa_s->key_mgmt) &&
	    (!uc_wpas_sae_password_equal(cur, ssid) ||
	     wpas_get_ssid_sae_pwe(wpa_s, cur) !=
	     wpas_get_ssid_sae_pwe(wpa_s, ssid)))
		return "SAE password or PWE";
#endif /* CONFIG_SAE */

	return NULL;
}

/*
 * The PMKSA cache stays: flushing it deauthenticates a station that holds
 * an SAE PMKSA.
 */
static void
uc_wpas_network_move(struct wpa_ssid *cur, struct wpa_ssid *ssid)
{
	str_clear_free(cur->passphrase);
	cur->passphrase = ssid->passphrase;
	ssid->passphrase = NULL;
	str_clear_free(cur->sae_password);
	cur->sae_password = ssid->sae_password;
	ssid->sae_password = NULL;
	os_memcpy(cur->psk, ssid->psk, PMK_LEN);
	cur->psk_set = ssid->psk_set;
	cur->key_mgmt = ssid->key_mgmt;
	cur->ieee80211w = ssid->ieee80211w;
	cur->sae_pwe = ssid->sae_pwe;
	cur->proto = ssid->proto;
	cur->pairwise_cipher = ssid->pairwise_cipher;
	cur->group_cipher = ssid->group_cipher;
#ifdef CONFIG_SAE
	sae_deinit_pt(cur->pt);
	cur->pt = NULL;
#endif /* CONFIG_SAE */
}

static uc_value_t *
uc_wpas_iface_network_update(uc_vm_t *vm, size_t nargs)
{
	struct wpa_supplicant *wpa_s = uc_fn_thisval("wpas.iface");
	struct wpa_config *conf;
	const char *mismatch = "configuration";

	if (!wpa_s)
		return NULL;

	if (!wpa_s->current_ssid || wpa_s->current_ssid != wpa_s->conf->ssid ||
	    wpa_s->conf->ssid->next || wpa_s->wpa_state != WPA_COMPLETED ||
	    !wpa_key_mgmt_wpa_psk(wpa_s->key_mgmt) || !wpa_s->confname)
		return ucv_boolean_new(false);

	conf = wpa_config_read(wpa_s->confname, NULL, false, false);
	if (!conf)
		return ucv_boolean_new(false);

	if (conf->ssid && !conf->ssid->next)
		mismatch = uc_wpas_network_mismatch(wpa_s, conf->ssid);

	if (mismatch)
		wpa_printf(MSG_INFO, "%s: new network does not fit the association: %s",
			   wpa_s->ifname, mismatch);
	else
		uc_wpas_network_move(wpa_s->current_ssid, conf->ssid);

	wpa_config_free(conf);

	return ucv_boolean_new(!mismatch);
}

int wpas_ucode_init(struct wpa_global *gl)
{
	static const uc_function_list_t global_fns[] = {
		{ "printf",	uc_wpa_printf },
		{ "getpid", uc_wpa_getpid },
		{ "add_iface", uc_wpas_add_iface },
		{ "remove_iface", uc_wpas_remove_iface },
		{ "udebug_set", uc_wpa_udebug_set },
	};
	static const uc_function_list_t iface_fns[] = {
		{ "status", uc_wpas_iface_status },
		{ "ctrl", uc_wpas_iface_ctrl },
		{ "config", uc_wpas_iface_config },
		{ "network_update", uc_wpas_iface_network_update },
		{ "wps_set_m7", uc_wpas_iface_wps_set_m7 },
#ifdef CONFIG_DPP
		{ "dpp_send_action", uc_wpas_iface_dpp_send_action },
		{ "dpp_send_gas_req", uc_wpas_iface_dpp_send_gas_req },
		{ "dpp_send_gas_comeback_req", uc_wpas_iface_dpp_send_gas_comeback_req },
#endif /* CONFIG_DPP */
	};

	wpa_global = gl;
	vm = wpa_ucode_create_vm();

	global_type = uc_type_declare(vm, "wpas.global", global_fns, NULL);
	iface_type = uc_type_declare(vm, "wpas.iface", iface_fns, NULL);

	iface_registry = ucv_array_new(vm);
	uc_vm_registry_set(vm, "wpas.iface_registry", iface_registry);

	global = wpa_ucode_global_init("wpas", global_type);

	if (wpa_ucode_run(HOSTAPD_UC_PATH "wpa_supplicant.uc"))
		goto free_vm;

	wpas_ucode_update_interfaces();

	return 0;

free_vm:
	wpa_ucode_free_vm();
	return -1;
}

void wpas_ucode_terminate(void)
{
	if (wpa_ucode_call_prepare("terminate") == 0)
		ucv_put(wpa_ucode_call(0));
}

void wpas_ucode_free(void)
{
	if (wpa_ucode_call_prepare("shutdown") == 0)
		ucv_put(wpa_ucode_call(0));
	wpa_ucode_free_vm();
}
