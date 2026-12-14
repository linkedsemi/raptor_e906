/*
 * eMMC host (DWC MSHC / SDHCI @ 0x92000000) pre-OS bring-up on E906.
 *
 * Everything here is a one-shot power-on init: pad mux, pipe_sys clock tree,
 * clock gates, top-level resets, eMMC device reset pulse.  Linux
 * (sdhci-of-dwcmshc) still owns card init, bus width, timing and the SDHCI
 * card clock divider.
 *
 * Primary source of truth, aligned item by item:
 *   LS_SDK soc/rv32/raptor/ls_msp_emmc.c :16-88   HAL_LSEMMC_MSP_Init()
 *   LS_SDK soc/rv32/raptor/ls_soc_gpio.c :339-391 pinmux_emmc_init()
 *   LS_SDK soc/rv32/qsh/ls_msp_emmc.c    :10-37   mux encodings (0x1/0x2/0x4)
 *   CMU910PIX UM V0.7 3.1.10.29..40      emmc_core/tm/cclk_tx/cclk_rx mux+div
 *   CMU910PIX UM V0.7 3.1.10.78          emmc_ctl0 soft signals
 *   CMU910PIX UM V0.7 3.1.10.81          emmc_reg0 tx_clk_inv_sel
 *   CMU910PIX UM V0.7 1.4.2.6            eMMC pins: gpee0..7/gpff0..3/gpq7
 *
 * UM mux encodings (divider = register value + 1):
 *   emmc_core_clk  SW3 @0x70  0x1 clk_xtal_25m | 0x2 clk_bpll_125m | 0x4 clk_cpll_200m
 *   emmc_cclk_tx   SW2 @0x7c  0x1 clk_xtal_25m | 0x2 clk_cpll_200m
 *   emmc_tm_clk    SW3 @0x88  0x1 clk_bpll_20m | 0x2 clk_xtal_25m | 0x4 clk_bpll_50m
 *   emmc_cclk_rx   SW3 @0x94  0x1 clk_xtal_25m | 0x2 clk_cpll_200m | 0x4 pad_emmc_sd_clk_i
 *
 * EMMC_TX_SRC_SEL selects the emmc_cclk_tx source (card clock):
 *   1  clk_xtal_25m   25 MHz
 *   2  clk_cpll_200m  200 MHz / (div + 1)
 *   3  clk_cpll_200m  200 MHz / 1
 *   4  clk_cpll_200m  200 MHz / (0x2b + 1) = 4.55 MHz  (default)
 *
 * The card clock is 200 MHz / (div + 1) with clk_cpll_200m, as the UM states.
 * SDHCI CLOCK_CONTROL.FREQ_SEL has no effect on this SoC: the 8-bit SDR read
 * throughput is identical for FREQ_SEL 0 and 1 at the same divider value, so
 * the divider register is the only frequency control.  The SDHCI driver
 * reprograms this divider for every gear; the value set here only has to be
 * slow enough for the card to identify.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <stdbool.h>
#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

#include "platform.h"
#include "field_manipulate.h"
#include "reg_base_addr.h"
#include "reg_pipe_sys.h"
#include "reg_cpu1_sys.h"
#include "reg_top_dig.h"
#include "reg_sysc_awo.h"
#include "ls_soc_gpio.h"

#include "emmc_init.h"

#define EMMC_REG32(off) ((volatile uint32_t *)(REG_EMMC0_BASE + (uint32_t)(off)))
#define EMMC_MMIO32(off) (*(EMMC_REG32(off)))
#define EMMC_MMIO16(off) (*(volatile uint16_t *)(REG_EMMC0_BASE + (uint32_t)(off)))

#define EMMC_PSTATE          0x24
#define EMMC_CLK_CTRL        0x2C
#define EMMC_CAPABILITIES1   0x40
#define EMMC_CAPABILITIES2   0x44
#define EMMC_HOST_VERSION    0xFE
#define EMMC_CTRL_R          0x52C
#define EMMC_MSHC_CTRL       0x508
#define EMMC_MSHC_CTRL_SW_CG_DIS (1u << 4)

#define EMMC_CTRL_R_CARD_IS_EMMC (1u << 0)
#define EMMC_CTRL_R_RST_N        (1u << 2)
#define EMMC_CTRL_R_RST_N_OE     (1u << 3)

#define EMMC_CORE_SRC_XTAL_25M    0x1u
#define EMMC_CORE_SRC_CPLL_200M   0x4u
#define EMMC_TM_SRC_XTAL_25M      0x2u
#define EMMC_CCLK_TX_SRC_XTAL_25M   0x1u
#define EMMC_CCLK_TX_SRC_CPLL_200M  0x2u
#define EMMC_CCLK_RX_SRC_PAD      0x4u
#define EMMC_DIV_1                0x0u
#define EMMC_DIV_65               0x40u

#ifndef EMMC_DIV_2
#define EMMC_DIV_2 0x1u
#endif

#ifndef EMMC_CARD_DETECT_N_VALUE
#define EMMC_CARD_DETECT_N_VALUE 0x1
#endif

#ifndef EMMC_TX_INV_SEL
#define EMMC_TX_INV_SEL 1
#endif

#ifndef EMMC_RX_INV_SEL
#define EMMC_RX_INV_SEL 0
#endif

#ifndef EMMC_RX_DLY_SEL
#define EMMC_RX_DLY_SEL 0
#endif

#ifndef EMMC_RX_DLY_CTL
#define EMMC_RX_DLY_CTL 0
#endif

#ifndef EMMC_TX_SRC_SEL
#define EMMC_TX_SRC_SEL 4
#endif

#if EMMC_TX_SRC_SEL == 1
#define EMMC_TX_SRC   EMMC_CCLK_TX_SRC_XTAL_25M
#define EMMC_TX_DIV   EMMC_DIV_1
#define EMMC_CORE_SRC EMMC_CORE_SRC_XTAL_25M
#define EMMC_TX_BASE_KHZ 25000u
#elif EMMC_TX_SRC_SEL == 2
#define EMMC_TX_SRC   EMMC_CCLK_TX_SRC_CPLL_200M
#define EMMC_TX_DIV   EMMC_DIV_2
#define EMMC_CORE_SRC EMMC_CORE_SRC_CPLL_200M
#define EMMC_TX_BASE_KHZ 100000u
#elif EMMC_TX_SRC_SEL == 3
#define EMMC_TX_SRC   EMMC_CCLK_TX_SRC_CPLL_200M
#define EMMC_TX_DIV   EMMC_DIV_1
#define EMMC_CORE_SRC EMMC_CORE_SRC_CPLL_200M
#define EMMC_TX_BASE_KHZ 200000u
#elif EMMC_TX_SRC_SEL == 4
#define EMMC_TX_SRC   EMMC_CCLK_TX_SRC_CPLL_200M
#define EMMC_TX_DIV   0x2Bu
#define EMMC_CORE_SRC EMMC_CORE_SRC_CPLL_200M
#define EMMC_TX_BASE_KHZ 4545u
#else
#error "EMMC_TX_SRC_SEL must be 1 (xtal 25M), 2 (cpll divided), 3 (cpll 200M) or 4 (cpll 4.55M)"
#endif

#define EMMC_TM_SRC   EMMC_TM_SRC_XTAL_25M
#define EMMC_TM_DIV   EMMC_DIV_1
#define EMMC_CORE_DIV EMMC_DIV_1

#define EMMC_PIPE_AXI_RST_BIT    0x20u
#define EMMC_PIPE_AHB_RST_BIT    0x2u

#define EMMC_CLK_RST_ALL (PIPE_SYS_EMMC_CORE_CLK_SOFT_RST_N_REG0_MASK | \
			  PIPE_SYS_EMMC_CCLK_TX_CLK_SOFT_RST_N_REG0_MASK | \
			  PIPE_SYS_EMMC_TM_CLK_SOFT_RST_N_REG0_MASK | \
			  PIPE_SYS_EMMC_CCLK_RX_CLK_SOFT_RST_N_REG0_MASK)

#define EMMC_PLL_LOCK_TIMEOUT_US 20000u
#define EMMC_GATE_SETTLE_US      6u
#define EMMC_RST_SETTLE_US       10u
#define EMMC_CLK_STABLE_US       2u
#define EMMC_DEV_RST_LOW_US      2000u
#define EMMC_DEV_RST_HIGH_US     2000u

#define EMMC_DS_CODE (DS0 | DS1 | DS2)

static int emmc_check_field(const char *name, volatile uint32_t *reg,
			    uint32_t mask, uint32_t expected)
{
	uint32_t val = READ_REG(*reg);

	if ((val & mask) != expected) {
		printk("emmc: FAIL %s = 0x%08x, mask 0x%08x expected 0x%08x\n",
		       name, val, mask, expected);
		return -EIO;
	}

	return 0;
}

static int emmc_poll_reg(volatile uint32_t *reg, uint32_t mask,
			 uint32_t expected, uint32_t timeout_us)
{
	uint32_t i;

	for (i = 0u; i < timeout_us; i++) {
		if ((READ_REG(*reg) & mask) == expected) {
			return 0;
		}
		k_busy_wait(1);
	}

	return -ETIMEDOUT;
}

static int emmc_pll_check(void)
{
	int rc_cpll = emmc_poll_reg(&TOP_DIG_CFG->CPLL_CTL0, TOP_DIG_CPLL_LOCK_MASK,
				    TOP_DIG_CPLL_LOCK_MASK, EMMC_PLL_LOCK_TIMEOUT_US);
	int rc_bpll = emmc_poll_reg(&TOP_DIG_CFG->BPLL_CTL0, TOP_DIG_BPLL_LOCK_MASK,
				    TOP_DIG_BPLL_LOCK_MASK, EMMC_PLL_LOCK_TIMEOUT_US);

	printk("emmc: pll cpll_lock=%u bpll_lock=%u (cpll_ctl0 0x%08x bpll_ctl0 0x%08x)\n",
	       (unsigned int)(rc_cpll == 0), (unsigned int)(rc_bpll == 0),
	       (uint32_t)TOP_DIG_CFG->CPLL_CTL0,
	       (uint32_t)TOP_DIG_CFG->BPLL_CTL0);

	if (rc_cpll != 0) {
		printk("emmc: clk_cpll_200m not locked, card clock unavailable\n");
		return rc_cpll;
	}

	return 0;
}

static int emmc_clock_sources(void)
{
	int rc;

	PIPE_SYS_CFG->EMMC_CORE_CLK_CLK_DEGLITCH_SW3_REG = EMMC_CORE_SRC;
	PIPE_SYS_CFG->EMMC_CORE_CLK_CLK_DIV0_DIV2_REG = EMMC_CORE_DIV;
	PIPE_SYS_CFG->EMMC_TM_CLK_CLK_DEGLITCH_SW3_REG = EMMC_TM_SRC;
	PIPE_SYS_CFG->EMMC_TM_CLK_CLK_DIV0_DIV8_REG = EMMC_TM_DIV;
	PIPE_SYS_CFG->EMMC_CCLK_TX_CLK_CLK_DEGLITCH_SW2_REG = EMMC_TX_SRC;
	PIPE_SYS_CFG->EMMC_CCLK_TX_CLK_CLK_DIV0_DIV10_REG = EMMC_TX_DIV;
	PIPE_SYS_CFG->EMMC_CCLK_RX_CLK_CLK_DEGLITCH_SW3_REG = EMMC_CCLK_RX_SRC_PAD;
	PIPE_SYS_CFG->EMMC_CCLK_RX_CLK_CLK_DIV0_DIV10_REG = EMMC_DIV_1;

	REG_FIELD_WR(PIPE_SYS_CFG->EMMC_REG0, PIPE_SYS_EMMC_TX_CLK_INV_SEL,
		     EMMC_TX_INV_SEL);
	REG_FIELD_WR(PIPE_SYS_CFG->EMMC_REG0, PIPE_SYS_EMMC_TX_DLL_SEL, 0x0);
	REG_FIELD_WR(PIPE_SYS_CFG->EMMC_REG0, PIPE_SYS_EMMC_TX_CLK_DLY_SEL, 0x0);
	REG_FIELD_WR(PIPE_SYS_CFG->EMMC_REG1, PIPE_SYS_EMMC_RX_CLK_INV_SEL,
		     EMMC_RX_INV_SEL);
	REG_FIELD_WR(PIPE_SYS_CFG->EMMC_REG1, PIPE_SYS_EMMC_RX_CLK_DLY_SEL,
		     EMMC_RX_DLY_SEL);
	REG_FIELD_WR(PIPE_SYS_CFG->EMMC_REG1, PIPE_SYS_EMMC_RX_CLK_DLY_CTL,
		     EMMC_RX_DLY_CTL);

	rc = emmc_check_field("clk_core src",
			      &PIPE_SYS_CFG->EMMC_CORE_CLK_CLK_DEGLITCH_SW3_REG,
			      PIPE_SYS_EMMC_CORE_CLK_CLK_DEGLITCH_SW3_REG_MASK,
			      EMMC_CORE_SRC);
	if (rc != 0) {
		return rc;
	}

	rc = emmc_check_field("clk_tm src",
			      &PIPE_SYS_CFG->EMMC_TM_CLK_CLK_DEGLITCH_SW3_REG,
			      PIPE_SYS_EMMC_TM_CLK_CLK_DEGLITCH_SW3_REG_MASK,
			      EMMC_TM_SRC);
	if (rc != 0) {
		return rc;
	}

	rc = emmc_check_field("clk_cclk_tx src",
			      &PIPE_SYS_CFG->EMMC_CCLK_TX_CLK_CLK_DEGLITCH_SW2_REG,
			      PIPE_SYS_EMMC_CCLK_TX_CLK_CLK_DEGLITCH_SW2_REG_MASK,
			      EMMC_TX_SRC);
	if (rc != 0) {
		return rc;
	}

	rc = emmc_check_field("clk_cclk_tx div",
			      &PIPE_SYS_CFG->EMMC_CCLK_TX_CLK_CLK_DIV0_DIV10_REG,
			      PIPE_SYS_EMMC_CCLK_TX_CLK_CLK_DIV0_DIV10_REG_MASK,
			      EMMC_TX_DIV);
	if (rc != 0) {
		return rc;
	}

	rc = emmc_check_field("clk_cclk_rx src",
			      &PIPE_SYS_CFG->EMMC_CCLK_RX_CLK_CLK_DEGLITCH_SW3_REG,
			      PIPE_SYS_EMMC_CCLK_RX_CLK_CLK_DEGLITCH_SW3_REG_MASK,
			      EMMC_CCLK_RX_SRC_PAD);
	if (rc != 0) {
		return rc;
	}

	rc = emmc_check_field("emmc_reg0 tx_clk_inv_sel",
			      &PIPE_SYS_CFG->EMMC_REG0,
			      PIPE_SYS_EMMC_TX_CLK_INV_SEL_MASK,
			      FIELD_BUILD(PIPE_SYS_EMMC_TX_CLK_INV_SEL, 1));
	if (rc != 0) {
		return rc;
	}

	printk("emmc: clk src core=0x%x tm=0x%x tx=0x%x rx=0x%x, tx_div=%u (sdclk base %u kHz), tx_inv=%u rx_inv=%u rx_dly_sel=%u\n",
	       (unsigned int)PIPE_SYS_CFG->EMMC_CORE_CLK_CLK_DEGLITCH_SW3_REG,
	       (unsigned int)PIPE_SYS_CFG->EMMC_TM_CLK_CLK_DEGLITCH_SW3_REG,
	       (unsigned int)PIPE_SYS_CFG->EMMC_CCLK_TX_CLK_CLK_DEGLITCH_SW2_REG,
	       (unsigned int)PIPE_SYS_CFG->EMMC_CCLK_RX_CLK_CLK_DEGLITCH_SW3_REG,
	       (unsigned int)(EMMC_TX_DIV + 1u),
	       (unsigned int)EMMC_TX_BASE_KHZ,
	       (unsigned int)EMMC_TX_INV_SEL,
	       (unsigned int)EMMC_RX_INV_SEL,
	       (unsigned int)EMMC_RX_DLY_SEL);

	return 0;
}

static void emmc_bus_gates(bool enable)
{
	uint32_t val = enable ? 0x1u : 0x0u;

	REG_FIELD_WR(CPU1_SYS_CFG->PIPE_SYS_CFG_REG1,
		     PIPE_SYS_EMMC_AXI_CLK_CLK_CG0_5, val);
	REG_FIELD_WR(CPU1_SYS_CFG->PIPE_SYS_CFG_REG3,
		     PIPE_SYS_EMMC_AHB_CLK_CLK_CG0_1, val);
	PIPE_SYS_CFG->EMMC_CORE_CLK_CLK_CG0_REG = val;
	PIPE_SYS_CFG->EMMC_TM_CLK_CLK_CG0_REG = val;
	PIPE_SYS_CFG->EMMC_CCLK_TX_CLK_CLK_CG0_REG = val;
	PIPE_SYS_CFG->EMMC_CCLK_RX_CLK_CLK_CG0_REG = val;
}

static int emmc_bus_gates_check(bool enable)
{
	uint32_t val = enable ? 0x1u : 0x0u;
	int rc;

	rc = emmc_check_field("pipe_sys_cfg_reg1 emmc axi gate",
			      &CPU1_SYS_CFG->PIPE_SYS_CFG_REG1,
			      PIPE_SYS_EMMC_AXI_CLK_CLK_CG0_5_MASK,
			      FIELD_BUILD(PIPE_SYS_EMMC_AXI_CLK_CLK_CG0_5, val));
	if (rc != 0) {
		return rc;
	}

	rc = emmc_check_field("pipe_sys_cfg_reg3 emmc ahb gate",
			      &CPU1_SYS_CFG->PIPE_SYS_CFG_REG3,
			      PIPE_SYS_EMMC_AHB_CLK_CLK_CG0_1_MASK,
			      FIELD_BUILD(PIPE_SYS_EMMC_AHB_CLK_CLK_CG0_1, val));
	if (rc != 0) {
		return rc;
	}

	rc = emmc_check_field("emmc_core_clk_cg0",
			      &PIPE_SYS_CFG->EMMC_CORE_CLK_CLK_CG0_REG,
			      PIPE_SYS_EMMC_CORE_CLK_CLK_CG0_REG_MASK, val);
	if (rc != 0) {
		return rc;
	}

	rc = emmc_check_field("emmc_tm_clk_cg0",
			      &PIPE_SYS_CFG->EMMC_TM_CLK_CLK_CG0_REG,
			      PIPE_SYS_EMMC_TM_CLK_CLK_CG0_REG_MASK, val);
	if (rc != 0) {
		return rc;
	}

	rc = emmc_check_field("emmc_cclk_tx_clk_cg0",
			      &PIPE_SYS_CFG->EMMC_CCLK_TX_CLK_CLK_CG0_REG,
			      PIPE_SYS_EMMC_CCLK_TX_CLK_CLK_CG0_REG_MASK, val);
	if (rc != 0) {
		return rc;
	}

	return emmc_check_field("emmc_cclk_rx_clk_cg0",
				&PIPE_SYS_CFG->EMMC_CCLK_RX_CLK_CLK_CG0_REG,
				PIPE_SYS_EMMC_CCLK_RX_CLK_CLK_CG0_REG_MASK, val);
}

static int emmc_reset_cycle(void)
{
	int rc;

	CPU1_SYS_CFG->PIPE_SYS_CRG_AXI_CLK_TOP_RST_N_REG0_CLR = EMMC_PIPE_AXI_RST_BIT;
	CPU1_SYS_CFG->PIPE_SYS_CRG_AHB_CLK_TOP_RST_N_REG0_CLR = EMMC_PIPE_AHB_RST_BIT;
	MODIFY_REG(PIPE_SYS_CFG->SOFT_RST_N_REG0_CLR, EMMC_CLK_RST_ALL, EMMC_CLK_RST_ALL);

	rc = emmc_check_field("pipe_sys_crg_axi_clk_top_rst_n_reg0 asserted",
			      &CPU1_SYS_CFG->PIPE_SYS_CRG_AXI_CLK_TOP_RST_N_REG0,
			      EMMC_PIPE_AXI_RST_BIT, 0u);
	if (rc != 0) {
		return rc;
	}

	rc = emmc_check_field("pipe_sys_crg_ahb_clk_top_rst_n_reg0 asserted",
			      &CPU1_SYS_CFG->PIPE_SYS_CRG_AHB_CLK_TOP_RST_N_REG0,
			      EMMC_PIPE_AHB_RST_BIT, 0u);
	if (rc != 0) {
		return rc;
	}

	rc = emmc_check_field("soft_rst_n_reg0 asserted",
			      &PIPE_SYS_CFG->SOFT_RST_N_REG0, EMMC_CLK_RST_ALL, 0u);
	if (rc != 0) {
		return rc;
	}

	k_busy_wait(EMMC_RST_SETTLE_US);

	CPU1_SYS_CFG->PIPE_SYS_CRG_AXI_CLK_TOP_RST_N_REG0 = EMMC_PIPE_AXI_RST_BIT;
	CPU1_SYS_CFG->PIPE_SYS_CRG_AHB_CLK_TOP_RST_N_REG0 = EMMC_PIPE_AHB_RST_BIT;
	MODIFY_REG(PIPE_SYS_CFG->SOFT_RST_N_REG0, EMMC_CLK_RST_ALL, EMMC_CLK_RST_ALL);

	rc = emmc_check_field("pipe_sys_crg_axi_clk_top_rst_n_reg0 released",
			      &CPU1_SYS_CFG->PIPE_SYS_CRG_AXI_CLK_TOP_RST_N_REG0,
			      EMMC_PIPE_AXI_RST_BIT, EMMC_PIPE_AXI_RST_BIT);
	if (rc != 0) {
		return rc;
	}

	rc = emmc_check_field("pipe_sys_crg_ahb_clk_top_rst_n_reg0 released",
			      &CPU1_SYS_CFG->PIPE_SYS_CRG_AHB_CLK_TOP_RST_N_REG0,
			      EMMC_PIPE_AHB_RST_BIT, EMMC_PIPE_AHB_RST_BIT);
	if (rc != 0) {
		return rc;
	}

	return emmc_check_field("soft_rst_n_reg0 released",
				&PIPE_SYS_CFG->SOFT_RST_N_REG0, EMMC_CLK_RST_ALL,
				EMMC_CLK_RST_ALL);
}

static int emmc_soft_signals(void)
{
	int rc;

	REG_FIELD_WR(CPU1_SYS_CFG->DDR_SYS_CFG_REG2,
		     DDR_SYS_AXI_SRAM_CLK_CLK_CG0_2, 0x1);

	REG_FIELD_WR(PIPE_SYS_CFG->EMMC_CTL0,
		     PIPE_SYS_EMMC_SOFT_HOST_REG_VOL_STABLE, 0x1);
	REG_FIELD_WR(PIPE_SYS_CFG->EMMC_CTL0,
		     PIPE_SYS_EMMC_SOFT_CARD_DETECT_N, EMMC_CARD_DETECT_N_VALUE);
	REG_FIELD_WR(PIPE_SYS_CFG->EMMC_CTL0,
		     PIPE_SYS_EMMC_SOFT_CARD_WRITE_PROT, 0x1);
	REG_FIELD_WR(PIPE_SYS_CFG->EMMC_CTL0,
		     PIPE_SYS_EMMC_SOFT_INT_BCLK_STABLE, 0x1);
	REG_FIELD_WR(PIPE_SYS_CFG->EMMC_CTL0,
		     PIPE_SYS_EMMC_SOFT_INT_ACLK_STABLE, 0x1);
	REG_FIELD_WR(PIPE_SYS_CFG->EMMC_CTL0,
		     PIPE_SYS_EMMC_SOFT_INT_TMCLK_STABLE, 0x1);
	REG_FIELD_WR(PIPE_SYS_CFG->EMMC_CTL0,
		     PIPE_SYS_EMMC_SOFT_CARD_CLK_STABLE, 0x1);

	rc = emmc_check_field("emmc_ctl0 soft signals",
			      &PIPE_SYS_CFG->EMMC_CTL0,
			      PIPE_SYS_EMMC_SOFT_HOST_REG_VOL_STABLE_MASK |
			      PIPE_SYS_EMMC_SOFT_CARD_WRITE_PROT_MASK |
			      PIPE_SYS_EMMC_SOFT_INT_BCLK_STABLE_MASK |
			      PIPE_SYS_EMMC_SOFT_INT_ACLK_STABLE_MASK |
			      PIPE_SYS_EMMC_SOFT_INT_TMCLK_STABLE_MASK |
			      PIPE_SYS_EMMC_SOFT_CARD_CLK_STABLE_MASK,
			      PIPE_SYS_EMMC_SOFT_HOST_REG_VOL_STABLE_MASK |
			      FIELD_BUILD(PIPE_SYS_EMMC_SOFT_CARD_WRITE_PROT, 0x1) |
			      PIPE_SYS_EMMC_SOFT_INT_BCLK_STABLE_MASK |
			      PIPE_SYS_EMMC_SOFT_INT_ACLK_STABLE_MASK |
			      PIPE_SYS_EMMC_SOFT_INT_TMCLK_STABLE_MASK |
			      PIPE_SYS_EMMC_SOFT_CARD_CLK_STABLE_MASK);
	if (rc != 0) {
		return rc;
	}

	EMMC_MMIO32(EMMC_CTRL_R) = EMMC_CTRL_R_CARD_IS_EMMC |
				   EMMC_CTRL_R_RST_N |
				   EMMC_CTRL_R_RST_N_OE;

	return emmc_check_field("emmc_ctrl_r card_is_emmc/rst_n/rst_n_oe",
				EMMC_REG32(EMMC_CTRL_R),
				EMMC_CTRL_R_CARD_IS_EMMC |
				EMMC_CTRL_R_RST_N |
				EMMC_CTRL_R_RST_N_OE,
				EMMC_CTRL_R_CARD_IS_EMMC |
				EMMC_CTRL_R_RST_N |
				EMMC_CTRL_R_RST_N_OE);
}

static uint32_t emmc_pin_bit(uint16_t pin)
{
	gpio_port_pin_t x;
	uint16_t v = pin;

	((uint16_t *)&x)[0] = v;

	return 1u << x.num << ((x.port % 4) * 8);
}

static uint32_t emmc_pin_bank(uint16_t pin)
{
	gpio_port_pin_t x;
	uint16_t v = pin;

	((uint16_t *)&x)[0] = v;

	return x.port / 4;
}

static const uint16_t emmc_pad_pins[] = {
	PEE00, PEE01, PEE02, PEE03, PEE04, PEE05,
	PFF00, PFF01, PFF02, PFF03,
};

#define EMMC_PAD_PIN_COUNT (sizeof(emmc_pad_pins) / sizeof(emmc_pad_pins[0]))

static uint32_t emmc_pad_mask(void)
{
	uint32_t i;
	uint32_t mask = 0u;

	for (i = 0u; i < EMMC_PAD_PIN_COUNT; i++) {
		mask |= emmc_pin_bit(emmc_pad_pins[i]);
	}

	return mask;
}

static void emmc_drive_capacity_all(void)
{
	uint32_t bank = emmc_pin_bank(PEE00);
	uint32_t mask = emmc_pad_mask();

	SYSC_AWO_CFG->IO_DS0[bank] |= mask;
	SYSC_AWO_CFG->IO_DS1[bank] |= mask;
	SYSC_AWO_CFG->IO_DS2[bank] |= mask;
	SYSC_AWO_CFG->IO_DS3[bank] &= ~mask;
	SYSC_AWO_CFG->IO_SLEW_RATE_CTRL[bank] |= mask;
	SYSC_AWO_CFG->IO_SCHMITT_TRIG[bank] &= ~mask;

	printk("emmc: pads 0x%08x (bank %u) DS[2:0]=111 SL=1 ST=0\n",
	       (unsigned int)mask, (unsigned int)bank);
}

static int emmc_drive_capacity_check(void)
{
	uint32_t bank = emmc_pin_bank(PEE00);
	uint32_t mask = emmc_pad_mask();
	uint32_t ds0 = SYSC_AWO_CFG->IO_DS0[bank] & mask;
	uint32_t ds1 = SYSC_AWO_CFG->IO_DS1[bank] & mask;
	uint32_t ds2 = SYSC_AWO_CFG->IO_DS2[bank] & mask;
	uint32_t ds3 = SYSC_AWO_CFG->IO_DS3[bank] & mask;
	uint32_t sl = SYSC_AWO_CFG->IO_SLEW_RATE_CTRL[bank] & mask;
	uint32_t st = SYSC_AWO_CFG->IO_SCHMITT_TRIG[bank] & mask;
	int bad = 0;

	if (ds0 != mask || ds1 != mask || ds2 != mask || ds3 != 0u) {
		printk("emmc: FAIL DS0=0x%08x DS1=0x%08x DS2=0x%08x DS3=0x%08x mask=0x%08x\n",
		       (unsigned int)ds0, (unsigned int)ds1, (unsigned int)ds2,
		       (unsigned int)ds3, (unsigned int)mask);
		bad++;
	}
	if (sl != mask || st != 0u) {
		printk("emmc: FAIL SL=0x%08x ST=0x%08x mask=0x%08x\n",
		       (unsigned int)sl, (unsigned int)st, (unsigned int)mask);
		bad++;
	}

	printk("emmc: pads check DS0=0x%08x DS1=0x%08x DS2=0x%08x DS3=0x%08x SL=0x%08x ST=0x%08x bad=%d\n",
	       (unsigned int)ds0, (unsigned int)ds1, (unsigned int)ds2,
	       (unsigned int)ds3, (unsigned int)sl, (unsigned int)st, bad);

	return bad == 0 ? 0 : -EIO;
}

static int emmc_pinmux_check(void)
{
	static const uint16_t func1_pins[] = {
		PEE00, PEE01, PEE02, PEE03, PEE04, PEE05, PEE06, PEE07,
		PFF02, PFF03
	};
	static const uint16_t func2_pins[] = { PFF00, PFF01, PQ07 };
	uint32_t i;
	uint32_t bad = 0u;

	for (i = 0u; i < sizeof(func1_pins) / sizeof(func1_pins[0]); i++) {
		uint32_t bank = emmc_pin_bank(func1_pins[i]);
		uint32_t bit = emmc_pin_bit(func1_pins[i]);

		if ((SYSC_AWO_CFG->IO_FUNC1_EN[bank] & bit) == 0u) {
			printk("emmc: FAIL pin 0x%03x func1 not enabled\n",
			       (unsigned int)func1_pins[i]);
			bad++;
		}
		if ((SYSC_AWO_CFG->IO_FUNC2_EN[bank] & bit) != 0u) {
			printk("emmc: FAIL pin 0x%03x func2 wrongly enabled\n",
			       (unsigned int)func1_pins[i]);
			bad++;
		}
	}

	for (i = 0u; i < sizeof(func2_pins) / sizeof(func2_pins[0]); i++) {
		uint32_t bank = emmc_pin_bank(func2_pins[i]);
		uint32_t bit = emmc_pin_bit(func2_pins[i]);

		if ((SYSC_AWO_CFG->IO_FUNC2_EN[bank] & bit) == 0u) {
			printk("emmc: FAIL pin 0x%03x func2 not enabled\n",
			       (unsigned int)func2_pins[i]);
			bad++;
		}
	}

	printk("emmc: pinmux ee func1=0x%08x func2=0x%08x ds3=0x%08x ds2=0x%08x ds1=0x%08x ds0=0x%08x pu=0x%08x pd=0x%08x\n",
	       (uint32_t)SYSC_AWO_CFG->IO_FUNC1_EN[emmc_pin_bank(PEE00)],
	       (uint32_t)SYSC_AWO_CFG->IO_FUNC2_EN[emmc_pin_bank(PEE00)],
	       (uint32_t)SYSC_AWO_CFG->IO_DS3[emmc_pin_bank(PEE00)],
	       (uint32_t)SYSC_AWO_CFG->IO_DS2[emmc_pin_bank(PEE00)],
	       (uint32_t)SYSC_AWO_CFG->IO_DS1[emmc_pin_bank(PEE00)],
	       (uint32_t)SYSC_AWO_CFG->IO_DS0[emmc_pin_bank(PEE00)],
	       (uint32_t)SYSC_AWO_CFG->GPM_DD_PU[emmc_pin_bank(PEE00) - 3u],
	       (uint32_t)SYSC_AWO_CFG->IO_PULL_DOWN[emmc_pin_bank(PEE00)]);
	printk("emmc: pinmux ff func1=0x%08x func2=0x%08x ds3=0x%08x ds2=0x%08x ds1=0x%08x ds0=0x%08x\n",
	       (uint32_t)SYSC_AWO_CFG->IO_FUNC1_EN[emmc_pin_bank(PFF00)],
	       (uint32_t)SYSC_AWO_CFG->IO_FUNC2_EN[emmc_pin_bank(PFF00)],
	       (uint32_t)SYSC_AWO_CFG->IO_DS3[emmc_pin_bank(PFF00)],
	       (uint32_t)SYSC_AWO_CFG->IO_DS2[emmc_pin_bank(PFF00)],
	       (uint32_t)SYSC_AWO_CFG->IO_DS1[emmc_pin_bank(PFF00)],
	       (uint32_t)SYSC_AWO_CFG->IO_DS0[emmc_pin_bank(PFF00)]);
	printk("emmc: pinmux pq1 func1=0x%08x func2=0x%08x ds3=0x%08x ds2=0x%08x ds1=0x%08x ds0=0x%08x\n",
	       (uint32_t)SYSC_AWO_CFG->IO_FUNC1_EN[emmc_pin_bank(PQ07)],
	       (uint32_t)SYSC_AWO_CFG->IO_FUNC2_EN[emmc_pin_bank(PQ07)],
	       (uint32_t)SYSC_AWO_CFG->IO_DS3[emmc_pin_bank(PQ07)],
	       (uint32_t)SYSC_AWO_CFG->IO_DS2[emmc_pin_bank(PQ07)],
	       (uint32_t)SYSC_AWO_CFG->IO_DS1[emmc_pin_bank(PQ07)],
	       (uint32_t)SYSC_AWO_CFG->IO_DS0[emmc_pin_bank(PQ07)]);

	return bad == 0u ? 0 : -EIO;
}

static void emmc_dev_rst_assert(void)
{
	per_func2_disable(PQ07);
	io_cfg_output(PQ07);
	io_clr_pin(PQ07);
	printk("emmc: emmc_rst_n (PQ07) driven low via GPIO, hold %u us\n",
	       (unsigned int)EMMC_DEV_RST_LOW_US);
	k_busy_wait(EMMC_DEV_RST_LOW_US);
}

static void emmc_dev_rst_release(void)
{
	io_set_pin(PQ07);
	k_busy_wait(EMMC_DEV_RST_HIGH_US);
	per_func2_enable(PQ07);
	EMMC_MMIO32(EMMC_CTRL_R) |= EMMC_CTRL_R_RST_N | EMMC_CTRL_R_RST_N_OE;
	k_busy_wait(EMMC_DEV_RST_HIGH_US);
	printk("emmc: emmc_rst_n released (func2 + ctrl rst_n_oe), ctrl_r=0x%08x\n",
	       EMMC_MMIO32(EMMC_CTRL_R));
}

static void emmc_report(void)
{
	uint32_t cap1 = EMMC_MMIO32(EMMC_CAPABILITIES1);
	uint32_t cap2 = EMMC_MMIO32(EMMC_CAPABILITIES2);
	uint32_t pstate = EMMC_MMIO32(EMMC_PSTATE);
	uint32_t clk_ctrl = EMMC_MMIO32(EMMC_CLK_CTRL);
	uint16_t ver = EMMC_MMIO16(EMMC_HOST_VERSION);
	uint32_t rd1 = PIPE_SYS_CFG->EMMC_RD1;

	printk("emmc: ver=0x%04x cap1=0x%08x cap2=0x%08x\n", ver, cap1, cap2);
	printk("emmc: pstate=0x%08x clk_ctrl=0x%04x intclk_stable=%u\n",
	       pstate, clk_ctrl, (unsigned int)((clk_ctrl >> 1) & 1u));
	printk("emmc: pstate cmd_inhibit=%u dat_inhibit=%u card_inserted=%u cmd_lvl=%u dat3_0=%u dat7_4=%u\n",
	       (unsigned int)(pstate & 1u),
	       (unsigned int)((pstate >> 1) & 1u),
	       (unsigned int)((pstate >> 7) & 1u),
	       (unsigned int)((pstate >> 24) & 1u),
	       (unsigned int)((pstate >> 16) & 0xfu),
	       (unsigned int)((pstate >> 20) & 0xfu));
	printk("emmc: emmc_rd1=0x%08x card_clk_en=%u intclk_en=%u ctl0=0x%08x\n",
	       rd1,
	       (unsigned int)((rd1 >> PIPE_SYS_EMMC_SOFT_RD_CARD_CLK_EN_POS) & 1u),
	       (unsigned int)((rd1 >> PIPE_SYS_EMMC_SOFT_RD_INTCLK_EN_POS) & 1u),
	       (uint32_t)PIPE_SYS_CFG->EMMC_CTL0);
	printk("emmc: emmc_ctrl_r=0x%08x card_is_emmc=%u rst_n=%u rst_n_oe=%u\n",
	       EMMC_MMIO32(EMMC_CTRL_R),
	       (unsigned int)(EMMC_MMIO32(EMMC_CTRL_R) & 1u),
	       (unsigned int)((EMMC_MMIO32(EMMC_CTRL_R) >> 2) & 1u),
	       (unsigned int)((EMMC_MMIO32(EMMC_CTRL_R) >> 3) & 1u));
	printk("emmc: mshc_ctrl=0x%08x ctrl_r_valid=0x%08x\n",
	       EMMC_MMIO32(EMMC_MSHC_CTRL), EMMC_MMIO32(EMMC_CTRL_R));
	printk("emmc: emmc_reg0=0x%08x (tx_clk_inv_sel=%u) reg1=0x%08x (rx_clk_inv_sel=%u rx_dly_sel=%u)\n",
	       (uint32_t)PIPE_SYS_CFG->EMMC_REG0,
	       (unsigned int)(((uint32_t)PIPE_SYS_CFG->EMMC_REG0 >>
			       PIPE_SYS_EMMC_TX_CLK_INV_SEL_POS) & 1u),
	       (uint32_t)PIPE_SYS_CFG->EMMC_REG1,
	       (unsigned int)(((uint32_t)PIPE_SYS_CFG->EMMC_REG1 >>
			       PIPE_SYS_EMMC_RX_CLK_INV_SEL_POS) & 1u),
	       (unsigned int)(((uint32_t)PIPE_SYS_CFG->EMMC_REG1 >>
			       PIPE_SYS_EMMC_RX_CLK_DLY_SEL_POS) & 1u));
	printk("emmc: gp_md_lp_ctrl0=0x%08x gpioemc_ms=%u (0=1.8V 1=3.0V io rail)\n",
	       (uint32_t)SYSC_AWO_CFG->GP_MD_LP_CTRL0,
	       (unsigned int)((uint32_t)SYSC_AWO_CFG->GP_MD_LP_CTRL0 & 1u));
}

int emmc_preinit(void)
{
	int rc;

	printk("emmc: preinit e906 start (SDK HAL_LSEMMC_MSP_Init aligned)\n");

	rc = emmc_pll_check();
	if (rc != 0) {
		return rc;
	}

	pinmux_emmc_init();
	emmc_drive_capacity_all();

	rc = emmc_pinmux_check();
	if (rc != 0) {
		return rc;
	}

	rc = emmc_drive_capacity_check();
	if (rc != 0) {
		return rc;
	}

	emmc_dev_rst_assert();

	rc = emmc_clock_sources();
	if (rc != 0) {
		return rc;
	}

	emmc_bus_gates(true);
	rc = emmc_bus_gates_check(true);
	if (rc != 0) {
		return rc;
	}

	k_busy_wait(EMMC_GATE_SETTLE_US);

	emmc_bus_gates(false);
	rc = emmc_bus_gates_check(false);
	if (rc != 0) {
		return rc;
	}

	rc = emmc_reset_cycle();
	if (rc != 0) {
		return rc;
	}

	k_busy_wait(EMMC_GATE_SETTLE_US);

	emmc_bus_gates(true);
	rc = emmc_bus_gates_check(true);
	if (rc != 0) {
		return rc;
	}

	k_busy_wait(EMMC_CLK_STABLE_US);

	rc = emmc_soft_signals();
	if (rc != 0) {
		return rc;
	}

	emmc_dev_rst_release();

	emmc_report();

	printk("emmc: preinit done, SDHCI card clock and card init left to Linux\n");

	return 0;
}
