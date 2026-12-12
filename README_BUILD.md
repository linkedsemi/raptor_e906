# build
- 编译 src/ 到 build/
```
$ ls build
    busybox
    linux
    opensbi
    raptor_e906
    u-boot
    zero_stage_boot
$ ls src
    busybox
    linux
    opensbi
    raptor_e906
    u-boot
    zero_stage_boot
```
- env
自行设定`ELF_NEWLIB_TOOLCHAIN_PATH` `LINUX_GLIBC_TOOLCHAIN_PATH` `PYTHON_VENV_ZEPHYR_PATH`
```
export ELF_NEWLIB_TOOLCHAIN_PATH="/xxx/Xuantie-900-gcc-elf-newlib-x86_64-V3.0.1"
export LINUX_GLIBC_TOOLCHAIN_PATH="/xxx/Xuantie-900-gcc-linux-6.6.36-glibc-x86_64-V3.5.0"
export PYTHON_VENV_ZEPHYR_PATH="/xxx/.venv/zephyr_xxx"
```
```
export PATH=$PATH:$ELF_NEWLIB_TOOLCHAIN_PATH/bin
export PATH=$PATH:$LINUX_GLIBC_TOOLCHAIN_PATH/bin
```
- 源码目录禁止产生新文件
- src
src已经ready，禁止agent执行git clone源码
```
mkdir src/raptor_e906
git clone git@10.10.20.8:sw/raptor_e906.git src/raptor_e906/raptor_e906
git clone git@10.10.20.8:sw/zero_stage_boot.git src/zero_stage_boot
git clone git@10.10.20.8:sw/opensbi.git src/opensbi
git clone git@10.10.20.8:sw/u-boot.git src/u-boot
git clone git@10.10.20.8:sw/linux.git src/linux
git clone -b 1_37_0 git@10.10.20.8:sw/busybox.git src/busybox
```
## E906
### LS_SDK && raptor_e906
```
source $PYTHON_VENV_ZEPHYR_PATH/bin/activate
export ZEPHYR_TOOLCHAIN_VARIANT=cross-compile

rm -rf build/LS_SDK

rm -rf build/raptor_e906
mkdir -p build/raptor_e906

cd src/raptor_e906
rm -rf .west
west init -l ./raptor_e906
west update
CROSS_COMPILE=$ELF_NEWLIB_TOOLCHAIN_PATH/bin/riscv64-unknown-elf- west build -p always -d ../../build/raptor_e906 -b lsraptor_evb raptor_e906

env -C modules/hal/linkedsemi/bootloader/boot_ram/raptor bash -c "rm -rf build;scons ic=raptor"
mv modules/hal/linkedsemi/bootloader/boot_ram/raptor/build ../../build/LS_SDK
```

## C908
### zero_stage_boot
```
rm -rf build/zero_stage_boot
mkdir -p build/zero_stage_boot
cd src/zero_stage_boot
cp -a . ../../build/zero_stage_boot/
make -C ../../build/zero_stage_boot clean
make -C ../../build/zero_stage_boot CROSS_COMPILE=riscv64-unknown-linux-gnu-
```

### opensbi
```
rm -rf build/opensbi
mkdir -p build/opensbi
cd src/opensbi
make O=../../build/opensbi PLATFORM=generic CROSS_COMPILE=riscv64-unknown-linux-gnu- clean
make O=../../build/opensbi PLATFORM=generic CROSS_COMPILE=riscv64-unknown-linux-gnu-
```

### u-boot
```
rm -rf build/u-boot
mkdir -p build/u-boot
cd src/u-boot
make O=../../build/u-boot CROSS_COMPILE=riscv64-unknown-linux-gnu- -j$(nproc) distclean
make O=../../build/u-boot CROSS_COMPILE=riscv64-unknown-linux-gnu- -j$(nproc) evb_ls2010_defconfig
make O=../../build/u-boot ARCH=riscv CROSS_COMPILE=riscv64-unknown-linux-gnu- -j$(nproc)
cp ../../build/u-boot/u-boot.dtb ../../build/
```

### linux
```
rm -rf build/linux
mkdir -p build/linux
cd src/linux
make O=../../build/linux clean
make O=../../build/linux ARCH=riscv CROSS_COMPILE=riscv64-unknown-linux-gnu- linkedsemi_ls2010_defconfig
make O=../../build/linux ARCH=riscv CROSS_COMPILE=riscv64-unknown-linux-gnu- -j$(nproc)
make O=../../build/linux ARCH=riscv CROSS_COMPILE=riscv64-unknown-linux-gnu- dtbs
cp ../../build/linux/arch/riscv/boot/dts/linkedsemi/evb_ls2010-linux.dtb ../../build/
```

### busybox
```
rm -rf build/busybox
mkdir -p build/busybox
cp src/raptor_e906/raptor_e906/busybox_config build/busybox/.config

cd src/busybox
make O=../../build/busybox clean
make O=../../build/busybox ARCH=riscv CROSS_COMPILE=riscv64-unknown-linux-gnu- -j$(nproc)
make O=../../build/busybox ARCH=riscv CROSS_COMPILE=riscv64-unknown-linux-gnu- CONFIG_PREFIX=_install install
```
### busybox initramfs
```
cd build/busybox/_install
mkdir -p dev proc sys

cat > init <<'EOF'
#!/bin/sh
mount -t devtmpfs devtmpfs /dev
mount -t proc proc /proc
mount -t sysfs sysfs /sys
exec 0</dev/console 1>/dev/console 2>&1
exec /bin/sh
EOF
chmod 755 init

cd ../../..
mkdir -p build/itb
fakeroot -- bash -c '
cd build/busybox/_install
rm -f dev/console
mknod dev/console c 5 1
find . -print0 | sort -z | cpio --null -o -H newc --owner=0:0 --reproducible | xz -6 --check=crc32 -T0 -c > ../../itb/busybox-initramfs.cpio.xz
'

./build/u-boot/tools/mkimage -A riscv -O linux -T ramdisk -C none \
  -n ls2010-busybox-initramfs \
  -d build/itb/busybox-initramfs.cpio.xz \
  build/itb/busybox-initramfs.cpio.xz.u-boot

./build/u-boot/tools/mkimage -l build/itb/busybox-initramfs.cpio.xz.u-boot
xxd -s 7 -l 1 -p build/itb/busybox-initramfs.cpio.xz
xz -dc build/itb/busybox-initramfs.cpio.xz | cpio -tv | grep dev/console
```
### boot linux.bin (gzip)
```
gzip -9 -k -c build/linux/arch/riscv/boot/Image > build/linux.bin
```
```
setenv kernel_comp_addr_r 0x120000000
setenv kernel_comp_size 0x900000
setenv initrd_high 0xffffffffffffffff
booti 0xc0200000 0x100000000 0x108000000
```

### mkimage boot.itb
- normal
```
./build/u-boot/tools/mkimage \
  -D "-I dts -O dtb -p 500 \
  -i build/opensbi/platform/generic/firmware \
  -i build \
  -i build/u-boot \
  -i build/zero_stage_boot" \
  -f src/raptor_e906/raptor_e906/boot.its \
  -E \
  build/itb/boot.itb
```

- secure
```
mkdir -p keys
openssl ecparam -name secp384r1 -genkey -noout -out keys/dev.pem
```
```
./build/u-boot/tools/mkimage \
  -D "-I dts -O dtb -p 500 \
  -i build/opensbi/platform/generic/firmware \
  -i build \
  -i build/u-boot \
  -i build/zero_stage_boot" \
  -f src/raptor_e906/raptor_e906/boot.its \
  -E  \
  -k keys \
  -r \
  build/itb/boot_signed.itb
```
