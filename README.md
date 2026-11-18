# raptor_e906

## 依赖

通过 west 清单拉取（见 `west.yml`）：

- `zephyr` —— linkedsemi fork，含 `lsraptor_evb` 板级与 `lsraptor` SoC
- `LS_SDK` —— `modules/hal/linkedsemi`，SSIv2 flash / IWDG 等 HAL

## 构建

```bash
west init -m http://10.10.20.8:8000/sw/raptor_e906.git raptor_c908_boot
cd raptor_c908_boot
west update
west build -b lsraptor_evb raptor_c908_boot
```
