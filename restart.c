// SPDX-License-Identifier: GPL-2.0-only
#include <linux/atomic.h>
#include <linux/cpu.h>
#include <linux/efi.h>
#include <linux/irqflags.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/reboot.h>
#include <linux/sched.h>
#include <linux/string.h>

#include "kexec_ko_internal.h"

enum rehearsal_state {
	REHEARSAL_IDLE,
	REHEARSAL_ARMED,
	REHEARSAL_ACTIVE,
};

static DEFINE_MUTEX(rehearsal_lock);
static atomic_t rehearsal_state = ATOMIC_INIT(REHEARSAL_IDLE);
static struct sys_off_handler *prepare_handler, *restart_handler;
static struct task_struct *reboot_task;
static int prepare_result;

static int accept_rehearsal(struct notifier_block *nb, unsigned long mode, void *cmd)
{
	if (mode != SYS_RESTART || !cmd || strcmp(cmd, KEXEC_KO_REHEARSAL_CMD))
		return NOTIFY_DONE;
	if (!try_module_get(THIS_MODULE))
		return NOTIFY_DONE;
	if (atomic_cmpxchg(&rehearsal_state, REHEARSAL_ARMED, REHEARSAL_ACTIVE) != REHEARSAL_ARMED) {
		module_put(THIS_MODULE);
		return NOTIFY_DONE;
	}

	/* The normal restart path runs both remaining phases in this task. */
	WRITE_ONCE(reboot_task, current);
	pr_notice("kexec_ko: rehearsal accepted\n");
	return NOTIFY_DONE;
}

static struct notifier_block reboot_notifier = {
	.notifier_call = accept_rehearsal,
};

static int prepare_rehearsal(struct sys_off_data *data)
{
	int ret;

	if (READ_ONCE(reboot_task) != current)
		return NOTIFY_DONE;
	pr_notice("kexec_ko: rehearsal reached restart-prepare after device shutdown\n");
	ret = kexec_ko_offline_secondary_cpus();
	WRITE_ONCE(prepare_result, ret);
	if (ret)
		pr_warn("kexec_ko: rehearsal CPU shutdown failed: %d\n", ret);
	else
		pr_notice("kexec_ko: rehearsal PSCI confirmed all secondary CPUs off\n");
	return NOTIFY_DONE;
}

static int finish_rehearsal(struct sys_off_data *data)
{
	int ret;

	if (READ_ONCE(reboot_task) != current || !data->cmd ||
	    strcmp(data->cmd, KEXEC_KO_REHEARSAL_CMD))
		return NOTIFY_DONE;
	ret = READ_ONCE(prepare_result);
	if (!ret && (raw_smp_processor_id() != 0 || num_online_cpus() != 1 || !irqs_disabled()))
		ret = -EBUSY;
	pr_notice("kexec_ko: rehearsal reached restart with prepare result %d, continuing reset\n",
		  ret);
	return NOTIFY_DONE;
}

static int probe_restart_callback(struct sys_off_data *data)
{
	return NOTIFY_DONE;
}

static int probe_restart_handler(enum sys_off_mode mode)
{
	struct sys_off_handler *handler;

	handler = register_sys_off_handler(mode, SYS_OFF_PRIO_HIGH, probe_restart_callback, NULL);
	if (IS_ERR(handler))
		return PTR_ERR(handler);
	unregister_sys_off_handler(handler);
	return 0;
}

void kexec_ko_check_restart(struct kexec_ko_restart_info *info)
{
	mutex_lock(&rehearsal_lock);
	*info = (struct kexec_ko_restart_info){
		.efi_runtime = efi_enabled(EFI_RUNTIME_SERVICES),
		.prepare_error = probe_restart_handler(SYS_OFF_MODE_RESTART_PREPARE),
		.restart_error = probe_restart_handler(SYS_OFF_MODE_RESTART),
	};
	mutex_unlock(&rehearsal_lock);
}

int kexec_ko_arm_rehearsal(void)
{
	int ret;

	mutex_lock(&rehearsal_lock);
	if (atomic_read(&rehearsal_state) != REHEARSAL_IDLE ||
	    READ_ONCE(system_state) != SYSTEM_RUNNING) {
		ret = -EBUSY;
		goto unlock;
	}
	if (efi_enabled(EFI_RUNTIME_SERVICES)) {
		ret = -EOPNOTSUPP;
		goto unlock;
	}
	prepare_handler = register_sys_off_handler(SYS_OFF_MODE_RESTART_PREPARE, SYS_OFF_PRIO_HIGH,
						   prepare_rehearsal, NULL);
	if (IS_ERR(prepare_handler)) {
		ret = PTR_ERR(prepare_handler);
		goto unlock;
	}
	restart_handler = register_sys_off_handler(SYS_OFF_MODE_RESTART, SYS_OFF_PRIO_HIGH,
						   finish_rehearsal, NULL);
	if (IS_ERR(restart_handler)) {
		ret = PTR_ERR(restart_handler);
		goto unregister_prepare;
	}
	ret = register_reboot_notifier(&reboot_notifier);
	if (ret)
		goto unregister_restart;

	WRITE_ONCE(prepare_result, -EINPROGRESS);
	atomic_set_release(&rehearsal_state, REHEARSAL_ARMED);
	goto unlock;

unregister_restart:
	unregister_sys_off_handler(restart_handler);
unregister_prepare:
	unregister_sys_off_handler(prepare_handler);
unlock:
	mutex_unlock(&rehearsal_lock);
	return ret;
}

int kexec_ko_disarm_rehearsal(void)
{
	int state, ret = 0;

	mutex_lock(&rehearsal_lock);
	state = atomic_cmpxchg(&rehearsal_state, REHEARSAL_ARMED, REHEARSAL_IDLE);
	if (state == REHEARSAL_ARMED) {
		unregister_reboot_notifier(&reboot_notifier);
		unregister_sys_off_handler(restart_handler);
		unregister_sys_off_handler(prepare_handler);
	} else if (state == REHEARSAL_ACTIVE) {
		ret = -EBUSY;
	}
	mutex_unlock(&rehearsal_lock);
	return ret;
}
