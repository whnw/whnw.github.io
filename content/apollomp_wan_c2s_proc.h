#ifndef APOLLOMP_WAN_C2S_PROC_H
#define APOLLOMP_WAN_C2S_PROC_H

struct mutex;

/* Resets the SVLAN tables. Caller holds the switch driver's ASIC lock. */
int apollomp_wan_svlan_init_locked(unsigned int cpu_port);

/* Register after board SVLAN setup. Pass the switch driver's ASIC lock. */
int apollomp_wan_c2s_proc_register(struct mutex *asic_lock);
void apollomp_wan_c2s_proc_unregister(void);

#endif
