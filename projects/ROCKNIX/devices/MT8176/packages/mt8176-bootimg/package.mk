# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 ROCKNIX (https://github.com/ROCKNIX)

PKG_NAME="mt8176-bootimg"
PKG_VERSION="1.0"
PKG_LICENSE="GPL-2.0-or-later"
PKG_SITE=""
PKG_URL=""
PKG_DEPENDS_TARGET="toolchain"
PKG_LONGDESC="Android boot.img v0 packer helper for MediaTek MT8176 (GPD XD+)"
PKG_TOOLCHAIN="manual"

makeinstall_target() {
  mkdir -p ${INSTALL}/usr/share/bootloader
  cp -f ${PKG_DIR}/sources/pack_bootimg.py ${INSTALL}/usr/share/bootloader/pack_bootimg.py
  chmod 0755 ${INSTALL}/usr/share/bootloader/pack_bootimg.py
}
