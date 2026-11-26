// SPDX-License-Identifier: GPL-2.0-only
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/version.h>

#include <dal/apollomp/dal_apollomp.h>
#include <dal/dal_mgmt.h>
#include <rtk/svlan.h>
#include <rtk/vlan.h>

#include "apollomp_wan_c2s_proc.h"

#define WAN_C2S_PROC_NAME "apollomp_wan_c2s"
#define WAN_C2S_PORT 4
#define WAN_C2S_SVID 3
#define WAN_SVLAN_TPID 0x8100
#define WAN_SVLAN_TPID_INDEX 0

static struct mutex *wan_c2s_asic_lock;
static struct proc_dir_entry *wan_c2s_proc;

int apollomp_wan_svlan_init_locked(unsigned int cpu_port)
{
	rtk_portmask_t members = {0};
	rtk_portmask_t untag = {0};
	rtk_vlan_acceptFrameType_t accept;
	uint32 tpid;
	int32 rc;

	if (!RT_MGMT || !RT_MAPPER)
		return RT_ERR_NOT_INIT;
	if (RT_MAPPER->family_id != APOLLOMP_CHIP_ID)
		return RT_ERR_CHIP_NOT_SUPPORTED;
	if (cpu_port > RTK_MAX_PORT_ID || cpu_port == WAN_C2S_PORT ||
	    !HAL_IS_PORT_EXIST(cpu_port) || !HAL_IS_PORT_EXIST(WAN_C2S_PORT))
		return RT_ERR_PORT_ID;

	/* ApolloMP init selects the dedicated S64 member table. */
	rc = rtk_svlan_init();
	if (rc != RT_ERR_OK)
		return rc;

	rc = rtk_svlan_tpidEntry_set(WAN_SVLAN_TPID_INDEX, WAN_SVLAN_TPID);
	if (rc != RT_ERR_OK)
		return rc;
	rc = rtk_svlan_tpidEntry_get(WAN_SVLAN_TPID_INDEX, &tpid);
	if (rc != RT_ERR_OK)
		return rc;
	if (tpid != WAN_SVLAN_TPID)
		return RT_ERR_FAILED;

	rc = rtk_svlan_create(WAN_C2S_SVID);
	if (rc != RT_ERR_OK)
		return rc;
	members.bits[0] = (1U << WAN_C2S_PORT) | (1U << cpu_port);
	untag.bits[0] = 1U << WAN_C2S_PORT;
	rc = rtk_svlan_memberPort_set(WAN_C2S_SVID, &members, &untag);
	if (rc != RT_ERR_OK)
		return rc;

	rc = rtk_vlan_portAcceptFrameType_get(WAN_C2S_PORT, &accept);
	if (rc != RT_ERR_OK)
		return rc;
	if (accept == ACCEPT_FRAME_TYPE_UNTAG_ONLY) {
		rc = rtk_vlan_portAcceptFrameType_set(WAN_C2S_PORT,
						     ACCEPT_FRAME_TYPE_ALL);
		if (rc != RT_ERR_OK)
			return rc;
	}

	/* Preserve the ingress C-VLAN tag format on WAN egress. */
	rc = rtk_vlan_tagMode_set(WAN_C2S_PORT, VLAN_TAG_MODE_KEEP_FORMAT);
	if (rc != RT_ERR_OK)
		return rc;
	rc = rtk_svlan_servicePort_set(WAN_C2S_PORT, DISABLED);
	if (rc != RT_ERR_OK)
		return rc;

	return rtk_svlan_servicePort_set(cpu_port, ENABLED);
}

/* Caller holds the switch driver's configuration lock. */
static int wan_c2s_update(rtk_vlan_t cvid, bool add)
{
	rtk_portmask_t members, untag;
	rtk_vlan_t svid;
	int32 rc;

	rc = rtk_svlan_c2s_get(cvid, WAN_C2S_PORT, &svid);
	if (rc == RT_ERR_OK) {
		if (svid != WAN_C2S_SVID)
			return -EEXIST;
		if (add)
			return 0;

		rc = rtk_svlan_c2s_del(cvid, WAN_C2S_PORT, WAN_C2S_SVID);
		if (rc != RT_ERR_OK)
			return -EIO;

		rc = rtk_svlan_c2s_get(cvid, WAN_C2S_PORT, &svid);
		return rc == RT_ERR_SVLAN_ENTRY_NOT_FOUND ? 0 : -EIO;
	}
	if (rc != RT_ERR_SVLAN_ENTRY_NOT_FOUND)
		return -EIO;
	if (!add)
		return 0;

	rc = rtk_svlan_memberPort_get(WAN_C2S_SVID, &members, &untag);
	if (rc == RT_ERR_SVLAN_NOT_EXIST || rc == RT_ERR_SVLAN_ENTRY_NOT_FOUND)
		return -ENODEV;
	if (rc != RT_ERR_OK)
		return -EIO;
	if (!(members.bits[0] & (1U << WAN_C2S_PORT)))
		return -ENODEV;

	rc = rtk_svlan_c2s_add(cvid, WAN_C2S_PORT, WAN_C2S_SVID);
	if (rc == RT_ERR_SVLAN_TABLE_FULL)
		return -ENOSPC;
	if (rc != RT_ERR_OK)
		return -EIO;

	rc = rtk_svlan_c2s_get(cvid, WAN_C2S_PORT, &svid);
	return rc == RT_ERR_OK && svid == WAN_C2S_SVID ? 0 : -EIO;
}

static ssize_t wan_c2s_write(struct file *file, const char __user *user_buf,
			     size_t count, loff_t *pos)
{
	char buf[32];
	char *args, *command;
	unsigned int cvid;
	bool add;
	int rc;

	if (!count)
		return 0;
	if (count >= sizeof(buf))
		return -E2BIG;
	if (copy_from_user(buf, user_buf, count))
		return -EFAULT;
	if (memchr(buf, '\0', count))
		return -EINVAL;
	buf[count] = '\0';

	args = strim(buf);
	command = strsep(&args, " \t");
	if (!args)
		return -EINVAL;
	if (!strcmp(command, "add"))
		add = true;
	else if (!strcmp(command, "del"))
		add = false;
	else
		return -EINVAL;

	rc = kstrtouint(strim(args), 10, &cvid);
	if (rc)
		return rc;
	if (cvid < 1 || cvid > 4094)
		return -EINVAL;

	mutex_lock(wan_c2s_asic_lock);
	rc = wan_c2s_update(cvid, add);
	mutex_unlock(wan_c2s_asic_lock);
	if (rc)
		return rc;
	return count;
}

static int wan_c2s_show(struct seq_file *seq, void *unused)
{
	uint32 index, cvid, portmask, svidx, svid;
	int32 rc = RT_ERR_OK;

	seq_puts(seq, "cvid ingress_port svid\n");

	mutex_lock(wan_c2s_asic_lock);
	for (index = 0; index < APOLLOMP_SVLAN_C2S_NO; index++) {
		rc = reg_array_field_read(APOLLOMP_SVLAN_C2Sr,
					  REG_ARRAY_INDEX_NONE, index,
					  APOLLOMP_C2SENPMSKf, &portmask);
		if (rc != RT_ERR_OK)
			break;
		if (!(portmask & (1U << WAN_C2S_PORT)))
			continue;

		rc = reg_array_field_read(APOLLOMP_SVLAN_C2Sr,
					  REG_ARRAY_INDEX_NONE, index,
					  APOLLOMP_EVIDf, &cvid);
		if (rc != RT_ERR_OK)
			break;
		rc = reg_array_field_read(APOLLOMP_SVLAN_C2Sr,
					  REG_ARRAY_INDEX_NONE, index,
					  APOLLOMP_SVIDXf, &svidx);
		if (rc != RT_ERR_OK)
			break;
		rc = reg_array_field_read(APOLLOMP_SVLAN_MBRCFGr,
					  REG_ARRAY_INDEX_NONE, svidx,
					  APOLLOMP_SVIDf, &svid);
		if (rc != RT_ERR_OK)
			break;

		seq_printf(seq, "%u %u %u\n", cvid, (unsigned int)WAN_C2S_PORT,
			   svid);
	}
	mutex_unlock(wan_c2s_asic_lock);
	return rc == RT_ERR_OK ? 0 : -EIO;
}

static int wan_c2s_open(struct inode *inode, struct file *file)
{
	return single_open(file, wan_c2s_show, NULL);
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 6, 0)
static const struct proc_ops wan_c2s_ops = {
	.proc_open = wan_c2s_open,
	.proc_read = seq_read,
	.proc_write = wan_c2s_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};
#else
static const struct file_operations wan_c2s_ops = {
	.owner = THIS_MODULE,
	.open = wan_c2s_open,
	.read = seq_read,
	.write = wan_c2s_write,
	.llseek = seq_lseek,
	.release = single_release,
};
#endif

int apollomp_wan_c2s_proc_register(struct mutex *asic_lock)
{
	if (!asic_lock)
		return -EINVAL;
	if (wan_c2s_proc)
		return -EBUSY;

	wan_c2s_asic_lock = asic_lock;
	wan_c2s_proc = proc_create(WAN_C2S_PROC_NAME, 0600, NULL, &wan_c2s_ops);
	if (!wan_c2s_proc) {
		wan_c2s_asic_lock = NULL;
		return -ENOMEM;
	}
	return 0;
}

void apollomp_wan_c2s_proc_unregister(void)
{
	if (!wan_c2s_proc)
		return;

	remove_proc_entry(WAN_C2S_PROC_NAME, NULL);
	wan_c2s_proc = NULL;
	wan_c2s_asic_lock = NULL;
}
