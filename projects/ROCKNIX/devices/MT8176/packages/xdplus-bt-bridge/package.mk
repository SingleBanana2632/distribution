# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 ROCKNIX (https://github.com/ROCKNIX)

PKG_NAME="xdplus-bt-bridge"
PKG_VERSION="1.0"
PKG_LICENSE="GPL-2.0-or-later"
PKG_SITE=""
PKG_URL=""
PKG_DEPENDS_TARGET="toolchain"
PKG_LONGDESC="H4 /dev/stpbt <-> /dev/vhci Bluetooth bridge for MT6630 on GPD XD+"
PKG_TOOLCHAIN="manual"

make_target() {
  ${CC} ${CFLAGS} ${LDFLAGS} -O2 -Wall -o xdplus-bt-bridge ${PKG_DIR}/sources/xdplus-bt-bridge.c
}

makeinstall_target() {
  mkdir -p ${INSTALL}/usr/bin
  cp -f xdplus-bt-bridge ${INSTALL}/usr/bin/xdplus-bt-bridge
  chmod 0755 ${INSTALL}/usr/bin/xdplus-bt-bridge
}

post_install() {
  enable_service xdplus-bt-bridge.service
}
