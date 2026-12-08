// SPDX-License-Identifier: GPL-2.0-only
#include <linux/arm-smccc.h>
#include <linux/cpu.h>
#include <linux/of.h>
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

int kexec_ko_get_psci_cpu(struct kexec_ko_psci_cpu *state)
{
	struct arm_smccc_res result;
	unsigned int cpu;
	u64 mpidr;
	int ret;

	if (state->reserved)
		return -EINVAL;
	if (state->cpu >= nr_cpu_ids)
		return -ENOENT;

	cpus_read_lock();
	cpu = cpumask_next((int)state->cpu - 1, cpu_present_mask);
	if (cpu >= nr_cpu_ids) {
		ret = -ENOENT;
		goto unlock;
	}
	ret = psci_cpu_mpidr(cpu, &mpidr);
	if (ret)
		goto unlock;
	if (arm_smccc_1_1_invoke(PSCI_0_2_FN64_AFFINITY_INFO, mpidr, 0, 0, &result) ==
	    SMCCC_CONDUIT_NONE) {
		ret = -EOPNOTSUPP;
		goto unlock;
	}
	*state = (struct kexec_ko_psci_cpu){
		.cpu = cpu,
		.mpidr = mpidr,
		.affinity_state = (s32)result.a0,
		.online = cpu_online(cpu),
	};
unlock:
	cpus_read_unlock();
	return ret;
}
