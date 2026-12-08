// SPDX-License-Identifier: GPL-2.0-only
#include <linux/arm-smccc.h>
#include <linux/cpu.h>
#include <linux/of.h>
#include <linux/sched.h>
#include <linux/string.h>
#include <uapi/linux/psci.h>

#include <asm/cputype.h>

#include "kexec_ko_internal.h"

static_assert(KEXEC_KO_PSCI_ON == PSCI_0_2_AFFINITY_LEVEL_ON);
static_assert(KEXEC_KO_PSCI_OFF == PSCI_0_2_AFFINITY_LEVEL_OFF);
static_assert(KEXEC_KO_PSCI_ON_PENDING == PSCI_0_2_AFFINITY_LEVEL_ON_PENDING);

static int psci_cpu_mpidr(unsigned int cpu, u64 *mpidr)
{
	struct device_node *node = of_get_cpu_node(cpu, NULL);
	const char *method;
	const __be32 *reg;
	int cells, len, ret;

	if (!node)
		return -ENODEV;
	ret = of_property_read_string(node, "enable-method", &method);
	if (ret || strcmp(method, "psci")) {
		ret = -EOPNOTSUPP;
		goto put_node;
	}
	cells = of_n_addr_cells(node);
	reg = of_get_property(node, "reg", &len);
	if (!reg || cells < 1 || cells > 2 || len != cells * sizeof(*reg)) {
		ret = -EINVAL;
		goto put_node;
	}
	*mpidr = of_read_number(reg, cells);
	if (*mpidr & ~MPIDR_HWID_BITMASK)
		ret = -EINVAL;
put_node:
	of_node_put(node);
	return ret;
}

static enum arm_smccc_conduit psci_dt_conduit(void)
{
	static const struct of_device_id psci_ids[] = {
		{ .compatible = "arm,psci-0.2" },
		{ .compatible = "arm,psci-1.0" },
		{ }
	};
	enum arm_smccc_conduit conduit = SMCCC_CONDUIT_NONE;
	struct device_node *node;
	const char *method;

	for_each_matching_node(node, psci_ids) {
		if (of_device_is_available(node))
			break;
	}
	if (!node)
		return conduit;
	if (!of_property_read_string(node, "method", &method)) {
		if (!strcmp(method, "smc"))
			conduit = SMCCC_CONDUIT_SMC;
		else if (!strcmp(method, "hvc"))
			conduit = SMCCC_CONDUIT_HVC;
	}
	of_node_put(node);
	return conduit;
}

static int read_psci_cpu(unsigned int cpu, struct kexec_ko_psci_cpu *state)
{
	enum arm_smccc_conduit conduit;
	struct arm_smccc_res result;
	u64 mpidr;
	u32 function = PSCI_0_2_FN64_AFFINITY_INFO;
	int ret = psci_cpu_mpidr(cpu, &mpidr);

	if (ret)
		return ret;
	conduit = arm_smccc_1_1_get_conduit();
	/* PSCI 0.2+ also supports AFFINITY_INFO with the SMCCC 1.0 ABI. */
	if (conduit == SMCCC_CONDUIT_NONE)
		conduit = psci_dt_conduit();
	if (conduit == SMCCC_CONDUIT_SMC)
		arm_smccc_smc(function, mpidr, 0, 0, 0, 0, 0, 0, &result);
	else if (conduit == SMCCC_CONDUIT_HVC)
		arm_smccc_hvc(function, mpidr, 0, 0, 0, 0, 0, 0, &result);
	else
		return -EOPNOTSUPP;
	*state = (struct kexec_ko_psci_cpu){
		.cpu = cpu,
		.mpidr = mpidr,
		.affinity_state = (s32)result.a0,
		.online = cpu_online(cpu),
	};
	return 0;
}

int kexec_ko_get_psci_cpu(struct kexec_ko_psci_cpu *state)
{
	unsigned int cpu;
	int ret = -ENOENT;

	if (state->reserved)
		return -EINVAL;
	if (state->cpu >= nr_cpu_ids)
		return -ENOENT;
	cpus_read_lock();
	cpu = cpumask_next((int)state->cpu - 1, cpu_present_mask);
	if (cpu < nr_cpu_ids)
		ret = read_psci_cpu(cpu, state);
	cpus_read_unlock();
	return ret;
}

/* Called only after device_shutdown(), on a path that will reset the system. */
int kexec_ko_offline_secondary_cpus(void)
{
	struct kexec_ko_psci_cpu state;
	unsigned int cpu;
	int ret;

	if (!cpu_online(0))
		return -ENODEV;
	ret = set_cpus_allowed_ptr(current, cpumask_of(0));
	if (ret)
		return ret;
	for_each_present_cpu(cpu) {
		if (!cpu || !cpu_online(cpu))
			continue;
		ret = remove_cpu(cpu);
		if (ret) {
			pr_warn("kexec_ko: could not offline CPU%u: %d\n", cpu, ret);
			return ret;
		}
	}

	cpu_hotplug_disable();
	cpus_read_lock();
	for_each_present_cpu(cpu) {
		int expected = cpu ? KEXEC_KO_PSCI_OFF : KEXEC_KO_PSCI_ON;

		ret = read_psci_cpu(cpu, &state);
		if (ret)
			break;
		if (state.online != !cpu || state.affinity_state != expected) {
			pr_warn("kexec_ko: CPU%u Linux online=%u PSCI=%d\n", cpu, state.online,
				state.affinity_state);
			ret = -EBUSY;
			break;
		}
	}
	cpus_read_unlock();
	if (ret)
		cpu_hotplug_enable();
	return ret;
}
