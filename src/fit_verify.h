#ifndef FIT_VERIFY_H
#define FIT_VERIFY_H

#include <stdint.h>
#include <stdbool.h>

/* 流式哈希：algo = "sm3" / "sha384"（OTBN 实现） */
void fit_hash_init(const char *algo);
void fit_hash_update(const void *data, uint32_t len);
void fit_hash_final(uint8_t *digest);   /* 输出 32 或 48 字节，由 algo 决定 */

/*
 * 校验 FIT configuration 签名。
 * 算法同 U-Boot boot/image-fit-sig.c：fdt_find_regions 取出被签名的区域，
 * 再对区域做哈希并验签（secure boot 镜像的 boot_ecc_verify）。
 * 签名节点 algo 支持：
 *   - "sm3,sm2"         （SM2：e = SM3(ZA || M)，sig 64B / key 64B）
 *   - "sha384,ecdsa384" （SHA-384 + ECDSA P-384，sig 96B / key 96B）
 *
 * 公钥由签名节点的 pubkey_slot 属性（也接受 pubkey-slot）指定：
 * 从常驻 secure boot 镜像的 otp_cfg.key_header[slot] 取 type/length/offset，
 * 再按 offset（单位 16 字节）从 OTP 读公钥（大端 x||y）。
 * 槽位未定义、类型与 algo 不匹配、长度不够都直接失败（fail-closed）。
 * 返回 0 成功，负数失败。
 */
int fit_verify_config(const void *fit);

/* 返回 image 第一个 hash-N 节点的 algo（"sm3"/"sha384"），没有返回 NULL */
const char *fit_get_image_hash_algo(const void *fit, int image_node);

/*
 * 把计算出的 digest 与该 image 的 hash-N.value 比对。
 * digest 缓冲区至少 48 字节；实际比较长度由 hash-N.algo 决定。
 */
bool fit_check_image_hash(const void *fit, int image_node,
                          const uint8_t *digest);

#endif /* FIT_VERIFY_H */
