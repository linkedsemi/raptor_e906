/*
 * FIT configuration 签名校验。
 *
 * 算法来自 U-Boot（boot/image-fit-sig.c + boot/fdt_region.c）：
 *   - configuration 签名覆盖根节点、configuration 节点，以及它引用的
 *     各 image 节点和这些节点的 hash 子节点；
 *   - 用 fdt_find_regions() 取出这些区域的字节流，再补上 hashed-strings
 *     指向的字符串表区域，对整段做哈希；
 *   - 用签名节点里的 value 验证哈希。
 *
 * 支持两种算法对：
 *   - "sm3,sm2"          ：SM3 + SM2（国密），digest 32B / sig 64B / key 64B
 *   - "sha384,ecdsa384"  ：SHA-384 + ECDSA P-384，digest 48B / sig 96B / key 96B
 * 签名都是大端 r||s，公钥都是大端 x||y。
 *
 * 哈希走常驻 secure boot 镜像里的 OTBN SM3/SHA-384；
 * 验签走 secure boot 镜像的 boot_ecc_verify（P-384 标准 ECDSA；
 * SM2 按 boot_sm3_ecdsa 的要求先算 ZA，e = SM3(ZA || M)）。
 */
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <libfdt.h>

#include "fdt_region.h"
#include "fit_verify.h"

#define FIT_IMAGES_PATH		"/images"
#define FIT_CONFS_PATH		"/configurations"

#define FIT_DATA_PROP		"data"
#define FIT_DATA_SIZE_PROP	"data-size"
#define FIT_DATA_POS_PROP	"data-position"
#define FIT_DATA_OFF_PROP	"data-offset"
#define FIT_HASH_NODENAME	"hash"
#define FIT_SIG_NODENAME	"signature"
#define FIT_ALGO_PROP		"algo"
#define FIT_VALUE_PROP		"value"
#define FIT_DEFAULT_PROP	"default"
#define FIT_DESC_PROP		"description"
#define FIT_COMPAT_PROP		"compatible"
#define FIT_HASHED_STRINGS	"hashed-strings"
#define FIT_PUBKEY_SLOT_PROP	"pubkey-slot"
#define FIT_PUBKEY_SLOT_PROP_ALT "pubkey_slot"

#define FIT_SIG_ALGO_SM2	"sm3,sm2"
#define FIT_SIG_ALGO_ECDSA384	"sha384,ecdsa384"
#define FIT_HASH_ALGO_SM3	"sm3"
#define FIT_HASH_ALGO_SHA384	"sha384"

#define FIT_DIGEST_LEN_256	32
#define FIT_DIGEST_LEN_384	48
#define FIT_SIG_LEN_256		64
#define FIT_SIG_LEN_384		96
#define FIT_KEY_LEN_256		64
#define FIT_KEY_LEN_384		96
#define FIT_DIGEST_MAX_LEN	FIT_DIGEST_LEN_384

/*
 * 被签名节点列表：实测当前 ITB 共 10 个节点（根 + conf + 4×(image + hash)），
 * 路径字符串合计约 162 字节，所以 16 个节点 / 512 字节够用。
 */
#define FIT_MAX_HASHED_NODES	16
#define FIT_MAX_PATH_BUF	512
/*
 * fdt_find_regions() 的输出数组。实测当前 ITB 只产生 7 个区域，加上字符串表
 * 区域共 8 个，取 16 留约 2 倍余量。数组不够时 fdt_find_regions 会返回错误，
 * 校验直接失败（fail-closed），不会越界。
 */
#define FIT_MAX_REGIONS		16
#define FIT_MAX_PATH_LEN	128

#define FIT_ARRAY_SIZE(a)	(sizeof(a) / sizeof((a)[0]))

static char *const fit_exc_props[] = {
	FIT_DATA_PROP, FIT_DATA_SIZE_PROP, FIT_DATA_POS_PROP, FIT_DATA_OFF_PROP,
};

struct fit_node_list {
	char *items[FIT_MAX_HASHED_NODES];
	int count;
	char buf[FIT_MAX_PATH_BUF];
	int used;
};

static struct fit_node_list fit_nodes;
static struct fdt_region fit_regions[FIT_MAX_REGIONS];
static char fit_path_buf[FIT_MAX_PATH_LEN];

/* 属性值是否等于 algo（长度等于 strlen，或带一个结尾 NUL） */
static bool fit_algo_match(const void *prop, int len, const char *algo)
{
	int algo_len = strlen(algo);

	if (prop == NULL || len < algo_len) {
		return false;
	}
	if (memcmp(prop, algo, algo_len) != 0) {
		return false;
	}

	return len == algo_len ||
	       (len == algo_len + 1 && ((const char *)prop)[algo_len] == '\0');
}

/* ---------------------- SM3 / SHA-384（OTBN） ------------------------ */
/*
 * 常驻 secure boot 镜像（0x0040xxxx 区）里的 OTBN 哈希实现。
 * 绝对地址见 secureboot_syms.ld（取自 raptor_secureboot.map）。
 */
int HAL_OTBN_SM3_Init(void);
int HAL_OTBN_SM3_Update(uint8_t *msg, uint32_t length);
int HAL_OTBN_SM3_Final(uint8_t *result);
int HAL_OTBN_SHA384_Init(void);
int HAL_OTBN_SHA384_Update(uint8_t *msg, uint32_t length);
int HAL_OTBN_SHA384_Final(uint8_t *result);

/* secure boot 镜像里的验签入口；curve: 4 = P-384, 6 = SM2 */
#define BOOT_ECC_CURVE_P384	4
#define BOOT_ECC_CURVE_SM2	6
bool boot_ecc_verify(int curve, uint8_t *pubkey_x, uint8_t *pubkey_y,
		     uint8_t *msg, uint8_t *sign);

/* secure boot 镜像里的 SM2 ZA 预置数据（地址见 secureboot_syms.ld） */
extern const uint32_t sm2_with_sm3_predata[36];

/* --------------------------- OTP 公钥 ---------------------------- */
/*
 * 公钥放在 OTP，由签名节点的 pubkey_slot 指定槽位：
 *   - otp_cfg 是 secure boot 的 struct boot_otp（boot.c），RAM 副本地址见
 *     secureboot_syms.ld；key_header[] 在结构体内偏移 0xc8，共 16 项；
 *   - 每项 16 位：type[3:0] / length[7:4] / offset[15:8]，
 *     length 和 offset 的单位都是 16 字节（与 secureboot 的 ali_boot.c 一致）；
 *   - 密钥数据位于 OTP 偏移 sizeof(struct boot_otp) = 0xe8 之后
 *     （OTP_OFFSET_KEY_START），用 secure boot 的 boot_otpv2_read 按字读取；
 *   - 系统侧 OTP 共 2048 字节，越界的槽位直接判失败。
 */
#define OTP_KEY_HEADER_OFFSET	0xc8	/* struct boot_otp.key_header[] */
#define OTP_KEY_HEADER_COUNT	16
#define OTP_KEY_START		0xe8	/* sizeof(struct boot_otp) */
#define OTP_KEY_UNIT		0x10
#define OTP_KEY_AREA_END	2048

#define OTP_KEY_TYPE_ECDSA_PUB	5	/* OTP_KEYHeader_Type_ECC_ECSDA_PubKey */
#define OTP_KEY_TYPE_SM2_PUB	7	/* OTP_KEYHeader_Type_ECC_SM2_PubKey */

extern const uint8_t otp_cfg[];
void boot_otpv2_read(uint32_t offset, uint32_t *data, uint32_t length);

enum fit_hash_algo {
	FIT_HASH_NONE,
	FIT_HASH_SM3,
	FIT_HASH_SHA384,
};

static enum fit_hash_algo fit_hash_active;
static bool fit_hash_failed;

/* algo 是 "sm3"/"sha384" 或完整的 "sm3,sm2"/"sha384,ecdsa384" */
static bool fit_hash_algo_is(const char *algo, const char *name)
{
	size_t len = strlen(name);

	return strncmp(algo, name, len) == 0 &&
	       (algo[len] == '\0' || algo[len] == ',');
}

void fit_hash_init(const char *algo)
{
	fit_hash_failed = false;

	if (algo == NULL) {
		fit_hash_active = FIT_HASH_NONE;
		return;
	}

	if (fit_hash_algo_is(algo, FIT_HASH_ALGO_SM3)) {
		fit_hash_active = FIT_HASH_SM3;
		fit_hash_failed = HAL_OTBN_SM3_Init() != 0;
	} else if (fit_hash_algo_is(algo, FIT_HASH_ALGO_SHA384)) {
		fit_hash_active = FIT_HASH_SHA384;
		fit_hash_failed = HAL_OTBN_SHA384_Init() != 0;
	} else {
		fit_hash_active = FIT_HASH_NONE;
		fit_hash_failed = true;
	}
}

void fit_hash_update(const void *data, uint32_t len)
{
	if (fit_hash_failed || len == 0U) {
		return;
	}

	switch (fit_hash_active) {
	case FIT_HASH_SM3:
		fit_hash_failed = HAL_OTBN_SM3_Update((uint8_t *)data, len) != 0;
		break;
	case FIT_HASH_SHA384:
		fit_hash_failed =
			HAL_OTBN_SHA384_Update((uint8_t *)data, len) != 0;
		break;
	default:
		fit_hash_failed = true;
		break;
	}
}

void fit_hash_final(uint8_t *digest)
{
	if (!fit_hash_failed) {
		switch (fit_hash_active) {
		case FIT_HASH_SM3:
			fit_hash_failed = HAL_OTBN_SM3_Final(digest) != 0;
			break;
		case FIT_HASH_SHA384:
			fit_hash_failed = HAL_OTBN_SHA384_Final(digest) != 0;
			break;
		default:
			fit_hash_failed = true;
			break;
		}
	}

	/* 失败时输出全 0，后续比对必然失败（fail-closed） */
	if (fit_hash_failed) {
		memset(digest, 0, FIT_DIGEST_MAX_LEN);
	}
}

/* ---------------------------- SM2 / ECDSA ---------------------------- */
/*
 * SM2 的签名对象是 e = SM3(ZA || M)，不是普通的 SM3(M)：
 *   ZA = SM3(ENTL || ID || a || b || Gx || Gy || Px || Py)
 * 参考 secureboot-rom rv32/raptor/bsp.c 的 boot_sm3_ecdsa。
 * 默认 ID 为 "1234567812345678"（16 字节，ENTL = 0x0080）。
 * predata 直接用 secure boot 镜像里的 sm2_with_sm3_predata
 * （地址见 secureboot_syms.ld），内容为 ID + a + b + Gx + Gy。
 */

/* 算 ZA 并以 ZA 作为后续消息 M 的前缀初始化 SM3 */
static bool fit_sm2_hash_init(const uint8_t *pubkey)
{
	uint16_t entl = 0x8000;   /* 小端存成 00 80，即大端 0x0080 */
	uint8_t za[32];

	if (HAL_OTBN_SM3_Init() != 0 ||
	    HAL_OTBN_SM3_Update((uint8_t *)&entl, sizeof(entl)) != 0 ||
	    HAL_OTBN_SM3_Update((uint8_t *)sm2_with_sm3_predata,
				sizeof(sm2_with_sm3_predata)) != 0 ||
	    HAL_OTBN_SM3_Update((uint8_t *)pubkey, 32) != 0 ||
	    HAL_OTBN_SM3_Update((uint8_t *)pubkey + 32, 32) != 0 ||
	    HAL_OTBN_SM3_Final(za) != 0) {
		return false;
	}

	/* e = SM3(ZA || M) */
	return HAL_OTBN_SM3_Init() == 0 &&
	       HAL_OTBN_SM3_Update(za, sizeof(za)) == 0;
}

/* pubkey x||y（64B 或 96B），digest 32B/48B，sig r||s（64B 或 96B） */
static int fit_sig_verify(const char *algo, const uint8_t *pubkey,
			  uint32_t key_len, const uint8_t *digest,
			  uint32_t digest_len, const uint8_t *sig,
			  uint32_t sig_len)
{
	int curve;
	bool ok;

	(void)digest_len;
	(void)sig_len;

	if (strcmp(algo, FIT_SIG_ALGO_SM2) == 0) {
		curve = BOOT_ECC_CURVE_SM2;
	} else if (strcmp(algo, FIT_SIG_ALGO_ECDSA384) == 0) {
		curve = BOOT_ECC_CURVE_P384;
	} else {
		return 0;
	}

	ok = boot_ecc_verify(curve, (uint8_t *)pubkey,
			     (uint8_t *)pubkey + key_len / 2,
			     (uint8_t *)digest, (uint8_t *)sig);

	return ok ? 1 : 0;
}

/* 根据签名节点 algo 得到 digest/signature/公钥长度 */
static int fit_sig_params(const void *algo, int len, uint32_t *digest_len,
			  uint32_t *sig_len, uint32_t *key_len)
{
	if (fit_algo_match(algo, len, FIT_SIG_ALGO_SM2)) {
		*digest_len = FIT_DIGEST_LEN_256;
		*sig_len = FIT_SIG_LEN_256;
		*key_len = FIT_KEY_LEN_256;
		return 0;
	}
	if (fit_algo_match(algo, len, FIT_SIG_ALGO_ECDSA384)) {
		*digest_len = FIT_DIGEST_LEN_384;
		*sig_len = FIT_SIG_LEN_384;
		*key_len = FIT_KEY_LEN_384;
		return 0;
	}

	return -FDT_ERR_BADVALUE;
}

/* 根据 hash 节点 algo 得到 digest 长度 */
static int fit_hash_len(const void *algo, int len)
{
	if (fit_algo_match(algo, len, FIT_HASH_ALGO_SM3)) {
		return FIT_DIGEST_LEN_256;
	}
	if (fit_algo_match(algo, len, FIT_HASH_ALGO_SHA384)) {
		return FIT_DIGEST_LEN_384;
	}

	return -FDT_ERR_NOTFOUND;
}

/* --------------------------- 节点列表构建 --------------------------- */

static int fit_node_list_add(struct fit_node_list *list, const void *fit,
			     int node)
{
	char path[FIT_MAX_PATH_LEN];
	int ret;
	int len;

	ret = fdt_get_path(fit, node, path, sizeof(path));
	if (ret < 0) {
		return ret;
	}

	len = strlen(path) + 1;
	if (list->count >= FIT_MAX_HASHED_NODES ||
	    list->used + len > (int)sizeof(list->buf)) {
		return -FDT_ERR_NOSPACE;
	}

	memcpy(&list->buf[list->used], path, len);
	list->items[list->count++] = &list->buf[list->used];
	list->used += len;

	return 0;
}

static int fit_image_get_node(const void *fit, const char *image_name)
{
	int images;

	images = fdt_path_offset(fit, FIT_IMAGES_PATH);
	if (images < 0) {
		return images;
	}

	return fdt_subnode_offset(fit, images, image_name);
}

/* 加入 image 节点及其所有 hash 子节点 */
static int fit_config_add_image_hashes(const void *fit, int image_node,
				       struct fit_node_list *list)
{
	int sub;
	int ret;
	int hash_count = 0;

	ret = fit_node_list_add(list, fit, image_node);
	if (ret < 0) {
		return ret;
	}

	fdt_for_each_subnode(sub, fit, image_node) {
		const char *name = fdt_get_name(fit, sub, NULL);

		if (name == NULL) {
			continue;
		}
		if (strncmp(name, FIT_HASH_NODENAME,
			    strlen(FIT_HASH_NODENAME)) != 0) {
			continue;
		}
		ret = fit_node_list_add(list, fit, sub);
		if (ret < 0) {
			return ret;
		}
		hash_count++;
	}

	return hash_count > 0 ? 0 : -FDT_ERR_NOTFOUND;
}

/*
 * 构建被签名的节点列表：根节点、configuration 节点，以及 configuration
 * 引用的各 image 节点和它们的 hash 子节点。跳过 description/compatible/
 * default 这类非 image 引用属性。
 */
static int fit_config_get_signed_nodes(const void *fit, int conf_node,
				       struct fit_node_list *list)
{
	int prop;
	int ret;
	int image_count = 0;

	memset(list, 0, sizeof(*list));

	ret = fit_node_list_add(list, fit, 0);
	if (ret < 0) {
		return ret;
	}
	ret = fit_node_list_add(list, fit, conf_node);
	if (ret < 0) {
		return ret;
	}

	fdt_for_each_property_offset(prop, fit, conf_node) {
		const char *prop_name;
		int count;
		int i;

		if (fdt_getprop_by_offset(fit, prop, &prop_name, NULL) == NULL ||
		    prop_name == NULL) {
			continue;
		}
		if (strcmp(prop_name, FIT_DESC_PROP) == 0 ||
		    strcmp(prop_name, FIT_COMPAT_PROP) == 0 ||
		    strcmp(prop_name, FIT_DEFAULT_PROP) == 0) {
			continue;
		}

		count = fdt_stringlist_count(fit, conf_node, prop_name);
		for (i = 0; i < count; i++) {
			const char *image_name =
				fdt_stringlist_get(fit, conf_node, prop_name, i,
						   NULL);
			int image_node;

			if (image_name == NULL) {
				continue;
			}
			image_node = fit_image_get_node(fit, image_name);
			if (image_node < 0) {
				continue;
			}
			ret = fit_config_add_image_hashes(fit, image_node, list);
			if (ret < 0) {
				return ret;
			}
			image_count++;
		}
	}

	return image_count > 0 ? list->count : -FDT_ERR_NOTFOUND;
}

/* --------------------------- 签名校验主体 --------------------------- */

static int fit_get_default_conf(const void *fit)
{
	int confs;
	const char *default_name;
	int conf;

	confs = fdt_path_offset(fit, FIT_CONFS_PATH);
	if (confs < 0) {
		return confs;
	}

	default_name = fdt_getprop(fit, confs, FIT_DEFAULT_PROP, NULL);
	if (default_name != NULL) {
		conf = fdt_subnode_offset(fit, confs, default_name);
		if (conf >= 0) {
			return conf;
		}
	}

	return fdt_first_subnode(fit, confs);
}

/*
 * 按签名节点的 pubkey_slot 从 OTP 读公钥（大端 x||y，64 或 96 字节）。
 * otp_cfg.key_header[slot] 的 type 必须与 algo 匹配：
 *   "sm3,sm2" -> SM2 公钥；"sha384,ecdsa384" -> ECDSA 公钥。
 * length 是密钥长度（16 字节为单位），必须不小于 key_len。
 */
static int fit_get_otp_pubkey(const void *fit, int sig_node, const void *algo,
			      int algo_len, uint32_t key_len, uint8_t *pubkey)
{
	const fdt32_t *slot_prop;
	uint32_t slot;
	uint32_t type;
	uint32_t length;
	uint32_t offset;
	uint16_t header;
	int len;

	slot_prop = fdt_getprop(fit, sig_node, FIT_PUBKEY_SLOT_PROP, &len);
	if (slot_prop == NULL) {
		slot_prop = fdt_getprop(fit, sig_node, FIT_PUBKEY_SLOT_PROP_ALT,
					&len);
	}
	if (slot_prop == NULL || len != (int)sizeof(fdt32_t)) {
		return -FDT_ERR_NOTFOUND;
	}

	slot = fdt32_to_cpu(*slot_prop);
	if (slot >= OTP_KEY_HEADER_COUNT) {
		return -FDT_ERR_BADVALUE;
	}

	header = *(const volatile uint16_t *)(otp_cfg + OTP_KEY_HEADER_OFFSET +
					      slot * sizeof(uint16_t));
	type = header & 0xf;
	length = (header >> 4) & 0xf;
	offset = (header >> 8) & 0xff;

	if (fit_algo_match(algo, algo_len, FIT_SIG_ALGO_SM2)) {
		if (type != OTP_KEY_TYPE_SM2_PUB) {
			return -FDT_ERR_BADVALUE;
		}
	} else if (fit_algo_match(algo, algo_len, FIT_SIG_ALGO_ECDSA384)) {
		if (type != OTP_KEY_TYPE_ECDSA_PUB) {
			return -FDT_ERR_BADVALUE;
		}
	} else {
		return -FDT_ERR_BADVALUE;
	}

	if (length == 0 || length * OTP_KEY_UNIT < key_len ||
	    OTP_KEY_START + offset * OTP_KEY_UNIT + key_len > OTP_KEY_AREA_END) {
		return -FDT_ERR_BADVALUE;
	}

	boot_otpv2_read(OTP_KEY_START + offset * OTP_KEY_UNIT,
			(uint32_t *)pubkey, key_len / sizeof(uint32_t));

	return 0;
}

static int fit_verify_signature(const void *fit, int sig_node, int conf_node)
{
	const fdt32_t *algo;
	const fdt32_t *value;
	const fdt32_t *strings;
	uint32_t pubkey[FIT_KEY_LEN_384 / sizeof(uint32_t)];
	uint8_t digest[FIT_DIGEST_MAX_LEN];
	uint32_t sig_len;
	uint32_t digest_len;
	uint32_t key_len;
	int value_len;
	int len;
	int count;
	int ret;
	int i;

	/* 支持 "sm3,sm2" / "sha384,ecdsa384" */
	algo = fdt_getprop(fit, sig_node, FIT_ALGO_PROP, &len);
	ret = fit_sig_params(algo, len, &digest_len, &sig_len, &key_len);
	if (ret < 0) {
		return -FDT_ERR_BADVALUE;
	}

	/* 公钥来源：签名节点的 pubkey_slot -> otp_cfg.key_header -> OTP */
	ret = fit_get_otp_pubkey(fit, sig_node, algo, len, key_len,
				 (uint8_t *)pubkey);
	if (ret < 0) {
		return ret;
	}

	value = fdt_getprop(fit, sig_node, FIT_VALUE_PROP, &value_len);
	if (value == NULL || (uint32_t)value_len != sig_len) {
		return -FDT_ERR_BADVALUE;
	}

	ret = fit_config_get_signed_nodes(fit, conf_node, &fit_nodes);
	if (ret <= 0) {
		return ret < 0 ? ret : -FDT_ERR_NOTFOUND;
	}

	count = fdt_find_regions(fit, fit_nodes.items, fit_nodes.count,
				 fit_exc_props, FIT_ARRAY_SIZE(fit_exc_props),
				 fit_regions, FIT_MAX_REGIONS - 1,
				 fit_path_buf, sizeof(fit_path_buf), 0);
	if (count <= 0 || count >= FIT_MAX_REGIONS - 1) {
		return count < 0 ? count : -FDT_ERR_NOSPACE;
	}

	/* hashed-strings: { offset, size }，offset 固定为 0，size 为字符串表长度 */
	strings = fdt_getprop(fit, sig_node, FIT_HASHED_STRINGS, &len);
	if (strings == NULL || len < 2 * (int)sizeof(fdt32_t)) {
		return -FDT_ERR_BADVALUE;
	}
	if (fdt32_to_cpu(strings[1]) > fdt_size_dt_strings(fit)) {
		return -FDT_ERR_BADVALUE;
	}
	fit_regions[count].offset = fdt_off_dt_strings(fit);
	fit_regions[count].size = (int)fdt32_to_cpu(strings[1]);
	count++;

	if (fit_algo_match(algo, len, FIT_SIG_ALGO_SM2)) {
		/* SM2: e = SM3(ZA || M)，M 为被签名的区域字节流 */
		if (!fit_sm2_hash_init((const uint8_t *)pubkey)) {
			return -FDT_ERR_BADVALUE;
		}
		for (i = 0; i < count; i++) {
			if (HAL_OTBN_SM3_Update(
				    (uint8_t *)fit + fit_regions[i].offset,
				    (uint32_t)fit_regions[i].size) != 0) {
				return -FDT_ERR_BADVALUE;
			}
		}
		if (HAL_OTBN_SM3_Final(digest) != 0) {
			return -FDT_ERR_BADVALUE;
		}
	} else {
		/* sha384,ecdsa384: 先做普通 SHA-384 */
		fit_hash_init((const char *)algo);
		for (i = 0; i < count; i++) {
			fit_hash_update(
				(const uint8_t *)fit + fit_regions[i].offset,
				(uint32_t)fit_regions[i].size);
		}
		fit_hash_final(digest);
	}

	ret = fit_sig_verify((const char *)algo, (const uint8_t *)pubkey,
			     key_len, digest, digest_len,
			     (const uint8_t *)value, sig_len);

	return ret == 1 ? 0 : -FDT_ERR_BADVALUE;
}

int fit_verify_config(const void *fit)
{
	int conf_node;
	int sig_node;
	int ret;
	int verified = 0;

	conf_node = fit_get_default_conf(fit);
	if (conf_node < 0) {
		return conf_node;
	}

	fdt_for_each_subnode(sig_node, fit, conf_node) {
		const char *name = fdt_get_name(fit, sig_node, NULL);

		if (name == NULL ||
		    strncmp(name, FIT_SIG_NODENAME,
			    strlen(FIT_SIG_NODENAME)) != 0) {
			continue;
		}
		ret = fit_verify_signature(fit, sig_node, conf_node);
		if (ret == 0) {
			verified = 1;
			break;
		}
	}

	return verified ? 0 : -FDT_ERR_BADVALUE;
}

/* ---------------------------- image hash ---------------------------- */

const char *fit_get_image_hash_algo(const void *fit, int image_node)
{
	int sub;

	fdt_for_each_subnode(sub, fit, image_node) {
		const char *name = fdt_get_name(fit, sub, NULL);
		const char *algo;

		if (name == NULL ||
		    strncmp(name, FIT_HASH_NODENAME,
			    strlen(FIT_HASH_NODENAME)) != 0) {
			continue;
		}

		algo = fdt_getprop(fit, sub, FIT_ALGO_PROP, NULL);
		if (algo != NULL) {
			return algo;
		}
	}

	return NULL;
}

bool fit_check_image_hash(const void *fit, int image_node,
			  const uint8_t *digest)
{
	int sub;

	fdt_for_each_subnode(sub, fit, image_node) {
		const char *name = fdt_get_name(fit, sub, NULL);
		const char *algo;
		const void *value;
		int hash_len;
		int len;

		if (name == NULL ||
		    strncmp(name, FIT_HASH_NODENAME,
			    strlen(FIT_HASH_NODENAME)) != 0) {
			continue;
		}

		algo = fdt_getprop(fit, sub, FIT_ALGO_PROP, &len);
		hash_len = fit_hash_len(algo, len);
		if (hash_len < 0) {
			continue;
		}

		value = fdt_getprop(fit, sub, FIT_VALUE_PROP, &len);
		if (value == NULL || len != hash_len) {
			continue;
		}

		if (memcmp(value, digest, hash_len) == 0) {
			return true;
		}
	}

	return false;
}

