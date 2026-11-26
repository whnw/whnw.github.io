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

#include "api_8367b/rtk_api_ext.h"
#include "api_8367b/rtl8367b_asicdrv_svlan.h"
#include "rtl8367b_wan_c2s_proc.h"

#define WAN_C2S_PROC_NAME "rtl8367b_wan_c2s"
#define WAN_C2S_PORT 4
#define WAN_C2S_SVID 3
#define WAN_SVLAN_TPID 0x8100

static struct mutex *wan_c2s_asic_lock;
static struct proc_dir_entry *wan_c2s_proc;

int rtl8367b_wan_svlan_init_locked(unsigned int cpu_port)
{
	rtk_svlan_memberCfg_t member = {0};
	rtk_vlan_acceptFrameType_t accept;
	rtk_svlan_tpid_t tpid;
	rtk_api_ret_t rc;

	if (cpu_port > RTK_PORT_ID_MAX || cpu_port == WAN_C2S_PORT)
		return RT_ERR_PORT_ID;

	rc = rtk_svlan_init();
	if (rc != RT_ERR_OK)
		return rc;

	rc = rtk_svlan_tpidEntry_set(WAN_SVLAN_TPID);
	if (rc != RT_ERR_OK)
		return rc;
	rc = rtk_svlan_tpidEntry_get(&tpid);
	if (rc != RT_ERR_OK)
		return rc;
	if (tpid != WAN_SVLAN_TPID)
		return RT_ERR_FAILED;

	member.svid = WAN_C2S_SVID;
	member.memberport = (1U << WAN_C2S_PORT) | (1U << cpu_port);
	member.untagport = 1U << WAN_C2S_PORT;
	rc = rtk_svlan_memberPortEntry_set(WAN_C2S_SVID, &member);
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

	/* rtk_svlan_init() cleared the service-port mask. UTP 4 stays customer. */
	return rtk_svlan_servicePort_add(cpu_port);
}

/* Caller holds the switch driver's ASIC lock. */
static int wan_c2s_update(rtk_vlan_t cvid, bool add)
{
	rtk_svlan_memberCfg_t member;
	rtk_vlan_t svid;
	rtk_api_ret_t rc;

	rc = rtk_svlan_c2s_get(cvid, WAN_C2S_PORT, &svid);
	if (rc == RT_ERR_OK) {
		if (svid != WAN_C2S_SVID)
			return -EEXIST;
		if (add)
			return 0;

		rc = rtk_svlan_c2s_del(cvid, WAN_C2S_PORT);
		if (rc != RT_ERR_OK)
			return -EIO;

		rc = rtk_svlan_c2s_get(cvid, WAN_C2S_PORT, &svid);
		return rc == RT_ERR_OUT_OF_RANGE ? 0 : -EIO;
	}
	if (rc != RT_ERR_OUT_OF_RANGE)
		return -EIO;
	if (!add)
		return 0;

	rc = rtk_svlan_memberPortEntry_get(WAN_C2S_SVID, &member);
	if (rc == RT_ERR_SVLAN_ENTRY_NOT_FOUND)
		return -ENODEV;
	if (rc != RT_ERR_OK)
		return -EIO;
	if (!(member.memberport & (1U << WAN_C2S_PORT)))
		return -ENODEV;

	rc = rtk_svlan_c2s_add(cvid, WAN_C2S_PORT, WAN_C2S_SVID);
	if (rc == RT_ERR_OUT_OF_RANGE)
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
	rtl8367b_svlan_memconf_t member;
	rtk_uint32 index, cvid, portmask, svidx;
	int rc = 0;

	seq_puts(seq, "cvid ingress_port svid\n");

	mutex_lock(wan_c2s_asic_lock);
	for (index = 0; index < RTL8367B_C2SIDXNO; index++) {
		if (rtl8367b_getAsicSvlanC2SConf(index, &cvid, &portmask,
					       &svidx) != RT_ERR_OK) {
			rc = -EIO;
			break;
		}
		if (!(portmask & (1U << WAN_C2S_PORT)))
			continue;
		if (rtl8367b_getAsicSvlanMemberConfiguration(svidx, &member)
		    != RT_ERR_OK) {
			rc = -EIO;
			break;
		}
		seq_printf(seq, "%u %u %u\n", cvid, (unsigned int)WAN_C2S_PORT,
			   (unsigned int)member.vs_svid);
	}
	mutex_unlock(wan_c2s_asic_lock);
	return rc;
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

int rtl8367b_wan_c2s_proc_register(struct mutex *asic_lock)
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

void rtl8367b_wan_c2s_proc_unregister(void)
{
	if (!wan_c2s_proc)
		return;

	remove_proc_entry(WAN_C2S_PROC_NAME, NULL);
	wan_c2s_proc = NULL;
	wan_c2s_asic_lock = NULL;
}
