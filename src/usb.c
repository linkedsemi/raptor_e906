/*
 * USB300/USB301 host 初始化（Raptor e906）
 *
 * 两个控制器寄存器布局与参考序列完全一致：
 *   - reg_periph_sys.h (PERIPH_SYS_CFG, 0x96000000)：
 *       USB300/USB301_SUSPEND_CLK_CLK_CG0_REG —— 挂起时钟门控；
 *       USB300/USB301_OTG_CTRL               —— DP/DM 下拉；
 *       USB300/USB301_HOST_CTRL              —— 端口数/PowerControl/MSI；
 *       USB300/USB301_OTHER_CTRL             —— XHC_BME/FLADJ/OPMODE/总线时钟；
 *       USB300/USB301_PIPE_CTRL              —— PIPE 电源/PHY 模式/速率；
 *       ADDR_HIGH2BIT_XOR_USB0/USB1          —— USB AXI 地址高位 XOR；
 *   - reg_ana_periph_sys.h (ANA_PERIPH_SYS, 0xa0010000)：
 *       USB0_PHY_CTRL / USB0_PHYCFG_CTRL / USB0_PHY_REFCLK_CLK_DIV0_DIV4_REG
 *         —— USB2 PHY0 host 模式与参考时钟分频；
 *       USB300_PHY_CTRL (0x18) / USB300_30PHY_REFCLK_CLK_DIV0_DIV4_REG (0x40) /
 *       USB300_PHY_CTRL_1 (0x1c) —— USB300 PHY 模式与 30PHY 参考时钟分频；
 *   - DWC3 USB300/USB301 控制器 (REG_USB0_BASE 0x94000000 /
 *     REG_USB1_BASE 0x94100000)：
 *       global 寄存器区在 +0xc100，GCTL 在 +0x10，即 0x9400c110 / 0x9410c110；
 *       GUSB2PHYCFG[0] 在 +0xc200 (0x9400c200)，GUSB3PIPECTL[0] 在 +0xc2c0
 *       (0x9400c2c0)。
 *
 * 写入顺序与参考 devmem 序列一致；除 GCTL 使用读改写只切换 PRTCAPDIR
 * 为 host 模式外，其余寄存器按参考值整字写入：
 *   时钟门控 -> OTG 下拉 -> host 端口/MSI -> OTHER_CTRL -> PIPE_CTRL
 *   -> AXI 地址 XOR -> GCTL host 模式 -> PHY 模式。
 */
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/pcie/endpoint/pcie_ep_dwc.h>
#include <zephyr/sys/printk.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include "reg_base_addr.h"
#include "reg_periph_sys.h"
#include "reg_ana_periph_sys.h"
#include "reg_pipe_sys.h"
#include "reg_gdma.h"
#include "field_manipulate.h"
#include "raptor.h"

#include "pcie.h"
#include "usb.h"

/*
 * pcie2usbhost0 别名指向 PCIe EP 的 USB host 功能节点（zephyr,pci-epf），
 * 通过其 epc 属性获取 linkedsemi,dwc-pcie-ep 控制器节点；function 属性
 * 用作 outbound ATU 的 requester function number。
 */
#if DT_HAS_ALIAS(pcie2usbhost0)
#define USB_HOST_ALIAS_NODE DT_ALIAS(pcie2usbhost0)
#if DT_NODE_HAS_PROP(USB_HOST_ALIAS_NODE, epc)
#define USB_HOST_EPC_NODE   DT_PHANDLE(USB_HOST_ALIAS_NODE, epc)
#define USB_HOST_FUNCTION   DT_PROP(USB_HOST_ALIAS_NODE, function)
#else
#error "pcie2usbhost0 alias must have epc property"
#endif
#endif

/*
 * pcie2usbhost1 别名指向 PCIe EP 的 USB301 host 功能节点（pcie1_epf0，
 * PCIe1 控制器的 function 0），BAR0 映射 REG_USB1_BASE（0x94100000）。
 */
#if DT_HAS_ALIAS(pcie2usbhost1)
#define USB_HOST1_ALIAS_NODE DT_ALIAS(pcie2usbhost1)
#if DT_NODE_HAS_PROP(USB_HOST1_ALIAS_NODE, epc)
#define USB_HOST1_EPC_NODE   DT_PHANDLE(USB_HOST1_ALIAS_NODE, epc)
#define USB_HOST1_FUNCTION   DT_PROP(USB_HOST1_ALIAS_NODE, function)
#else
#error "pcie2usbhost1 alias must have epc property"
#endif
#endif

/* 0xb0000000 处 GDMA 链表节点与 xHCI MSI 描述符布局 */
#define USB_HOST_GDMA_MSI_LAYOUT_ADDR 0xb0000000
/* xHCI GDMA MSI 描述符偏移 */
#define USB_HOST_XHCI_MSI_DESC_OFFSET 0x18U

#define USB_HOST_GDMA_MODULE_EN (&PIPE_SYS_CFG->GDMA2_MODULE_EN)

/* GDMA 通道触发的内中断号规则：sel = e906 IRQ 号 + 8 */
#define GDMA_TRG_SEL_OFS          8U

/* CH01_CFG 各 16 位承载一路触发配置，字段布局见 reg_gdma.h 的
 * GDMA_REG_CH01_CFG_FIELD：TRG_EN/TRG_SEL/PARA */
#define GDMA_CH0_CFG_VAL                                       \
    (FIELD_BUILD(GDMA_CH0_TRG_EN, 1) |                         \
     FIELD_BUILD(GDMA_CH0_TRG_SEL,                             \
                 ((uint32_t)PERIPH_USB300_IRQn + GDMA_TRG_SEL_OFS)) | \
     FIELD_BUILD(GDMA_CH0_PARA, 1))

#define GDMA_CH1_CFG_VAL                                       \
    (FIELD_BUILD(GDMA_CH1_TRG_EN, 1) |                         \
     FIELD_BUILD(GDMA_CH1_TRG_SEL,                             \
                 ((uint32_t)PERIPH_USB301_IRQn + GDMA_TRG_SEL_OFS)) | \
     FIELD_BUILD(GDMA_CH1_PARA, 1))

/* 通道启动：链表参数校验 + 链表模式 + 读写 burst 长度 7 + 通道使能 */
#define GDMA_CH_START_VAL                                       \
    (FIELD_BUILD(GDMA_CH_LLI_PARA_EN, 1) |                     \
     FIELD_BUILD(GDMA_CH_LLI_LIST, 1) |                        \
     FIELD_BUILD(GDMA_CH_WBLEN, 7) |                           \
     FIELD_BUILD(GDMA_CH_RBLEN, 7) |                           \
     FIELD_BUILD(GDMA_CH_ENABLE, 1))

/* GDMA VCMD 节点字段（参考 gdma配置.docx 的 VCMD node 表） */
struct usb_host_gdma_vcmd_node {
    uint32_t vcmd;         /* 0x00: trans_width[31:6]|dst_inc[5]|dst_trans_dis[4]|
                            *       src_inc[3]|src_trans_dis[2]|dma_rd[0] */
    uint32_t src_addr;     /* 0x04: DMA 源地址 */
    uint32_t param;        /* 0x08: [3:0] 节点参数，与通道参考参数比较 */
    uint32_t lnk_lst_rval; /* 0x0c: [31:4] 下一节点地址(128-bit 对齐)，[0] param_skp */
    uint32_t ds_addr;      /* 0x10: DMA 目的地址（仅 DMA write 使用） */
};

/* GDMA 从 0xb0000018 读取的 xHCI MSI 64 位描述符 */
struct usb_host_xhci_msi_desc {
    uint32_t data; /* 0x18: MSI data */
    uint32_t addr; /* 0x1c: 搬运目标地址 */
};

struct usb_host_gdma_msi_layout {
    struct usb_host_gdma_vcmd_node node; /* 0x00..0x13 */
    uint32_t reserved;                   /* 0x14..0x17: 对齐填充，硬件不使用 */
    struct usb_host_xhci_msi_desc desc;  /* 0x18..0x1f */
};

BUILD_ASSERT(sizeof(struct usb_host_gdma_vcmd_node) == 0x14U,
             "unexpected VCMD node size");
BUILD_ASSERT(offsetof(struct usb_host_gdma_msi_layout, reserved) == 0x14U,
             "unexpected GDMA reserved offset");
BUILD_ASSERT(offsetof(struct usb_host_gdma_msi_layout, desc) ==
                 USB_HOST_XHCI_MSI_DESC_OFFSET,
             "xHCI MSI descriptor must be at offset 0x18");
BUILD_ASSERT(sizeof(struct usb_host_gdma_msi_layout) == 0x20U,
             "unexpected GDMA MSI layout size");

static inline struct usb_host_gdma_msi_layout *
usb_host_gdma_msi_layout(void)
{
    return (struct usb_host_gdma_msi_layout *)(uintptr_t)
        USB_HOST_GDMA_MSI_LAYOUT_ADDR;
}

/*
 * USB301 的 GDMA 链表/描述符布局地址：按 0x20 字节结构顺延放在 USB300
 * 布局（0xb0000000..0xb000001f）之后。
 */
#define USB_HOST1_GDMA_MSI_LAYOUT_ADDR 0xb0000020

static inline struct usb_host_gdma_msi_layout *
usb_host1_gdma_msi_layout(void)
{
    return (struct usb_host_gdma_msi_layout *)(uintptr_t)
        USB_HOST1_GDMA_MSI_LAYOUT_ADDR;
}

/* GDMA xHCI MSI 配置（参考 gdma配置.docx / gmda_reg.xlsx） */
static void usb300_gdma_msi_init(void)
{
    struct usb_host_gdma_msi_layout *layout =
        usb_host_gdma_msi_layout();

    /* 0xb0000000 链表节点：VCMD / src=xhci msi desc / param=1 / next / dst */
    layout->node.vcmd = 0x22cU;
    layout->node.src_addr =
        (uint32_t)((uintptr_t)layout +
                   offsetof(struct usb_host_gdma_msi_layout, desc));
    layout->node.param = 0x1U;
    layout->node.lnk_lst_rval = (uint32_t)(uintptr_t)layout | 0x1U;
    layout->node.ds_addr = 0x0U;

    /* GDMA 模块使能 */
    *USB_HOST_GDMA_MODULE_EN = 0x1U;

    /* 地址保护 mask：先写 CFG=1 使能配置，再写全 1 跳过地址保护检查 */
    GDMA2_CFG->CH0_DST_ADDR_MSK = FIELD_BUILD(GDMA_DST_ADDR_CFG, 1);
    GDMA2_CFG->CH0_DST_ADDR_MSK = 0xffffffffU;

    /* Ch0 触发源配置：sel = PERIPH_USB300_IRQn + 8 = 0x57，ref_para=1 */
    GDMA2_CFG->CH01_CFG = GDMA_CH0_CFG_VAL;

    /* Ch0 链表起点 */
    GDMA2_CFG->CH0_LLI_FLP = (uint32_t)(uintptr_t)layout;

    /* Ch0 启动 */
    GDMA2_CFG->CH0_CTRL = GDMA_CH_START_VAL;
}


/*
 * USB300 的 ADDR_HIGH2BIT_XOR_USB0 配置翻转 AXI 地址 bit62，USB300 DMA
 * 访问 host 内存时本地地址落在 0x4000000000000000 起始的窗口。
 * outbound ATU 将该窗口映射到 PCIe 地址 0，大小 1 EiB。
 */
#define USB_HOST_ATU_LOCAL_ADDR 0x4000000000000000ULL
#define USB_HOST_ATU_PCIE_ADDR  0x0ULL
#define USB_HOST_ATU_SIZE       0x1000000000000000ULL

/*
 * USB301 的 ADDR_HIGH2BIT_XOR_USB1 配置翻转 AXI 地址 bit63，USB301 DMA
 * 落在 0x8000000000000000 起始的窗口。USB301 经 PCIe1 EP 暴露，
 * 0x8000... 是 PCIe1 出向口的本地路由象限（0x8000... 不被 PCIe0 路由，
 * 实测验证）；USB300 走 PCIe0 的 0x4000... 象限，两者天然错开。
 */
#define USB_HOST1_ATU_LOCAL_ADDR 0x8000000000000000ULL
#define USB_HOST1_ATU_PCIE_ADDR  0x0ULL
#define USB_HOST1_ATU_SIZE       0x1000000000000000ULL

/* 以下两个头文件未提供指针宏，与 soc_clk.c / main.c 保持一致本地定义 */
#ifndef PERIPH_SYS_CFG
#define PERIPH_SYS_CFG ((reg_periph_sys_t *)(REG_PERIPH_SYS_CFG_BASE))
#endif
#ifndef ANA_PERIPH_SYS_CFG
#define ANA_PERIPH_SYS_CFG \
    ((reg_ana_periph_sys_t *)(REG_TOP_SYS_CFG1_ANA_PERIPH_BASE))
#endif

/* DWC3 global 寄存器区偏移 +0xc100，GCTL 偏移 +0x10 */
#define USB300_DWC3_GCTL_ADDR     (REG_USB0_BASE + 0xc110U)
#define USB301_DWC3_GCTL_ADDR     (REG_USB1_BASE + 0xc110U)
#define USB300_DWC3_GUSB2PHYCFG0_ADDR  (REG_USB0_BASE + 0xc200U)
#define USB300_DWC3_GUSB3PIPECTL0_ADDR (REG_USB0_BASE + 0xc2c0U)
#define USB301_DWC3_GUSB2PHYCFG0_ADDR  (REG_USB1_BASE + 0xc200U)
#define USB301_DWC3_GUSB3PIPECTL0_ADDR (REG_USB1_BASE + 0xc2c0U)
/* GCTL.PRTCAPDIR[13:12]：01 = host 模式（读改写，保留其他位） */
#define USB3_DWC3_GCTL_PRTCAPDIR_MASK  (0x3U << 12)
#define USB3_DWC3_GCTL_PRTCAPDIR_HOST  (0x1U << 12)

/* GUSB2PHYCFG[0] = 0x40002407：U2_FREECLK_EXISTS=1(bit30)、
 * USBTRDTIM=9(bits[13:10])、TOutCal=7(bits[2:0])；
 * PHYIF=0（8-bit UTMI+）、ULPI_UTMI_Sel=0（UTMI+）、SUSPENDUSB20=0 */
#define USB3_DWC3_GUSB2PHYCFG0_VAL 0x40002407U
/* GUSB3PIPECTL[0] = 0x10c0182：request_p1p2p3=1(bit24)、
 * DelayP1P2P3=1(bits[21:19])、DELAYP1TRANS=1(bit18)、
 * RX_DETECT_to_Polling_LFPS_Control=1(bit8)、SSICEn=1(bit7)、
 * SS_TX_DE_EMPHASIS=1(bits[2:1])；DATWIDTH=0（32-bit PIPE） */
#define USB3_DWC3_GUSB3PIPECTL0_VAL 0x10c0182U

/* USB0_PHY_CTRL = 0x21c0034：USB2 PHY0 host 模式配置 */
#define USB0_PHY_CTRL_VAL                                         \
    (FIELD_BUILD(ANA_PERIPH_SYS_USB0_CFG_REFCLK_DIV, 4) |         \
     FIELD_BUILD(ANA_PERIPH_SYS_USB0_CFG_OTG_SUSPENDM, 1) |       \
     FIELD_BUILD(ANA_PERIPH_SYS_USB0_CFG_OTG_SUSPENDM_BYPS, 1) |  \
     FIELD_BUILD(ANA_PERIPH_SYS_USB0_CFG_PLL_EN, 1) |             \
     FIELD_BUILD(ANA_PERIPH_SYS_USB0_CFG_UTMIOTG_DMPULLDOWN, 1) | \
     FIELD_BUILD(ANA_PERIPH_SYS_USB0_CFG_UTMIOTG_DPPULLDOWN, 1) | \
     FIELD_BUILD(ANA_PERIPH_SYS_USB0_CFG_UTMIOTG_IDPULLUP, 1))

/* USB0_PHYCFG_CTRL = 0x600：PHYCFG_RST_N=1、PHYCFG_REN=1 */
#define USB0_PHYCFG_CTRL_VAL                                      \
    (FIELD_BUILD(ANA_PERIPH_SYS_USB0_PHYCFG_RST_N, 1) |           \
     FIELD_BUILD(ANA_PERIPH_SYS_USB0_PHYCFG_REN, 1))

/* ---- USB300 字段值（参考序列 0x960000xx / 0xa0010018） ---- */

/* 0x96000038 = 0x3：UTMIOTG_DPPULLDOWN=1、UTMIOTG_DMPULLDOWN=1 */
#define USB300_OTG_CTRL_VAL                                      \
    (FIELD_BUILD(PERIPH_SYS_USB300_CFG_UTMIOTG_DPPULLDOWN, 1) |  \
     FIELD_BUILD(PERIPH_SYS_USB300_CFG_UTMIOTG_DMPULLDOWN, 1))

/* 0x96000028 的公共位：U3 端口数 1、U2 端口数 1、Port Power Control Present
 * (0x2044)，先带 MSI_ENABLE 写一次 (0x3044)，再清 MSI_ENABLE 写一次 */
#define USB300_HOST_CTRL_PORTS                                   \
    (FIELD_BUILD(PERIPH_SYS_USB300_CFG_HOST_NUM_U3_PORT, 1) |    \
     FIELD_BUILD(PERIPH_SYS_USB300_CFG_HOST_NUM_U2_PORT, 1) |    \
     FIELD_BUILD(PERIPH_SYS_USB300_CFG_HOST_PORT_POWER_CONTROL_PRESENT, 1))

/* 0x9600002c = 0x0C010081 */
#define USB300_OTHER_CTRL_VAL                                    \
    (FIELD_BUILD(PERIPH_SYS_USB300_CFG_XHC_BME, 1) |             \
     FIELD_BUILD(PERIPH_SYS_USB300_CFG_FLADJ_30MHZ_REG, 0x20) |  \
     FIELD_BUILD(PERIPH_SYS_USB300_CFG_OPERATIONAL_MODE, 2) |    \
     FIELD_BUILD(PERIPH_SYS_USB300_CFG_BUS_CLKEN_GM, 1) |        \
     FIELD_BUILD(PERIPH_SYS_USB300_CFG_BUS_CLKEN_GS, 1))

/* 0x9600003c = 0xa（PIPE_POWER_PRESENT=0、PHY_MODE=1、RATE=1） */
#define USB300_PIPE_CTRL_VAL                                     \
    (FIELD_BUILD(PERIPH_SYS_USB300_CFG_PIPE_PHY_MODE, 1) |       \
     FIELD_BUILD(PERIPH_SYS_USB300_CFG_PIPE_RATE, 1))

/* 0x96000068 = 0xa */
#define USB300_AXI_ADDR_XOR_VAL                                  \
    (FIELD_BUILD(PERIPH_SYS_USB0_AR_BIT62_CFG, 1) |              \
     FIELD_BUILD(PERIPH_SYS_USB0_AW_BIT62_CFG, 1))

/* 0xa0010018 = 0x08000020：PHY_MODE=1、CLK_SEL=1 */
#define USB300_PHY_CTRL_VAL                                       \
    (FIELD_BUILD(ANA_PERIPH_SYS_USB300_CFG_PHY_MODE, 1) |         \
     FIELD_BUILD(ANA_PERIPH_SYS_USB300_CFG_CLK_SEL, 1))

/* ---- USB301 字段值（与 USB300 相同布局） ---- */

/* 0x96000054 = 0x3 */
#define USB301_OTG_CTRL_VAL                                      \
    (FIELD_BUILD(PERIPH_SYS_USB301_CFG_UTMIOTG_DPPULLDOWN, 1) |  \
     FIELD_BUILD(PERIPH_SYS_USB301_CFG_UTMIOTG_DMPULLDOWN, 1))

/* 0x96000044：先 0x3044 后 0x2044 */
#define USB301_HOST_CTRL_PORTS                                   \
    (FIELD_BUILD(PERIPH_SYS_USB301_CFG_HOST_NUM_U3_PORT, 1) |    \
     FIELD_BUILD(PERIPH_SYS_USB301_CFG_HOST_NUM_U2_PORT, 1) |    \
     FIELD_BUILD(PERIPH_SYS_USB301_CFG_HOST_PORT_POWER_CONTROL_PRESENT, 1))

/* 0x96000048 = 0x0C010081 */
#define USB301_OTHER_CTRL_VAL                                    \
    (FIELD_BUILD(PERIPH_SYS_USB301_CFG_XHC_BME, 1) |             \
     FIELD_BUILD(PERIPH_SYS_USB301_CFG_FLADJ_30MHZ_REG, 0x20) |  \
     FIELD_BUILD(PERIPH_SYS_USB301_CFG_OPERATIONAL_MODE, 2) |    \
     FIELD_BUILD(PERIPH_SYS_USB301_CFG_BUS_CLKEN_GM, 1) |        \
     FIELD_BUILD(PERIPH_SYS_USB301_CFG_BUS_CLKEN_GS, 1))

/* 0x96000058 = 0xa（PIPE_POWER_PRESENT=0、PHY_MODE=1、RATE=1） */
#define USB301_PIPE_CTRL_VAL                                     \
    (FIELD_BUILD(PERIPH_SYS_USB301_CFG_PIPE_PHY_MODE, 1) |       \
     FIELD_BUILD(PERIPH_SYS_USB301_CFG_PIPE_RATE, 1))

/* 0x9600006c = 0x5：USB301 用 bit63，DMA 落进 PCIe1 的 0x8000... 路由象限 */
#define USB301_AXI_ADDR_XOR_VAL                                  \
    (FIELD_BUILD(PERIPH_SYS_USB1_AR_BIT63_CFG, 1) |              \
     FIELD_BUILD(PERIPH_SYS_USB1_AW_BIT63_CFG, 1))

/* 0xa0010020 = 0x08000020：PHY_MODE=1、CLK_SEL=1 */
#define USB301_PHY_CTRL_VAL                                       \
    (FIELD_BUILD(ANA_PERIPH_SYS_USB301_CFG_PHY_MODE, 1) |         \
     FIELD_BUILD(ANA_PERIPH_SYS_USB301_CFG_CLK_SEL, 1))

/* ---- USB200 字段值（USB2-only 控制器，U2 口接 u2phy2） ---- */

/* USB2 PHY（u2phy2）host 模式配置：与 USB0_PHY_CTRL_VAL 同布局同值
 * (REFCLK_DIV=4、OTG_SUSPENDM/BYPS、PLL_EN、DP/DM 下拉、ID 上拉) */
#define USB2_PHY_CTRL_VAL                                         \
    (FIELD_BUILD(ANA_PERIPH_SYS_USB2_CFG_REFCLK_DIV, 4) |         \
     FIELD_BUILD(ANA_PERIPH_SYS_USB2_CFG_OTG_SUSPENDM, 1) |       \
     FIELD_BUILD(ANA_PERIPH_SYS_USB2_CFG_OTG_SUSPENDM_BYPS, 1) |  \
     FIELD_BUILD(ANA_PERIPH_SYS_USB2_CFG_PLL_EN, 1) |             \
     FIELD_BUILD(ANA_PERIPH_SYS_USB2_CFG_UTMIOTG_DMPULLDOWN, 1) | \
     FIELD_BUILD(ANA_PERIPH_SYS_USB2_CFG_UTMIOTG_DPPULLDOWN, 1) | \
     FIELD_BUILD(ANA_PERIPH_SYS_USB2_CFG_UTMIOTG_IDPULLUP, 1))

/* 0x600：PHYCFG_RST_N=1、PHYCFG_REN=1 */
#define USB2_PHYCFG_CTRL_VAL                                      \
    (FIELD_BUILD(ANA_PERIPH_SYS_USB2_PHYCFG_RST_N, 1) |           \
     FIELD_BUILD(ANA_PERIPH_SYS_USB2_PHYCFG_REN, 1))

/* 0x96000004 = 0x900381：
 *   bit0      PME_EN       = 1  电源管理事件使能
 *   [7:2]     FLADJ_30MHZ_REG = 0x20（与 USB300 OTHER_CTRL 一致）
 *   bit8/9    BUS_CLKEN_GS/GM = 1  总线时钟使能
 *   bit20     HOST_PORT_POWER_CONTROL_PRESENT = 1（PPCP）
 *   [26:23]   HOST_NUM_U2_PORT = 1（1 个 U2 口）
 *   bit27     HOST_SYSTEM_ERR = 1 */
#define USB200_CTRL_VAL                                           \
    (FIELD_BUILD(PERIPH_SYS_USB200_CFG_PME_EN, 1) |               \
     FIELD_BUILD(PERIPH_SYS_USB200_CFG_FLADJ_30MHZ_REG, 0x20) |   \
     FIELD_BUILD(PERIPH_SYS_USB200_CFG_BUS_CLKEN_GS, 1) |         \
     FIELD_BUILD(PERIPH_SYS_USB200_CFG_BUS_CLKEN_GM, 1) |         \
     FIELD_BUILD(PERIPH_SYS_USB200_CFG_HOST_PORT_POWER_CONTROL_PRESENT, 1) | \
     FIELD_BUILD(PERIPH_SYS_USB200_CFG_HOST_NUM_U2_PORT, 1) |     \
     FIELD_BUILD(PERIPH_SYS_USB200_CFG_HOST_SYSTEM_ERR, 1))

/* 0x9600000c = 0x1004（手册 3.1.9.4）：
 *   bit12 XHC_BME            = 1  总线主控使能（host 必需）
 *   bit2  UTMI_BVALID_VALUE  = 1  强制 BVALID 有效（无 VBUS 检测）
 *   bit1  UTMI_BVALID_SEL    = 0  选寄存器值（=1 改走 PHY 信号，VALUE 失效） */
#define USB200_UTMI_REG_VAL                                       \
    (FIELD_BUILD(PERIPH_SYS_USB200_CFG_XHC_BME, 1) |              \
     FIELD_BUILD(PERIPH_SYS_USB200_CFG_UTMI_BVALID_VALUE, 1))

/* UTMI 时钟源选择（USB20xx_UTMI_CLK_CLK_DEGLITCH_SW4_REG）：
 * 2 = u2phy0、4 = u2phy1、8 = u2phy2 */
#define USB_UTMI_PHY0 2U
#define USB_UTMI_PHY1 4U
#define USB_UTMI_PHY2 8U

/* USB20_UTMI_SEL 字段选择 u2phy 对应的 USB 控制器：
 * 0 = u200、5 = u201、a = u300、f = u301 */
#define USB_CTRL_SEL_U200 0x0U
#define USB_CTRL_SEL_U201 0x5U
#define USB_CTRL_SEL_U300 0xAU
#define USB_CTRL_SEL_U301 0xFU

/* 各控制器 UTMI 时钟源选择：可选 USB_UTMI_PHY0/1/2 */
#define USB200_UTMI_PHY_SEL USB_UTMI_PHY2
#define USB300_UTMI_PHY_SEL USB_UTMI_PHY0
#define USB301_UTMI_PHY_SEL USB_UTMI_PHY1

/* 各 u2phy 的 USB 控制器路由选择：可选 USB_CTRL_SEL_U200/U201/U300/U301 */
#define USB20_U2PHY0_CTRL_SEL USB_CTRL_SEL_U300
#define USB20_U2PHY1_CTRL_SEL USB_CTRL_SEL_U301
#define USB20_U2PHY2_CTRL_SEL USB_CTRL_SEL_U200

/* GCTL 切换 host 模式：只改 PRTCAPDIR[13:12] = 01，保留其余位 */
static void dwc3_gctl_set_host_mode(volatile uint32_t *gctl)
{
    uint32_t val = *gctl;

    val &= ~USB3_DWC3_GCTL_PRTCAPDIR_MASK;
    val |= USB3_DWC3_GCTL_PRTCAPDIR_HOST;
    *gctl = val;
}

void usb300_host_init(void)
{
    volatile uint32_t *gctl =
        (volatile uint32_t *)(uintptr_t)USB300_DWC3_GCTL_ADDR;
    volatile uint32_t *gusb2phycfg0 =
        (volatile uint32_t *)(uintptr_t)USB300_DWC3_GUSB2PHYCFG0_ADDR;
    volatile uint32_t *gusb3pipectl0 =
        (volatile uint32_t *)(uintptr_t)USB300_DWC3_GUSB3PIPECTL0_ADDR;

    /* usb300_suspend_clk_clk_cg0 */
    PERIPH_SYS_CFG->USB300_SUSPEND_CLK_CLK_CG0_REG =
        FIELD_BUILD(PERIPH_SYS_USB300_SUSPEND_CLK_CLK_CG0_REG, 1);

    /* USB2 PHY0 host 模式与参考时钟分频 */
    ANA_PERIPH_SYS_CFG->USB0_PHY_CTRL = USB0_PHY_CTRL_VAL;
    ANA_PERIPH_SYS_CFG->USB0_PHYCFG_CTRL = USB0_PHYCFG_CTRL_VAL;
    ANA_PERIPH_SYS_CFG->USB0_PHY_REFCLK_CLK_DIV0_DIV4_REG =
        FIELD_BUILD(ANA_PERIPH_SYS_USB0_PHY_REFCLK_CLK_DIV0_DIV4_REG, 3);

    /* usb otg dp dm pulldown */
    PERIPH_SYS_CFG->USB300_OTG_CTRL = USB300_OTG_CTRL_VAL;

    /* usb300_num_port_host_msi */
    PERIPH_SYS_CFG->USB300_HOST_CTRL =
        USB300_HOST_CTRL_PORTS |
        FIELD_BUILD(PERIPH_SYS_USB300_CFG_HOST_MSI_ENABLE, 1);
    
    /* usb300_bme */
    PERIPH_SYS_CFG->USB300_OTHER_CTRL = USB300_OTHER_CTRL_VAL;

    /* usb300_pipe_ctrl */
    PERIPH_SYS_CFG->USB300_PIPE_CTRL = USB300_PIPE_CTRL_VAL;

    /* usb300 axi addr for pcie */
    PERIPH_SYS_CFG->ADDR_HIGH2BIT_XOR_USB0 = USB300_AXI_ADDR_XOR_VAL;

    /* cfg pipe bus data width */
    ANA_PERIPH_SYS_CFG->USB300_PHY_CTRL = USB300_PHY_CTRL_VAL;

    /* USB300 30PHY 参考时钟分频 ÷4 */
    ANA_PERIPH_SYS_CFG->USB300_30PHY_REFCLK_CLK_DIV0_DIV4_REG =
        FIELD_BUILD(ANA_PERIPH_SYS_USB300_30PHY_REFCLK_CLK_DIV0_DIV4_REG, 3);

    /* USB300 PHY_CTRL_1：TX_SYNC_EN=0 */
    ANA_PERIPH_SYS_CFG->USB300_PHY_CTRL_1 = 0U;

    /* DWC3 USB2 PHY / USB3 PIPE 接口配置 */
    *gusb2phycfg0 = USB3_DWC3_GUSB2PHYCFG0_VAL;
    *gusb3pipectl0 = USB3_DWC3_GUSB3PIPECTL0_VAL;

    /* usb300 host mode */
    dwc3_gctl_set_host_mode(gctl);
}

void usb301_host_init(void)
{
    volatile uint32_t *gctl =
        (volatile uint32_t *)(uintptr_t)USB301_DWC3_GCTL_ADDR;
    volatile uint32_t *gusb2phycfg0 =
        (volatile uint32_t *)(uintptr_t)USB301_DWC3_GUSB2PHYCFG0_ADDR;
    volatile uint32_t *gusb3pipectl0 =
        (volatile uint32_t *)(uintptr_t)USB301_DWC3_GUSB3PIPECTL0_ADDR;

    /* usb301_suspend_clk_clk_cg0 */
    PERIPH_SYS_CFG->USB301_SUSPEND_CLK_CLK_CG0_REG =
        FIELD_BUILD(PERIPH_SYS_USB301_SUSPEND_CLK_CLK_CG0_REG, 1);

    /* USB2 PHY1 host 模式与参考时钟分频（USB301 的 U2 口接 u2phy1） */
    ANA_PERIPH_SYS_CFG->USB1_PHY_CTRL = USB0_PHY_CTRL_VAL;
    ANA_PERIPH_SYS_CFG->USB1_PHYCFG_CTRL = USB0_PHYCFG_CTRL_VAL;
    ANA_PERIPH_SYS_CFG->USB1_PHY_REFCLK_CLK_DIV0_DIV4_REG =
        FIELD_BUILD(ANA_PERIPH_SYS_USB1_PHY_REFCLK_CLK_DIV0_DIV4_REG, 3);

    /* usb otg dp dm pulldown */
    PERIPH_SYS_CFG->USB301_OTG_CTRL = USB301_OTG_CTRL_VAL;

    /* usb301_num_port_host_msi */
    PERIPH_SYS_CFG->USB301_HOST_CTRL =
        USB301_HOST_CTRL_PORTS |
        FIELD_BUILD(PERIPH_SYS_USB301_CFG_HOST_MSI_ENABLE, 1);

    /* usb301_bme */
    PERIPH_SYS_CFG->USB301_OTHER_CTRL = USB301_OTHER_CTRL_VAL;

    /* usb301_pipe_ctrl */
    PERIPH_SYS_CFG->USB301_PIPE_CTRL = USB301_PIPE_CTRL_VAL;

    /* usb301 axi addr for pcie */
    PERIPH_SYS_CFG->ADDR_HIGH2BIT_XOR_USB1 = USB301_AXI_ADDR_XOR_VAL;

    /* cfg pipe bus data width */
    ANA_PERIPH_SYS_CFG->USB301_PHY_CTRL = USB301_PHY_CTRL_VAL;

    /* USB301 30PHY 参考时钟分频 ÷4 */
    ANA_PERIPH_SYS_CFG->USB301_30PHY_REFCLK_CLK_DIV0_DIV4_REG =
        FIELD_BUILD(ANA_PERIPH_SYS_USB301_30PHY_REFCLK_CLK_DIV0_DIV4_REG, 3);

    /* USB301 PHY_CTRL_1：TX_SYNC_EN=0 */
    ANA_PERIPH_SYS_CFG->USB301_PHY_CTRL_1 = 0U;

    /* DWC3 USB2 PHY / USB3 PIPE 接口配置 */
    *gusb2phycfg0 = USB3_DWC3_GUSB2PHYCFG0_VAL;
    *gusb3pipectl0 = USB3_DWC3_GUSB3PIPECTL0_VAL;

    /* usb301 host mode */
    dwc3_gctl_set_host_mode(gctl);
}

#if DT_HAS_ALIAS(pcie2usbhost1)
static int usb301_gdma_msi_init(struct usb_host_gdma_msi_layout *layout)
{
    /* ch1 链表节点：与 ch0 同构（gdma配置.docx VCMD node 表），
     * src 指向本 layout 的 MSI 描述符，GDMA 读取 {addr, data} 对
     * 发出 MSI 写事务；param_skp=1 自环等待下次触发 */
    layout->node.vcmd = 0x22cU;
    layout->node.src_addr =
        (uint32_t)((uintptr_t)layout +
                   offsetof(struct usb_host_gdma_msi_layout, desc));
    layout->node.param = 0x1U;
    layout->node.lnk_lst_rval = (uint32_t)(uintptr_t)layout | 0x1U;
    layout->node.ds_addr = 0x0U;

    /* 模块使能幂等重写；地址保护 mask 用 ch1 自己的一组（0x358/0x35c）：
     * 先写 CFG=1 使能配置，再写全 1 跳过地址保护检查 */
    *USB_HOST_GDMA_MODULE_EN = 0x1U;
    GDMA2_CFG->CH1_DST_ADDR_MSK = FIELD_BUILD(GDMA_DST_ADDR_CFG, 1);
    GDMA2_CFG->CH1_DST_ADDR_MSK = 0xffffffffU;

    /* CH01_CFG：高 16 位写 ch1（sel = 0x56、ref_para=1），
     * 低 16 位保持 ch0 既有配置 */
    GDMA2_CFG->CH01_CFG = GDMA_CH1_CFG_VAL | GDMA_CH0_CFG_VAL;

    /* Ch1 链表起点 */
    GDMA2_CFG->CH1_LLI_FLP = (uint32_t)(uintptr_t)layout;

    /* Ch1 启动（与 ch0 同值） */
    GDMA2_CFG->CH1_CTRL = GDMA_CH_START_VAL;

    return 0;
}
#endif

#if DT_HAS_ALIAS(pcie2usbhost0)
static int usb300_pcie_init(void)
{
    const struct device *epc = DEVICE_DT_GET(USB_HOST_EPC_NODE);
    struct usb_host_gdma_msi_layout *layout = usb_host_gdma_msi_layout();
    int ret;

    if (!device_is_ready(epc)) {
        printk("usb_host: pcie_ep device %s not ready\n", epc->name);
        return -ENODEV;
    }

    ret = pcie_ep_dwc_set_outbound_atu(epc, USB_HOST_FUNCTION,
                                       PCIE_EP_DWC_ATU_TYPE_MEM, 0U,
                                       USB_HOST_ATU_LOCAL_ADDR,
                                       USB_HOST_ATU_PCIE_ADDR,
                                       USB_HOST_ATU_SIZE);
    if (ret != 0) {
        printk("usb_host: set outbound ATU failed (%d)\n", ret);
        return ret;
    }

    ret = pcie_msi_en_register(epc, USB_HOST_FUNCTION,
                               &layout->desc.data, &layout->desc.addr,
                               NULL, NULL);
    if (ret != 0) {
        printk("usb: register xhci msi callback failed (%d)\n", ret);
        return ret;
    }

    usb300_gdma_msi_init();

    usb300_host_init();

    return 0;
}
#endif

#if DT_HAS_ALIAS(pcie2usbhost1)
static int usb301_pcie_init(void)
{
    const struct device *epc = DEVICE_DT_GET(USB_HOST1_EPC_NODE);
    struct usb_host_gdma_msi_layout *layout = usb_host1_gdma_msi_layout();
    int ret;

    if (!device_is_ready(epc)) {
        printk("usb_host1: pcie_ep device %s not ready\n", epc->name);
        return -ENODEV;
    }

    /* USB301 经 PCIe1 暴露：bit63 XOR 使 DMA 落进 PCIe1 出向口路由的
     * [0x8000000000000000, +2^60) 象限 → PCIe 0，TLP 盖
     * USB_HOST1_FUNCTION 的 requester ID（见 USB_HOST1_ATU_* 定义处注释） */
    ret = pcie_ep_dwc_set_outbound_atu(epc, USB_HOST1_FUNCTION,
                                       PCIE_EP_DWC_ATU_TYPE_MEM, 0U,
                                       USB_HOST1_ATU_LOCAL_ADDR,
                                       USB_HOST1_ATU_PCIE_ADDR,
                                       USB_HOST1_ATU_SIZE);
    if (ret != 0) {
        printk("usb_host1: set outbound ATU failed (%d)\n", ret);
        return ret;
    }

    ret = pcie_msi_en_register(epc, USB_HOST1_FUNCTION,
                               &layout->desc.data, &layout->desc.addr,
                               NULL, NULL);
    if (ret != 0) {
        printk("usb: register xhci msi callback failed (%d)\n", ret);
        return ret;
    }

    ret = usb301_gdma_msi_init(layout);
    if (ret != 0) {
        printk("usb_host1: gdma msi init failed (%d)\n", ret);
        return ret;
    }

    usb301_host_init();

    return 0;
}
#endif

static void usb200_host_init(void)
{
    /* USB2 PHY（u2phy2）host 模式与参考时钟 */
    ANA_PERIPH_SYS_CFG->USB2_PHY_CTRL = USB2_PHY_CTRL_VAL;
    ANA_PERIPH_SYS_CFG->USB2_PHYCFG_CTRL = USB2_PHYCFG_CTRL_VAL;
    ANA_PERIPH_SYS_CFG->USB2_PHY_REFCLK_CLK_DIV0_DIV4_REG =
        FIELD_BUILD(ANA_PERIPH_SYS_USB2_PHY_REFCLK_CLK_DIV0_DIV4_REG, 3);
    ANA_PERIPH_SYS_CFG->USB2_PHY_REFCLK_CLK_CG0_REG =
        FIELD_BUILD(ANA_PERIPH_SYS_USB2_PHY_REFCLK_CLK_CG0_REG, 1);

    /* USB200_CTRL：host 模式（位域说明见 USB200_CTRL_VAL 宏） */
    PERIPH_SYS_CFG->USB200_CTRL = USB200_CTRL_VAL;

    /* USB200_UTMI_REG：XHC_BME + 强制 BVALID（位域说明见 USB200_UTMI_REG_VAL 宏） */
    PERIPH_SYS_CFG->USB200_UTMI_REG = USB200_UTMI_REG_VAL;

    /* usb200_ref_clk：硬件固定 100 MHz，源不可选；CG0 = 1 门控打开 */
    PERIPH_SYS_CFG->USB200_REF_CLK_CLK_CG0_REG =
        FIELD_BUILD(PERIPH_SYS_USB200_REF_CLK_CLK_CG0_REG, 1);
    /* UTMI 时钟门控 */
    PERIPH_SYS_CFG->USB200_UTMI_CLK_CLK_CG0_REG =
        FIELD_BUILD(PERIPH_SYS_USB200_UTMI_CLK_CLK_CG0_REG, 1);
}

/*
 * UTMI 时钟源与数据路由：
 *   USB200<-u2phy2、USB300<-u2phy0、USB301<-u2phy1（时钟源）；
 *   u2phy0->u300(a)、u2phy1->u301(f)、u2phy2->u200(0)（USB20_UTMI_SEL）。
 */
static void usb_utmi_route_init(void)
{
    /* UTMI 时钟源 */
    PERIPH_SYS_CFG->USB200_UTMI_CLK_CLK_DEGLITCH_SW4_REG = USB200_UTMI_PHY_SEL;
    PERIPH_SYS_CFG->USB300_UTMI_CLK_CLK_DEGLITCH_SW4_REG = USB300_UTMI_PHY_SEL;
    PERIPH_SYS_CFG->USB301_UTMI_CLK_CLK_DEGLITCH_SW4_REG = USB301_UTMI_PHY_SEL;

    /* USB20_UTMI_SEL 数据路由 */
    MODIFY_REG(PERIPH_SYS_CFG->USB20_UTMI_SEL,
               PERIPH_SYS_USB0_CTRL_SEL_MASK |
               PERIPH_SYS_USB1_CTRL_SEL_MASK |
               PERIPH_SYS_USB2_CTRL_SEL_MASK,
               (USB20_U2PHY0_CTRL_SEL << PERIPH_SYS_USB0_CTRL_SEL_POS) |
               (USB20_U2PHY1_CTRL_SEL << PERIPH_SYS_USB1_CTRL_SEL_POS) |
               (USB20_U2PHY2_CTRL_SEL << PERIPH_SYS_USB2_CTRL_SEL_POS));
}

void usb_init(void)
{
    usb_utmi_route_init();
    usb200_host_init();

#if DT_HAS_ALIAS(pcie2usbhost0)
    if (usb300_pcie_init() != 0) {
        return;
    }
#endif

#if DT_HAS_ALIAS(pcie2usbhost1)
    if (usb301_pcie_init() != 0) {
        return;
    }
#endif
}

/* Zephyr 启动阶段调用：在 main() 之前完成 PCIe outbound ATU 与 USB300 host 初始化。
 * pcie_ep 控制器与 pci-epf 设备分别在 POST_KERNEL 50/51 初始化，这里用 52
 * 保证 pcie_ep 控制器设备已就绪。 */
static int usb_sys_init(void)
{
    usb_init();
    return 0;
}

SYS_INIT(usb_sys_init, POST_KERNEL, 52);
