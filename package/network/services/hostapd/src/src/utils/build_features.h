#ifndef BUILD_FEATURES_H
#define BUILD_FEATURES_H

static inline int has_feature(const char *feat)
{
#if defined(IEEE8021X_EAPOL) || (defined(HOSTAPD) && !defined(CONFIG_NO_RADIUS))
	if (!strcmp(feat, "eap"))
		return 1;
#endif
#ifdef CONFIG_IEEE80211AC
	if (!strcmp(feat, "11ac"))
		return 1;
#endif
#ifdef CONFIG_IEEE80211AX
	if (!strcmp(feat, "11ax"))
		return 1;
#endif
#ifdef CONFIG_IEEE80211BE
	if (!strcmp(feat, "11be"))
		return 1;
#endif
#ifdef CONFIG_IEEE80211R
	if (!strcmp(feat, "11r"))
		return 1;
#endif
#ifdef CONFIG_ACS
	if (!strcmp(feat, "acs"))
		return 1;
#endif
#ifdef CONFIG_SAE
	if (!strcmp(feat, "sae"))
		return 1;
#endif
#ifdef CONFIG_OWE
	if (!strcmp(feat, "owe"))
		return 1;
#endif
#ifdef CONFIG_SUITEB192
	if (!strcmp(feat, "suiteb192"))
		return 1;
#endif
#ifdef CONFIG_WEP
	if (!strcmp(feat, "wep"))
		return 1;
#endif
#ifdef CONFIG_HS20
	if (!strcmp(feat, "hs20"))
		return 1;
#endif
#ifdef CONFIG_WPS
	if (!strcmp(feat, "wps"))
		return 1;
#endif
#ifdef CONFIG_FILS
	if (!strcmp(feat, "fils"))
		return 1;
#endif
#ifdef CONFIG_OCV
	if (!strcmp(feat, "ocv"))
		return 1;
#endif
#ifdef CONFIG_MESH
	if (!strcmp(feat, "mesh"))
		return 1;
#endif
#ifdef CONFIG_DPP
	if (!strcmp(feat, "dpp"))
		return 1;
	if (!strcmp(feat, "dpp-map"))
		return 1;
#endif
#ifdef CONFIG_INTERWORKING
	if (!strcmp(feat, "interworking"))
		return 1;
#endif
#ifdef CONFIG_ROBUST_AV
	if (!strcmp(feat, "robust-av"))
		return 1;
	if (!strcmp(feat, "robust-av-scs"))
		return 1;
#endif
#ifdef CONFIG_WNM_AP
	if (!strcmp(feat, "wnm-ap"))
		return 1;
#endif
#ifdef CONFIG_MBO
	if (!strcmp(feat, "mbo"))
		return 1;
#endif
#ifdef CONFIG_PROXYARP
	if (!strcmp(feat, "proxyarp"))
		return 1;
#endif
	return 0;
}

#endif /* BUILD_FEATURES_H */
