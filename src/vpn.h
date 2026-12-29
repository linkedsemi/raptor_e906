#ifndef VPN_H_
#define VPN_H_

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 初始化 VPN0，寄存器序列与 EDK2 GOP 驱动的
 * linkedsemi_vpn_hw_init() (LinkedSemiRegs.c) 保持一致。
 */
void vpn0_hw_init(void);

#ifdef __cplusplus
}
#endif

#endif /* VPN_H_ */
