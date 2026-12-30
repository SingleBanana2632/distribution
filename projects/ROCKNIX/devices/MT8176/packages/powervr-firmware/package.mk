# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 ROCKNIX (https://github.com/ROCKNIX)

PKG_NAME="powervr-firmware"
PKG_VERSION="8a58f81883f7be458daa34e418cc4079f995b279"
PKG_LICENSE="other"
PKG_SITE="https://gitlab.freedesktop.org/imagination/linux-firmware"
PKG_URL=""
PKG_DEPENDS_TARGET="toolchain"
PKG_LONGDESC="Open-source PowerVR Rogue GX6250 firmware (rogue_4.40.2.51_v1.fw)"
PKG_TOOLCHAIN="manual"

FW_FILE="rogue_4.40.2.51_v1.fw"
FW_SHA256="e6bf10aaf442798fd81df9b9122e7e85900aafe77fcbec34b426af435c2b1c44"
FW_URL="https://gitlab.freedesktop.org/imagination/linux-firmware/-/raw/${PKG_VERSION}/powervr/${FW_FILE}"

makeinstall_target() {
  local fw_dir="${INSTALL}/$(get_full_firmware_dir)/powervr"
  local cache_dir="${SOURCES}/${PKG_NAME}"
  mkdir -p "${fw_dir}" "${cache_dir}"

  if [ ! -f "${cache_dir}/${FW_FILE}" ] || ! echo "${FW_SHA256}  ${cache_dir}/${FW_FILE}" | sha256sum -c - >/dev/null 2>&1; then
    curl -fsSL -o "${cache_dir}/${FW_FILE}" "${FW_URL}"
    echo "${FW_SHA256}  ${cache_dir}/${FW_FILE}" | sha256sum -c -
  fi

  cp -f "${cache_dir}/${FW_FILE}" "${fw_dir}/${FW_FILE}"
}
