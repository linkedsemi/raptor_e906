#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/init.h>
#include <zephyr/sys/printk.h>
#include <stdint.h>

#include "pcie.h"
#include "reg_base_addr.h"
#include "reg_ddr_sys.h"

#if DT_HAS_ALIAS(pcievhub0)
#define VHUB_ALIAS_NODE DT_ALIAS(pcievhub0)
#if DT_NODE_HAS_PROP(VHUB_ALIAS_NODE, epc)
#define VHUB_EPC_NODE   DT_PHANDLE(VHUB_ALIAS_NODE, epc)
#define VHUB_FUNCTION   DT_PROP(VHUB_ALIAS_NODE, function)
#else
#error "pcievhub0 alias must have epc property"
#endif
#endif

#if DT_HAS_ALIAS(pcievhub0)
static uint32_t *vhub_msi_data = &DDR_SYS_CFG->DDR_DUMMY0;
static uint32_t *vhub_msi_addr = &DDR_SYS_CFG->DDR_DUMMY1;
#endif

static int pcie_vhub_init(void)
{
#if DT_HAS_ALIAS(pcievhub0)
    const struct device *epc = DEVICE_DT_GET(VHUB_EPC_NODE);
    int ret;

    if (!device_is_ready(epc)) {
        printk("pcie_vhub: pcie_ep device %s not ready\n", epc->name);
        return -ENODEV;
    }

    ret = pcie_msi_en_register(epc, (uint8_t)VHUB_FUNCTION,
                               vhub_msi_data, vhub_msi_addr,
                               NULL, NULL);
    if (ret != 0) {
        printk("pcie_vhub: register msi failed (%d)\n", ret);
        return ret;
    }
#endif
    return 0;
}

SYS_INIT(pcie_vhub_init, POST_KERNEL, 52);
