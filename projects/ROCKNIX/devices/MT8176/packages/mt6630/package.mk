# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 ROCKNIX (https://github.com/ROCKNIX)

PKG_NAME="mt6630"
PKG_VERSION="ba17b9897e3ffd311cb3388cc0c3358d6b178911"
PKG_SHA256="08c960003941d4e04f91561647e813cc668fa7912f639099d899fdad7331dddf"
PKG_LICENSE="GPL-2.0"
PKG_SITE="https://github.com/gpd-xdplus/mt6630"
PKG_URL="https://github.com/gpd-xdplus/mt6630/archive/${PKG_VERSION}.tar.gz"
PKG_LONGDESC="MediaTek MT6630 WMT/STP + Wi-Fi gen3 out-of-tree driver for GPD XD+ (Linux 6.12)"
PKG_TOOLCHAIN="make"
PKG_IS_KERNEL_PKG="yes"

pre_make_target() {
  unset LDFLAGS
}

make_target() {
  kernel_make -C $(kernel_path) M=${PKG_BUILD} modules
}

makeinstall_target() {
  local mod_dir="${INSTALL}/$(get_full_module_dir)/kernel/drivers/net/wireless/mt6630"
  mkdir -p "${mod_dir}"
  cp -f common/mtk_wmt.ko wlan/wlan_gen3.ko "${mod_dir}/"

  mkdir -p "${INSTALL}/usr/bin"
  cp -f "${PKG_DIR}/sources/xdplus-mt6630-init" "${INSTALL}/usr/bin/xdplus-mt6630-init"
  chmod 0755 "${INSTALL}/usr/bin/xdplus-mt6630-init"
}

post_install() {
  enable_service mt6630-wifi.service
}
