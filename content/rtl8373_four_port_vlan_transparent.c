#include <rtk_switch.h>
#include <rtk_error.h>
#include <vlan.h>
#include <svlan.h>
#include <acl.h>
#include <dal/rtl8373/dal_rtl8373_svlan.h>

#include <linux/kernel.h>
#include <linux/string.h>

/* 方案 2：CPU3 与 UTP4 之间启用双向 VLAN 透明转发。 */

static const struct
{
	rtk_port_t port;
	rtk_vlan_t svid;
} port_cfg[] = {
	{UTP_PORT4, PORT4_VLAN}, /* SVID 3 */
	{UTP_PORT5, PORT5_VLAN}, /* SVID 4 */
	{UTP_PORT6, PORT6_VLAN}, /* SVID 5 */
	{UTP_PORT7, PORT7_VLAN}, /* SVID 6 */
};
/*
 * Switch 和 SerDes 初始化成功后，按 VLAN、SVLAN、ACL 的顺序调用。
 * ACL 初始化会清空 ACL 表，应在启动时安装其他 ACL 规则之前执行。
 */
static rtk_api_ret_t rtl8366u_port_vlan_init(void)
{
	rtk_vlan_entry_t vlan1 = {0};
	size_t i;
	RTK_CHK_INIT_STATE();
	RTK_ERR_CHK(rtk_vlan_init());
	RTK_ERR_CHK(rtk_vlan_get(1, &vlan1));
	/* UTP4、UTP5、UTP6、UTP7 分别对应 VLAN 3、4、5、6。 */
	for (i = 0; i < ARRAY_SIZE(port_cfg); i++)
	{
		vlan1.mbr.bits[0] &= ~(1U << port_cfg[i].port);
		RTK_ERR_CHK(rtk_vlan_portPvid_set(port_cfg[i].port, port_cfg[i].svid));
		RTK_ERR_CHK(rtk_vlan_portAcceptFrameType_set(
			port_cfg[i].port, port_cfg[i].port == UTP_PORT4 ? ACCEPT_FRAME_TYPE_ALL : ACCEPT_FRAME_TYPE_UNTAG_ONLY));
	}
	vlan1.untag.bits[0] &= vlan1.mbr.bits[0];
	RTK_ERR_CHK(rtk_vlan_set(1, &vlan1));
	RTK_ERR_CHK(rtk_vlan_portAcceptFrameType_set(RTL8366U_SW_CPU_PORT, ACCEPT_FRAME_TYPE_ALL));
	RTK_ERR_CHK(rtk_vlan_tagMode_set(RTL8366U_SW_CPU_PORT, VLAN_EGRESS_TAG_MODE_REAL_KEEP));
	return rtk_vlan_tagMode_set(UTP_PORT4, VLAN_EGRESS_TAG_MODE_REAL_KEEP);
}
static rtk_api_ret_t rtl8366u_port_svlan_init(void)
{
	rtk_svlan_tpid_t tpid;
	size_t i;
	rtk_svlan_memberCfg_t row;
	RTK_CHK_INIT_STATE();
	RTK_ERR_CHK(rtk_svlan_init());
	RTK_ERR_CHK(rtk_svlan_tpidEntry_set(0x8100));
	RTK_ERR_CHK(rtk_svlan_tpidEntry_get(&tpid));
	if (tpid != 0x8100)
		return RT_ERR_FAILED;
	/* 每个 VID 的共享表项只包含 CPU3 和对应的外线口。 */
	for (i = 0; i < ARRAY_SIZE(port_cfg); i++)
	{
		memset(&row, 0, sizeof(row));
		row.svid = port_cfg[i].svid;
		row.memberport.bits[0] = (1U << RTL8366U_SW_CPU_PORT) | (1U << port_cfg[i].port);
		row.untagport.bits[0] = 1U << port_cfg[i].port;
		row.ivl_svl = ENABLED;
		RTK_ERR_CHK(dal_rtl8373_svlanMbrPortEntry_set(row.svid, &row));
		RTK_ERR_CHK(rtk_svlan_defaultSvlan_set(port_cfg[i].port, row.svid));
	}
	RTK_ERR_CHK(rtk_svlan_unassign_action_set(UNASSIGN_PBSVID));
	return rtk_svlan_servicePort_add(RTL8366U_SW_CPU_PORT);
}

static rtk_api_ret_t rtl8366u_wan_vlan_transparent_set(rtk_port_t ingress,
						     rtk_port_t egress)
{
	rtk_portmask_t mask = {0};
	rtk_uint32 ingress_phy = rtk_switch_port_L2P_get(ingress);
	rtk_uint32 egress_phy = rtk_switch_port_L2P_get(egress);
	rtk_uint32 prev;

	if (ingress_phy == UNDEFINE_PHY_PORT || egress_phy == UNDEFINE_PHY_PORT)
		return RT_ERR_PORT_ID;

	/* The RTL8373 DAL takes a physical egress port and a physical ingress mask. */
	RTK_ERR_CHK(rtk_vlan_transparent_get(egress_phy, &mask));
	prev = mask.bits[0];
	mask.bits[0] |= 1U << ingress_phy;
	if (prev == mask.bits[0])
		return RT_ERR_OK;
	return rtk_vlan_transparent_set(egress_phy, &mask);
}

static rtk_api_ret_t rtl8366u_wan_vlan_acl_add(rtk_filter_id_t rule,
					    rtk_port_t ingress)
{
	rtk_filter_cfg_t cfg = {0};
	rtk_filter_field_t field = {0};
	rtk_filter_action_t act = {0};
	rtk_filter_number_t rule_num;
	bool from_cpu = ingress == RTL8366U_SW_CPU_PORT;

	cfg.activeport.value.bits[0] = 1U << ingress;
	cfg.activeport.mask.bits[0] = 1U << ingress;
	cfg.careTag.tagType[CARE_TAG_STAG].value = from_cpu;
	cfg.careTag.tagType[CARE_TAG_STAG].mask = 1;
	cfg.careTag.tagType[CARE_TAG_CTAG].value = 1;
	cfg.careTag.tagType[CARE_TAG_CTAG].mask = 1;
	if (from_cpu) {
		/* CPU3 sends [WAN SVID][any CVID]. Match the outer tag only. */
		field.fieldType = FILTER_FIELD_STAG;
		field.filter_pattern_union.l2tag.vid.value = PORT4_VLAN;
		field.filter_pattern_union.l2tag.vid.mask = 0x0fff;
	} else {
		/* UTP4 receives a single C-tag. A zero VID mask matches every CVID. */
		field.fieldType = FILTER_FIELD_CTAG;
	}
	RTK_ERR_CHK(rtk_filter_igrAcl_field_add(&cfg, &field));

	/* Admit tagged WAN frames even when their on-wire CVID has no table row. */
	act.actEnable[FILTER_ENACT_BYPASS_IGRVLAN_FLTR] = TRUE;
	act.actEnable[FILTER_ENACT_ISOLATION] = TRUE;
	act.filterPortmask.bits[0] = 1U << (from_cpu ? UTP_PORT4 : RTL8366U_SW_CPU_PORT);
	RTK_ERR_CHK(rtk_filter_igrAcl_cfg_add(rule, &cfg, &act, &rule_num));
	return rule_num == 1 ? RT_ERR_OK : RT_ERR_FAILED;
}

static rtk_api_ret_t rtl8366u_cpu_vlan_acl_init(void)
{
	size_t i;
	rtk_vlan_t vid;
	rtk_filter_cfg_t cfg;
	rtk_filter_field_t field;
	rtk_filter_action_t act;
	rtk_filter_number_t rule_num;
	RTK_CHK_INIT_STATE();
	RTK_ERR_CHK(rtk_filter_igrAcl_init());
	for (i = 0; i < ARRAY_SIZE(port_cfg); i++)
	{
		vid = port_cfg[i].svid;
		memset(&field, 0, sizeof(field));
		memset(&cfg, 0, sizeof(cfg));
		memset(&act, 0, sizeof(act));
		/* 只匹配从 CPU3 进入、有 S-tag、无 C-tag 的帧。 */
		cfg.activeport.value.bits[0] = 1U << RTL8366U_SW_CPU_PORT;
		cfg.activeport.mask.bits[0] = 1U << RTL8366U_SW_CPU_PORT;
		cfg.careTag.tagType[CARE_TAG_STAG].value = 1;
		cfg.careTag.tagType[CARE_TAG_STAG].mask = 1;
		cfg.careTag.tagType[CARE_TAG_CTAG].value = 0;
		cfg.careTag.tagType[CARE_TAG_CTAG].mask = 1;
		field.fieldType = FILTER_FIELD_STAG;
		field.filter_pattern_union.l2tag.vid.value = vid;
		field.filter_pattern_union.l2tag.vid.mask = 0x0fff;
		RTK_ERR_CHK(rtk_filter_igrAcl_field_add(&cfg, &field));
		/* 根据 SVID 设置内部 CVID，例如单层 [5] 使用 CVID 5。 */
		act.actEnable[FILTER_ENACT_CVLAN_INGRESS] = TRUE;
		act.filterCvlanVid = vid;
		/* Keep CPU-originated single-tag LAN traffic off the transparent WAN path. */
		act.actEnable[FILTER_ENACT_ISOLATION] = TRUE;
		act.filterPortmask.bits[0] = 1U << port_cfg[i].port;
		RTK_ERR_CHK(rtk_filter_igrAcl_cfg_add(i, &cfg, &act, &rule_num));
		if (rule_num != 1)
			return RT_ERR_FAILED;
	}
	RTK_ERR_CHK(rtl8366u_wan_vlan_acl_add(i, UTP_PORT4));
	RTK_ERR_CHK(rtl8366u_wan_vlan_acl_add(i + 1, RTL8366U_SW_CPU_PORT));
	/* Program the two directions after the ingress rules are installed. */
	RTK_ERR_CHK(rtl8366u_wan_vlan_transparent_set(UTP_PORT4, RTL8366U_SW_CPU_PORT));
	return rtl8366u_wan_vlan_transparent_set(RTL8366U_SW_CPU_PORT, UTP_PORT4);
}
